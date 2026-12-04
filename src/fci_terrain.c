/* gfx-terrain-distance (RECOMP_FCI_TERRAIN_DISTANCE): the game keeps full terrain only for the 64 m sectors its
 * level table asks for (about the 3x3 around the camera) and draws the rest as low-detail placeholders. The
 * per-sector read of that table (Instincts sub_004768A0, Evolution sub_0033A387; tools/compile.py and the
 * Evolution profile) goes through this call, which also requests the full sector within the radius. The
 * game streams, loads and releases them itself. Evidence: re/notes/TERRAIN-DISTANCE.md. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PREFIX      "RECOMP_FCI_TERRAIN_DISTANCE="
#define FULL_RADIUS 64 /* sectors: more than any level's grid */

static volatile int s_radius = -1; /* sectors around the camera's; 0: the level's table alone */

/* "full" (or "unlimited"): the whole level; else metres, rounded up to whole 64 m sectors; 0 or unset: original */
int fci_terrain_radius_of(const char *v)
{
    double m;
    if (!v || !*v)
        return 0;
    if (!strcmp(v, "full") || !strcmp(v, "FULL") || !strcmp(v, "unlimited"))
        return FULL_RADIUS;
    m = atof(v);
    if (!(m > 0.0) || m > 100000.0)
        return 0;
    return m >= 64.0 * FULL_RADIUS ? FULL_RADIUS : (int)ceil(m / 64.0);
}

static void announce(int r)
{
    if (!r)
        fprintf(stderr, "[FCI] terrain: the level's own sectors (gfx-terrain-distance original)\n");
    else if (r >= FULL_RADIUS)
        fprintf(stderr, "[FCI] terrain: every sector at full detail (gfx-terrain-distance full)\n");
    else
        fprintf(stderr, "[FCI] terrain: full detail within %d sectors, %d m (gfx-terrain-distance)\n", r,
                r * 64);
    fflush(stderr);
}

/* dx, dy: the sector's origin minus the camera sector's, in world units (64 per sector); flags: the table's
 * byte for this sector, bit 0 the full-sector request */
uint8_t fci_terrain_sector_gate(int32_t dx, int32_t dy, uint8_t flags)
{
    int r = s_radius;
    if (r < 0) {
        r = fci_terrain_radius_of(getenv("RECOMP_FCI_TERRAIN_DISTANCE"));
        s_radius = r;
        announce(r);
    }
    if (r > 0 && dx / 64 >= -r && dx / 64 <= r && dy / 64 >= -r && dy / 64 <= r)
        flags |= 1;
    return flags;
}

/* the settings menu's live change; the next frame's pass requests the new sectors and releases the others */
int fci_terrain_set(const char *key_value)
{
    char buf[96];
    if (strncmp(key_value, PREFIX, sizeof PREFIX - 1))
        return 0;
    snprintf(buf, sizeof buf, "%s", key_value);
    _putenv(buf);
    s_radius = fci_terrain_radius_of(key_value + sizeof PREFIX - 1);
    announce(s_radius);
    return 1;
}
