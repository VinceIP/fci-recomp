/* DXT1 encoder declarations (types are in fci_predator_common.h). */
#ifndef FCI_PREDATOR_DXT1_H
#define FCI_PREDATOR_DXT1_H
#include "fci_predator_common.h"

/* Encode one 4x4 block (r/g/b each 16 values, row-major) as the 8 bytes of a
 * DXT1 block (the same BC1 rules as fci_pred_dxt1_body). */
void fci_pred_bc1_encode(const int *r, const int *g, const int *b, uint8_t *out);

#endif
