#!/usr/bin/env python3
"""fc1_texpack.py -- build a texture pack that replaces the Xbox game's textures with Far Cry 1
(PC 2004) sources, for the runtime's pack loader.

The runtime (src/xbr/fci_texmods.cpp ParseDds, src/xbr/gpu/d3d12.cpp BindGuestTexture) replaces a
guest texture when `<mods-dir>\\<pack>\\textures\\<name>.dds` exists, where <name> is the
frozen 64-bit fci_texname of the guest texture's top level (tools/texname.py is the Python
twin). This tool computes those names offline from the discs and writes the pack files.

The FC1 file paths share no hash with the title's archives (0 of the 16,288 FC1 names match a
DAT2 entry; research/qwen/notes/n287-fc1-textures.md), so the match is by picture content, in
two stages: 32x32 luminance NCC with an aspect gate and a high-frequency-energy gate, then
64x64 RGB NCC on the top 5 gated candidates. The verification stage is what separates true
pairs (0.95-0.999) from siblings of skybox/animation sets (the 32x32 stage alone scores a known
false positive, water1, at 0.66 and a skybox panel at 0.99+). A pair is convincing at
--min-score (default 0.9), the survey's convincing threshold.

The FC1 paks are plain zips of DDS, TGA, JPG, BMP and PNG (6,399 entries in the six paks). The
DDS container is the public Microsoft format; the measured layouts (n287):
    - DXT1/3/5: standard, complete mip chain plus exactly 4 trailing bytes; the header
      mipMapCount is the total level count (the PC convention) and the caps carry
      DDSCAPS_COMPLEX. The runtime's ParseDds (fixed to the DDS spec) accepts these as-is: it
      counts mipMapCount levels and ignores the tail. DXT pack files are therefore the pak
      bytes verbatim -- no caps rewrite, no re-encode (tests/test_fc1_texpack.py checks real
      pak files through the C++ harness).
    - "LUM32" (pff 0x41, bitcount 32): level 0 is plain A8R8G8B8, followed by an appended L8
      tail. The level 0 is kept as-is, but the tail is never carried over: it is (usually)
      exactly as long as the BGRA chain ParseDds expects, so an as-is file "parses" with mips
      1+ reading L8 bytes as BGRA. A conforming header is written and the chain box-filtered.
    - "LUM24" (pff 0x40, bitcount 24): level 0 is RGB8 (3 bytes a texel) plus an L8 tail; the
      runtime does not accept 24-bit, so the level 0 is expanded to A8R8G8B8, chain
      box-filtered.
    - TGA/JPG/BMP/PNG: decoded to RGBA, written as A8R8G8B8 with a box-filtered chain.
Every written file carries a complete chain down to 1x1 (the DXT files' own chain, the others'
box-filtered one), because the guest adopts the pack file's level count.

Normal maps: FC1's "_bump" textures are height maps, not normal maps. The Xbox layout is
(X, Y, Z) so a normal map's Z is blue; FC1's own "_ddn" maps are (Z, Y, X) so their Z is red.
a pair must agree on normal-map-ness (P8 originals are always normal maps; the rest are
checked by their pixels, either layout): a diffuse original is not replaced by a normal map and
vice versa, because they share one varying channel and the RGB NCC is high for the wrong reason.
the count is reported in the summary. a matching FC1 "_ddn" source is written in its own
(Z, Y, X) channel order.

Skip rules (all recorded in the manifest, none silent):
    - the XBT is a cube (the runtime does not substitute it);
    - no gated candidate at all, or the best 64x64 score is below --min-score;
    - the original is sparse (more than half its level-0 texels below 10% luminance, after
      alpha) and the score is below --sparse-score (default 0.985): a sparse sprite on black is
      matched by its radial shape, so a near-threshold score is not enough to trust it;
    - the FC1 texture is not larger (area) than the original, unless --all-sizes;
    - the pair disagrees on normal-map-ness (one is a normal map, the other is not);
    - the per-channel tone differs (NCC is gain/offset invariant, so a darkened copy would
      otherwise score ~1.0): the 64x64 R, G, B means are not within 1.35x either way (floor +8)
      or the stds within 1.6x; --tone off disables it.
    - the original has a real alpha channel (level 0, a texel below 250) and the FC1 file has
      none (DXT1 without punch-through, LUM24, an alpha-less TGA), or the 64x64 alpha NCC is
      below --min-score (a constant FC1 alpha against a varying original scores 0). A DXT1
      original has no alpha and is unaffected.
An FC1 file written for more than one distinct guest name is reported in the manifest (the row's
action) and the summary as a shared source; it is not skipped. The manifest is <out>/../fc1-texpack.txt:
name, archive, crc, original size/format, FC1 path, FC1 size/format, score, written or skipped
and why.

Discs and paks are read only; everything is written under --out. The pack is built from the
user's own media and is never shipped.

Usage:
    python tools/fc1_texpack.py --game <title game folder> --fc1 <folder with the paks>
        --out <mods dir>/fc1/textures [--levels 00_Training,...] [--min-score 0.9]
        [--sparse-score 0.985] [--all-sizes] [--tone on|off] [--dry-run]

<out> is the textures folder. --levels names folders under <game>/levels (default: all of
them).
"""

