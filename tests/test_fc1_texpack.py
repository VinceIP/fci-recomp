"""tools/fc1_texpack.py: the offline FC1 texture-pack build.

A synthetic title (12-byte .fat) and a synthetic FC1 .pak zip (a FC1-style DXT with the
COMPLEX caps and the 4-byte tail, LUM32 and LUM24 with L8 tails, and TGAs) exercise: the
two-stage match, the DXT as-is path, the LUM32 clean-chain conversion (the as-is L8 tail
would parse with garbage mips), the LUM24 and TGA conversions, the normal-map skips (FC1's
"_bump" sources are height maps), the score and size filters, dry runs, the manifest, and
that the game folder is read only. The last test parses real pak DXTs through the
runtime's ParseDds (the C++ harness of tests/test_texmods_c.py).
"""

import hashlib
import io
from pathlib import Path
import struct
import sys
import zipfile

import numpy as np
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import dds as ddsmod  # noqa: E402
import fc1_texpack as fcpack  # noqa: E402
import predator_texpack as texpack  # noqa: E402

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_predator_texpack as pt  # noqa: E402
import test_texmods_c as ttc  # noqa: E402

R = pt.RAMP  # [4, 12, 20, 28]: four 5-bit greys, the step values of the ramps
QUAD = [32, 96, 160, 224]  # the four quadrant greys


# ---------------------------------------------------------------------------
# FC1-style file builders (the measured layouts, research/qwen/notes/n287-fc1-textures.md)
# ---------------------------------------------------------------------------
def fc1_dxt_file(w, h, kind, chain):
    """A FC1 DXT file: the complete chain plus exactly 4 trailing bytes, the caps
    COMPLEX|TEXTURE|MIPMAP (0x401008), and the mipMapCount the total level count."""
    levels = max(texpack._log2(w), texpack._log2(h)) + 1
    hdr = bytearray(ddsmod.header(w, h, levels, kind.lower()))
    struct.pack_into("<I", hdr, 108, 0x401008)
    return bytes(hdr) + chain + b"\x00" * 4


def _l8_tail(w, h, levels):
    out = b""
    for lv in range(levels):
        out += b"\x7f" * (max(w >> lv, 1) * max(h >> lv, 1))
    return out + b"\x00"  # the paks carry one trailing byte past the chain


def fc1_lum32_file(w, h, rgba):
    """A FC1 LUM32 file: pff 0x41, bitcount 32, level 0 plain A8R8G8B8 (BGRA bytes), then the
    L8 tail. Written as-is, this parses with mips 1+ reading the L8 tail as BGRA."""
    levels = max(texpack._log2(w), texpack._log2(h)) + 1
    hdr = ddsmod.header(w, h, levels, "bgra8")
    l0 = np.ascontiguousarray(rgba[..., [2, 1, 0, 3]]).tobytes()
    return hdr + l0 + _l8_tail(w, h, levels)


def fc1_lum24_file(w, h, rgb):
    """A FC1 LUM24 file: pff 0x40, bitcount 24, level 0 plain RGB8, then the L8 tail."""
    levels = max(texpack._log2(w), texpack._log2(h)) + 1
    hdr = bytearray(ddsmod.header(w, h, levels, "bgra8"))
    struct.pack_into("<I", hdr, 80, 0x40)
    struct.pack_into("<I", hdr, 88, 24)
    return bytes(hdr) + np.ascontiguousarray(rgb).tobytes() + _l8_tail(w, h, levels)


def tga_bytes(rgba):
    buf = io.BytesIO()
    Image.fromarray(rgba, "RGBA").save(buf, format="tga")
    return buf.getvalue()


# ---------------------------------------------------------------------------
# the pictures. Each original's pattern is near-orthogonal (NCC <= 0.5) to every other
# FC1 picture, so its own source wins the top-5.
# ---------------------------------------------------------------------------
def dxt1_h16():
    return pt.dxt_chain(16, 16, lambda i, j: pt.dxt1_block(R[i], R[i] * 2, R[i]), 5)


def dxt1_v16():
    return pt.dxt_chain(16, 16, lambda i, j: pt.dxt1_block(R[j], R[j] * 2, R[j]), 5)


def dxt1_shifted16():
    return pt.dxt_chain(16, 16, lambda i, j: pt.dxt1_block(R[(i + 1) % 4], R[(i + 1) % 4] * 2, R[(i + 1) % 4]), 5)


def dxt1_check16():
    blk = {0: (0, 0, 0), 1: (31, 63, 31)}
    return pt.dxt_chain(16, 16, lambda i, j: pt.dxt1_block(*blk[(i + j) % 2]), 5)


