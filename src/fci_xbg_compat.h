/* Accept Instincts v0 XBG model resources in Evolution: see fci_xbg_compat.c. */
#ifndef FCI_XBG_COMPAT_H
#define FCI_XBG_COMPAT_H

#include <stdint.h>

#define FCI_XBG_HDR_V0 0x01010900u
#define FCI_XBG_HDR_V1 0x01010901u

/* Flip the header at guest VA hdr_va from the Instincts v0 marker to the v1 Evolution's loader
 * wants. Returns 1 if it converted, 0 if the header was not v0. */
int fci_xbgcompat_migrate(uint32_t hdr_va);

/* How many v0 headers this process has converted. */
uint32_t fci_xbgcompat_conversions(void);

/* How many v0 shape streams this process has had their node d2 bits 6-13 cleared. */
uint32_t fci_xbgcompat_shape_conversions(void);

/* The prehook on Evolution's XBG resource loader (sub_001BA913, data/evolution/default.profile.json).
 * Records the resource range and flips v0->v1. */
void fci_prehook_001BA913(void);

/* The prehook on Evolution's shape Load method (sub_0030ED0B, shape vtable 004DCEF8 +0x48).
 * If the stream position is in a recorded v0 range, clears d2 bits 6-13 of the nodes in place. */
void fci_prehook_0030ED0B(void);

#endif
