/* RFC 1951 DEFLATE inflate, hand-written (no vendored code).
 *
 * The Predator map packages arrive as .zip files whose entries are DEFLATE
 * streams; the in-game importer and the predator_convert CLI both need to
 * inflate them. This is a small, dependency-free inflater: a LSB-first bit
 * reader, canonical Huffman decoding (fixed and dynamic tables), and the
 * LZ77 length/distance tables. It is pinned by tests against Python's
 * zlib (see tools/predator_convert.c --inflate and the pytest that feeds it
 * random streams).
 *
 * No I/O, no globals: the caller owns every buffer. */
#ifndef FCI_PREDATOR_INFLATE_H
#define FCI_PREDATOR_INFLATE_H

#include <stdint.h>
#include <stddef.h>

/* inflate a DEFLATE stream (no zlib wrapper) from in[0..inlen) into
 * out[0..outcap). Returns the number of bytes written on success, or a
 * negative error code. The stream must be complete (a final block) and must
 * end on a byte boundary; a stream that runs out of input mid-block is an
 * error. */
int fci_pred_inflate(const uint8_t *in, size_t inlen, uint8_t *out, size_t outcap, size_t *outlen);

/* the error codes (negative) */
enum {
    FCI_PRED_INFLATE_OK = 0,
    FCI_PRED_INFLATE_SHORT = -1,   /* ran out of input mid-stream */
    FCI_PRED_INFLATE_NOSPACE = -2, /* the output buffer is too small */
    FCI_PRED_INFLATE_BAD = -3,     /* corrupt stream (bad code, bad length, ...) */
};

#endif
