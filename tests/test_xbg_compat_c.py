"""Unit test for the instincts-maps XBG compat hook (fci_xbg_compat.c): the v0->v1 header
migration, the loader's prehook (range recording), and the shape Load prehook (d2 bits 6-13
clearing), run natively against the shipping source.

Compiles src/fci_xbg_compat.c with the host compiler against the test driver
(tests/xbg_compat_test.c) and runs it with the log file in pytest's temp dir (argv[1], as
tests/test_fov_c.py passes its vector name): the driver lays resource headers, stream
pointers, and node data in a guest buffer and asserts fci_xbgcompat_migrate converts a v0
header to v1, the loader prehook records ranges, the shape prehook clears d2 bits 6-13 for
v0 streams (never past the resource, whatever count the file gives) and leaves v1 and out-of-range
streams alone; the one-shot stderr lines are
each emitted exactly once.

    pytest tests/test_xbg_compat_c.py
"""

from pathlib import Path

import pytest

import cc_helper

REPO = cc_helper.REPO
CC = cc_helper.find_cc()


@pytest.mark.skipif(not CC, reason="no C compiler (cc, gcc or the bundled clang) on this machine")
def test_xbg_compat_c(tmp_path: Path) -> None:
    exe = tmp_path / "xbg_compat_test.exe"
    log = tmp_path / "xbg_compat_test.log"
    includes = [REPO / "tests" / "xbg_mock", REPO / "src"]
    build, run = cc_helper.build_run(
        [REPO / "src" / "fci_xbg_compat.c", REPO / "tests" / "xbg_compat_test.c"],
        exe,
        cc=CC,
        includes=includes,
        args=[str(log)],
    )
    assert build.returncode == 0, "the xbg-compat check failed to compile:\n" + build.stderr
    assert run.returncode == 0, "the xbg-compat check failed its vectors:\n" + run.stdout + run.stderr
    assert "14 tests, 0 failed" in run.stdout
