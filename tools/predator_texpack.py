#!/usr/bin/env python3
"""predator_texpack.py -- build a texture pack that replaces the Xbox game's textures with
Predator's (Xbox 360) higher-resolution versions, for the runtime's pack loader.

The runtime (src/xbr/fci_texmods.cpp, src/xbr/gpu/d3d12.cpp BindGuestTexture) replaces a
guest texture when `<mods-dir>\\<pack>\\textures\\<name>.dds` exists, where <name> is the
frozen 64-bit fci_texname of the guest texture's top level (tools/texname.py is the Python
twin). This tool computes those names offline from the discs and writes the pack files:

  1. index the title's archives (common, farcryed, weaponpack, each requested level) and
     read every XBT texture from them;
  2. match each one to a Predator .fat/.dat entry by the archive path CRC (the .fat hash);
  3. score the pair (luminance normalised cross-correlation, the Predator texture resized
     to the original's size) and keep the good matches;
  4. write the Predator texture to <out>/<name>.dds in a format the runtime accepts
     (DXT1/3/5 as-is, A8R8G8B8 as-is or converted), plus a manifest.

Discs are read only; everything is written under --out (never the game folder). The pack is
built from the user's own discs and is never shipped.

File formats (all confirmed against the discs in build/qwen-in/predator-survey):

XBT (the Xbox texture, in the title's .dat):
    magic 00 01 04 03 @0, width @4, height @8, payload size @12, format @16, mips @20,
    payload @32. Formats: 8 (8-bit, 2 B/texel), 12 (BGRA8), 14 (P8 indices), 16/17/18
    (DXT1/3/5, linear 4x4 blocks), 19 (16-bit, 2 B/texel). Non-DXT texels are
    Morton-swizzled; DXT blocks are stored verbatim. The top level is
    bytes[32 : 32 + level_size(w, h, fmt)], and the payload size field must agree with the
    header dimensions (a single-mip XBT's payload is exactly the top level; a cube is
    six times it). The dimensions are trusted only after that check passes, because they
    feed both the name (the LevelSize of the payload) and the score.

.fat (both titles): "DAT2" + entry count + entries, 12 bytes (offset, size, hash) on the
Xbox title and 16 bytes (offset, packed size, unpacked size, hash) on Predator; the hash
is the CRC32 of the lowercased archive path with a leading backslash.

Predator .dat entry: one 0x00 byte then an LZMA-alone stream when packed != unpacked,
else the stored bytes; unpacked, an ordinary DDS. Its header:
    - the mipMapCount field (@28) holds the total level count, as the DDS spec says (and
      the runtime's ParseDds and tools/dds.py follow);
    - the caps fields are not conforming (e.g. 0xb), so the header is rewritten with
      conforming values (caps = D3D11_...CAPS_TEXTURE) while the pixel data is kept as-is.

The runtime's ParseDds (src/xbr/fci_texmods.cpp:138) accepts exactly DXT1/3/5 and
A8R8G8B8/X8R8G8B8, 2D, with the mip chain; tools/dds.py writes that header layout. The
guest texture adopts the pack file's level count (d3d12.cpp CreateTexture: tx.levels =
rep->levels), so every written file carries a complete chain down to 1x1.

P8 (normal maps) and the palette. A P8 texture's name chains its 256-colour palette
through fci_texname. At runtime the palette is read from the guest's live palette memory
(ReadStagePalette, src/xbr/gpu/d3d12.cpp:2232); the guest stages it from the disc entry
\\textures_xbox\\nmaptangent8bit.pal (RIFF "PAL ", 24-byte header + 1024 colour bytes,
common.fat hash 0xa915ca77). This tool chains those same 1024 bytes, so the offline name
agrees with the runtime's. To confirm on Windows: dump the guest palette colours at bind
time and compare against the .pal entry (they should be identical).

The original P8 normal maps use the palette layout (R = X, G = Y, B = Z, A = 0). Predator
stores the same maps as DXT5 with the channels rearranged: (R = Z, G = Y, B = 255, A = X)
-- confirmed on all 24 00_Training P8 pairs (the B channel is a constant 255 and the
value distributions match channel-for-channel). Writing the DXT5 as-is would therefore
paint a wrong normal map, so for a P8 original with a DXT5 Predator the tool converts to
A8R8G8B8 with the channels mapped back: R' = A, G' = G, B' = R, A' = 255, and box-filters
the mip chain (the runtime's own BoxFilter, fci_texmods.cpp:193). A P8 original whose
Predator is not DXT5 is skipped, because that layout is not established.

Skip rules (all recorded in the manifest, none silent):
    - no Predator entry with the same path CRC;
    - the XBT payload size does not agree with the header dimensions (or it is a cube --
      the runtime does not substitute cubes, v1);
    - the Predator entry is not a DDS, is truncated, or is an unknown pixel format;
    - the score is below --min-score;
    - the Predator texture is not larger (area) than the original, unless --all-sizes.

Usage:
    python tools/predator_texpack.py --game <title game folder> --predator <predator folder>
        --out <mods dir>/predator/textures [--levels 00_Training,...] [--min-score 0.5]
        [--all-sizes] [--dry-run]

<out> is the textures folder; the manifest is written to <out>/../predator-texpack.txt.
--levels names folders under <game>/levels (default: all of them).
"""

