/* Test the portable manifest line rule (fci_pred_manifest_status). Compiles and
 * runs on any platform. The manifest is append-only, so the last line for a
 * hash decides. This tests the real function the runtime uses, not a replica.
 *
 * Statuses: 1=ok (final: skip), 2=fail (final: not retried), 3=older ok, 0=re-convert. */
#include "fci_predator_convert.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Format a 20-byte hash as 40 lowercase hex chars. */
static void hash_hex(const uint8_t *sha1, char out[41])
{
    for (int i = 0; i < 20; i++)
        sprintf(out + i * 2, "%02x", sha1[i]);
    out[40] = 0;
}

int main(void)
{
    /* Two distinct hashes, as 20 raw bytes. */
    uint8_t hA[20], hB[20];
    for (int i = 0; i < 20; i++) {
        hA[i] = (uint8_t)(0xA0 + i);
        hB[i] = (uint8_t)(0xB0 + i);
    }
    char hexA[41], hexB[41];
    hash_hex(hA, hexA);
    hash_hex(hB, hexB);

    /* Build manifest texts with the correct 40-char hex prefix. */
    char t_okcur[128], t_okold[128], t_okv2[128], t_okplain[128], t_failcur[128], t_failold[128];
    char t_failfut[128], t_other[128], t_garbage[128];
    sprintf(t_okcur, "%s ok@3 sf /p\n", hexA);
    sprintf(t_okold, "%s ok@1 sf /p\n", hexA);
    sprintf(t_okv2, "%s ok@2 sf /p\n", hexA);
    sprintf(t_okplain, "%s ok sf /p\n", hexA);
    sprintf(t_failcur, "%s fail@3 r /p\n", hexA);
    sprintf(t_failold, "%s fail@1 r /p\n", hexA);
    sprintf(t_failfut, "%s fail@99 r /p\n", hexB);
    sprintf(t_other, "%s ok@3 other /p\n", hexB);
    sprintf(t_garbage, "%s garbage /p\n", hexA);

    /* Multi-line: the last line for a hash decides; an unrelated hash between
     * them does not affect the result. */
    char t_plain_then_ok[512], t_ok_then_fail[512];
    char t_plain_other_ok[512], t_ok_other_fail[512];
    sprintf(t_plain_then_ok, "%s\n%s\n", t_okplain, t_okcur);
    sprintf(t_ok_then_fail, "%s\n%s\n", t_okcur, t_failcur);
    sprintf(t_plain_other_ok, "%s\n%s\n%s\n", t_okplain, t_other, t_okcur);
    sprintf(t_ok_other_fail, "%s\n%s\n%s\n", t_okcur, t_other, t_failcur);

    int failures = 0;
    struct {
        const char *text;
        const uint8_t *sha1;
        int expect;
        const char *name;
    } tests[] = {
        { t_okcur, hA, 1, "ok@current" },
        { t_okold, hA, 3, "ok@older" },
        { t_okv2, hA, 3, "ok@v2 (thumbnail screenshot) re-converts" },
        { t_okplain, hA, 3, "ok (no version)" },
        { t_failcur, hA, 2, "fail@current" },
        { t_failold, hA, 0, "fail@older" },
        { t_failfut, hB, 0, "fail@future" },
        { t_other, hA, 0, "different hash" },
        { t_garbage, hA, 0, "unrecognised status" },
        { t_plain_then_ok, hA, 1, "versionless ok then ok@3 -> skip" },
        { t_ok_then_fail, hA, 2, "ok@3 then fail@3 -> fail" },
        { t_plain_other_ok, hA, 1, "unrelated hash between -> skip" },
        { t_ok_other_fail, hA, 2, "unrelated hash between -> fail" },
    };
    int n = (int)(sizeof(tests) / sizeof(tests[0]));

    for (int i = 0; i < n; i++) {
        size_t len = strlen(tests[i].text);
        int got = fci_pred_manifest_status(tests[i].text, len, tests[i].sha1);
        if (got != tests[i].expect) {
            printf("FAIL %s: expected %d, got %d\n", tests[i].name, tests[i].expect, got);
            failures++;
        } else {
            printf("ok   %s\n", tests[i].name);
        }
    }

    printf("%d checks, %d failed\n", n, failures);
    return failures ? 1 : 0;
}
