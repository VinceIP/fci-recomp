"""tools/predator_texpack.py: the offline Predator texture-pack build.

Synthetic discs (a 12-byte .fat title and a 16-byte .fat Predator) exercise:
the frozen name, the DXT as-is path, the P8 normal-map channel remap, the score
and size filters, the cube and dimension-mismatch skips, the stored (non-LZMA)
Predator entry, dry runs, and that the game folder is read only.
"""

import hashlib
import lzma
from pathlib import Path
import struct
import sys

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import dds as ddsmod  # noqa: E402
import predator_texpack as texpack  # noqa: E402
import texname as texname_mod  # noqa: E402


# ---------------------------------------------------------------------------
# builders
# ---------------------------------------------------------------------------
def make_xbt(w, h, fmt, payload, mips=1, psize=None):
    """An XBT: magic, w, h, psize, fmt, mips, zeros, payload."""
    out = bytearray(32)
    out[0:4] = b"\x00\x01\x04\x03"
    struct.pack_into("<II", out, 4, w, h)
    struct.pack_into("<I", out, 12, len(payload) if psize is None else psize)
    struct.pack_into("<I", out, 16, fmt)
    struct.pack_into("<I", out, 20, mips)
    return bytes(out) + payload


def make_fat(rows, stride):
    """A DAT2 index; rows are (offset, size, hash) or (offset, packed, unpacked, hash)."""
    out = b"DAT2" + struct.pack("<I", len(rows))
    for r in rows:
        out += struct.pack("<III" if stride == 12 else "<IIII", *r)
    return out


def dxt1_block(r5, g6, b5):
    """A 4x4 DXT1 block, all texels one colour."""
    v = (r5 << 11) | (g6 << 5) | b5
    return struct.pack("<HH", v, v) + b"\x00" * 4


def dxt5_block(r5, g6, b5, a):
    """A 4x4 DXT5 block: all texels (r5, g6, b5) at alpha a."""
    v = (r5 << 11) | (g6 << 5) | b5
    return bytes([a, a, 0, 0, 0, 0, 0, 0]) + struct.pack("<HH", v, v) + b"\x00" * 4