from __future__ import annotations

import argparse
import io
from pathlib import Path
import struct
import sys
import time
import zipfile

import numpy as np
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parent))
import dds as ddsmod  # noqa: E402
import predator_texpack as texpack  # noqa: E402
import texname as texname_mod  # noqa: E402
import tone as tonemod  # noqa: E402

THUMB = 32  # the thumbnail edge for the 32x32 match stage
ASPECT_MIN, ASPECT_MAX = 0.5, 2.0  # a true pair can be letterboxed: wave1.xbt 256x128 vs wave1.dds 256x256
HF_MIN, HF_MAX = 0.25, 4.0  # the high-frequency-energy ratio gate (rejects the smooth correlators)
HF_SMOOTH = 0.02  # below this an image is "smooth": only other smooth images are candidates
VERIFY_SIZE = 64  # the verification NCC thumbnail (RGB, 3 channels)
TOP_K = 5  # the gated candidates the verification stage re-scores
EXTS = (".dds", ".tga", ".jpg", ".jpeg", ".bmp", ".png")
WT = np.array([0.2126, 0.7152, 0.0722], np.float64)


# ---------------------------------------------------------------------------
# the scoring (the two stages of the n287 survey)
# ---------------------------------------------------------------------------
def _thumb_lum(rgba: np.ndarray) -> np.ndarray:
    # the RGB channels only: PIL's RGBA resize blends the RGB with a varying alpha
    # (premultiplied), which would distort the luminance of an alpha-light
    return np.asarray(Image.fromarray(rgba[..., :3], "RGB").resize((THUMB, THUMB), Image.BILINEAR), np.float64) @ WT


def lum_vector(rgba: np.ndarray) -> np.ndarray:
    """The 32x32 luminance, centred and unit-normalised; a flat image gives the zero vector.

    The variance is tested against a relative floor: float summation leaves a ~1e-16 relative
    residual on constant inputs, which a plain normalisation would read as a real direction.
    """
    raw = _thumb_lum(rgba)
    a = raw - raw.mean()
    va = float((a * a).sum())
    e = float((raw * raw).sum())
    if e == 0.0 or va < 1e-9 * e:
        return np.zeros(THUMB * THUMB)
    return a.ravel() / np.sqrt(va)