def dxt1_quad16():
    q = {(0, 0): (4, 8, 4), (1, 0): (12, 24, 12), (0, 1): (20, 40, 20), (1, 1): (28, 56, 28)}
    return pt.dxt_chain(16, 16, lambda i, j: pt.dxt1_block(*q[(i // 2, j // 2)]), 5)


def dxt5_nm16():
    """A flat 16x16 DXT5 normal map (X = 131, Y = 130, Z = 255, A = 255): blue (Z) dominant,
    so is_normal_map reads it. Flat, like the real 4x4 BGRA8 normal maps: it matches by its
    channel bias, not by picture content."""
    return pt.dxt_chain(16, 16, lambda i, j: pt.dxt5_block(16, 32, 31, 255), 5, bits=16)


ALPHA_VAL = [0, 4, 6, 1]  # the DXT5 3-bit alpha values of the 4-step ramp: a0 = 255,
# a1 = 0, the table is [a0, a1, 218, 182, 145, 109, 72, 36], so 255, 145, 72, 0


def dxt5_block_a(r5, g6, b5, v):
    """A 4x4 DXT5 block: all texels (r5, g6, b5) at 3-bit alpha value v (a0 = 255, a1 = 0;
    DXT5 alpha is 16 x 3-bit indices, 48 bits, little-endian: texel i is bits 3i..3i+2)."""
    bits = sum(v << (3 * i) for i in range(16))
    v5 = (r5 << 11) | (g6 << 5) | b5
    return bytes([255, 0]) + bits.to_bytes(6, "little") + struct.pack("<HH", v5, v5) + b"\x00" * 4


def dxt5_alpha16():
    """A 16x16 DXT5: the dxt1_h ramp in RGB, the alpha a 4-step ramp (255, 145, 72, 0) in
    4px columns: a light texture whose falloff is in the alpha."""
    return pt.dxt_chain(16, 16, lambda i, j: dxt5_block_a(R[i], R[i] * 2, R[i], ALPHA_VAL[i]), 5, bits=16)


def dxt5_alpha32():
    """The 32x32 FC1 source of dxt5_alpha16: the same ramps, 8px per step."""
    blk = lambda i, j: dxt5_block_a(R[i // 2], R[i // 2] * 2, R[i // 2], ALPHA_VAL[i // 2])
    return pt.dxt_chain(32, 32, blk, 6, bits=16)


def dxt1_stripes16():
    """4px vertical stripes, white/black: NCC 0 against every FC1 picture here."""
    blk = lambda i, j: pt.dxt1_block(31 if i % 2 else 0, 63 if i % 2 else 0, 31 if i % 2 else 0)
    return pt.dxt_chain(16, 16, blk, 5)


def sparse_blob(w, sigma_frac, value=255):
    """A sparse sprite: a radial Gaussian blob on black (most texels below 10% luminance)."""
    y, x = np.mgrid[0:w, 0:w]
    s = sigma_frac * w
    d2 = (x - w / 2) ** 2 + (y - w / 2) ** 2
    v = (value * np.exp(-d2 / (2 * s * s))).astype(np.uint8)
    rgba = np.zeros((w, w, 4), np.uint8)
    rgba[..., :3] = v[..., None]
    rgba[..., 3] = 255
    return rgba


def sparse_dxt1(w, sigma_frac, value=255):
    """The DXT1 chain of a sparse blob (5-bit per channel, the block endpoints from the pixels)."""
    rgba = sparse_blob(w, sigma_frac, value)

    def blk(i, j):
        sub = rgba[4 * i : 4 * i + 4, 4 * j : 4 * j + 4, 0]
        lo5, hi5 = int(sub.min()) * 31 // 255, int(sub.max()) * 31 // 255
        if hi5 - lo5 < 2:
            hi5, lo5 = lo5 + 2, lo5
        return pt.dxt1_block(hi5, hi5, hi5)

    return pt.dxt_chain(w, w, blk, texpack._log2(w) + 1)


def ramp_v32_rgba():
    a = np.empty((32, 32, 4), np.uint8)
    for j in range(8):
        a[4 * j : 4 * j + 4, :, :3] = [QUAD[0], QUAD[1], QUAD[2], QUAD[3]][j // 2]
    a[..., 3] = 255
    return a


def check32_rgb():
    """A 32x32 checkerboard with 8px blocks (the 16x16 original's 4px blocks at 2x scale; a
    4px-block 32x32 checkerboard would NCC 0 against it) plus per-pixel noise (sigma 35): a
    block-constant image has hf ratio 0 and would be gated out against the blurred original.
    With the noise the hf ratio is ~0.026 (within the 4x band of the original's 0.081) and the
    luminance NCC stays >= 0.94."""
    v = (np.arange(4)[:, None] + np.arange(4)[None, :]) % 2
    c = np.repeat(np.repeat(v, 8, axis=0), 8, axis=1).astype(np.float64) * 255
    c = np.clip(c + np.random.default_rng(7).normal(0, 35, c.shape), 0, 255)
    return np.stack([c, c, c], axis=-1).astype(np.uint8)


def quad32_rgba():
    a = np.zeros((32, 32, 4), np.uint8)
    a[:16, :16, :3] = QUAD[0]
    a[:16, 16:, :3] = QUAD[1]
    a[16:, :16, :3] = QUAD[2]
    a[16:, 16:, :3] = QUAD[3]
    a[..., 3] = 255
    return a


def water32_rgba():
    """A 32x32 low-contrast blue-ish 4-step ramp, a FC1 water texture: it matches the flat
    normal maps by its channel bias (B well above R and G) at ~0.93, and nothing else at >= 0.9.
    Its B mean is 195 < 200, so is_normal_map does not read it (a height map)."""
    a = np.zeros((32, 32, 4), np.uint8)
    for i in range(8):
        a[:, 4 * i : 4 * i + 4, 0] = 60 + 20 * (i // 2)
        a[:, 4 * i : 4 * i + 4, 1] = 60 + 20 * (i // 2)
        a[:, 4 * i : 4 * i + 4, 2] = 180 + 10 * (i // 2)
    a[..., 3] = 255
    return a


# ---------------------------------------------------------------------------
# the discs
# ---------------------------------------------------------------------------
H_H = 0x11111111  # the 16x16 DXT1 horizontal ramp (common)
H_V = 0x22222222  # the 16x16 DXT1 vertical ramp (common)
H_C = 0x33333333  # the 16x16 DXT1 checkerboard (common)
H_Q = 0x44444444  # the 16x16 DXT1 quadrants (common)
H_NM = 0x55555555  # the flat 16x16 DXT5 normal map (common)
H_P8 = 0x66666666  # the flat 16x16 P8 (common): the game's normal maps are P8, B = 200 (< 200)
H_EQ = 0x77777777  # the 16x16 DXT1 shifted ramp (level): its FC1 source is 16x16 too
H_LOW = 0x88888888  # the 16x16 DXT1 stripes (level): no convincing FC1 source
H_A = 0x99999999  # the 16x16 DXT5 with the alpha ramp (common): the falloff is in the alpha
H_SPARSE = 0xAA112233  # the 32x32 DXT1 sparse blob (common): a light sprite on black


def build_discs(tmp_path):
    """A title game folder and a FC1 folder with one .pak zip. Returns (game, fc1)."""
    game = tmp_path / "game"
    fc1 = tmp_path / "fc1"
    (game / "levels" / "00_Training").mkdir(parents=True)
    fc1.mkdir()

    c = lambda w, h, f, p, m=1: pt.make_xbt(w, h, f, p, m)
    # the palette: index 0 is (128, 128, 200, 255), the flat P8 normal map's colour (B = 200,
    # just under is_normal_map's 200 threshold: only the P8 rule catches it)
    pal = bytearray(1024)
    pal[0:4] = bytes((128, 128, 200, 255))
    palette_entry = pt.PALETTE_HDR + bytes(pal)
    blobs = [
        (0xA915CA77, palette_entry),
        (H_H, c(16, 16, 16, dxt1_h16(), 5)),
        (H_V, c(16, 16, 16, dxt1_v16(), 5)),
        (H_C, c(16, 16, 16, dxt1_check16(), 5)),
        (H_Q, c(16, 16, 16, dxt1_quad16(), 5)),
        (H_NM, c(16, 16, 18, dxt5_nm16(), 5)),
        (H_P8, c(16, 16, 14, b"\x00" * 256)),  # all indices 0
        (H_A, c(16, 16, 18, dxt5_alpha16(), 5)),
    ]
    off, rows, dat = 0, [], b""
    for h, b in blobs:
        rows.append((off, len(b), h))
        dat += b
        off += len(b)
    (game / "common.dat").write_bytes(dat)
    (game / "common.fat").write_bytes(pt.make_fat(rows, 12))

    (game / "farcryed.dat").write_bytes(b"not a texture")
    (game / "farcryed.fat").write_bytes(pt.make_fat([(0, 11, 0x99999999)], 12))
    (game / "weaponpack.dat").write_bytes(b"not a texture")
    (game / "weaponpack.fat").write_bytes(pt.make_fat([(0, 11, 0x99999998)], 12))

    l_blobs = [
        (H_EQ, c(16, 16, 16, dxt1_shifted16(), 5)),
        (H_LOW, c(16, 16, 16, dxt1_stripes16(), 5)),
    ]
    off, rows, dat = 0, [], b""
    for h, b in l_blobs:
        rows.append((off, len(b), h))
        dat += b
        off += len(b)
    (game / "levels" / "00_Training" / "00_training.dat").write_bytes(dat)
    (game / "levels" / "00_Training" / "00_training.fat").write_bytes(pt.make_fat(rows, 12))

    dxt_h32 = pt.dxt_chain(32, 32, lambda i, j: pt.dxt1_block(R[i // 2], R[i // 2] * 2, R[i // 2]), 6)
    dxt_eq16 = dxt1_shifted16()
    with zipfile.ZipFile(fc1 / "Textures.pak", "w") as z:
        z.writestr("Textures/dxt1_h.dds", fc1_dxt_file(32, 32, "DXT1", dxt_h32))
        z.writestr("Textures/lum32_v.dds", fc1_lum32_file(32, 32, ramp_v32_rgba()))
        z.writestr("Textures/lum24_c.dds", fc1_lum24_file(32, 32, check32_rgb()))
        z.writestr("Textures/tga_quad.tga", tga_bytes(quad32_rgba()))
        z.writestr("Textures/tga_water.tga", tga_bytes(water32_rgba()))
        z.writestr("Textures/dxt1_eq16.dds", fc1_dxt_file(16, 16, "DXT1", dxt_eq16))
    return game, fc1


def run(game, fc1, out, **kw):
    return fcpack.build(
        game,
        fc1,
        out,
        kw.get("levels", ["00_Training"]),
        kw.get("min_score", 0.9),
        kw.get("all_sizes", False),
        kw.get("dry_run", False),
        kw.get("tone_on", True),
        kw.get("sparse_score", 0.985),
    )


def row(rows, h):
    return [r for r in rows if r["crc"] == f"{h:08x}"][0]


def swap_pak_entry(fc1, drop, add_name, add_data):
    """Rebuild Textures.pak without the drop entry and with the new one."""
    src = zipfile.ZipFile(fc1 / "Textures.pak")
    items = [(i.filename, src.read(i.filename)) for i in src.infolist() if not i.is_dir() and i.filename != drop]
    src.close()
    with zipfile.ZipFile(fc1 / "Textures.pak", "w") as z:
        for fn, d in items:
            z.writestr(fn, d)
        z.writestr(add_name, add_data)


def add_game_entry(game, archive, h, xbt_bytes):
    """Append an XBT entry to the game's <archive>.dat/.fat."""
    dat_p, fat_p = game / f"{archive}.dat", game / f"{archive}.fat"
    dat, fat = dat_p.read_bytes(), fat_p.read_bytes()
    entries = [struct.unpack_from("<III", fat, i * 12) for i in range(len(fat) // 12)]
    entries.append((len(dat), len(xbt_bytes), h))
    dat_p.write_bytes(dat + xbt_bytes)
    fat_p.write_bytes(pt.make_fat(entries, 12))


def add_pak_entries(fc1, entries):
    """Add entries (a list of (name, data)) to Textures.pak, keeping the existing ones."""
    src = zipfile.ZipFile(fc1 / "Textures.pak")
    items = [(i.filename, src.read(i.filename)) for i in src.infolist() if not i.is_dir()]
    src.close()
    with zipfile.ZipFile(fc1 / "Textures.pak", "w") as z:
        for fn, d in items:
            z.writestr(fn, d)
        for fn, d in entries:
            z.writestr(fn, d)


def digest_dir(d: Path) -> str:
    h = hashlib.sha256()
    for p in sorted(d.rglob("*")):
        if p.is_file():
            h.update(p.read_bytes())
    return h.hexdigest()


# a local mirror of the runtime's ParseDds (src/xbr/fci_texmods.cpp): 0 = A8R8G8B8, 1 = DXT1,
# 2 = DXT3, 3 = DXT5
def _parse(f: bytes):
    assert f[:4] == b"DDS " and struct.unpack_from("<I", f, 4)[0] == 124
    h, w = struct.unpack_from("<II", f, 12)
    fourcc = struct.unpack_from("<I", f, 84)[0]
    mips = struct.unpack_from("<I", f, 28)[0]
    fmt = 1 if fourcc == 0x31545844 else 2 if fourcc == 0x33545844 else 3 if fourcc == 0x35545844 else 0
    return w, h, mips, fmt, f[128:]


# ---------------------------------------------------------------------------
# the build
# ---------------------------------------------------------------------------
def test_build_writes_named_files(tmp_path):
    game, fc1 = build_discs(tmp_path)
    out = tmp_path / "mods" / "fc1" / "textures"
    rows = run(game, fc1, out)
    written = [r for r in rows if r["action"] == "written"]
    assert {r["crc"] for r in written} == {f"{h:08x}" for h in (H_H, H_V, H_C, H_Q)}, rows
    for r in written:
        assert (out / f"{r['name']}.dds").exists(), r
    # the names are the frozen texname of the originals
    assert len({r["name"] for r in written}) == 4
    # the manifest is beside the textures folder, with the survey's columns
    man = out.parent / "fc1-texpack.txt"
    assert man.exists()
    lines = man.read_text().splitlines()
    assert lines[0].split("\t") == ["name", "arch", "crc", "orig", "fc1path", "fc1", "score", "action"]
    assert len(lines) == 1 + len(rows)
    assert len(rows) == 9  # the 7 common XBTs and the 2 level XBTs (the palette entry is not an XBT)


def test_dxt_written_as_is(tmp_path):
    game, fc1 = build_discs(tmp_path)
    out = tmp_path / "mods" / "fc1" / "textures"
    rows = run(game, fc1, out)
    r = row(rows, H_H)
    f = (out / f"{r['name']}.dds").read_bytes()
    w, h, mips, fmt, _ = _parse(f)
    assert (w, h, mips, fmt) == (32, 32, 6, 1)
    # the file is the pak bytes verbatim: header, chain, and the 4-byte tail
    z = zipfile.ZipFile(fc1 / "Textures.pak")
    assert f == z.read("Textures/dxt1_h.dds")


def test_lum32_converted_to_clean_chain(tmp_path):
    game, fc1 = build_discs(tmp_path)
    out = tmp_path / "mods" / "fc1" / "textures"
    rows = run(game, fc1, out)
    r = row(rows, H_V)
    assert r["fc1path"].endswith("lum32_v.dds"), r
    f = (out / f"{r['name']}.dds").read_bytes()
    w, h, mips, fmt, px = _parse(f)
    assert fmt == 0  # A8R8G8B8, not the LUM32 container
    assert (w, h, mips) == (32, 32, 6)
    # a clean chain, not the as-is file's size (level 0 + the L8 tail + 1 byte)
    assert len(f) == 128 + ddsmod.chain_bytes(32, 32, 6, "bgra8")
    # level 1 is the box-filtered ramp: 4 rows per step, each a constant
    img = np.frombuffer(px, np.uint8).reshape(-1, 4)
    l1 = img[32 * 32 : 32 * 32 + 16 * 16].reshape(16, 16, 4)
    assert (l1[..., 3] == 255).all()
    for j in range(4):
        v = l1[4 * j : 4 * j + 4, 0, 0]  # the B channel of each step's rows
        assert (v == QUAD[j]).all(), (j, np.unique(v))


def test_lum24_converted(tmp_path):
    game, fc1 = build_discs(tmp_path)
    out = tmp_path / "mods" / "fc1" / "textures"
    rows = run(game, fc1, out)
    r = row(rows, H_C)
    assert r["fc1path"].endswith("lum24_c.dds"), r
    f = (out / f"{r['name']}.dds").read_bytes()
    w, h, mips, fmt, px = _parse(f)
    assert (fmt, (w, h, mips)) == (0, (32, 32, 6))
    l0 = np.frombuffer(px[: 32 * 32 * 4], np.uint8).reshape(32, 32, 4)[..., [2, 1, 0, 3]]
    # the checkerboard, 8px blocks (noisy: the block means, not the exact pixels; the
    # top-left block is dark: (0 + 0) % 2 == 0)
    light = l0[:8, 8:16, 0].mean()
    dark = l0[:8, :8, 0].mean()
    assert light > 200 and dark < 55 and l0[16:24, 8:16, 0].mean() > 200
    assert (l0[..., 3] == 255).all()


def test_tga_converted(tmp_path):
    game, fc1 = build_discs(tmp_path)
    out = tmp_path / "mods" / "fc1" / "textures"
    rows = run(game, fc1, out)
    r = row(rows, H_Q)
    assert r["fc1path"].endswith("tga_quad.tga"), r
    f = (out / f"{r['name']}.dds").read_bytes()
    w, h, mips, fmt, px = _parse(f)
    assert (fmt, (w, h, mips)) == (0, (32, 32, 6))
    l0 = np.frombuffer(px[: 32 * 32 * 4], np.uint8).reshape(32, 32, 4)[..., [2, 1, 0, 3]]
    assert l0[0, 0, 0] == QUAD[0] and l0[0, 16, 0] == QUAD[1] and l0[16, 0, 0] == QUAD[2] and l0[16, 16, 0] == QUAD[3]


def test_normal_map_pairs_skipped(tmp_path):
    game, fc1 = build_discs(tmp_path)
    out = tmp_path / "mods" / "fc1" / "textures"
    rows = run(game, fc1, out)
    for h in (H_NM, H_P8):
        r = row(rows, h)
        assert r["action"].startswith("skipped: original is a normal map"), r
        assert "height map" in r["action"]
        assert not (out / f"{r['name']}.dds").exists()
        # both matched the low-contrast blue water TGA, a channel-bias match with no Z channel
        assert r["fc1path"].endswith("tga_water.tga"), r


def test_is_normal_map_both_layouts():
    """is_normal_map detects the Xbox (X, Y, Z) layout (Z = blue) and FC1's (Z, Y, X) layout
    (Z = red). A diffuse texture with one varying channel and the others at 0 is not a normal
    map in either layout -- that is the signature of the false match a red gradient makes with
    a (Z, Y, X) map (they share the one varying channel, so the RGB NCC is high)."""
    zxyz = np.full((8, 8, 4), 0, np.uint8)  # (X, Y, Z): Z blue-dominant, X, Y centred
    zxyz[..., 0], zxyz[..., 1], zxyz[..., 2] = 128, 128, 255
    zyxx = np.full((8, 8, 4), 0, np.uint8)  # (Z, Y, X): Z red-dominant, X, Y centred
    zyxx[..., 0], zyxx[..., 1], zyxx[..., 2] = 255, 128, 128
    red_grad = np.zeros((8, 8, 4), np.uint8)  # a diffuse red gradient: only R varies
    for c in range(8):
        red_grad[:, c, 0] = 200 + c * 7
    grey = np.zeros((8, 8, 4), np.uint8)  # a diffuse grey ramp
    for c in range(8):
        grey[:, c] = [c * 32, c * 32, c * 32, 255]
    assert fcpack.is_normal_map(zxyz)
    assert fcpack.is_normal_map(zyxx)
    assert not fcpack.is_normal_map(red_grad)
    assert not fcpack.is_normal_map(grey)


def test_alpha_dxt1_match_skipped(tmp_path):
    """An original with a real alpha channel is not replaced by a DXT1 (no alpha): the match
    is RGB only, and the light's falloff lives in the alpha."""
    game, fc1 = build_discs(tmp_path)
    out = tmp_path / "mods" / "fc1" / "textures"
    rows = run(game, fc1, out)
    r = row(rows, H_A)
    assert r["fc1path"].endswith("dxt1_h.dds"), r  # the RGB ramp match, as for H_H
    assert r["action"] == "skipped: original has alpha, FC1 file has none", r
    assert not (out / f"{r['name']}.dds").exists()


def test_alpha_dxt5_match_written(tmp_path):
    """The same original, against a DXT5 with the same alpha ramp: written, with the ramp.
    dxt1_h is swapped out of the pak so the DXT5 is the only RGB match."""
    game, fc1 = build_discs(tmp_path)
    swap_pak_entry(fc1, "Textures/dxt1_h.dds", "Textures/dxt5_a.dds", fc1_dxt_file(32, 32, "DXT5", dxt5_alpha32()))
    out = tmp_path / "mods" / "fc1" / "textures"
    rows = run(game, fc1, out)
    r = row(rows, H_A)
    assert r["fc1path"].endswith("dxt5_a.dds"), r
    assert r["action"].startswith("written"), r  # "written (shared source: 2 names)"
    f = (out / f"{r['name']}.dds").read_bytes()
    w, h, mips, fmt, _px = _parse(f)
    assert (fmt, (w, h, mips)) == (3, (32, 32, 6))
    # the alpha plane is the ramp: 255, 145, 72, 0 in 8px columns
    got = fcpack.fc1_decode(f)
    a = got[3][..., 3]
    means = [float(a[:, 8 * c : 8 * c + 8].mean()) for c in range(4)]
    assert means[0] > 250 and means[-1] < 5 and all(x > y for x, y in zip(means, means[1:])), means


def dxt1_ramp32(scale):
    """A 32x32 DXT1 vertical ramp, the dxt1_h pattern scaled by `scale` (clamped to 5-bit): a
    gain change of the same picture, so the NCC is high but the per-channel tone differs."""
    r = [max(0, min(31, round(scale * v))) for v in R]
    return pt.dxt_chain(32, 32, lambda i, j: pt.dxt1_block(r[i // 2], 2 * r[i // 2], r[i // 2]), 6)


def test_tone_darkened_skipped(tmp_path):
    """A 0.2x-darkened copy of the match: the NCC is high (gain-invariant) but the per-channel
    means are out of ratio, so the tone gate skips it with both means in the action."""
    game, fc1 = build_discs(tmp_path)
    swap_pak_entry(fc1, "Textures/dxt1_h.dds", "Textures/dxt1_dark.dds", fc1_dxt_file(32, 32, "DXT1", dxt1_ramp32(0.2)))
    out = tmp_path / "mods" / "fc1" / "textures"
    rows = run(game, fc1, out)
    r = row(rows, H_H)
    assert r["fc1path"].endswith("dxt1_dark.dds"), r
    assert r["action"].startswith("skipped: tone differs"), r
    assert not (out / f"{r['name']}.dds").exists()


def test_tone_brighter_written(tmp_path):
    """A 1.1x-brightened copy: the per-channel means are within 1.35x, so the tone gate passes
    and the file is written."""
    game, fc1 = build_discs(tmp_path)
    swap_pak_entry(
        fc1, "Textures/dxt1_h.dds", "Textures/dxt1_bright.dds", fc1_dxt_file(32, 32, "DXT1", dxt1_ramp32(1.1))
    )
    out = tmp_path / "mods" / "fc1" / "textures"
    rows = run(game, fc1, out)
    r = row(rows, H_H)
    assert r["fc1path"].endswith("dxt1_bright.dds"), r
    assert r["action"] == "written", r
    assert (out / f"{r['name']}.dds").exists()


def test_tone_ok_direct():
    """The tone helper in isolation: a 0.2x-darkened copy fails (means out of ratio), a 1.1x
    copy passes (means within 1.35x). The R channel carries the ramp; G, B are constants."""
    import tone as tonemod

    base = np.zeros((64, 64, 4), np.uint8)
    base[..., 0] = np.linspace(33, 231, 64, dtype=np.uint8)
    base[..., 1] = 128
    base[..., 2] = 64
    base[..., 3] = 255

    def scaled(f):
        rgb = (base[..., :3].astype(np.float64) * f).clip(0, 255).astype(np.uint8)
        return np.dstack([rgb, base[..., 3]])

    assert not tonemod.tone_ok(base, scaled(0.2))  # 0.2x: the means are ~5x apart
    assert tonemod.tone_ok(base, scaled(1.1))  # 1.1x: the means are within 1.35x
    m = tonemod.tone_means(base)
    assert 100 < m[0] < 150 and abs(m[1] - 128) < 2 and abs(m[2] - 64) < 2, m


def test_tone_off_disables_gate(tmp_path):
    """--tone off disables the gate: the 0.2x-darkened copy is written."""
    game, fc1 = build_discs(tmp_path)
    swap_pak_entry(fc1, "Textures/dxt1_h.dds", "Textures/dxt1_dark.dds", fc1_dxt_file(32, 32, "DXT1", dxt1_ramp32(0.2)))
    out = tmp_path / "mods" / "fc1" / "textures"
    rows = fcpack.build(game, fc1, out, ["00_Training"], 0.9, False, False, tone_on=False)
    r = row(rows, H_H)
    assert r["action"] == "written", r
    assert (out / f"{r['name']}.dds").exists()


def test_low_score_skipped(tmp_path):
    game, fc1 = build_discs(tmp_path)
    out = tmp_path / "mods" / "fc1" / "textures"
    rows = run(game, fc1, out)
    r = row(rows, H_LOW)
    assert r["action"].startswith("skipped: score"), r
    assert not (out / f"{r['name']}.dds").exists()


def test_size_filter_and_all_sizes(tmp_path):
    game, fc1 = build_discs(tmp_path)
    out = tmp_path / "mods" / "fc1" / "textures"
    rows = run(game, fc1, out)
    r = row(rows, H_EQ)
    assert r["action"].startswith("skipped: not larger"), r  # 16x16 source, 16x16 original
    rows = run(game, fc1, out, all_sizes=True)
    r = row(rows, H_EQ)
    assert r["action"] == "written", r
    # the as-is DXT path again
    assert (out / f"{r['name']}.dds").read_bytes() == zipfile.ZipFile(fc1 / "Textures.pak").read(
        "Textures/dxt1_eq16.dds"
    )


def test_dry_run_writes_nothing(tmp_path):
    game, fc1 = build_discs(tmp_path)
    out = tmp_path / "mods" / "fc1" / "textures"
    rows = run(game, fc1, out, dry_run=True)
    assert any(r["action"] == "written (dry run)" for r in rows)
    assert not out.exists()
    assert not (out.parent / "fc1-texpack.txt").exists()


def test_game_folder_untouched(tmp_path):
    game, fc1 = build_discs(tmp_path)
    out = tmp_path / "mods" / "fc1" / "textures"
    before = digest_dir(game)
    run(game, fc1, out)
    assert digest_dir(game) == before


def test_real_fc1_dxt_files_parse(tmp_path):
    """The as-is DXT path against real pak files, through the runtime's ParseDds (ed70845 fixed
    the parser to the DDS spec: the mipMapCount the total level count, DDSCAPS_COMPLEX allowed)."""
    paks = Path("/workspace/build/qwen-in/fc1")
    if not paks.is_dir():
        import pytest

        pytest.skip("no FC1 paks at build/qwen-in/fc1")
    d = tmp_path / "dds"
    d.mkdir()
    want = {
        "gk_spotlight_01.dds": ("Textures.pak", "Textures/lights/gk_spotlight_01.dds", 256, 256, 9, 1),
        "wave1.dds": ("Textures.pak", "Textures/wave1.dds", 256, 256, 9, 2),
        "mk19.dds": ("Objects.pak", "Objects/Weapons/mk19/mk19.dds", 512, 512, 10, 2),
        "fire_ball6.DDS": ("Textures.pak", "Textures/fire_ball6.DDS", 256, 256, 9, 3),
    }
    for name, (pak, path, *_rest) in want.items():
        z = zipfile.ZipFile(paks / pak)
        (d / name).write_bytes(z.read(path))
    out = ttc.run(tmp_path, "dds", str(d))
    lines = [ln for ln in out.splitlines() if ln.startswith("ok ")]
    assert len(lines) == len(want), out
    for ln in lines:
        p = ln.split()
        name, w, h, levels, fmt = p[1], int(p[2]), int(p[3]), int(p[4]), int(p[5])
        _pak, _path, ew, eh, el, efmt = want[name]
        assert (w, h, levels, fmt) == (ew, eh, el, efmt), ln
        # the complete chain, to the 1x1 level
        assert [int(x) for x in p[6:]] == [
            ddsmod.level_bytes(ew, eh, lv, {1: "dxt1", 2: "dxt3", 3: "dxt5"}[efmt]) for lv in range(el)
        ], ln


def test_sparse_high_score_written(tmp_path):
    """A sparse sprite matched at ~0.99 (a faithful near-copy) is written: the high score clears
    --sparse-score, so a genuinely matching sparse pair is kept."""
    game, fc1 = build_discs(tmp_path)
    add_game_entry(game, "common", H_SPARSE, pt.make_xbt(32, 32, 16, sparse_dxt1(32, 0.12), 6))
    add_pak_entries(fc1, [("Textures/sparse_hi.dds", fc1_dxt_file(32, 32, "DXT1", sparse_dxt1(32, 0.115)))])
    out = tmp_path / "mods" / "fc1" / "textures"
    rows = run(game, fc1, out, all_sizes=True)
    r = row(rows, H_SPARSE)
    assert r["fc1path"].endswith("sparse_hi.dds"), r
    assert r["action"] == "written", r
    assert (out / f"{r['name']}.dds").exists()


def test_sparse_low_score_skipped(tmp_path):
    """A sparse sprite matched at ~0.96 (a same-size, similar-but-not-identical blob) is skipped:
    the score is below --sparse-score (0.985), because a sparse sprite on black is matched by its
    radial shape, so a near-threshold score is not enough to trust it."""
    game, fc1 = build_discs(tmp_path)
    add_game_entry(game, "common", H_SPARSE, pt.make_xbt(32, 32, 16, sparse_dxt1(32, 0.12), 6))
    add_pak_entries(fc1, [("Textures/sparse_lo.dds", fc1_dxt_file(32, 32, "DXT1", sparse_dxt1(32, 0.16)))])
    out = tmp_path / "mods" / "fc1" / "textures"
    rows = run(game, fc1, out, all_sizes=True)
    r = row(rows, H_SPARSE)
    assert r["fc1path"].endswith("sparse_lo.dds"), r
    assert r["action"] == "skipped: sparse sprite below 0.985", r
    assert not (out / f"{r['name']}.dds").exists()


def test_shared_source_reported(tmp_path):
    """An FC1 file written for more than one distinct guest name is reported (no skip) as a shared
    source, in the manifest and the summary. Here dxt5_a.dds serves both H_H (its RGB ramp) and
    H_A (the alpha version)."""
    game, fc1 = build_discs(tmp_path)
    swap_pak_entry(fc1, "Textures/dxt1_h.dds", "Textures/dxt5_a.dds", fc1_dxt_file(32, 32, "DXT5", dxt5_alpha32()))
    out = tmp_path / "mods" / "fc1" / "textures"
    rows = run(game, fc1, out)
    hh, ha = row(rows, H_H), row(rows, H_A)
    assert hh["fc1path"].endswith("dxt5_a.dds"), hh
    assert ha["fc1path"].endswith("dxt5_a.dds"), ha
    assert hh["action"] == "written (shared source: 2 names)", hh
    assert ha["action"] == "written (shared source: 2 names)", ha
    # both are still written (the report does not skip)
    assert (out / f"{hh['name']}.dds").exists()
    assert (out / f"{ha['name']}.dds").exists()
    # the manifest reports it
    assert "shared source" in (out.parent / "fc1-texpack.txt").read_text()
