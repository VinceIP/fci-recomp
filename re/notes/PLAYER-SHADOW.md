# Player-cast shadows (backlog 93)

Images: Instincts retail default.xbe, Evolution retail default.xbe, and the Aug 5, 2005 Instincts prototype
(FarCry.xbe, US_Review_Code_OXM, supplied by the maintainer; reference only). Found 2026-11-21.

## What the prototype did

The prototype registers `g_player_castshadow` (int, default 0, empty help) once, bound to its global 00658648,
inside a player method (prototype 000A2670, player vtable slot 17). On every call it reads the entity at
player+4 and sets or clears bit 4 of the entity's render flags through the entity's get/set pair (prototype
vtable slots 0x50 get, 0x4C set): `flags | 4` when the variable is on, `flags & ~4` when off.

Retail has no `g_player_castshadow` string and no `or 4` through that pair anywhere. Its player reset
(Instincts sub_00084370, esi the player) still clears bit 4 and sets bit 2, as the prototype's does (prototype
00096311).

## Retail rendering

- Entity render flags: entity+0x444 in both titles (prototype +0x448). Instincts entity vtable 005F6AA0 slot
  0x50 sets (00020630), slot 0x54 gets (00020640); Evolution 004AA7E0 (0001B6C0, 0001B6CD).
- The render pass: a global that is 2 while the shadow maps are drawn (Instincts 00643C50, Evolution
  004FB7B8). The sector caster loops (Instincts sub_0047A180 and sub_0047D170; Evolution 0033FEE0) skip, in
  pass 2, every object whose render flags lack bit 4.
- The player draw (Instincts sub_0008C370, Evolution sub_0006B873; thiscall, ret 8) in pass 2 returns without
  drawing when the player's first-person byte is set (Instincts +0x220, Evolution +0x210), and skips the
  third-person body (entity character slot 0, entity+0x2A0, through entity vtable slot 0xC0) when its draw bit
  (character flags bit 1; Instincts +0x11C, character vtable 00629550; Evolution +0x124, 004E0E28) is off and
  there is one view.
- Saves restore the entity's render flags: the entity serializer (Instincts 00030C10, entity vtable slot 85)
  reads them back on load, so the reset's value does not last (seen: 7 after the reset, 0xB after a load).

So a first-person player has three reasons not to cast: no bit 4 (the cvar's job in the prototype), the
first-person skip in the shadow pass, and the hidden body.

## The change (src/fci_player_shadow.c)

With `gfx-player-shadow = 1` (RECOMP_FCI_PLAYER_SHADOW), a gate on the player draw sets bit 4 on the player's
entity on every draw, as the prototype re-applied it on every call, and in the shadow pass only draws a
first-person player's body with the first-person byte cleared and the body's draw bit set, restoring both
after. The visible draw is unchanged. Off by default.

## Evidence

Runs on copies of the regress saves (tools/game_driver.py).
- Flag only (reset gate, then also forced through the setter): no shadow (ps-on1, ps-on5, ps-on6 with
  `e_shadow_maps=1`). The getter's callers showed the player's entity reaching the pass-2 test at 0047D201
  (ps-d7).
- First-person byte cleared in the pass: no shadow (ps-on8). Body draw bit set as well: the player's shadow
  on the ground (ps-on11, Training).
- The single gate: Instincts Training, the shadow on the grass and on a palm trunk (ps-w12 vs ps-w12off);
  Evolution 22_duneb, the shadow and the pistol's on the dock (ps-evo1 vs ps-evo1off).
- The GRAPHICS page shows PLAYER SHADOW OFF (ps-menu3).

Not checked: AI and remote players (they get bit 4 through the same draw; none was in view in daylight),
vehicles, split screen (the body test differs with more than one view). The body's shadow also falls on the
first-person arms when the sun is behind the player.