def hf_ratio(rgba: np.ndarray) -> float:
    """The share of the 32x32 luminance energy that is NOT 4x4-block-constant (0 for a flat or
    pure-smooth image, ~0.3-0.9 for a texture). A true pair (the same picture at two sizes)
    has a ratio of ~1 both ways; a smooth gradient against a texture is 0 vs 0.3+."""
    raw = _thumb_lum(rgba)
    a = raw - raw.mean()
    tot = float((a * a).sum())
    e = float((raw * raw).sum())
    if e == 0.0 or tot < 1e-9 * e:
        return 0.0
    lo = a.reshape(8, 4, 8, 4).mean(axis=(1, 3))
    lo = lo - lo.mean()
    rec = np.kron(lo, np.ones((4, 4)))
    rec = rec - rec.mean()
    return 1.0 - float((rec * rec).sum()) / tot


def ncc64(a: np.ndarray, b: np.ndarray, size: int = VERIFY_SIZE) -> float:
    """RGB NCC of the two images resized to size x size: ~0.99 for a true pair (the same
    picture at two sizes, two compression formats), well below 0.9 for a different picture.
    Flat against anything is 0 (the centred vector is zero)."""
    ta = np.asarray(Image.fromarray(a[..., :3], "RGB").resize((size, size), Image.LANCZOS), np.float64).ravel()
    tb = np.asarray(Image.fromarray(b[..., :3], "RGB").resize((size, size), Image.LANCZOS), np.float64).ravel()
    ta = ta - ta.mean()
    tb = tb - tb.mean()
    d = np.sqrt((ta * ta).sum() * (tb * tb).sum())
    return float((ta * tb).sum() / d) if d > 0 else 0.0


def alpha_ncc64(a: np.ndarray, b: np.ndarray, size: int = VERIFY_SIZE) -> float:
    """Alpha-plane NCC of the two images resized to size x size: ~1.0 for the same alpha shape,
    0 when one side is constant (its centred vector is zero)."""
    ta = np.asarray(Image.fromarray(a[..., 3], "L").resize((size, size), Image.LANCZOS), np.float64).ravel()
    tb = np.asarray(Image.fromarray(b[..., 3], "L").resize((size, size), Image.LANCZOS), np.float64).ravel()
    ta = ta - ta.mean()
    tb = tb - tb.mean()
    d = np.sqrt((ta * ta).sum() * (tb * tb).sum())
    return float((ta * tb).sum() / d) if d > 0 else 0.0


def carries_alpha(kind: str, rgba: np.ndarray) -> bool:
    """Whether the written file carries an alpha channel: DXT3/5 and A8R8G8B8 always; a DXT1
    only with punch-through; a decoded image only if its alpha is not a constant 255."""
    if kind in ("DXT3", "DXT5", "rgba32"):
        return True
    return int(rgba[..., 3].min()) < 250


def is_normal_map(rgba: np.ndarray) -> bool:
    """A tangent-space normal map: one channel (Z) dominant, the other two (X, Y) centred on 128.
    The Xbox layout is (X, Y, Z) so Z is blue; FC1's "_ddn" maps are (Z, Y, X) so Z is red."""
    m = rgba[..., :3].mean(axis=(0, 1))
    centred = lambda i: abs(m[i] - 128) < 40
    return (m[2] > 200 and centred(0) and centred(1)) or (m[0] > 200 and centred(1) and centred(2))


def is_sparse(rgba: np.ndarray, frac: float = 0.5, lum_frac: float = 0.10) -> bool:
    """An original is sparse if more than `frac` of its level-0 texels are below `lum_frac`
    luminance, after alpha (a transparent texel counts as black). A sparse sprite on black is
    matched by NCC on its radial shape, so a low score is not enough to trust it."""
    rgb = rgba[..., :3].astype(np.float64)
    lum = 0.299 * rgb[..., 0] + 0.587 * rgb[..., 1] + 0.114 * rgb[..., 2]
    if int(rgba[..., 3].min()) < 250:  # the alpha varies: premultiply, so transparent is black
        lum = lum * (rgba[..., 3].astype(np.float64) / 255.0)
    return float((lum < lum_frac * 255.0).mean()) > frac


