/* Player-cast shadows (backlog 93; evidence re/notes/PLAYER-SHADOW.md).
 *
 * The Aug 5, 2005 prototype re-applied render flag 4 (the shadow-map caster flag) to each player from its
 * g_player_castshadow variable; retail dropped the variable, so players never cast. The shadow pass (0x643C50 == 2)
 * draws only entities with flag 4, and the player draw skips a first-person player there and a character whose
 * draw bit is off. RECOMP_FCI_PLAYER_SHADOW=1 (fci.ini gfx-player-shadow) sets the flag on every player draw and
 * draws the first-person player's body into the shadow map only. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "recomp_types.h"

/* Per title: the render pass global (2 while the shadow maps are drawn), the player's first-person byte (the
 * draw skips the body in the shadow pass when set), the character flags (bit 1 draws it). The entity's render
 * flags (+0x444; bit 4 casts into the shadow maps) and its character slot 0, the third-person body (+0x2A0), are
 * the same in both. Instincts: entity vtable 005F6AA0, character vtable 00629550; Evolution: 004AA7E0, 004E0E28. */
struct title_offsets {
    uint32_t render_pass, first_person, char_flags;
};
static const struct title_offsets INSTINCTS = {0x00643C50u, 0x220u, 0x11Cu};
static const struct title_offsets EVOLUTION = {0x004FB7B8u, 0x210u, 0x124u};
#define PASS_SHADOW          2u
#define ENT_RND_FLAGS        0x444u
#define RND_CAST_SHADOW_MAPS 4u
#define ENT_CHAR0            0x2A0u

__attribute__((weak)) void sub_0008C370_fci_body(void);
__attribute__((weak)) void sub_0006B873_fci_body(void);

static int enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_FCI_PLAYER_SHADOW");
        on = e && atoi(e) > 0;
        if (on)
            fprintf(stderr, "[FCI] player shadow: on (players cast into the shadow maps)\n");
    }
    return on;
}

/* The player draw (thiscall: ecx the player; two arguments, ret 8; returns al = 1). */
static int player_draw(const struct title_offsets *t, void (*body)(void))
{
    if (!body || !enabled())
        return 0;
    const uint32_t player = g_ecx, entity = MEM32(player + 4);
    if (!entity)
        return 0;
    MEM32(entity + ENT_RND_FLAGS) |= RND_CAST_SHADOW_MAPS;
    if (MEM32(t->render_pass) != PASS_SHADOW || !MEM8(player + t->first_person))
        return 0;
    const uint32_t ch = MEM32(entity + ENT_CHAR0);
    const uint32_t flags = ch ? MEM32(ch + t->char_flags) : 0;
    const uint8_t first_person = MEM8(player + t->first_person);
    MEM8(player + t->first_person) = 0;
    if (ch)
        MEM32(ch + t->char_flags) = flags | 1;
    body();
    if (ch)
        MEM32(ch + t->char_flags) = flags;
    MEM8(player + t->first_person) = first_person;
    return 1;
}

int fci_gate_0008C370(void) { return player_draw(&INSTINCTS, sub_0008C370_fci_body); }
int fci_gate_0006B873(void) { return player_draw(&EVOLUTION, sub_0006B873_fci_body); }
