/* The prototype's blur texture (g_use_blur_texture; research/qwen/notes/b94-proto-cvars.md, correction section).
 * The player's screen-effect update (Instincts 0005C3A0, Evolution 0004779A) turns on screen effect 11 while a
 * player state at +0x9B4 (Evolution +0xA10) is below 1, only if a global is set; retail dropped the variable,
 * so nothing writes the global (Instincts 006DB634, Evolution 0059363C) and the effect never shows.
 * gfx-damage-blur (off by default; 1 turns it on) sets it before each update. What the player state is is not
 * known yet. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "recomp_types.h"

static int enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_FCI_BLUR_TEXTURE");
        on = v && atoi(v) > 0; /* off unless gfx-damage-blur = 1 */
        if (on)
            fprintf(stderr, "[FCI] blur texture: on (the prototype's g_use_blur_texture)\n");
    }
    return on;
}

void fci_prehook_0005C3A0(void)
{
    if (enabled())
        MEM32(0x006DB634u) = 1;
}

void fci_prehook_0004779A(void)
{
    if (enabled())
        MEM32(0x0059363Cu) = 1;
}
