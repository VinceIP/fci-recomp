"""The C side of the texture mods (re/notes/TEXTURES.md): the DDS parser, the pack scan (the order and
the clash rule), and the dump's 10-second rule. The fixtures are built with tools/dds.py (the same
code the pack tool uses); the drivers are compiled from the runtime sources and their output checked.

Run with: python -m pytest tests/test_texmods_c.py
"""

from pathlib import Path
import struct
import subprocess
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
import dds  # noqa: E402

sys.path.insert(0, str(Path(__file__).resolve().parent))
import cc_helper  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "src" / "xbr"
GXX = cc_helper.find_cxx()

DRIVERS = {
    "dds": "tests/dds_test.cpp",
    "packscan": "tests/packscan_test.cpp",
    "dump": "tests/dump_test.cpp",
}

LIBS = ["fci_texname.cpp", "fci_texmods.cpp", "gpu/texture.cpp"]


def build_driver(tmp_path: Path, name: str) -> Path:
    out = tmp_path / f"{name}_test"
    if out.exists():
        return out
    cmd = [GXX, "-std=c++20", f"-I{SRC}", "-o", str(out)]
    cmd += [str(ROOT / DRIVERS[name])] + [str(SRC / lib) for lib in LIBS]
    if sys.platform == "win32":
        # WIC for the PNG paths; no runtime DLLs on PATH; -l after the sources, as GNU ld resolves in order
        cmd += ["-static", "-lole32", "-lwindowscodecs"]
    subprocess.run(cmd, check=True, capture_output=True)
    return out


def run(tmp_path: Path, name: str, *args: str) -> str:
    drv = build_driver(tmp_path, name)
    p = subprocess.run([str(drv), *args], capture_output=True, text=True, timeout=60)
    assert p.returncode == 0, p.stderr
    return p.stdout


# ---- the DDS parser ------------------------------------------------------------------------------


def pattern(w: int, h: int, levels: int, fmt: str) -> bytes:
    n = dds.chain_bytes(w, h, levels, fmt)
    return bytes((i * 7 + 3) & 0xFF for i in range(n))


@pytest.mark.parametrize(
    "fname,w,h,levels,fmt",
    [
        ("dxt1-4x4-1", 4, 4, 1, "dxt1"),
        ("dxt3-8x8-3", 8, 8, 3, "dxt3"),
        ("dxt5-16x16-4", 16, 16, 4, "dxt5"),
        ("bgra-16x16-2", 16, 16, 2, "bgra8"),
    ],
)
def test_dds_ok(tmp_path, fname, w, h, levels, fmt):
    d = tmp_path / "dds"
    d.mkdir()
    dds.write_dds(d / f"{fname}.dds", w, h, levels, fmt, pattern(w, h, levels, fmt))
    out = run(tmp_path, "dds", str(d))
    lines = [ln for ln in out.splitlines() if ln.startswith("ok ")]
    assert len(lines) == 1, out
    parts = lines[0].split()
    assert parts[1] == f"{fname}.dds"
    assert (int(parts[2]), int(parts[3]), int(parts[4])) == (w, h, levels)
    fmtc = {"bgra8": 0, "dxt1": 1, "dxt3": 2, "dxt5": 3}[fmt]
    assert int(parts[5]) == fmtc
    sizes = [int(x) for x in parts[6:]]
    assert sizes == [dds.level_bytes(w, h, lv, fmt) for lv in range(levels)], (sizes, w, h, levels, fmt)


@pytest.mark.parametrize(
    "fname,w,h,levels,fmt,cut",
    [
        ("trunc", 8, 8, 2, "dxt1", 100),  # the second level missing
        ("short", 8, 8, 1, "bgra8", 60),  # the top level short
    ],
)
def test_dds_truncated(tmp_path, fname, w, h, levels, fmt, cut):
    d = tmp_path / "dds"
    d.mkdir()
    full = dds.header(w, h, levels, fmt) + pattern(w, h, levels, fmt)
    (d / f"{fname}.dds").write_bytes(full[:cut])
    out = run(tmp_path, "dds", str(d))
    assert f"reject {fname}.dds" in out, out


def test_dds_bad_magic(tmp_path):
    d = tmp_path / "dds"
    d.mkdir()
    (d / "bad.dds").write_bytes(b"\0" * 128 + pattern(4, 4, 1, "dxt1"))
    out = run(tmp_path, "dds", str(d))
    assert "reject bad.dds" in out, out


def test_dds_cube_and_volume_and_other(tmp_path):
    d = tmp_path / "dds"
    d.mkdir()
    w = h = 4
    data = pattern(w, h, 1, "dxt1")

    def with_caps(base: bytes, caps: int, caps2: int = 0) -> bytes:
        b = bytearray(base)
        struct.pack_into("<I", b, 108, caps)
        struct.pack_into("<I", b, 112, caps2)
        return bytes(b)

    # a cube: DDSCAPS_COMPLEX | the cubemap faces in caps2
    (d / "cube.dds").write_bytes(with_caps(dds.header(w, h, 1, "dxt1"), dds.SURF | 0x8, 0x200) + data)
    # a volume: DDSCAPS_COMPLEX | DDSCAPS2_VOLUME in caps2
    (d / "volume.dds").write_bytes(with_caps(dds.header(w, h, 1, "dxt1"), dds.SURF | 0x8, 0x200000) + data)
    # an unsupported format: RGB565
    hdr = bytearray(dds.header(w, h, 1, "bgra8"))
    struct.pack_into("<I", hdr, 80, 0x40)  # DDSPF_RGB only
    struct.pack_into("<I", hdr, 88, 16)  # 16 bits
    (d / "rgb565.dds").write_bytes(bytes(hdr) + pattern(w, h, 1, "bgra8")[: w * h * 2])
    out = run(tmp_path, "dds", str(d))
    for f in ("cube.dds", "volume.dds", "rgb565.dds"):
        assert f"reject {f}" in out, (f, out)


