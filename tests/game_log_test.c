/* Test driver for fci_game_log: the guest-printf formatter (fci_gamelog_vformat) and the log/path
 * filter (fci_gamelog_is_log). Compiles natively with the shipping source (src/fci_game_log.c), so
 * it exercises the card's own code, not a copy:
 *
 *   cc -std=gnu11 -O2 -Wall -Werror src/fci_game_log.c tests/game_log_test.c -o game_log_test
 *
 * The guest memory is a host buffer (g_xbox_mem_offset points at it), so guest VAs are offsets into
 * it, as in tests/fov_test.c.
 */
#include <stdio.h>
#include <string.h>

#include "recomp_types.h"
#include "fci_game_log.h"

/* the guest address space: VA 0 maps to the start of this buffer */
static char guest[0x00500000];
ptrdiff_t g_xbox_mem_offset = (ptrdiff_t)guest;
uint32_t g_esp = 0x00400000u;

#define FMT_VA 0x00410000u /* the format string */
#define ARG_VA 0x00420000u /* the variadic arguments */

static int nfail, ntotal;

static void put_fmt(const char *s)
{
    size_t n = strlen(s);
    memcpy(guest + FMT_VA, s, n + 1);
}

int main(void)
{
    /* --- fci_gamelog_is_log: a space means a log line, not a path or name --- */
    ntotal++; if (fci_gamelog_is_log("hello world") != 1) { nfail++; printf("FAIL islog: 'hello world'\n"); } else printf("ok   islog: 'hello world'\n");
    ntotal++; if (fci_gamelog_is_log("[FATAL ERROR] x") != 1) { nfail++; printf("FAIL islog: '[FATAL ERROR] x'\n"); } else printf("ok   islog: '[FATAL ERROR] x'\n");
    ntotal++; if (fci_gamelog_is_log("levels\\m01.m01.fat") != 0) { nfail++; printf("FAIL islog: path\n"); } else printf("ok   islog: path\n");
    ntotal++; if (fci_gamelog_is_log("piece01") != 0) { nfail++; printf("FAIL islog: 'piece01'\n"); } else printf("ok   islog: 'piece01'\n");
    ntotal++; if (fci_gamelog_is_log("") != 0) { nfail++; printf("FAIL islog: empty\n"); } else printf("ok   islog: empty\n");

    /* --- fci_gamelog_vformat --- */
    char out[512];

    /* no conversions */
    put_fmt("hello world");
    ntotal++;
    if (fci_gamelog_vformat(out, sizeof out, FMT_VA, ARG_VA) != 11 || strcmp(out, "hello world") != 0)
    { nfail++; printf("FAIL vformat plain: '%s'\n", out); }
    else printf("ok   vformat plain: '%s'\n", out);

    /* %% literal */
    put_fmt("100%%");
    ntotal++;
    if (fci_gamelog_vformat(out, sizeof out, FMT_VA, ARG_VA) != 4 || strcmp(out, "100%") != 0)
    { nfail++; printf("FAIL vformat percent: '%s'\n", out); }
    else printf("ok   vformat percent: '%s'\n", out);

    /* %d and %s (the %s argument is a guest pointer to a guest string) */
    put_fmt("level=%d mission=%s");
    {
        uint32_t i = 42;
        memcpy(guest + ARG_VA, &i, 4);
        memcpy(guest + 0x00430000u, "M01", 4);
        uint32_t sp = 0x00430000u;
        memcpy(guest + ARG_VA + 4, &sp, 4);
    }
    ntotal++;
    if (fci_gamelog_vformat(out, sizeof out, FMT_VA, ARG_VA) != 20 || strcmp(out, "level=42 mission=M01") != 0)
    { nfail++; printf("FAIL vformat d+s: '%s'\n", out); }
    else printf("ok   vformat d+s: '%s'\n", out);

    /* %x */
    put_fmt("id=%x");
    {
        uint32_t v = 0xabcd;
        memcpy(guest + ARG_VA, &v, 4);
    }
    ntotal++;
    if (fci_gamelog_vformat(out, sizeof out, FMT_VA, ARG_VA) != 7 || strcmp(out, "id=abcd") != 0)
    { nfail++; printf("FAIL vformat x: '%s'\n", out); }
    else printf("ok   vformat x: '%s'\n", out);

    /* %f (double, 8 bytes) */
    put_fmt("fov=%g");
    {
        double d = 1.5;
        memcpy(guest + ARG_VA, &d, 8);
    }
    ntotal++;
    if (fci_gamelog_vformat(out, sizeof out, FMT_VA, ARG_VA) != 7 || strcmp(out, "fov=1.5") != 0)
    { nfail++; printf("FAIL vformat f: '%s'\n", out); }
    else printf("ok   vformat f: '%s'\n", out);

    /* %c */
    put_fmt("c=%c");
    {
        uint32_t v = 'A';
        memcpy(guest + ARG_VA, &v, 4);
    }
    ntotal++;
    if (fci_gamelog_vformat(out, sizeof out, FMT_VA, ARG_VA) != 3 || strcmp(out, "c=A") != 0)
    { nfail++; printf("FAIL vformat c: '%s'\n", out); }
    else printf("ok   vformat c: '%s'\n", out);

    /* a path (no space): formatted correctly but is_log rejects it */
    put_fmt("levels\\%s.fat");
    {
        uint32_t sp = 0x00430000u;
        memcpy(guest + 0x00430000u, "m01", 4);
        memcpy(guest + ARG_VA, &sp, 4);
    }
    ntotal++;
    int len = fci_gamelog_vformat(out, sizeof out, FMT_VA, ARG_VA);
    if (len != 14 || strcmp(out, "levels\\m01.fat") != 0 || fci_gamelog_is_log(out) != 0)
    { nfail++; printf("FAIL vformat path: '%s' islog=%d\n", out, fci_gamelog_is_log(out)); }
    else printf("ok   vformat path: '%s' (filtered)\n", out);

    /* a long format string is bounded (no overrun): 600 'a's, expect 511 kept */
    {
        for (int i = 0; i < 600; i++)
            guest[FMT_VA + i] = 'a';
        guest[FMT_VA + 600] = 0;
    }
    ntotal++;
    len = fci_gamelog_vformat(out, sizeof out, FMT_VA, ARG_VA);
    if (len != 511 || out[511] != 0)
    { nfail++; printf("FAIL vformat bound: len=%d\n", len); }
    else printf("ok   vformat bound: len=%d\n", len);

    /* a NULL format string is refused */
    ntotal++;
    if (fci_gamelog_vformat(out, sizeof out, 0, ARG_VA) != -1)
    { nfail++; printf("FAIL vformat null\n"); }
    else printf("ok   vformat null\n");

    printf("\n%d tests, %d failed\n", ntotal, nfail);
    return nfail ? 1 : 0;
}
