# Blur texture (the prototype's g_use_blur_texture)

The Aug 5, 2005 prototype registers `g_use_blur_texture` (int, default 0, storage 00657560; 00067CAE). Its reader is
the player's screen-effect update 00067B20 (called at 000684EC): when the value at player +0x9B4 (in a block of
player state from +0x9AC) is below 1 and the variable is set, it takes screen effect 11 from the system's +0x1148
(vt+0x12C, `push 0xB`), sets parameter 0 to 0xBE0 and parameter 1 to 2*v-1, then calls vt+0x130 (11, 0).

Retail keeps the same code: Instincts 0005C3A0 (gate 0005C515 `mov eax,[006DB634]; test; je`; effect 11 via
vt+0x13C, the same 0xBE0 and 2*v-1), Evolution 0004779A (gate 00047925 `cmp [0059363C], ecx`, ecx 0; vt+0x140;
player block +0xA08..). The variable's registration is gone, and each gate global has that one reference and lies
past .data's raw size (zero-filled), so the effect never shows.

src/fci_blur_texture.c (gfx-damage-blur, RECOMP_FCI_BLUR_TEXTURE; on by default; the pre-rename key
debug-mystery-blur is still read as an alias, the new key winning if both are set) sets the global in a
prehook on the update.
Checked: both titles load and log the hook (b93/runs/drive/blur1, blur2). Not checked: what the player state is
(candidates from script names in both builds: DrawBlurDamage, SetSonicAlarmBlur, FadeIn/OutBlur) and how the
effect looks; the user is testing it.

`r_sunshadow_drawvolume` (also prototype-only) is not a shadowing method: its reader 004B923F, on a one-shot
byte (+0x3CAC, cleared), sets white colours (0049B380) and draws lines (0049B8A0, a dozen calls), a debug
wireframe of the sun shadow volume. Retail has neither the variable nor that code.

debug-shadow-volume (RECOMP_FCI_XBR_SHADOW_VOLUME, off by default) draws a stand-in in the xbr post pass
(fci_enhance.cpp BoxEdges): the prototype's box came from a caster-bounds object retail lacks, so it outlines the
shadow map's own box instead, the c161-c163 texel transform inverted over x 0..map width, y 0..height, z 0..65535,
seen through the main view. Colours follow the prototype's (red and blue ends, white along the light).