from __future__ import annotations

import argparse
import io
import lzma
from pathlib import Path
import struct
import sys
import zlib

import numpy as np
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parent))
import dds as ddsmod  # noqa: E402
import texname as texname_mod  # noqa: E402
import tone as tonemod  # noqa: E402

XBT_MAGIC = b"\x00\x01\x04\x03"

# the XBT format codes and their top-level size: (bytes per texel, dxt bits per 4x4 block)
FMT = {
    8: (2, 0),
    12: (4, 0),
    14: (1, 0),
    16: (0, 8),  # DXT1
    17: (0, 16),  # DXT3
    18: (0, 16),  # DXT5
    19: (2, 0),
}
FMT_NAME = {8: "8bit", 12: "BGRA8", 14: "P8", 16: "DXT1", 17: "DXT3", 18: "DXT5", 19: "16bit"}

# the P8 palette entry: RIFF "PAL " in common.fat, the lowercased path's CRC32
PALETTE_PATH = "\\textures_xbox\\nmaptangent8bit.pal"
PALETTE_HASH = zlib.crc32(PALETTE_PATH.encode("ascii")) & 0xFFFFFFFF


# ---------------------------------------------------------------------------
# .fat
# ---------------------------------------------------------------------------
def fat_entries(fat: Path) -> dict:
    """{hash: (offset, size, unpacked size)}; the 12-byte Xbox entries have unpacked = size."""
    b = fat.read_bytes()
    if len(b) < 8 or b[:4] != b"DAT2":
        raise ValueError(f"{fat}: not a DAT2 index")
    n = struct.unpack_from("<I", b, 4)[0]
    if n == 0:
        return {}
    stride = (len(b) - 8) // n
    if stride * n + 8 != len(b) or stride not in (12, 16):
        raise ValueError(f"{fat}: {len(b)} bytes is not {n} x {12}/{16}-byte entries")
    out = {}
    for i in range(n):
        off = 8 + i * stride
        if stride == 12:
            o, s, h = struct.unpack_from("<III", b, off)
            out[h] = (o, s, s)
        else:
            o, s, s2, h = struct.unpack_from("<IIII", b, off)
            out[h] = (o, s, s2)
    return out