def test_dds_standard_mip_header(tmp_path):
    """A DDS as texconv writes it: caps COMPLEX | MIPMAP | TEXTURE, dwMipMapCount the total level count."""
    d = tmp_path / "dds"
    d.mkdir()
    w, h, levels = 16, 8, 5
    hdr = bytearray(dds.header(w, h, levels, "dxt5"))
    assert struct.unpack_from("<I", hdr, 28)[0] == levels  # the writer follows the spec too
    struct.pack_into("<I", hdr, 108, 0x1000 | 0x8 | 0x400000)
    (d / "std.dds").write_bytes(bytes(hdr) + pattern(w, h, levels, "dxt5"))
    out = run(tmp_path, "dds", str(d))
    assert f"ok std.dds {w} {h} {levels}" in out, out


@pytest.mark.skipif(sys.platform != "win32", reason="the PNG paths use WIC")
def test_png_load(tmp_path):
    """LoadPng through WIC: BGRA8 level 0 plus a box-filtered chain (a wrong pixel format GUID failed it)."""
    from PIL import Image

    d = tmp_path / "dds"
    d.mkdir()
    Image.new("RGBA", (8, 4), (200, 100, 50, 255)).save(d / "a.png")
    out = run(tmp_path, "dds", str(d))
    line = next((ln for ln in out.splitlines() if ln.startswith("ok a.png")), None)
    assert line, out
    parts = line.split()
    assert (int(parts[2]), int(parts[3])) == (8, 4)
    assert int(parts[4]) == 4  # 8x4, 4x2, 2x1, 1x1
    assert parts[-5:] == ["px", "50", "100", "200", "255"], line


# ---- the pack scan -------------------------------------------------------------------------------


def test_pack_scan(tmp_path):
    mods = tmp_path / "mods"
    n1 = 0x1111111111111111
    n2 = 0x2222222222222222
    n3 = 0x3333333333333333
    hex1 = f"{n1:016x}"
    hex2 = f"{n2:016x}"
    hex3 = f"{n3:016x}"
    # packA and packB both have n1: packB wins (the later name)
    dds.write_dds(mods / "packA" / "textures" / f"{hex1}.dds", 4, 4, 1, "dxt1", pattern(4, 4, 1, "dxt1"))
    dds.write_dds(mods / "packB" / "textures" / f"{hex1}.dds", 4, 4, 1, "dxt1", pattern(4, 4, 1, "dxt1"))
    (mods / "packB" / "textures" / f"{hex2}.png").write_bytes(b"\x89PNG\r\n\x1a\n")
    # not a pack: no textures folder
    (mods / "notapack").mkdir(parents=True)
    (mods / "notapack" / "readme.txt").write_text("no textures here")
    # packC: a valid file, a bad name (not 16 hex), and a bad extension
    dds.write_dds(mods / "packC" / "textures" / f"{hex3}.dds", 4, 4, 1, "dxt1", pattern(4, 4, 1, "dxt1"))
    (mods / "packC" / "textures" / "zzz.dds").write_bytes(b"junk")
    (mods / "packC" / "textures" / f"{hex3}.txt").write_bytes(b"junk")
    out = run(tmp_path, "packscan", str(mods))
    lines = out.splitlines()
    assert lines[0] == "packs 3", out  # packA, packB, packC (notapack has no textures folder)
    files = {}
    for ln in lines[1:]:
        _, name, pack, path = ln.split()
        files[int(name, 16)] = (pack, path)
    assert files[n1] == ("packB", f"{hex1}.dds"), files  # the later pack wins the clash
    assert files[n2] == ("packB", f"{hex2}.png")
    assert files[n3] == ("packC", f"{hex3}.dds")
    assert len(files) == 3, files


# ---- the dump's 10-second rule -------------------------------------------------------------------


def test_dump_rule(tmp_path):
    d = tmp_path / "dumproot"
    d.mkdir()
    out = run(tmp_path, "dump", str(d))
    lines = dict(ln.split(None, 1) for ln in out.splitlines())
    name = lines["name"]
    assert len(name) == 16 and int(name, 16) > 0, out
    exists, size = lines["file"].split()
    assert exists == "1", out
    # an 8x8 DXT1, one level: the 128-byte header plus the 32-byte top level
    assert int(size) == 128 + 32, out
    f = d / "dump" / f"{name}.dds"
    assert f.exists()
    hdr = f.read_bytes()
    assert hdr[:4] == b"DDS "
    assert struct.unpack_from("<II", hdr, 12) == (8, 8)  # h, w
    # the round trip: the file the dumper wrote parses back to the same texture
    reparsed, rw, rh, rl = lines["reparsed"].split()
    assert reparsed == "1", out
    assert (int(rw), int(rh), int(rl)) == (8, 8, 1), out
    # A. the unchanged texture is written once, and one address is tracked
    assert lines["written_a"] == "1", out
    assert lines["tracked_a"] == "1", out
    # B. the texture that changes every tick is never written (still one), and the map gains one
    #    address, not one entry per name (50 changes -> tracked_b is 2, not 51)
    assert lines["written_b"] == "1", out
    assert lines["tracked_b"] == "2", out
    # C. a texture whose memory is reused without a new upload is not dumped under its old name (the
    #    garbled 512x512 dumps of 0.4.0 test build 3), and its address is dropped (A's and B's stay)
    assert lines["file_c"] == "0", out
    assert lines["tracked_c"] == lines["tracked_b"], out
