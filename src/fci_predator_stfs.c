/* STFS (Standard Title File System) reader for Xbox 360 CON packages.
 * Ported from tools/stfs.py. Read-only: the package is never modified. */
#include "fci_predator_common.h"
#include <string.h>
#include <stdlib.h>

#define BLOCK     0x1000
#define FT_OFFSET 0xC000
#define FT_ENTRY  64
#define GROUP0    0xAA
#define GROUP1    0x70E4

static int is_magic(const uint8_t *d)
{ return memcmp(d, "CON ", 4) == 0 || memcmp(d, "LIVE", 4) == 0 || memcmp(d, "PIRS", 4) == 0; }

static int table_size_shift(uint32_t header_size)
{ return (((header_size + 0xFFF) & 0xF000) >> 0xC) == 0xB ? 0 : 1; }

static int fix_blocknum(int i, int shift)
{
    int sep = 0;
    if (i >= GROUP0)
        sep += ((i / GROUP0) + 1) << shift;
    if (i >= GROUP1)
        sep += ((i / GROUP1) + 1) << shift;
    return i + sep;
}

static size_t block_offset(int i, int shift) { return FT_OFFSET + (size_t)fix_blocknum(i, shift) * BLOCK; }

/* Decode UTF-16BE to Latin-1 (one byte per character).
 * Code points 0x00-0xFF map to the same byte; above U+00FF become '?'. */
static int utf16be_to_latin1(const uint8_t *src, size_t src_len, char *dst, size_t dst_cap)
{
    size_t di = 0;
    for (size_t i = 0; i + 1 < src_len && di + 1 < dst_cap; i += 2) {
        uint16_t c = (uint16_t)(src[i] << 8 | src[i + 1]);
        if (c == 0)
            break;
        dst[di++] = (c <= 0xFF) ? (char)c : '?';
    }
    dst[di] = 0;
    return (int)di;
}

int fci_pred_stfs_read(const uint8_t *data, size_t len, fci_pred_stfs_pkg *pkg)
{
    memset(pkg, 0, sizeof(*pkg));
    if (len < 0x1711) /* the header's name and publisher fields end here */
        return FCI_PRED_ERR_FORMAT;
    if (!is_magic(data))
        return FCI_PRED_ERR_FORMAT;

    uint32_t header_size = fci_pred_u32be(data + 0x340);
    pkg->shift = table_size_shift(header_size);
    pkg->title_id = fci_pred_u32be(data + 0x360);
    pkg->content_type = (int)(int32_t)fci_pred_u32be(data + 0x344);

    /* display name: UTF-16BE at 0x411, up to 0x900 bytes */
    utf16be_to_latin1(data + 0x411, 0x900, pkg->display_name, sizeof(pkg->display_name));
    /* publisher: UTF-16BE at 0x1611, up to 0x100 bytes */
    utf16be_to_latin1(data + 0x1611, 0x100, pkg->publisher, sizeof(pkg->publisher));

    pkg->data = (uint8_t *)data; /* borrowed, not owned */
    pkg->data_len = len;

    /* file table at FT_OFFSET */
    size_t ft_start = FT_OFFSET;
    if (ft_start >= len)
        return FCI_PRED_ERR_FORMAT;
    int max_entries = (int)((len - ft_start) / FT_ENTRY);
    pkg->entries = calloc((size_t)max_entries + 1, sizeof(fci_pred_stfs_entry));
    if (!pkg->entries)
        return FCI_PRED_ERR_OOM;

    for (int i = 0; i < max_entries; i++) {
        size_t off = ft_start + (size_t)i * FT_ENTRY;
        const uint8_t *e = data + off;
        int flen = e[0x28] & 0x3F;
        if (flen == 0)
            break;
        fci_pred_stfs_entry *ent = &pkg->entries[pkg->n_entries];
        int copy = flen < 63 ? flen : 63;
        memcpy(ent->name, e, (size_t)copy);
        ent->name[copy] = 0;
        ent->flags = e[0x28];
        ent->block_count = (int)fci_pred_i24le(e + 0x29);
        ent->start_block = (int)fci_pred_i24le(e + 0x2F);
        ent->size = fci_pred_u32be(e + 0x34);
        pkg->n_entries++;
    }
    return FCI_PRED_OK;
}

void fci_pred_stfs_free(fci_pred_stfs_pkg *pkg)
{
    free(pkg->entries);
    pkg->entries = NULL;
    pkg->n_entries = 0;
    pkg->data = NULL;
}

int fci_pred_stfs_read_file(const fci_pred_stfs_pkg *pkg, const fci_pred_stfs_entry *e, fci_pred_buf *out)
{
    int sb = e->start_block;
    int total = e->block_count;
    uint32_t size = e->size;
    for (int b = 0; b < total; b++) {
        size_t off = block_offset(sb + b, pkg->shift);
        if (off + BLOCK > pkg->data_len)
            return FCI_PRED_ERR_FORMAT;
        fci_pred_buf_put(out, pkg->data + off, BLOCK);
    }
    if (out->len > size)
        out->len = size;
    return FCI_PRED_OK;
}
