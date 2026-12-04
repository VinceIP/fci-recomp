/* LZMA-alone (.lzma) decoding into a caller buffer of the known unpacked size: Predator's disc archives. */
#ifndef FCI_LZMA_H
#define FCI_LZMA_H

#include <stddef.h>
#include <stdint.h>

/* 0 when in (props, dictionary size, u64 size, range-coded data) unpacks to exactly out_len bytes; nonzero on
 * corrupt or short input. Never reads or writes out of bounds. */
int fci_lzma_alone_decode(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_len);

#endif
