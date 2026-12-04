# Terrain distance (gfx-terrain-distance)

Distant terrain in the original game is a low-detail stand-in: each 64 m terrain sector is either loaded in
full or drawn as its placeholder (a 32x32 preview texture). Which sectors load is decided by a table baked
into each level. `gfx-terrain-distance` asks for more of them; the game's own streaming loads and releases them.

## The mechanism (Instincts; Evolution in brackets)

- Sectors: a grid at `[level+0x58]`, 0x114-byte entries (Evolution 0x120); `DAT_00643C4C` is the grid size
  (16 at Cliffs and Rain Forest). A sector's origin is at `+0x60`/`+0x64` in world units; its state flags at
  `+0xA1`: 0x10/0x20 full sector requested/loaded, 0x04/0x08 placeholder, 0x02/0x01 detail.
- `sub_004768A0` [`sub_0033A387`], run each frame from `sub_000490B0`: for every sector, reads the table byte
  `table[(s16)sector+0x48][camera sector]`. Bit 0 requests the full sector (`sub_00476BD0`, resource `+0x54`);
  bit 3 the placeholder (`sub_00476B50`, `+0x58`); bit 0 plus the camera's sector +-1 the detail
  (`sub_00476C30`, `+0x5C`). A sector without bit 0 is released (`sub_0045CE10`). The requests go onto the
  queue at `level+0xE78` (`sub_001E17D0`, a vector push) and are submitted the same frame (`sub_002AAF80`).
- Deliveries arrive through the stream callbacks (`sub_002AB2E0` > `sub_00476DB0` > `sub_00476DF0` finds the
  sector owning the resource > `sub_0045C640`, which builds it via `sub_0047D570` and sets 0x20).
- The draw (`sub_0047A2C0`) draws a sector with 0x20 as terrain, else its placeholder.
- When `game+0x60 >= 2` or `game+0x329` is set, `sub_004768A0` requests every sector in full (meaning of the
  fields unchecked).

## The option

The table read becomes `fci_terrain_sector_gate(dx, dy, byte)` (src/fci_terrain.c), which sets bit 0 for
sectors within the radius of the camera's. Nothing else changes: the detail ring stays +-1 (widening it showed no
visible change), and the level's fog is untouched.

## Evidence (2026-12-02, Instincts, Cliffs quick save `fog-cliffs-vista`)

- Static: Ghidra decompiles of the functions above (retail-default.xbe).
- Runtime, with request/delivery/release logs on `sub_00476BD0`, `sub_0045C640`, `sub_0045CE10`: radius 2
  requests and delivers the 20 sectors of the grid-clipped 5x5 within 0.4 s; the whole grid (256) loads with no
  errors. Every sector in view (out to 347 m) then draws as terrain, none as a placeholder.
- Frames: draws 621 (original) and 775 (full); the far cliffs show their terrain and rock texture and the
  sectors' trees. With the game's fog off (`e_fog 0`, test only) the far cliffs are fully textured, so the
  remaining haze is the level's fog.
- Ruled out as the cause of the far look: the level's SectorParameters Geometry/TextureLodRatio (x4, x0.25),
  `e_terrain_merge_far_sectors`, `e_detail_texture_quality`, `e_stream_preload_textures`,
  `e_sector_placeholders`.
- Not found in the map editors' lifts (no such per-sector table read); not checked at runtime there.
- Evolution: the site applies at build (`sub_0033A387`); not run yet.