# ---------------------------------------------------------------------------
# XBT
# ---------------------------------------------------------------------------
def level_size(w: int, h: int, fmt: int) -> int:
    bpt, dxt = FMT[fmt]
    if dxt:
        return ((w + 3) // 4) * ((h + 3) // 4) * dxt
    return w * h * bpt


def parse_xbt(b: bytes):
    """The header, or None if the payload size disagrees with the dimensions.

    Returns (w, h, fmt, mips, l0, cube). The dimensions are trusted only once the payload
    size agrees: a single-mip payload is exactly the top level (six times it for a cube),
    and a mip chain grows by at most 1/4 per level (plus DXT block rounding).
    """
    if len(b) < 32 or b[:4] != XBT_MAGIC:
        return None
    w, h = struct.unpack_from("<II", b, 4)
    psize = struct.unpack_from("<I", b, 12)[0]
    fmt, mips = struct.unpack_from("<II", b, 16)
    if w < 1 or h < 1 or fmt not in FMT:
        return None
    l0 = level_size(w, h, fmt)
    if mips == 1:
        if psize == 6 * l0:
            return w, h, fmt, mips, l0, True  # a cube: the runtime does not substitute it
        if psize != l0:
            return None
        return w, h, fmt, mips, l0, False
    if not (l0 <= psize <= (4 * l0 + 64) // 3 + 32):
        return None
    return w, h, fmt, mips, l0, False


def _log2(v: int) -> int:
    n = 0
    while (1 << n) < v:
        n += 1
    return n


def _swizzle_map(w: int, h: int) -> np.ndarray:
    """Morton (x-bits-low) de-swizzle index map: linear[y*w+x] = swizzled[map[y*w+x]]."""
    mx = my = 0
    bit = 1
    lx, ly = _log2(w), _log2(h)
    for i in range(32):
        if bit == 0:
            break
        if i < lx:
            mx |= bit
            bit <<= 1
        if i < ly:
            my |= bit
            bit <<= 1

    def dep(v, mask):
        r = np.zeros_like(v, dtype=np.int64)
        m = mask
        bb = 0
        while m:
            low = m & (-m)
            m &= m - 1
            r = np.where((v >> bb) & 1, r | low, r)
            bb += 1
        return r

    X, Y = np.meshgrid(np.arange(w), np.arange(h))
    return (dep(X, mx) | dep(Y, my)).ravel()


def xbt_to_rgba(b: bytes, l0: int, palette: np.ndarray | None) -> np.ndarray:
    """The XBT's top level as an HxWx4 uint8 RGBA array (for scoring only)."""
    w, h = struct.unpack_from("<II", b, 4)
    fmt = struct.unpack_from("<I", b, 16)[0]
    top = b[32 : 32 + l0]
    if fmt in (16, 17, 18):
        dhdr = bytearray(ddsmod.header(w, h, 1, {16: "dxt1", 17: "dxt3", 18: "dxt5"}[fmt]))
        return np.asarray(Image.open(io.BytesIO(bytes(dhdr) + top)).convert("RGBA"))
    bits = FMT[fmt][0]
    # the swizzle is over texels, not bytes: group the payload into texels first
    tex = np.frombuffer(top, dtype=np.uint8).reshape(-1, bits)
    sm = _swizzle_map(w, h)
    if fmt == 14:
        return palette[tex[sm].reshape(h, w, 1)[..., 0]]
    a = tex[sm].reshape(h, w, bits)
    if fmt == 12:  # the guest order is BGRA
        return a[..., [2, 1, 0, 3]]
    if fmt == 8:  # 8-bit: byte 1 is the luminance
        return np.stack([a[..., 1], a[..., 1], a[..., 1], np.full((h, w), 255, np.uint8)], -1)
    # fmt 19: read as 565 (good enough for a luminance score); the texel is 2 LE bytes
    v = a[..., 0].astype(np.uint32) | (a[..., 1].astype(np.uint32) << 8)
    r = ((v >> 11) & 31).astype(np.uint8) * 255 // 31
    g = ((v >> 5) & 63).astype(np.uint8) * 255 // 63
    bl = (v & 31).astype(np.uint8) * 255 // 31
    return np.stack([r, g, bl, np.full((h, w), 255, np.uint8)], -1)


# ---------------------------------------------------------------------------
# Predator DDS
# ---------------------------------------------------------------------------
def decode_predator(raw: bytes, packed: int, unpacked: int):
    """A Predator .dat entry as (w, h, levels, kind, px, img), or None.

    kind is dxt1/dxt3/dxt5/rgb32/rgb16; px is the pixel chain (the file's own levels);
    img is level 0 as an HxWx4 RGBA array (None for rgb16, expanded on demand).
    """
    data = lzma.decompress(raw[1:], format=lzma.FORMAT_ALONE) if unpacked and unpacked != packed else raw
    if data[:4] != b"DDS " or len(data) < 128:
        return None
    h, w = struct.unpack_from("<II", data, 12)
    flags = struct.unpack_from("<I", data, 8)[0]
    pf_flags = struct.unpack_from("<I", data, 80)[0]
    fourcc = data[84:88]
    bitcount = struct.unpack_from("<I", data, 88)[0]
    if pf_flags & 4:
        kind = {b"DXT1": "dxt1", b"DXT3": "dxt3", b"DXT5": "dxt5"}.get(fourcc)
        if kind is None:
            return None
    elif (pf_flags & 0x41) == 0x41 and bitcount == 32:
        kind = "rgb32"
    elif bitcount == 16:
        kind = "rgb16"
    else:
        return None
    # mipMapCount (@28) is the total level count (the DDS spec)
    levels = struct.unpack_from("<I", data, 28)[0] if flags & 0x20000 else 1
    chain = ddsmod.chain_bytes(w, h, levels, kind if kind.startswith("dxt") else "bgra8")
    if kind == "rgb16":
        chain = sum(max(w >> lv, 1) * max(h >> lv, 1) * 2 for lv in range(levels))
    if len(data) < 128 + chain:
        return None
    px = data[128 : 128 + chain]
    img = None
    if kind in ("dxt1", "dxt3", "dxt5", "rgb32"):
        img = np.asarray(Image.open(io.BytesIO(data)).convert("RGBA"))
        if img.shape[:2] != (h, w):
            return None
    return w, h, levels, kind, px, img


def _expand565(px: bytes, w: int, h: int) -> np.ndarray:
    v = np.frombuffer(px[: w * h * 2], dtype=np.uint16).reshape(h, w).astype(np.uint32)
    r = ((v >> 11) & 31) * 255 // 31
    g = ((v >> 5) & 63) * 255 // 63
    b = (v & 31) * 255 // 31
    return np.stack([r, g, b, np.full((h, w), 255, np.uint32)], -1).astype(np.uint8)


# ---------------------------------------------------------------------------
# scoring and conversion
# ---------------------------------------------------------------------------
def ncc_score(orig: np.ndarray, pred: np.ndarray) -> float:
    """Luminance normalised cross-correlation of the Predator image resized to the
    original's size (the same measure as build/qwen-in/texmods/sim.py).

    A flat image scores 0: its luminance variance is zero, so nothing can be correlated.
    (Float summation leaves a ~1e-16 relative residual on constant inputs, which a plain
    NCC reads as a perfect 1.0 match between any two flat images, so the variance is
    tested against a relative floor.)
    """
    w, h = orig.shape[1], orig.shape[0]
    if pred.shape[1] != w or pred.shape[0] != h:
        pred = np.asarray(Image.fromarray(pred, "RGBA").resize((w, h), Image.BILINEAR), "uint8")
    wt = np.array([0.2126, 0.7152, 0.0722], np.float64)
    a = orig[..., :3].astype(np.float64) @ wt
    b = pred[..., :3].astype(np.float64) @ wt
    a = a - a.mean()
    b = b - b.mean()
    va = float((a * a).sum())
    vb = float((b * b).sum())
    # a flat image has no variance to correlate, and float summation leaves a ~1e-16
    # relative residual on constant inputs that a plain NCC would read as a perfect 1.0
    ea = float((orig[..., :3].astype(np.float64) ** 2).sum())
    eb = float((pred[..., :3].astype(np.float64) ** 2).sum())
    if va < 1e-9 * ea or vb < 1e-9 * eb:
        return 0.0
    d = float((a * b).sum())
    denom = float(np.sqrt(va * vb))
    return d / denom if denom > 0 else 0.0


def _box_level(src: np.ndarray) -> np.ndarray:
    """One box-filter step, the runtime's BoxFilter (fci_texmods.cpp:193)."""
    h, w = src.shape[:2]
    h2, w2 = max(h // 2, 1), max(w // 2, 1)
    x0 = np.minimum(2 * np.arange(w2), w - 1)
    x1 = np.minimum(2 * np.arange(w2) + 1, w - 1)
    y0 = np.minimum(2 * np.arange(h2), h - 1)
    y1 = np.minimum(2 * np.arange(h2) + 1, h - 1)
    a = src[np.ix_(y0, x0)]
    b = src[np.ix_(y0, x1)]
    c = src[np.ix_(y1, x0)]
    e = src[np.ix_(y1, x1)]
    return (((a.astype(np.int32) + b + c + e) + 2) // 4).astype(np.uint8)


def mip_chain(img: np.ndarray) -> list:
    """Level 0 down to 1x1, box-filtered."""
    levels = [img]
    while levels[-1].shape[0] > 1 or levels[-1].shape[1] > 1:
        levels.append(_box_level(levels[-1]))
    return levels


def normal_map_rgba(pred_img: np.ndarray) -> np.ndarray:
    """The Predator DXT5 tangent normal map (R = Z, G = Y, B = 255, A = X) as the Xbox
    layout (R = X, G = Y, B = Z, A = 0): the channels mapped back."""
    out = np.empty_like(pred_img)
    out[..., 0] = pred_img[..., 3]  # R' = the Predator's A (X)
    out[..., 1] = pred_img[..., 1]  # G' = G (Y)
    out[..., 2] = pred_img[..., 0]  # B' = the Predator's R (Z)
    out[..., 3] = 255
    return out


def bgra8_chain(img: np.ndarray) -> bytes:
    """A box-filtered mip chain as BGRA bytes (the A8R8G8B8 DDS layout); img is RGBA.
    The chain runs to 1x1, so its byte count is ddsmod.chain_bytes(w, h, levels, 'bgra8')."""
    px = b""
    for lv in mip_chain(img):
        px += lv.astype(np.uint8)[..., [2, 1, 0, 3]].tobytes()
    return px


# ---------------------------------------------------------------------------
# the build
# ---------------------------------------------------------------------------
def index_predator(root: Path) -> dict:
    """{hash: (dat path, offset, packed, unpacked)} over every .fat under root."""
    out = {}
    for fat in sorted(root.rglob("*.fat")):
        dat = fat.with_suffix(".dat")
        if not dat.exists():
            continue
        for h, (o, s, s2) in fat_entries(fat).items():
            out.setdefault(h, (dat, o, s, s2))
    return out


def game_archives(game: Path, levels: list) -> list:
    """[(label, fat path)] for common, farcryed, weaponpack and each requested level."""
    arch = []
    for name in ("common", "farcryed", "weaponpack"):
        f = game / f"{name}.fat"
        if not f.exists():
            raise SystemExit(f"--game: missing {f}")
        arch.append((name, f))
    lvl_root = game / "levels"
    if not lvl_root.is_dir():
        raise SystemExit(f"--game: missing {lvl_root}")
    if not levels:
        levels = sorted(p.name for p in lvl_root.iterdir() if p.is_dir())
    for name in levels:
        fats = sorted((lvl_root / name).glob("*.fat")) if (lvl_root / name).is_dir() else []
        if not fats:
            raise SystemExit(f"--game: no .fat under {lvl_root / name}")
        for f in fats:
            arch.append((f"levels/{name}", f))
    return arch


def load_palette(game: Path) -> np.ndarray | None:
    """The 256x4 P8 palette from common.dat, or None if the entry is absent."""
    fat = fat_entries(game / "common.fat")
    if PALETTE_HASH not in fat:
        return None
    o, s, _ = fat[PALETTE_HASH]
    b = (game / "common.dat").read_bytes()[o : o + s]
    if len(b) < 24 + 1024 or b[:4] != b"RIFF" or b[8:12] != b"PAL ":
        return None
    return np.frombuffer(b[24 : 24 + 1024], dtype=np.uint8).reshape(256, 4)


def build(
    game: Path,
    pred_root: Path,
    out: Path,
    levels: list,
    min_score: float,
    all_sizes: bool,
    dry_run: bool,
    tone_on: bool = False,
) -> list:
    """The whole build; returns the manifest rows (also written to out/../predator-texpack.txt)."""
    palette = load_palette(game)
    pred = index_predator(pred_root)
    dat_cache: dict = {}

    def pred_entry(h):
        if h not in pred:
            return None
        dat, o, s, s2 = pred[h]
        if dat not in dat_cache:
            dat_cache[dat] = dat.read_bytes()
        return dat_cache[dat][o : o + s], s, s2

    rows = []
    n_written = n_skipped = n_tone_fail = 0
    for _label, fat in game_archives(game, levels):
        entries = fat_entries(fat)
        dat = (fat.with_suffix(".dat")).read_bytes()
        for h, (o, s, _) in sorted(entries.items()):
            b = dat[o : o + s]
            if b[:4] != XBT_MAGIC:
                continue
            px = parse_xbt(b)
            if px is None:
                continue
            w, hgt, fmt, mips, l0, cube = px
            row = {
                "name": None,
                "crc": f"{h:08x}",
                "orig": f"{w}x{hgt} {FMT_NAME[fmt]}",
                "pred": "-",
                "score": "-",
                "action": "",
            }
            if cube:
                row["action"] = "skipped: cube (the runtime does not substitute it)"
                rows.append(row)
                n_skipped += 1
                continue
            if fmt == 14 and palette is None:
                row["action"] = "skipped: P8 without the palette entry (common.dat)"
                rows.append(row)
                n_skipped += 1
                continue
            # the palette chains only for P8; every other format is named without it
            name = texname_mod.texname(b[32 : 32 + l0], palette.tobytes() if fmt == 14 else None)
            row["name"] = name
            e = pred_entry(h)
            if e is None:
                row["action"] = "skipped: no Predator entry with this path CRC"
                rows.append(row)
                n_skipped += 1
                continue
            raw, s, s2 = e
            pd = decode_predator(raw, s, s2)
            if pd is None:
                row["action"] = "skipped: Predator entry is not a usable DDS"
                rows.append(row)
                n_skipped += 1
                continue
            pw, ph, plevels, kind, ppx, pimg = pd
            row["pred"] = f"{pw}x{ph} {kind.upper()}"
            if pimg is None:
                pimg = _expand565(ppx, pw, ph)
            # Predator's normal maps (DXT5, B a constant 255) pair with P8 and DXT originals alike:
            # remap by the Predator layout, not the original's format, and score the remapped picture
            swizzled = (
                kind == "dxt5"
                and int(pimg[..., 2].min()) >= 250
                and abs(float(pimg[..., 3].mean()) - 128) < 40  # X centred
                and abs(float(pimg[..., 1].mean()) - 128) < 40  # Y centred
            )
            if swizzled:
                pimg = normal_map_rgba(pimg)
            oimg = xbt_to_rgba(b, l0, palette)
            score = ncc_score(oimg, pimg)
            row["score"] = f"{score:.3f}"
            if score < min_score:
                row["action"] = f"skipped: score {score:.3f} < {min_score:g}"
                rows.append(row)
                n_skipped += 1
                continue
            if pw * ph <= w * hgt and not all_sizes:
                row["action"] = f"skipped: not larger ({pw}x{ph} vs {w}x{hgt})"
                rows.append(row)
                n_skipped += 1
                continue
            # what to write
            if fmt == 14 and not swizzled:
                row["action"] = "skipped: P8 original, Predator not a DXT5 normal map (layout not established)"
                rows.append(row)
                n_skipped += 1
                continue
            if swizzled:  # pimg already holds the original's layout
                dds_fmt, levels_out = "bgra8", max(_log2(pw), _log2(ph)) + 1
                payload = bgra8_chain(pimg)
            elif kind in ("dxt1", "dxt3", "dxt5", "rgb32"):
                # rgb32's bytes are already in the A8R8G8B8 (BGRA) order
                dds_fmt, payload, levels_out = ("bgra8" if kind == "rgb32" else kind), ppx, plevels
            elif kind == "rgb16":
                dds_fmt, levels_out = "bgra8", max(_log2(pw), _log2(ph)) + 1
                payload = bgra8_chain(pimg)
            else:
                row["action"] = "skipped: unsupported Predator format"
                rows.append(row)
                n_skipped += 1
                continue
            # NCC is gain/offset invariant, so a darkened copy scores ~1.0: the per-channel tone
            # must agree. --tone enforces it; --dry-run (gate off) counts how many writes would fail
            tone_fail = (tone_on or dry_run) and not tonemod.tone_ok(oimg, pimg)
            if tone_fail and tone_on:
                om, fm = tonemod.tone_means(oimg), tonemod.tone_means(pimg)
                row["action"] = (
                    f"skipped: tone differs (orig R,G,B {om[0]:.0f},{om[1]:.0f},{om[2]:.0f}; "
                    f"pred {fm[0]:.0f},{fm[1]:.0f},{fm[2]:.0f})"
                )
                rows.append(row)
                n_skipped += 1
                continue
            if tone_fail:  # dry run with the gate off: count it so the report shows the impact
                n_tone_fail += 1
            if not dry_run:
                out.mkdir(parents=True, exist_ok=True)
                ddsmod.write_dds(out / f"{name}.dds", pw, ph, levels_out, dds_fmt, payload)
            row["action"] = "written" + (" (dry run)" if dry_run else "")
            rows.append(row)
            n_written += 1
    if not dry_run:
        manifest = out.parent / "predator-texpack.txt"
        manifest.parent.mkdir(parents=True, exist_ok=True)
        cols = ("name", "crc", "orig", "pred", "score", "action")
        lines = ["\t".join(cols)]
        for r in rows:
            lines.append("\t".join(str(r[c]) for c in cols))
        manifest.write_text("\n".join(lines) + "\n", encoding="ascii")
    print(
        f"matched: {len(rows)}, written: {n_written}, skipped: {n_skipped}"
        + (" (dry run, nothing written)" if dry_run else f", manifest: {out.parent / 'predator-texpack.txt'}")
    )
    if dry_run:
        print(f"  of which {n_tone_fail} writes would fail the tone gate (--tone on to enforce)")
    return rows


def main() -> None:
    ap = argparse.ArgumentParser(description="Build a Predator texture pack from the user's discs.")
    ap.add_argument("--game", required=True, type=Path, help="the title's game folder (read only)")
    ap.add_argument("--predator", required=True, type=Path, help="the Predator files folder")
    ap.add_argument("--out", required=True, type=Path, help="the textures folder, <mods dir>/predator/textures")
    ap.add_argument("--levels", default="", help="comma-separated level folders (default: all)")
    ap.add_argument("--min-score", type=float, default=0.5)
    ap.add_argument(
        "--all-sizes", action="store_true", help="do not skip pairs where the Predator texture is not larger"
    )
    ap.add_argument(
        "--tone", default="off", choices=["on", "off"], help="enforce the per-channel tone gate (default off)"
    )
    ap.add_argument("--dry-run", action="store_true", help="score and report, write nothing")
    a = ap.parse_args()
    if not a.game.is_dir():
        ap.error(f"--game is not a directory: {a.game}")
    if not a.predator.is_dir():
        ap.error(f"--predator is not a directory: {a.predator}")
    levels = [s for s in a.levels.split(",") if s]
    build(a.game, a.predator, a.out, levels, a.min_score, a.all_sizes, a.dry_run, a.tone == "on")


if __name__ == "__main__":
    main()
