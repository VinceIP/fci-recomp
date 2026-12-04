/* Shared types and declarations for the Predator map import C port.
 * Portable C99, no Win32 in the core files. */
#ifndef FCI_PREDATOR_COMMON_H
#define FCI_PREDATOR_COMMON_H

#include <stdint.h>
#include <stddef.h>

/* --- dynamic byte buffer (grow-on-write) --- */
typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} fci_pred_buf;

void fci_pred_buf_init(fci_pred_buf *b);
void fci_pred_buf_free(fci_pred_buf *b);
void fci_pred_buf_reserve(fci_pred_buf *b, size_t need);
void fci_pred_buf_put(fci_pred_buf *b, const void *data, size_t len);
void fci_pred_buf_put_byte(fci_pred_buf *b, uint8_t c);
void fci_pred_buf_put_u16le(fci_pred_buf *b, uint16_t v);
void fci_pred_buf_put_u32le(fci_pred_buf *b, uint32_t v);
void fci_pred_buf_put_u32be(fci_pred_buf *b, uint32_t v);
uint8_t *fci_pred_buf_take(fci_pred_buf *b); /* returns data, resets buf */

/* --- little-endian readers --- */
static inline uint16_t fci_pred_u16le(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t fci_pred_u32le(const uint8_t *p)
{ return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static inline uint32_t fci_pred_u32be(const uint8_t *p)
{ return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3]; }
static inline int16_t fci_pred_i24le(const uint8_t *p)
{
    uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
    return (int16_t)v;
}

/* --- error codes --- */
enum {
    FCI_PRED_OK = 0,
    FCI_PRED_ERR_IO = 1,
    FCI_PRED_ERR_FORMAT = 2,
    FCI_PRED_ERR_OOM = 3,
    FCI_PRED_ERR_LOGIC = 4,
};

/* --- STFS reader (fci_predator_stfs.c) --- */
typedef struct {
    char name[64];
    uint8_t flags;
    int block_count;
    int start_block;
    uint32_t size;
} fci_pred_stfs_entry;

typedef struct {
    uint8_t *data;
    size_t data_len;
    char display_name[256];
    char publisher[256];
    uint32_t title_id;
    int content_type;
    int shift;
    fci_pred_stfs_entry *entries;
    int n_entries;
} fci_pred_stfs_pkg;

int fci_pred_stfs_read(const uint8_t *data, size_t len, fci_pred_stfs_pkg *pkg);
void fci_pred_stfs_free(fci_pred_stfs_pkg *pkg);
int fci_pred_stfs_read_file(const fci_pred_stfs_pkg *pkg, const fci_pred_stfs_entry *e, fci_pred_buf *out);

/* --- zip reader (fci_predator_zip.c) --- */
typedef struct {
    char name[256];
    uint32_t compressed_size;
    uint32_t uncompressed_size;
    uint32_t local_header_offset;
    int compression_method; /* 0=store, 8=deflate */
} fci_pred_zip_entry;

typedef struct {
    uint8_t *data;
    size_t data_len;
    fci_pred_zip_entry *entries;
    int n_entries;
} fci_pred_zip;

int fci_pred_zip_read(const uint8_t *data, size_t len, fci_pred_zip *zip);
void fci_pred_zip_free(fci_pred_zip *zip);
int fci_pred_zip_extract(const fci_pred_zip *zip, const fci_pred_zip_entry *e, fci_pred_buf *out);

/* --- CRC forge (fci_predator_crcforge.c) --- */
uint32_t fci_pred_crc_fwd(uint32_t state, const uint8_t *data, int len);
uint32_t fci_pred_crc_back(uint32_t state, const uint8_t *data, int len);
uint32_t fci_pred_crc_state_before(uint32_t crc, const uint8_t *suffix, int suffix_len);
/* forge: set free_pos[0..nfree-1] to '0'..'7' so fwd(prefix_state, template) == target.
 * Returns 1 on success (template modified in place), 0 if unsolvable. */
int fci_pred_crc_forge(uint32_t prefix_state, uint8_t *template_buf, int tlen, const int *free_pos, int nfree,
                       uint32_t target);

/* --- DXT1 encoder (fci_predator_dxt1.c) --- */
/* Decode a DDS texture (RGBA32 or DXT1) to 8-bit RGBA, halve by 2x2 box
 * average until size x size, encode as DXT1 body (size*size/2 bytes).
 * Returns 0 on success, negative on error. */
int fci_pred_dxt1_body(const uint8_t *dds, size_t dds_len, int size, uint8_t *out, size_t out_cap,
                       size_t *out_len);

/* --- converter (fci_predator_convert.c) --- */
/* See fci_predator_convert.h for the converter API. */

#endif /* FCI_PREDATOR_COMMON_H */
