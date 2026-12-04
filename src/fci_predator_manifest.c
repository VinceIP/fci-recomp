/* Portable manifest line rule (no Win32): the manifest is append-only, so the
 * last line for a hash decides. fci_predator_import.c reads the file and calls
 * this; tests/manifest_test.c tests it directly.
 *
 * Returns 1=ok (final: skip), 2=fail (final: not retried), 3=ok by an older converter (re-convert, unless
 * the player deleted the map), 0=not found or re-convert (an older fail, or an unrecognised status). */
#include "fci_predator_convert.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int fci_pred_manifest_status(const char *text, size_t len, const uint8_t *sha1)
{
    char hash_hex[65];
    for (int i = 0; i < 20; i++)
        sprintf(hash_hex + i * 2, "%02x", sha1[i]);
    hash_hex[40] = 0;

    int result = 0;
    const char *p = text;
    const char *end = text + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t line_len = nl ? (size_t)(nl - p) : (size_t)(end - p);
        /* a line is "<40 hex> <status> <detail> <source>"; the status starts at 41 */
        if (line_len > 41 && strncmp(p, hash_hex, 40) == 0 && p[40] == ' ') {
            const char *s = p + 41;
            result = 0; /* last line for this hash: default is re-convert */
            if (strncmp(s, "ok@", 3) == 0 && atoi(s + 3) == FCI_PRED_CONVERTER_VERSION)
                result = 1;
            else if (strncmp(s, "fail@", 5) == 0 && atoi(s + 5) == FCI_PRED_CONVERTER_VERSION)
                result = 2;
            else if (strncmp(s, "ok", 2) == 0 && (s[2] == ' ' || s[2] == '@'))
                result = 3;
        }
        if (!nl)
            break;
        p = nl + 1;
    }
    return result;
}
