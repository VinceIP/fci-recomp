/* Unit test for gfx-terrain-distance (src/fci_terrain.c): prints the table byte the game would see for a
 * sector argv[1],argv[2] sectors from the camera's with table byte argv[3] (hex), under the
 * RECOMP_FCI_TERRAIN_DISTANCE the test sets; argv[4], when given, is a live change applied first.
 *
 *   pytest tests/test_terrain_distance_c.py
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

uint8_t fci_terrain_sector_gate(int32_t dx, int32_t dy, uint8_t flags);
int fci_terrain_set(const char *key_value);

int main(int argc, char **argv)
{
    int dc = argc > 1 ? atoi(argv[1]) : 0, dr = argc > 2 ? atoi(argv[2]) : 0;
    unsigned flags = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 16) : 0;
    if (argc > 4)
        fci_terrain_set(argv[4]);
    printf("%02X\n", fci_terrain_sector_gate(dc * 64, dr * 64, (uint8_t)flags));
    return 0;
}
