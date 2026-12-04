/* RECOMP_FCI_GAME_LOG=1 (fci.ini key: game-log): mirror the game's own log and script errors to
 * stderr as "[FCI] game: <text>" lines. Default off. See fci_game_log.h for the hook point.
 *
 * The prehook is written for the default title (Instincts) at sub_0029EBD0; Evolution reuses it
 * from its profile with the third element naming this address (data/evolution/default.profile.json,
 * sub_0039CBB5). Both are the same CRT vsprintf wrapper with the same argument layout
 * (buffer, format, variadic args), so one prehook serves both titles.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp_types.h"
#include "fci_game_log.h"

static int game_log_enabled;

void fci_gamelog_init(void)
{
    const char *v = getenv("RECOMP_FCI_GAME_LOG");
    game_log_enabled
            = (v != NULL) && (v[0] == '1' || v[0] == 't' || v[0] == 'T' || v[0] == 'y' || v[0] == 'Y');
    if (v != NULL && v[0] == '2')
        game_log_enabled = 2; /* every formatted string, paths too: asset lookups for diagnosis */
}

int fci_gamelog_is_log(const char *msg) { return strchr(msg, ' ') != NULL; }

int fci_gamelog_vformat(char *out, size_t cap, uint32_t fmt_va, uint32_t args_base)
{
    if (cap == 0)
        return -1;
    out[0] = 0;
    if (fmt_va == 0)
        return -1;

    /* the format string, read from guest memory with a hard bound */
    char fmt[512];
    size_t n = 0;
    for (int i = 0; i < 511; i++) {
        char c = (char)MEM8(fmt_va + (size_t)i);
        if (!c)
            break;
        fmt[n++] = c;
    }
    fmt[n] = 0;

    size_t o = 0;
    size_t off = 0; /* running offset into the guest variadic arguments */
    const char *p = fmt;
    while (*p && o < cap - 1) {
        if (*p != '%') {
            out[o++] = *p++;
            continue;
        }
        p++; /* consume the % */
        const char *q = p;
        while (*q && strchr("-+ #0", *q) != NULL)
            q++; /* flags */
        while (*q >= '0' && *q <= '9')
            q++; /* width */
        if (*q == '.') {
            q++;
            while (*q >= '0' && *q <= '9')
                q++;
        } /* precision */
        while (*q == 'l')
            q++; /* length modifier */
        char conv = *q;
        p = q + 1; /* past the conversion character */

        if (conv == '%') {
            out[o++] = '%';
            continue;
        }

        if (conv == 's' || conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X'
            || conv == 'o' || conv == 'c' || conv == 'p') {
            uint32_t v = MEM32(args_base + off);
            off += 4;
            int w = 0;
            switch (conv) {
            case 's':
                for (int i = 0; i < 255 && o < cap - 1; i++) {
                    char c = (char)MEM8(v + (size_t)i);
                    if (!c)
                        break;
                    out[o++] = c;
                }
                break;
            case 'c':
                out[o++] = (char)v;
                break;
            case 'd':
            case 'i':
                w = snprintf(out + o, cap - o, "%d", (int)v);
                break;
            case 'u':
                w = snprintf(out + o, cap - o, "%u", v);
                break;
            case 'x':
                w = snprintf(out + o, cap - o, "%x", v);
                break;
            case 'X':
                w = snprintf(out + o, cap - o, "%X", v);
                break;
            case 'o':
                w = snprintf(out + o, cap - o, "%o", v);
                break;
            case 'p':
                w = snprintf(out + o, cap - o, "%p", (void *)(uintptr_t)v);
                break;
            default:
                break;
            }
            if (w > 0)
                o += (size_t)w;
        } else if (conv == 'f' || conv == 'e' || conv == 'E' || conv == 'g' || conv == 'G') {
            double d = MEMD(args_base + off);
            off += 8;
            int w = 0;
            switch (conv) {
            case 'f':
                w = snprintf(out + o, cap - o, "%f", d);
                break;
            case 'e':
                w = snprintf(out + o, cap - o, "%e", d);
                break;
            case 'E':
                w = snprintf(out + o, cap - o, "%E", d);
                break;
            case 'g':
                w = snprintf(out + o, cap - o, "%g", d);
                break;
            case 'G':
                w = snprintf(out + o, cap - o, "%G", d);
                break;
            default:
                break;
            }
            if (w > 0)
                o += (size_t)w;
        } else {
            /* an unrecognised conversion: emit it literally rather than guessing an argument */
            out[o++] = '%';
            if (conv)
                out[o++] = conv;
        }
    }
    out[o] = 0;
    return (int)o;
}

/* The CRT vsprintf wrapper (Instincts sub_0029EBD0, Evolution sub_0039CBB5): (buffer, format,
 * variadic args). arg2 (g_esp+8) is the format string; the variadic arguments start at g_esp+12.
 * Format the message, keep only the log-looking ones, and mirror them to stderr. */
void fci_prehook_0029EBD0(void)
{
    if (!game_log_enabled)
        return;
    uint32_t fmt = MEM32(g_esp + 8);
    char msg[1024];
    int len = fci_gamelog_vformat(msg, sizeof msg, fmt, (uint32_t)(g_esp + 12));
    if (len <= 0 || (game_log_enabled != 2 && !fci_gamelog_is_log(msg)))
        return;
    fprintf(stderr, "[FCI] game: %s\n", msg);
    fflush(stderr);
}