# ---------------------------------------------------------------------------
# the FC1 side
# ---------------------------------------------------------------------------
def fc1_decode(b: bytes) -> tuple[int, int, str, np.ndarray] | None:
    """A FC1 image file as (w, h, kind, RGBA level 0), or None if undecodable."""
    if b[:4] == b"DDS " and len(b) >= 128:
        h, w = struct.unpack_from("<II", b, 12)
        pff = struct.unpack_from("<I", b, 80)[0]
        fourcc = b[84:88]
        bc = struct.unpack_from("<I", b, 88)[0]
        px = b[128:]
        if pff & 4:
            if fourcc not in (b"DXT1", b"DXT3", b"DXT5"):
                return None
            img = Image.open(io.BytesIO(b)).convert("RGBA")
            if img.size != (w, h):
                return None
            return w, h, fourcc.decode(), np.asarray(img)
        if pff & 0x40 and bc == 24 and len(px) >= w * h * 3:
            rgb = np.frombuffer(px[: w * h * 3], np.uint8).reshape(h, w, 3)
            return w, h, "rgb8", np.dstack([rgb, np.full((h, w), 255, np.uint8)])
        if pff & 0x40 and bc == 32 and len(px) >= w * h * 4:
            return w, h, "rgba32", np.frombuffer(px[: w * h * 4], np.uint8).reshape(h, w, 4)
        return None
    img = Image.open(io.BytesIO(b)).convert("RGBA")
    w, h = img.size
    return w, h, "img", np.asarray(img)


def fc1_index(root: Path) -> list:
    """[(pak, path, w, h, kind, luminance vector, hf ratio)] for every decodable FC1 image.

    The pixels are not kept: the vector and the hf ratio are all the 32x32 stage needs, and the
    verification stage re-decodes its candidates on demand (an in-memory cache, nothing on
    disk).
    """
    out = []
    fails = 0
    for pak in sorted(root.glob("*.pak")):
        z = zipfile.ZipFile(pak)
        for info in z.infolist():
            if info.is_dir() or not info.filename.lower().endswith(EXTS):
                continue
            try:
                got = fc1_decode(z.read(info))
            except Exception:
                fails += 1
                continue
            if got is None:
                fails += 1
                continue
            w, h, kind, rgba = got
            out.append((pak.name, info.filename, w, h, kind, lum_vector(rgba), hf_ratio(rgba)))
    if fails:
        print(f"fc1: {fails} undecodable", file=sys.stderr)
    return out


def make_fc1_pixels(fc1_root: Path):
    """(pak, path) -> (w, h, kind, RGBA level 0, raw bytes), decoded once and cached in memory."""
    cache: dict = {}
    zips: dict = {}

    def get(pak: str, path: str):
        key = (pak, path)
        if key not in cache:
            if pak not in zips:
                zips[pak] = zipfile.ZipFile(fc1_root / pak)
            raw = zips[pak].read(path)
            try:
                got = fc1_decode(raw)
            except Exception:
                got = None
            cache[key] = got + (raw,) if got else None
        return cache[key]

    return get


