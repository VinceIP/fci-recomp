/* Unit test for gfx-grass-distance (src/fci_grass.c).
 *
 *   grass_test <metres>   the distance the draw uses for a level asking for that many
 *   grass_test search     the slot search from fci_grass_search's start ends as the game's own, from slot 0
 *
 *   pytest tests/test_grass_distance_c.py
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/fci_grass.h"

float fci_grass_view_distance(float level);

#define CAP 64

struct table {
    struct grass_slot t[CAP];
    uint32_t used;
};

/* the emitter's loop: the slot the sector gets, *hit when its buffer is already filled */
static uint32_t emit(struct table *s, uint32_t i, uint32_t key, uint32_t frame, int *hit)
{
    uint32_t oldest = 0, best = frame;
    *hit = 0;
    for (; i < s->used; i++) {
        if (s->t[i].key == key) {
            s->t[i].frame = frame;
            *hit = 1;
            return i;
        }
        if (s->t[i].frame < best) {
            oldest = i;
            best = s->t[i].frame;
        }
    }
    if (i < CAP)
        s->used++;
    else
        i = oldest;
    s->t[i].key = key;
    s->t[i].frame = frame;
    return i;
}

static int search(void)
{
    static struct table game, ours;
    static uint16_t hints[1u << GRASS_HINT_BITS];
    uint32_t seed = 1;
    for (uint32_t frame = 1; frame < 4000; frame++) {
        /* sectors from a window that moves, now and then more than the table holds, and a reset */
        const uint32_t n = frame % 50 == 0 ? CAP * 3 : 8 + frame % 40;
        if (frame % 700 == 0)
            game.used = ours.used = 0;
        for (uint32_t k = 0; k < n; k++) {
            int h1, h2;
            seed = seed * 1103515245u + 12345u;
            const uint32_t key = 0x1000 + frame / 8 + (seed >> 16) % 90;
            const uint32_t a = emit(&game, 0, key, frame, &h1);
            const uint32_t from = fci_grass_search(ours.t, ours.used, CAP, key, hints);
            const uint32_t b = emit(&ours, from, key, frame, &h2);
            if (a != b || h1 != h2 || game.used != ours.used) {
                printf("frame %u key %x: slot %u hit %d, from the search %u hit %d\n", frame, key, a, h1, b,
                       h2);
                return 1;
            }
        }
    }
    printf("same\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "search"))
        return search();
    float level = argc > 1 ? strtof(argv[1], NULL) : 30.0f;
    printf("%g\n", fci_grass_view_distance(level));
    return 0;
}
