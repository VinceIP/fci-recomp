"""The Predator disc reader (src/fci_predator_disc.c, src/fci_lzma.c) against Python's LZMA on a real disc copy.

Every packed entry of common.dat is unpacked by the shipping C decoder and compared (CRC-32) with
lzma.LZMADecompressor(FORMAT_ALONE); a truncated and a flipped stream must be rejected; and one path read
through fci_predator_disc_read must match. Needs a disc copy: FCI_PREDATOR_DISC=<folder with common.fat>
(skipped otherwise; nothing from the disc is kept).

    FCI_PREDATOR_DISC=Z:/path/files pytest tests/test_predator_disc_c.py
"""

import lzma
import os
from pathlib import Path
import struct
import zlib

import pytest

import cc_helper

REPO = cc_helper.REPO
CC = cc_helper.find_cc()
DISC = os.environ.get("FCI_PREDATOR_DISC", "")
PATH = r"Shaders\HLSL\Textures\WaveNormal.xbt"


@pytest.mark.skipif(not CC, reason="no C compiler on this machine")
@pytest.mark.skipif(not DISC or not (Path(DISC) / "common.fat").exists(), reason="FCI_PREDATOR_DISC not set")
def test_predator_disc_c(tmp_path: Path) -> None:
    exe = tmp_path / "predator_disc_test.exe"
    srcs = [REPO / "src" / n for n in ("fci_lzma.c", "fci_predator_disc.c")] + [REPO / "tests" / "predator_disc_test.c"]
    build, _ = cc_helper.build_run(srcs, exe, cc=CC, includes=[REPO / "src"])
    assert build.returncode == 0, build.stderr
    import subprocess

    run = subprocess.run([str(exe), DISC, PATH], capture_output=True, text=True, timeout=600)
    assert run.returncode == 0, run.stdout[-2000:] + run.stderr
    lines = run.stdout.splitlines()

    fat = (Path(DISC) / "common.fat").read_bytes()
    dat = (Path(DISC) / "common.dat").read_bytes()
    want, entries = {}, {}
    for i in range(struct.unpack_from("<I", fat, 4)[0]):
        o, s, s2, h = struct.unpack_from("<IIII", fat, 8 + 16 * i)
        entries[h] = (o, s, s2)
        if s == s2 or dat[o] != 0:
            continue
        try:
            out = lzma.LZMADecompressor(format=lzma.FORMAT_ALONE).decompress(dat[o + 1 : o + s])
        except lzma.LZMAError:
            out = None
        want[str(i)] = "FAIL" if out is None or len(out) != s2 else f"{zlib.crc32(out):08x}"
    got = dict(ln.split(" ", 1) for ln in lines if ln[:1].isdigit())
    assert got.keys() == want.keys()
    bad = [k for k in want if got[k] != want[k]]
    assert not bad, f"{len(bad)} of {len(want)} entries differ from Python, first {bad[:5]}"
    assert "truncated rejected" in lines and "flipped rejected" in lines

    o, s, s2 = entries[zlib.crc32(("\\" + PATH.lower()).encode())]
    ref = lzma.LZMADecompressor(format=lzma.FORMAT_ALONE).decompress(dat[o + 1 : o + s])
    assert f"read ok {len(ref)} {zlib.crc32(ref):08x}" in lines
