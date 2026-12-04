/* gfx-grass-distance (RECOMP_FCI_GRASS_DISTANCE): the detail grass draw culls its sectors past the
 * environment's DetailGrass.ViewDistance, which levels set to 30 or less (the loader clamps it to 30, and an
 * environment copy on load overwrites the loaded value). The draw's read of it becomes this call (tools/
 * compile.py and the Evolution profile, the "site" entries): set, the option is the distance; unset, the
 * game's own. The larger sector budget a longer distance needs is in fci_grass_slots.c. */
#include "fci_grass.h"

#include <stdio.h>
#include <stdlib.h>

/* the option in metres, 0 when unset */
float fci_grass_option(void)
{
    static float v = -1.0f;
    if (v < 0.0f) {
        const char *e = getenv("RECOMP_FCI_GRASS_DISTANCE");
        float f = e ? strtof(e, NULL) : 0.0f;
        v = f >= 1.0f && f <= 1000.0f ? f : 0.0f;
    }
    return v;
}

float fci_grass_view_distance(float level)
{
    static int logged;
    const float v = fci_grass_option();
    if (!logged) {
        logged = 1;
        if (v > 0.0f)
            fprintf(stderr, "[FCI] grass: drawn to %g m (gfx-grass-distance; the level asks %g)\n", v, level);
        else
            fprintf(stderr, "[FCI] grass: the level's own distance, %g m\n", level);
        fflush(stderr);
    }
    return v > 0.0f ? v : level;
}

/* Where the emitter's slot search may start and still end as from slot 0: the key's own slot; else the last
 * slot in use while there are free ones; else the one unused longest. hints maps a key to its last slot. */
uint32_t fci_grass_search(const struct grass_slot *t, uint32_t used, uint32_t cap, uint32_t key,
                          uint16_t *hints)
{
    uint16_t *hint = &hints[(key * 2654435761u) >> (32 - GRASS_HINT_BITS)];
    uint32_t oldest = 0;
    if (!used)
        return 0;
    if (*hint < used && t[*hint].key == key)
        return *hint;
    for (uint32_t i = 0; i < used; i++) {
        if (t[i].key == key) {
            *hint = (uint16_t)i;
            return i;
        }
        if (t[i].frame < t[oldest].frame)
            oldest = i;
    }
    *hint = (uint16_t)(used < cap ? used : oldest); /* the slot it is about to get */
    return used < cap ? used - 1 : oldest;
}
