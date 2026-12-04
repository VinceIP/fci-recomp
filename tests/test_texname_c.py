"""Unit test for fci_texname v1 (src/xbr/fci_texname.cpp): the frozen texture name.

Compiles the shipping source with the host C++ compiler against the test driver
(tests/texname_test.cpp) and runs it: the driver asserts the frozen vectors and prints the
names of a set of synthetic patterns, which are compared here with tools/texname.py (the
Python twin the pack tool imports) — C and Python must agree on every pattern. The test
fails if the frozen function is changed, so every pack built with it would be renamed.

    pytest tests/test_texname_c.py
"""

from pathlib import Path
import sys

import pytest

import cc_helper

REPO = cc_helper.REPO
CXX = cc_helper.find_cxx()

sys.path.insert(0, str(REPO / "tools"))
import texname  # noqa: E402  (the Python twin under test)


# id: (payload bytes, palette 1024 bytes or None), the driver's patterns
def _pattern(n: int, a: int, b: int) -> bytes:
    return bytes(((i * a + b) & 0xFF) for i in range(n))


def _palette() -> bytes:
    out = bytearray()
    for i in range(256):
        v = (i * 257) & 0xFFFFFF
        out += bytes([v & 0xFF, (v >> 8) & 0xFF, (v >> 16) & 0xFF, 0xFF])
    return bytes(out)


PATTERNS = {
    "empty": (b"", None),
    "tail-3": (_pattern(3, 53, 11), None),
    "tail-8": (_pattern(8, 113, 5), None),
    "tail-15": (_pattern(15, 97, 3), None),
    "block-16": (_pattern(16, 17, 1), None),
    "block-17": (_pattern(17, 31, 7), None),
    "tail-8-big": (_pattern(1608, 19, 13), None),
    "top-64k": (_pattern(65536, 131, 17), None),
    "top-64k-pal": (_pattern(65536, 131, 17), _palette()),
    "vector-64-pal": (bytes(range(64)), _palette()),
}


@pytest.mark.skipif(not CXX, reason="no C++ compiler (g++, clang++ or the bundled clang++) on this machine")
def test_texname_c(tmp_path: Path) -> None:
    exe = tmp_path / "texname_test.exe"
    build, run = cc_helper.build_run(
        [REPO / "src" / "xbr" / "fci_texname.cpp", REPO / "tests" / "texname_test.cpp"],
        exe,
        cc=CXX,
        includes=[REPO / "src" / "xbr"],
        flags=["-std=c++17", "-O2", "-Wall", "-Werror"],
    )
    assert build.returncode == 0, "the texname check failed to compile:\n" + build.stderr
    assert run.returncode == 0, "the texname check failed its vectors:\n" + run.stdout + run.stderr

    lines = run.stdout.splitlines()
    # the driver asserts the frozen vectors itself; a change to any of them renames every pack
    assert "13 checks, 0 failed" in run.stdout, run.stdout

    # C and Python agree on every pattern (the pack tool names files with the Python twin)
    got = {}
    for ln in lines:
        if ln.startswith("name "):
            _, pid, hexname = ln.split()
            got[pid] = hexname
    assert set(got) == set(PATTERNS), f"pattern ids differ: {sorted(set(got) ^ set(PATTERNS))}"
    for pid, (payload, pal) in PATTERNS.items():
        want = texname.texname(payload, pal)
        assert got[pid] == want, f"{pid}: C {got[pid]} != Python {want}"