def dxt_chain(w, h, block_at, levels, bits=8):
    """A complete DXT chain; block_at(i, j) gives the block for the 4x4 at (i, j) of level 0."""
    out = b""
    for lv in range(levels):
        lw, lh = max(w >> lv, 1), max(h >> lv, 1)
        for j in range((lh + 3) // 4):
            for i in range((lw + 3) // 4):
                out += block_at(i << lv, j << lv)
    assert len(out) == ddsmod.chain_bytes(w, h, levels, "dxt1" if bits == 8 else "dxt5")
    return out


def dds_bytes(w, h, fmt, px, levels=1):
    """A Predator-style DDS: ddsmod.header (mipMapCount = the total level count) and the pixels."""
    return ddsmod.header(w, h, levels, fmt) + px


def lzma_entry(data):
    """A Predator .dat entry: 0x00 + LZMA-alone."""
    return b"\x00" + lzma.compress(data, format=lzma.FORMAT_ALONE)


RAMP = [4, 12, 20, 28]  # four 5-bit greys: a gentle left-right ramp


def ramp_block(i, j):
    return dxt1_block(RAMP[i // 2], RAMP[i // 2] * 2, RAMP[i // 2])


def ramp16():
    return dxt_chain(16, 16, lambda i, j: dxt1_block(RAMP[i], RAMP[i] * 2, RAMP[i]), 1)


def ramp16b():
    """The H_STORED original: a shifted ramp, so its fci_texname differs from ramp16's."""
    return dxt_chain(16, 16, lambda i, j: dxt1_block(RAMP[(i + 1) % 4], RAMP[(i + 1) % 4] * 2, RAMP[(i + 1) % 4]), 1)


def grey16():
    return dxt_chain(16, 16, lambda i, j: dxt1_block(15, 31, 15), 1)


def p8_ramp_orig():
    """A 16x16 P8 payload: the index is x (a left-right ramp through the palette), swizzled."""
    idx = np.tile(np.arange(16, dtype=np.uint8), (16, 1))
    sm = texpack._swizzle_map(16, 16)
    payload = np.empty(256, np.uint8)
    payload[sm] = idx.ravel()
    return payload.tobytes()


NM_X = [100, 120, 140, 160]  # X (the Predator's A) per pair of block columns, centred on 128


def dxt5_nm_chain(w, h, levels):
    """A DXT5 normal map in Predator's layout (R = Z, G = Y, B = 255, A = X): Z = R5 28, Y = G6 32
    (centred), B5 = 31, and X = NM_X[(i << l) // 2] rising left to right, so the remapped picture
    is a luminance ramp that scores against p8_ramp_orig."""
    out = b""
    for lv in range(levels):
        lw, lh = max(w >> lv, 1), max(h >> lv, 1)
        for _j in range((lh + 3) // 4):
            for i in range((lw + 3) // 4):
                out += dxt5_block(28, 32, 31, NM_X[min((i << lv) // 2, 3)])
    return out


PALETTE = bytes(c for i in range(256) for c in (i % 256, 128, 200, 255))  # 256 x 4


# the palette entry's 24-byte header, byte for byte from the disc (RIFF "PAL "; the field
# encodings are not plain RIFF, but the colours are a flat 1024 bytes at offset 24, which
# is all the tool consumes)
PALETTE_HDR = bytes.fromhex("524946461004202050414c20646174610404202020032001")


def palette_entry():
    return PALETTE_HDR + PALETTE


# the archive hashes
H_DXT = 0x11111111  # the DXT1 pair (common)
H_P8 = 0x22222222  # the P8 normal-map pair (common)
H_LEVEL = 0x33333333  # the level DXT1 with the constant (low-score) Predator
H_STORED = 0x44444444  # the stored (non-LZMA) Predator entry (level)
H_BGRA = 0x55555555  # a BGRA8 XBT with no Predator entry (farcryed)
H_DXT_NM = 0x99999999  # a DXT1 original whose Predator is a DXT5 normal map (common)


def build_discs(tmp_path, stored_size=32, darken_dxt=False):
    """A title game folder and a Predator folder. Returns (game, predator).

    stored_size is the width/height of the H_STORED Predator texture (32 by default,
    16 to exercise the size filter against the 16x16 original). darken_dxt makes the H_DXT
    Predator a 0.2x-darkened copy of the guest (the NCC is high, the per-channel tone differs).
    """
    game = tmp_path / "game"
    pred = tmp_path / "pred"
    (game / "levels" / "00_Training").mkdir(parents=True)
    pred.mkdir()

    # ---- the title's .dat/.fat (12-byte entries)
    blobs = [
        (0xA915CA77, palette_entry()),
        (H_DXT, make_xbt(16, 16, 16, ramp16())),
        (H_P8, make_xbt(16, 16, 14, p8_ramp_orig())),
        (H_DXT_NM, make_xbt(16, 16, 16, dxt_chain(16, 16, lambda i, j: dxt1_block(RAMP[i], 0, RAMP[i]), 1))),
    ]
    off, rows, dat = 0, [], b""
    for h, b in blobs:
        rows.append((off, len(b), h))
        dat += b
        off += len(b)
    (game / "common.dat").write_bytes(dat)
    (game / "common.fat").write_bytes(make_fat(rows, 12))

    b = make_xbt(16, 16, 12, b"\x10\x20\x30\x40" * 256)
    (game / "farcryed.dat").write_bytes(b)
    (game / "farcryed.fat").write_bytes(make_fat([(0, len(b), H_BGRA)], 12))

    b = b"not a texture"
    (game / "weaponpack.dat").write_bytes(b)
    (game / "weaponpack.fat").write_bytes(make_fat([(0, len(b), 0x66666666)], 12))

    l_blobs = [
        (H_LEVEL, make_xbt(16, 16, 16, grey16())),
        (H_STORED, make_xbt(16, 16, 16, ramp16b())),
        (0x77777777, make_xbt(16, 16, 16, b"\x00" * (6 * texpack.level_size(16, 16, 16)))),  # a cube
        (0x88888888, make_xbt(16, 16, 16, b"\x00" * 128, psize=512)),  # psize disagrees
    ]
    off, rows, dat = 0, [], b""
    for h, b in l_blobs:
        rows.append((off, len(b), h))
        dat += b
        off += len(b)
    (game / "levels" / "00_Training" / "00_training.dat").write_bytes(dat)
    (game / "levels" / "00_Training" / "00_training.fat").write_bytes(make_fat(rows, 12))

    # ---- the Predator .dat/.fat (16-byte entries)
    sl = max(stored_size.bit_length() - 1, 1) + 1  # the stored entry's level count

    def dxt_pred_block(i, j):
        r5 = RAMP[i // 2]
        if darken_dxt:
            r5 = max(0, min(31, round(0.2 * r5)))
        return dxt1_block(r5, 2 * r5, r5)

    p_blobs = {
        H_DXT: lzma_entry(dds_bytes(32, 32, "dxt1", dxt_chain(32, 32, dxt_pred_block, 6), 6)),
        H_P8: lzma_entry(dds_bytes(32, 32, "dxt5", dxt5_nm_chain(32, 32, 6), 6)),
        H_DXT_NM: lzma_entry(dds_bytes(32, 32, "dxt5", dxt5_nm_chain(32, 32, 6), 6)),
        H_LEVEL: lzma_entry(dds_bytes(32, 32, "dxt1", dxt_chain(32, 32, lambda i, j: dxt1_block(15, 31, 15), 6), 6)),
        H_STORED: dds_bytes(
            stored_size,
            stored_size,
            "dxt1",
            dxt_chain(
                stored_size,
                stored_size,
                lambda i, j: dxt1_block(
                    RAMP[(i // (stored_size // 16) + 1) % 4],
                    RAMP[(i // (stored_size // 16) + 1) % 4] * 2,
                    RAMP[(i // (stored_size // 16) + 1) % 4],
                ),
                sl,
            ),
            sl,
        ),
    }  # H_STORED is stored, not LZMA: packed == unpacked
    off, rows, dat = 0, [], b""
    for h in sorted(p_blobs):
        b = p_blobs[h]
        unpacked = len(b) if h == H_STORED else len(lzma.decompress(b[1:], format=lzma.FORMAT_ALONE))
        rows.append((off, len(b), unpacked, h))
        dat += b
        off += len(b)
    (pred / "common.dat").write_bytes(dat)
    (pred / "common.fat").write_bytes(make_fat(rows, 16))
    return game, pred


def run(game, pred, out, **kw):
    return texpack.build(
        game,
        pred,
        out,
        kw.get("levels", ["00_Training"]),
        kw.get("min_score", 0.5),
        kw.get("all_sizes", False),
        kw.get("dry_run", False),
        kw.get("tone_on", False),
    )


def digest_dir(d: Path) -> str:
    h = hashlib.sha256()
    for p in sorted(d.rglob("*")):
        if p.is_file():
            h.update(p.read_bytes())
    return h.hexdigest()


def xbt_of(game, fat_name, h):
    es = texpack.fat_entries(game / fat_name)
    o, s, _ = es[h]
    return (game / fat_name.replace(".fat", ".dat")).read_bytes()[o : o + s]


def name_of(xbt_bytes, palette=None):
    w, h = struct.unpack_from("<II", xbt_bytes, 4)
    fmt = struct.unpack_from("<I", xbt_bytes, 16)[0]
    l0 = texpack.level_size(w, h, fmt)
    return texname_mod.texname(xbt_bytes[32 : 32 + l0], palette)


# a local mirror of the runtime's ParseDds (src/xbr/fci_texmods.cpp:138)
def _parse(f: bytes):
    assert f[:4] == b"DDS " and struct.unpack_from("<I", f, 4)[0] == 124
    h, w = struct.unpack_from("<II", f, 12)
    pff = struct.unpack_from("<I", f, 80)[0]
    dxt = pff & 4
    mips = struct.unpack_from("<I", f, 28)[0]
    fmt = (
        1
        if struct.unpack_from("<I", f, 84)[0] == 0x31545844
        else 2
        if struct.unpack_from("<I", f, 84)[0] == 0x33545844
        else 3
        if dxt
        else 0
    )
    return w, h, mips, fmt, f[128:]


# ---------------------------------------------------------------------------
# the build
# ---------------------------------------------------------------------------
def test_build_writes_named_files(tmp_path):
    game, pred = build_discs(tmp_path)
    out = tmp_path / "mods" / "predator" / "textures"
    rows = run(game, pred, out)
    written = [r for r in rows if r["action"] == "written"]
    assert len(written) == 4  # the DXT pair, the P8 and DXT normal maps, the stored pair
    for r in written:
        assert (out / f"{r['name']}.dds").exists(), r
    # the names are the frozen texname of the originals (P8 chains the palette)
    assert {r["name"] for r in written} == {
        name_of(xbt_of(game, "common.fat", H_DXT)),
        name_of(xbt_of(game, "common.fat", H_P8), PALETTE),
        name_of(xbt_of(game, "common.fat", H_DXT_NM)),
        name_of(xbt_of(game, "levels/00_Training/00_training.fat", H_STORED)),
    }
    # the four originals differ, so do the names (no cross-pair collision)
    assert len({r["name"] for r in written}) == 4
    # the manifest is beside the textures folder
    man = out.parent / "predator-texpack.txt"
    assert man.exists()
    lines = man.read_text().splitlines()
    assert lines[0].split("\t") == ["name", "crc", "orig", "pred", "score", "action"]
    assert len(lines) == 1 + len(rows)


def test_dxt_written_as_is(tmp_path):
    game, pred = build_discs(tmp_path)
    out = tmp_path / "mods" / "predator" / "textures"
    rows = run(game, pred, out)
    r = [r for r in rows if r["crc"] == f"{H_DXT:08x}"][0]
    f = (out / f"{r['name']}.dds").read_bytes()
    w, h, mips, fmt, px = _parse(f)
    assert (w, h, mips, fmt) == (32, 32, 6, 1)
    # the pixel chain is the Predator's, byte for byte
    es = texpack.fat_entries(pred / "common.fat")
    o, s, s2 = es[H_DXT]
    d = lzma.decompress((pred / "common.dat").read_bytes()[o : o + s][1:], format=lzma.FORMAT_ALONE)
    assert px == d[128:]


def test_normal_map_channel_remap(tmp_path):
    game, pred = build_discs(tmp_path)
    out = tmp_path / "mods" / "predator" / "textures"
    rows = run(game, pred, out)
    r = [r for r in rows if r["crc"] == f"{H_P8:08x}"][0]
    f = (out / f"{r['name']}.dds").read_bytes()
    w, h, mips, fmt, px = _parse(f)
    assert fmt == 0  # A8R8G8B8
    assert mips == 6
    assert len(px) == sum(max(w >> lv, 1) * max(h >> lv, 1) * 4 for lv in range(mips))
    # level 0: the Predator's (R = Z, G = Y, B = 255, A = X) mapped back to (X, Y, Z, 255):
    # output columns 4i..4i+3 are (NM_X[i // 2], expand6(32), expand5(28), 255).
    img = np.frombuffer(px[: w * h * 4], np.uint8).reshape(h, w, 4)[..., [2, 1, 0, 3]]
    assert (img[..., 3] == 255).all()
    assert (img[..., 1] == ((32 << 2) | (32 >> 4))).all()  # Y = G (exact)
    assert (img[..., 2] == ((28 << 3) | (28 >> 2))).all()  # Z = the Predator's R
    for i in range(w // 4):
        col = img[:, 4 * i : 4 * i + 4]
        assert (col[..., 0] == NM_X[i // 2]).all(), (i, np.unique(col[..., 0]))  # X = the Predator's A


def test_dxt_original_with_predator_normal_map_is_remapped(tmp_path):
    """A DXT original paired with a Predator normal map is remapped too (the layout is the
    Predator's, not the original's format): the H_DXT_NM pair is written as A8R8G8B8."""
    game, pred = build_discs(tmp_path)
    out = tmp_path / "mods" / "predator" / "textures"
    rows = run(game, pred, out)
    r = [r for r in rows if r["crc"] == f"{H_DXT_NM:08x}"][0]
    assert r["action"] == "written", r
    _w, _h, _mips, fmt, _px = _parse((out / f"{r['name']}.dds").read_bytes())
    assert fmt == 0  # A8R8G8B8, not the Predator's DXT5 as is


def test_low_score_skipped(tmp_path):
    game, pred = build_discs(tmp_path)
    out = tmp_path / "mods" / "predator" / "textures"
    rows = run(game, pred, out)
    r = [r for r in rows if r["crc"] == f"{H_LEVEL:08x}"][0]
    assert r["action"].startswith("skipped: score")
    assert not (out / f"{r['name']}.dds").exists()


def test_size_filter_and_all_sizes(tmp_path):
    game, pred = build_discs(tmp_path, stored_size=16)  # 16x16 Predator, 16x16 original
    out = tmp_path / "mods" / "predator" / "textures"
    rows = run(game, pred, out)
    r = [r for r in rows if r["crc"] == f"{H_STORED:08x}"][0]
    assert r["action"].startswith("skipped: not larger")
    assert not (out / f"{r['name']}.dds").exists()
    rows = run(game, pred, out, all_sizes=True)
    r = [r for r in rows if r["crc"] == f"{H_STORED:08x}"][0]
    assert r["action"] == "written"
    assert (out / f"{r['name']}.dds").exists()


def test_dry_run_writes_nothing(tmp_path):
    game, pred = build_discs(tmp_path)
    out = tmp_path / "mods" / "predator" / "textures"
    rows = run(game, pred, out, dry_run=True)
    assert any(r["action"].startswith("written") for r in rows)
    assert not out.exists()
    assert not (out.parent / "predator-texpack.txt").exists()


def test_dry_run_reports_tone_failures(tmp_path, capsys):
    """With the gate off (the default), a --dry-run counts the writes that would fail it. With a
    0.2x-darkened H_DXT there are three: the darkened copy, plus the two normal-map pairs -- the
    (Z,Y,X)->(X,Y,Z) remap rearranges the channels, so their per-channel means differ too. This is
    why the gate defaults off for Predator: the impact is shown before deciding."""
    game, pred = build_discs(tmp_path, darken_dxt=True)
    out = tmp_path / "mods" / "predator" / "textures"
    run(game, pred, out, dry_run=True)
    captured = capsys.readouterr().out
    assert "3 writes would fail the tone gate" in captured, captured


def test_tone_on_skips_darkened(tmp_path):
    """--tone on enforces the gate: the 0.2x-darkened H_DXT copy is skipped with its means."""
    game, pred = build_discs(tmp_path, darken_dxt=True)
    out = tmp_path / "mods" / "predator" / "textures"
    rows = run(game, pred, out, tone_on=True)
    r = [x for x in rows if x["action"].startswith("skipped: tone differs")]
    assert r, rows
    assert not (out / f"{r[0]['name']}.dds").exists()


def test_game_folder_untouched(tmp_path):
    game, pred = build_discs(tmp_path)
    out = tmp_path / "mods" / "predator" / "textures"
    before = digest_dir(game)
    run(game, pred, out)
    assert digest_dir(game) == before


def test_cube_and_dimension_mismatch_skipped(tmp_path):
    game, pred = build_discs(tmp_path)
    out = tmp_path / "mods" / "predator" / "textures"
    rows = run(game, pred, out)
    assert any(r["action"].startswith("skipped: cube") for r in rows)
    # the psize-mismatched XBT is rejected before it is named
    assert all(r["crc"] != "88888888" for r in rows)


def test_missing_predator_entry_skipped(tmp_path):
    game, pred = build_discs(tmp_path)
    out = tmp_path / "mods" / "predator" / "textures"
    rows = run(game, pred, out)
    r = [r for r in rows if r["crc"] == f"{H_BGRA:08x}"][0]
    assert r["action"].startswith("skipped: no Predator entry")