# ---------------------------------------------------------------------------
# the build
# ---------------------------------------------------------------------------
def build(
    game: Path,
    fc1_root: Path,
    out: Path,
    levels: list,
    min_score: float,
    all_sizes: bool,
    dry_run: bool,
    tone_on: bool = True,
    sparse_score: float = 0.985,
) -> list:
    """The whole build; returns the manifest rows (also written to out/../fc1-texpack.txt)."""
    t0 = time.time()
    palette = texpack.load_palette(game)
    meta = fc1_index(fc1_root)
    print(f"fc1: {len(meta)} images in {time.time() - t0:.1f}s")

    rows = []
    n_written = n_skipped = n_nm = n_alpha = n_tone = n_sparse = n_shared = 0
    xbts = []  # (row, oimg, fmt, luminance vector, hf ratio)
    for label, fat in texpack.game_archives(game, levels):
        entries = texpack.fat_entries(fat)
        dat = (fat.with_suffix(".dat")).read_bytes()
        for h, (o, s, _) in sorted(entries.items()):
            b = dat[o : o + s]
            if b[:4] != texpack.XBT_MAGIC:
                continue
            px = texpack.parse_xbt(b)
            if px is None:
                continue
            w, hgt, fmt, mips, l0, cube = px
            row = {
                "name": "-",
                "arch": label,
                "crc": f"{h:08x}",
                "orig": f"{w}x{hgt} {texpack.FMT_NAME[fmt]}",
                "fc1path": "-",
                "fc1": "-",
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
            row["name"] = texname_mod.texname(b[32 : 32 + l0], palette.tobytes() if fmt == 14 else None)
            oimg = texpack.xbt_to_rgba(b, l0, palette)
            xbts.append((row, oimg, fmt, lum_vector(oimg), hf_ratio(oimg)))
    print(f"instincts: {len(xbts)} XBTs in {time.time() - t0:.1f}s")

    if not meta:
        for row, *_ in xbts:
            row["action"] = "skipped: no decodable FC1 image"
            rows.append(row)
            n_skipped += 1
        _finish(out, rows, n_written, n_skipped, n_nm, n_alpha, n_tone, n_sparse, n_shared, dry_run)
        return rows
    if not xbts:
        _finish(out, rows, n_written, n_skipped, n_nm, n_alpha, n_tone, n_sparse, n_shared, dry_run)
        return rows

    M, N = len(xbts), len(meta)
    A = np.array([x[3] for x in xbts])
    B = np.array([m[5] for m in meta])
    inst_hf = np.array([x[4] for x in xbts])
    fc_hf = np.array([m[6] for m in meta])
    inst_aspect = np.array([x[1].shape[1] / x[1].shape[0] for x in xbts])
    fc_aspect = np.array([m[2] / m[3] for m in meta])

    t0 = time.time()
    ncc = A @ B.T  # M x N, the 32x32 luminance stage
    ratio = fc_aspect[None, :] / inst_aspect[:, None]
    ok = (ratio >= ASPECT_MIN) & (ratio <= ASPECT_MAX)
    r = np.where(inst_hf[:, None] > HF_SMOOTH, fc_hf[None, :] / np.maximum(inst_hf[:, None], 1e-9), 0.0)
    hf_ok = (r >= HF_MIN) & (r <= HF_MAX)
    hf_ok |= (inst_hf[:, None] <= HF_SMOOTH) & (fc_hf[None, :] <= HF_SMOOTH * 2)
    ok &= hf_ok
    # -inf, not nan: np.argmax returns a NaN index on NaN input, which silently wins rows
    masked = np.where(ok, ncc, -np.inf)
    top = np.argmax(masked, axis=1)
    top_score = masked.max(axis=1)
    for i in np.where(np.isneginf(top_score))[0]:  # no gated candidate at all
        top[i] = int(np.argmax(ncc[i]))
        top_score[i] = ncc[i, int(top[i])]
    print(f"32x32 stage: {M}x{N} in {time.time() - t0:.1f}s")

    # verification stage: the 32x32 stage finds the right family, but near-duplicates (skybox
    # panels, animation frames, flat fills) beat each other at 32x32. Re-score the top 5 gated
    # candidates at 64x64 RGB, where the true pair is ~0.99 and a wrong sibling is < 0.9.
    t0 = time.time()
    get_px = make_fc1_pixels(fc1_root)
    for i, (row, oimg, fmt, _vec, _hf) in enumerate(xbts):
        cand = [int(j) for j in np.argsort(-masked[i])[:TOP_K] if np.isfinite(masked[i, int(j)])]
        if not cand:  # no gated candidate at all: verify the ungated best
            cand = [int(np.argmax(ncc[i]))]
        best, best_s = cand[0], -2.0
        for j in cand:
            got = get_px(meta[j][0], meta[j][1])
            if got is None:
                continue
            s = ncc64(oimg, got[3])
            if s > best_s:
                best, best_s = j, s
        j = int(best)
        pak, path, fw, fh, kind = meta[j][0], meta[j][1], meta[j][2], meta[j][3], meta[j][4]
        got = get_px(pak, path)
        row["fc1path"] = f"{pak}/{path}"
        row["fc1"] = f"{fw}x{fh} {kind}"
        row["score"] = f"{best_s:.3f}"
        w, hgt = oimg.shape[1], oimg.shape[0]
        if best_s < min_score:
            row["action"] = f"skipped: score {best_s:.3f} < {min_score:g}"
            rows.append(row)
            n_skipped += 1
            continue
        # a sparse sprite on black is matched by NCC on its radial shape, so a near-threshold
        # score is not enough to trust it: a sparse original needs a higher score
        if is_sparse(oimg) and best_s < sparse_score:
            row["action"] = f"skipped: sparse sprite below {sparse_score:g}"
            rows.append(row)
            n_skipped += 1
            n_sparse += 1
            continue
        if fw * fh <= w * hgt and not all_sizes:
            row["action"] = f"skipped: not larger ({fw}x{fh} vs {w}x{hgt})"
            rows.append(row)
            n_skipped += 1
            continue
        if got is None:
            row["action"] = "skipped: FC1 entry undecodable on re-read"
            rows.append(row)
            n_skipped += 1
            continue
        # P8 originals are the game's normal maps; the rest are checked by their pixels. The pair
        # must agree on normal-map-ness: a diffuse original is not replaced by a normal map and
        # vice versa -- they share one varying channel, so the RGB NCC is high for the wrong reason
        orig_nm = fmt == 14 or is_normal_map(oimg)
        if orig_nm != is_normal_map(got[3]):
            if orig_nm:
                row["action"] = "skipped: original is a normal map, FC1 source is not (a height map?)"
            else:
                row["action"] = "skipped: FC1 source is a normal map, original is not"
            rows.append(row)
            n_skipped += 1
            n_nm += 1
            continue
        # an original with a real alpha channel must be replaced by a file with a matching one:
        # the match is RGB only, so a DXT5 light with its falloff in alpha would otherwise be
        # replaced by an opaque DXT1
        if int(oimg[..., 3].min()) < 250:
            if not carries_alpha(kind, got[3]):
                row["action"] = "skipped: original has alpha, FC1 file has none"
                rows.append(row)
                n_skipped += 1
                n_alpha += 1
                continue
            sa = alpha_ncc64(oimg, got[3])
            if sa < min_score:
                row["action"] = f"skipped: alpha NCC {sa:.3f} < {min_score:g}"
                rows.append(row)
                n_skipped += 1
                n_alpha += 1
                continue
        # NCC is gain/offset invariant, so a darkened copy scores ~1.0: the per-channel tone
        # (means and stds on 64x64) must agree, or a near-black guest takes a bright source
        if tone_on and not tonemod.tone_ok(oimg, got[3]):
            om, fm = tonemod.tone_means(oimg), tonemod.tone_means(got[3])
            row["action"] = (
                f"skipped: tone differs (orig R,G,B {om[0]:.0f},{om[1]:.0f},{om[2]:.0f}; "
                f"fc1 {fm[0]:.0f},{fm[1]:.0f},{fm[2]:.0f})"
            )
            rows.append(row)
            n_skipped += 1
            n_tone += 1
            continue
        if kind in ("DXT1", "DXT3", "DXT5"):
            # the pak bytes are spec-conformant to the fixed ParseDds: complete chain, the
            # mipMapCount the total level count, the 4-byte tail ignored
            if not dry_run:
                out.mkdir(parents=True, exist_ok=True)
                (out / f"{row['name']}.dds").write_bytes(got[4])
        else:
            levels_out = max(texpack._log2(fw), texpack._log2(fh)) + 1
            payload = texpack.bgra8_chain(got[3])
            if not dry_run:
                out.mkdir(parents=True, exist_ok=True)
                ddsmod.write_dds(out / f"{row['name']}.dds", fw, fh, levels_out, "bgra8", payload)
        row["action"] = "written" + (" (dry run)" if dry_run else "")
        rows.append(row)
        n_written += 1
    # report (no skip) any FC1 file written for more than one distinct guest name
    by_src: dict = {}
    for r in rows:
        if r["action"].startswith("written"):
            by_src.setdefault(r["fc1path"], set()).add(r["name"])
    n_shared = 0
    for src, names in by_src.items():
        if len(names) > 1:
            n_shared += 1
            for r in rows:
                if r["action"].startswith("written") and r["fc1path"] == src:
                    suffix = " (dry run)" if r["action"] != "written" else ""
                    r["action"] = f"written (shared source: {len(names)} names){suffix}"
    print(f"verify: {M} rows vs top-{TOP_K} in {time.time() - t0:.1f}s")
    _finish(out, rows, n_written, n_skipped, n_nm, n_alpha, n_tone, n_sparse, n_shared, dry_run)
    return rows


def _finish(
    out: Path,
    rows: list,
    n_written: int,
    n_skipped: int,
    n_nm: int,
    n_alpha: int,
    n_tone: int,
    n_sparse: int,
    n_shared: int,
    dry_run: bool,
) -> None:
    if not dry_run:
        manifest = out.parent / "fc1-texpack.txt"
        manifest.parent.mkdir(parents=True, exist_ok=True)
        cols = ("name", "arch", "crc", "orig", "fc1path", "fc1", "score", "action")
        lines = ["\t".join(cols)]
        for r in rows:
            lines.append("\t".join(str(r[c]) for c in cols))
        manifest.write_text("\n".join(lines) + "\n", encoding="ascii")
    summary = f"matched: {len(rows)}, written: {n_written}, skipped: {n_skipped}"
    if n_nm:
        summary += f", normal-map skips: {n_nm}"
    if n_alpha:
        summary += f", alpha skips: {n_alpha}"
    if n_tone:
        summary += f", tone skips: {n_tone}"
    if n_sparse:
        summary += f", sparse skips: {n_sparse}"
    if n_shared:
        summary += f", shared sources: {n_shared}"
    summary += " (dry run, nothing written)" if dry_run else f", manifest: {out.parent / 'fc1-texpack.txt'}"
    print(summary)


def main() -> None:
    ap = argparse.ArgumentParser(description="Build an FC1 texture pack from the user's media.")
    ap.add_argument("--game", required=True, type=Path, help="the title's game folder (read only)")
    ap.add_argument("--fc1", required=True, type=Path, help="the folder with the FC1 .pak zips")
    ap.add_argument("--out", required=True, type=Path, help="the textures folder, <mods dir>/fc1/textures")
    ap.add_argument("--levels", default="", help="comma-separated level folders (default: all)")
    ap.add_argument("--min-score", type=float, default=0.9, help="the 64x64 RGB NCC threshold (the survey's 0.9)")
    ap.add_argument("--all-sizes", action="store_true", help="do not skip pairs where the FC1 texture is not larger")
    ap.add_argument(
        "--tone", default="on", choices=["on", "off"], help="enforce the per-channel tone gate (default on)"
    )
    ap.add_argument(
        "--sparse-score",
        type=float,
        default=0.985,
        help="the score a sparse original (more than half its texels below 10%% luminance) needs",
    )
    ap.add_argument("--dry-run", action="store_true", help="score and report, write nothing")
    a = ap.parse_args()
    if not a.game.is_dir():
        ap.error(f"--game is not a directory: {a.game}")
    if not a.fc1.is_dir():
        ap.error(f"--fc1 is not a directory: {a.fc1}")
    levels = [s for s in a.levels.split(",") if s]
    build(a.game, a.fc1, a.out, levels, a.min_score, a.all_sizes, a.dry_run, a.tone == "on", a.sparse_score)


if __name__ == "__main__":
    main()
