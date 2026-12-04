# Texture mods

Replace the game's textures with files from a pack folder, and dump the game's own textures to a
folder a pack can start from. The two share one identity: a frozen 64-bit name of a texture's top
level. `src/xbr/fci_texname.cpp` (the name), `src/xbr/fci_texmods.cpp` (the packs and the dump),
`src/xbr/gpu/d3d12.cpp` (the swap and the upload hook). Design: `research/qwen/notes/n283-texture-mods.md`
and `research/qwen/notes/q74-textures.md`.

## The name (fci_texname)

The pack name is a **frozen** 64-bit function of the texture's top-level payload, defined
independently of the runtime's `gpu::Hash` so a pack does not move if the runtime hash ever
changes. `src/xbr/fci_texname.cpp` (`fci_tex::Texname`):

```
K0 = 0x9E3779B97F4A7C15        K1 = 0xE7037ED1A0B428DB
mix(a, b) = the low 64 bits of a*b  XOR  the high 64 bits
hash(seed, data, n):
    seed ^= K0
    for each full 16-byte block:  x = LE64[0:8], y = LE64[8:16];   seed = mix(x^K1, y^seed)
    r = n mod 16:
        if r >= 8:  x = LE64[i:i+8],  y = LE64[n-8:n]
        else:       x = LE64[i:i+r] (zero-padded to 8),  y = 0
        seed = mix(x^K1, y ^ seed ^ r)
    return mix(seed^K0, n^K1)

fci_texname(payload)           = hash(0, payload, len)
fci_texname(payload, palette)  = hash(fci_texname(payload), palette(256*4), 1024)   # P8, chained
```

The input is the guest's top level as the game holds it (`xbt[32 : 32+LevelSize]`); a P8 texture
chains its 256-colour palette (1024 bytes) through a second pass. It is computable **offline** from
the disc bytes, so a pack is built without the runtime. `tools/texname.py` is the Python twin;
`tests/texname_test.cpp` and `tests/test_texname_c.py` assert the frozen vectors on every run:

| input | `fci_texname` |
|---|---|
| `bytes(range(64))` | `45424b3f820d2602` |
| `bytes(0xA0+i for i in range(13))` | `70aaf97e5be51d87` |
| `bytes((7i+3)&0xFF for i in range(1024))` | `2210755ef8f4328a` |

Today the runtime's `gpu::Hash` (`src/xbr/gpu/shaders.cpp`) *is* this algorithm, so the offline and
runtime names agree; the pack format is defined by `fci_texname`, not by `gpu::Hash`.

## The pack layout

```
<mods-dir>/
  <pack>/                       # one folder per pack
    textures/
      <name>.dds                # <name> = the 16-hex fci_texname; the substitute
      <name>.png
  dump/                         # the texture dump writes here (see below)
```

`Index::Scan` (`fci_texmods.cpp`) walks `<mods-dir>/*/textures/` in folder-name order; a later pack
wins a name clash. Files are `<name>.dds` or `<name>.png`, nothing else is read. DDS and PNG are
2D only in v1 (no cube, no volume). A PNG is decoded to BGRA8 through WIC and its mips are
box-filtered on the CPU; a DDS is read as-is (DXT1/3/5 or A8R8G8B8). Decoded files are kept in a
128-entry LRU cache so a texture is decoded once.

The DDS header is read as the format defines it, so files from texconv or an image editor load:
`dwMipMapCount` is the total level count (used when `DDSD_MIPMAPCOUNT` is set, else one level),
`DDSCAPS_COMPLEX` is allowed, and cube or volume files are refused by `dwCaps2` (0x200, 0x200000).
`tools/dds.py` and the dump write the same header. WIC needs `GUID_WICPixelFormat32bppBGRA` and
`GUID_ContainerFormatPng` spelled out (mingw's `wincodec.h` lacks them); `test_png_load` guards the first.

## The settings (`fci.ini`, section `;; Textures`)

| Key | Option | Default |
|---|---|---|
| `mods-dir` | `RECOMP_FCI_XBR_MODS_DIR` | `mods` beside the executable |
| `texture-packs` | `RECOMP_FCI_XBR_TEXTURE_PACKS` | `1` (on) |
| `texture-dump` | `RECOMP_FCI_XBR_TEXTURE_DUMP` | off (unset) |

`src/fci_config.c` always sets `RECOMP_FCI_XBR_MODS_DIR` (the `mods-dir` key, else `<exe>\mods`) and
`RECOMP_FCI_XBR_TEXTURE_PACKS=1`; the ini's `texture-packs` is applied after that default (the
`translate()` line, `src/fci_config.c:454`) so `texture-packs = 0` turns the packs off. `texture-dump` is
set only when the ini has the key, so it is off by default. `fci_enhance.cpp` (`g_registered`) reads
the three at start, before the backend is made, and calls `fci_texmods::Init`.

## Replacement (the runtime)

