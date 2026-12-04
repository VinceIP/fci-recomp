/* gfx-grass-distance: fci_grass.c, fci_grass_slots.c */
#ifndef FCI_GRASS_H
#define FCI_GRASS_H

#include <stdint.h>

/* the game's slot: the sector, its vertex buffer, the frame it was last drawn in */
struct grass_slot {
    uint32_t key, buffer, frame;
};

#define GRASS_HINT_BITS 12

float fci_grass_option(void);
uint32_t fci_grass_search(const struct grass_slot *t, uint32_t used, uint32_t cap, uint32_t key,
                          uint16_t *hints);

#endif
