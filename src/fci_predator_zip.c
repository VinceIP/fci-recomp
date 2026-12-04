/* Zip reader: parse the central directory and extract files.
 * Supports stored (method 0) and deflated (method 8) entries.
 * Uses fci_pred_inflate for deflated entries. */
#include "fci_predator_common.h"
#include "fci_predator_inflate.h"
#include <string.h>
#include <stdlib.h>

/* Find the End of Central Directory record (scan from the end). */
static const uint8_t *find_eocd(const uint8_t *data, size_t len, size_t *eocd_off)
{
    if (len < 22)
        return NULL;
    /* EOCD signature: 0x06054b50, minimum size 22, comment up to 65535 */
    size_t max_scan = len - 21 < 65536 ? len - 21 : 65536; /* the record is 22 bytes, its comment <= 65535 */
    for (size_t i = 0; i < max_scan; i++) {
        size_t off = len - 22 - i;
        if (data[off] == 0x50 && data[off + 1] == 0x4b && data[off + 2] == 0x05 && data[off + 3] == 0x06) {
            *eocd_off = off;
            return data + off;
        }
    }
    return NULL;
}

int fci_pred_zip_read(const uint8_t *data, size_t len, fci_pred_zip *zip)
{
    memset(zip, 0, sizeof(*zip));
    size_t eocd_off;
    const uint8_t *eocd = find_eocd(data, len, &eocd_off);
    if (!eocd)
        return FCI_PRED_ERR_FORMAT;

    uint16_t n_entries = fci_pred_u16le(eocd + 10);
    uint32_t cd_offset = fci_pred_u32le(eocd + 16);
    if ((size_t)cd_offset >= len)
        return FCI_PRED_ERR_FORMAT;

    zip->data = (uint8_t *)data;
    zip->data_len = len;
    zip->entries = calloc((size_t)n_entries + 1, sizeof(fci_pred_zip_entry));
    if (!zip->entries)
        return FCI_PRED_ERR_OOM;

    size_t at = cd_offset;
    for (int i = 0; i < n_entries; i++) {
        const uint8_t *p = data + at;
        /* Central directory file header signature: 0x02014b50; the entry must fit in the file */
        if (len - at < 46 || p[0] != 0x50 || p[1] != 0x4b || p[2] != 0x01 || p[3] != 0x02
            || len - at - 46
                       < (size_t)fci_pred_u16le(p + 28) + fci_pred_u16le(p + 30) + fci_pred_u16le(p + 32)) {
            fci_pred_zip_free(zip);
            return FCI_PRED_ERR_FORMAT;
        }
        fci_pred_zip_entry *e = &zip->entries[i];
        e->compression_method = fci_pred_u16le(p + 10);
        e->compressed_size = fci_pred_u32le(p + 20);
        e->uncompressed_size = fci_pred_u32le(p + 24);
        uint16_t name_len = fci_pred_u16le(p + 28);
        uint16_t extra_len = fci_pred_u16le(p + 30);
        uint16_t comment_len = fci_pred_u16le(p + 32);
        e->local_header_offset = fci_pred_u32le(p + 42);
        int copy = name_len < 255 ? name_len : 255;
        memcpy(e->name, p + 46, copy);
        e->name[copy] = 0;
        at += 46 + (size_t)name_len + extra_len + comment_len;
        zip->n_entries++;
    }
    return FCI_PRED_OK;
}

void fci_pred_zip_free(fci_pred_zip *zip)
{
    free(zip->entries);
    zip->entries = NULL;
    zip->n_entries = 0;
    zip->data = NULL;
}

int fci_pred_zip_extract(const fci_pred_zip *zip, const fci_pred_zip_entry *e, fci_pred_buf *out)
{
    /* Read the local file header to find the data offset */
    size_t lh_off = e->local_header_offset;
    if (lh_off + 30 > zip->data_len)
        return FCI_PRED_ERR_FORMAT;
    const uint8_t *lh = zip->data + lh_off;
    if (lh[0] != 0x50 || lh[1] != 0x4b || lh[2] != 0x03 || lh[3] != 0x04)
        return FCI_PRED_ERR_FORMAT;
    uint16_t name_len = fci_pred_u16le(lh + 26);
    uint16_t extra_len = fci_pred_u16le(lh + 28);
    size_t data_off = lh_off + 30 + name_len + extra_len;
    if (data_off + e->compressed_size > zip->data_len)
        return FCI_PRED_ERR_FORMAT;
    const uint8_t *comp_data = zip->data + data_off;

    if (e->compression_method == 0) {
        /* stored */
        fci_pred_buf_put(out, comp_data, e->compressed_size);
    } else if (e->compression_method == 8) {
        /* deflated; the size comes from the file and the reserve aborts on failure: cap it */
        if (e->uncompressed_size > (256u << 20))
            return FCI_PRED_ERR_FORMAT;
        fci_pred_buf_reserve(out, e->uncompressed_size);
        size_t out_len = 0;
        int r = fci_pred_inflate(comp_data, e->compressed_size, out->data + out->len, e->uncompressed_size,
                                 &out_len);
        if (r != FCI_PRED_INFLATE_OK)
            return FCI_PRED_ERR_FORMAT;
        out->len += out_len;
    } else {
        return FCI_PRED_ERR_FORMAT;
    }
    return FCI_PRED_OK;
}