`BindGuestTexture` (`d3d12.cpp`) already holds everything the name needs: the raw guest bytes
(`d.data`), the `TextureDesc` (dims/format), and, for P8, the stage palette (`ReadStagePalette`).
The lookup is on an **upload, not every bind**: inside the `sig != tx.sig || !same` branch, on a 2D
guest it calls the extension's `Replaced` hook (`src/xbr/gpu/ext.h`, implemented in
`fci_enhance.cpp`), which builds the `Upload` and calls `fci_texmods::Replace`. `Replace` computes
`fci_texname(top[, palette])`, looks it up in the pack index, and returns the decoded `Loaded` (and
the name, so the hash runs once). Between uploads nothing is hashed. The name is kept in `tx.rep`,
so the dump (`Uploaded`) reuses it rather than hashing a second time.

When a pack file matches, the texture is made and uploaded **from the file, not the guest**:
`CreateTexture` uses the file's dims/format (`RepFormat`: BC1/BC2/BC3 or BGRA8) and `UploadTexture`
copies the file's levels (`RepPitch` row size). The guest keeps its own copy; the pack texture is a
host texture, so a pack at higher resolution costs host VRAM only (the guest's 64 MB does not
apply). `tx.rep` records the pack's name; if the same guest address is served by a *different* pack
file, `same` is forced false and the resource is re-made.

`Replaced` returns `nullptr` for cubes and volumes (v1 is 2D) and when the packs are off.

## The dump

`texture-dump = 1` writes the game's textures to `<mods-dir>\dump\<name>.<ext>` once their content
has been **unchanged for 10 seconds** (a steady clock, not a present count, since the frame rate
varies). A texture is "unchanged" when it is not re-uploaded: `BindGuestTexture` calls
`fci_texmods::Uploaded` only inside the `sig != tx.sig || !same` block, i.e. on a real content
change. `Dumper::Note` records, **per guest address**, the name of what is there and since when;
a content change (a new name) resets the clock, it does not add an entry, so the map is bounded by
the number of live textures, not the number of names. `Dumper::Tick` (called every present from the
render loop, `d3d12.cpp`) marks the addresses whose content has stayed put for 10 seconds as due and
queues a write on a worker thread, so the file I/O is off the render thread. A due address is
hashed again first: memory freed by the game (a level load) is reused without a new upload, so the
bytes there may no longer be the named texture, and such an address is dropped, not written (0.4.0
test build 3 wrote 6 of 520 Instincts and 17 of 773 Evolution dumps as other data under a texture's
name, garbled 512x512 DXT1 among them; tests/dump_test.cpp case C). Each name is written
once (a set of written names), at any address. A DXT texture is written as a `.dds` (all mips, the
guest's blocks as-is); everything else as a `.png` (level 0, decoded BGRA8). `Note` keeps a copy of
a P8 texture's palette and a linear texture's pitch, since the write happens seconds later. P8
normal maps come out with alpha 0 (the palette's), V8U8 as its raw signed bytes in B/G.

Excluded from the dump (the reason is logged once per name): depth formats, font pages (the check
is injected with `SetFontCheck`; `fci_glyphs::IsFontPage` owns it, so `fci_texmods` does not include
the glyph code), 1x1 textures, cubes, and volumes.

The dump's files are exactly what a pack starts from: dump, then replace the files in
`<pack>\textures\`.

## What v1 leaves out

- **Cube and volume** textures (the swap and the dump are 2D only).
- **File-level override** (`<pack>\files\<path>`, a loose file in place of a `.dat` entry) — the
  `NtReadFile` bridge hook, `research/qwen/notes/n283-texture-mods.md` Q3.

## The pack tools

Both read the player's own copies and write `<pack>\textures\<name>.dds` plus a manifest (every pair,
written or skipped and why); nothing they read or write belongs in the repository.

- `tools/predator_texpack.py`: Predator (Xbox 360) to Instincts. Pairs by path CRC, then a luminance
  NCC >= 0.5, larger only. Predator normal maps (DXT5, R=Z G=Y A=X) are recognised from the picture
  and rewritten as BGRA8 (X, Y, Z). `--tone on` adds the tone gate below (off by default: it also
  rejects the remapped normal maps).
- `tools/fc1_texpack.py`: Far Cry (PC) paks to Instincts. No FC1 path hashes to an Instincts name, so
  pairs are found by picture: a 32x32 luminance gate, then 64x64 RGB NCC >= 0.9 on the best five,
  larger only. Gates, each found by looking at wrong pairs: a varying original alpha needs an FC1 alpha
  that agrees; normal maps pair only with normal maps (either channel layout); the tone gate
  (`tools/tone.py`: per-channel means within 1.35x, deviations within 1.6x) stops a darkened copy
  matching its bright source; a sparse sprite (over half its texels below 10% luminance) needs 0.985,
  since flares and muzzle flashes match by radial shape. DXT and A8R8G8B8 are kept as they are; TGA,
  JPG and BMP become A8R8G8B8 with a box-filtered chain.
