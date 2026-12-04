/* The detail grass sector budget. The renderer draws at most 128 grass sectors a frame (+0xFC, shared by every
 * grass grid), from 256 vertex buffers it reuses by sector (the slot table in the renderer, +0x104; the count in
 * use at +0x100, the frame number at +0x105C). Longer distances need more, so with gfx-grass-distance set the
 * table is a larger block in guest memory. The sites (tools/compile.py, the Evolution profile) use a base that
 * keeps the game's own offsets; with the option unset it is the renderer, and nothing changes. */
#include <stdio.h>
#include <string.h>

#include "fci_grass.h"
#include "recomp_types.h"

#define SLOTS   2048u
#define SECTORS 1024u /* half the slots, as in the original: the last frame's buffers stay untouched */
#define TABLE   0x104u

extern uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);

static uint32_t s_block, s_renderer;
static uint16_t s_hints[1u << GRASS_HINT_BITS];

static int moved(uint32_t renderer) { return s_block && renderer == s_renderer; }

uint32_t fci_grass_slots(uint32_t renderer) { return moved(renderer) ? s_block - TABLE : renderer; }
uint32_t fci_grass_slot_count(uint32_t renderer) { return moved(renderer) ? SLOTS : 256; }
uint32_t fci_grass_sectors(uint32_t renderer) { return moved(renderer) ? SECTORS : 128; }

/* the table is being made: the block is allocated once and kept */
uint32_t fci_grass_slots_init(uint32_t renderer)
{
    if (!s_block && fci_grass_option() > 0.0f) {
        s_block = xbox_HeapAlloc(SLOTS * sizeof(struct grass_slot), 16);
        if (s_block) {
            s_renderer = renderer;
            memset((void *)XBOX_PTR(s_block), 0, SLOTS * sizeof(struct grass_slot));
        }
        fprintf(stderr, "[FCI] grass: %u sectors a frame\n", fci_grass_sectors(renderer));
    }
    return fci_grass_slots(renderer);
}

/* the slot the emitter's search starts at: the stock table from 0, as the game does */
uint32_t fci_grass_slot_start(uint32_t renderer, uint32_t key)
{
    if (!moved(renderer))
        return 0;
    return fci_grass_search((const struct grass_slot *)XBOX_PTR(s_block), MEM32(renderer + 0x100), SLOTS, key,
                            s_hints);
}
