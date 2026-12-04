/* Hostile inputs for the Predator import parsers (zip, STFS): each must be rejected with
 * FCI_PRED_ERR_FORMAT, not read past its buffer or abort. Prints one "name rc" line per case.
 *
 *   pytest tests/test_predator_hostile_c.py
 */
#include "fci_predator_common.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void le32(uint8_t *p, uint32_t v) { le16(p, (uint16_t)v); le16(p + 2, (uint16_t)(v >> 16)); }

/* a zip of one central directory entry at 0 and the EOCD right after it */
static uint8_t *zip_one(size_t *len, uint16_t name_len, uint32_t usize, int method)
{
    size_t n = 46 + 22;
    uint8_t *z = calloc(1, n);
    le32(z, 0x02014b50);
    le16(z + 10, (uint16_t)method);
    le32(z + 24, usize);
    le16(z + 28, name_len);
    le32(z + 42, 0);
    uint8_t *e = z + 46;
    le32(e, 0x06054b50);
    le16(e + 10, 1);
    le32(e + 16, 0);
    *len = n;
    return z;
}

int main(void)
{
    size_t n;
    fci_pred_zip zip;

    /* the central directory entry's name runs past the end of the file */
    uint8_t *z = zip_one(&n, 4000, 10, 0);
    printf("zip_name_overrun %d\n", fci_pred_zip_read(z, n, &zip));
    free(z);

    /* the directory offset points past the end */
    z = zip_one(&n, 0, 10, 0);
    le32(z + 46 + 16, 0xFFFFFFFFu);
    printf("zip_cd_offset %d\n", fci_pred_zip_read(z, n, &zip));
    free(z);

    /* a deflated entry claiming 4 GB: rejected before the reserve (which aborts on failure) */
    z = zip_one(&n, 0, 0xFFFFFFF0u, 8);
    fci_pred_zip_entry e = {0};
    e.compression_method = 8;
    e.uncompressed_size = 0xFFFFFFF0u;
    e.local_header_offset = 0;
    uint8_t lh[64] = {0};
    le32(lh, 0x04034b50);
    fci_pred_zip big = {lh, sizeof(lh), &e, 1};
    fci_pred_buf out = {0};
    printf("zip_huge_entry %d\n", fci_pred_zip_extract(&big, &e, &out));
    fci_pred_buf_free(&out);
    free(z);

    /* exactly an EOCD and nothing else: valid, no entries (the scan must not read past the end) */
    uint8_t *eo = calloc(1, 22);
    le32(eo, 0x06054b50);
    printf("zip_bare_eocd %d\n", fci_pred_zip_read(eo, 22, &zip));
    fci_pred_zip_free(&zip);
    free(eo);

    /* an STFS header cut before the publisher field */
    uint8_t *s = calloc(1, 0x500);
    memcpy(s, "CON ", 4);
    fci_pred_stfs_pkg pkg;
    printf("stfs_short %d\n", fci_pred_stfs_read(s, 0x500, &pkg));
    free(s);
    return 0;
}
