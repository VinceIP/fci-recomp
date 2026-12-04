"""The Predator import parsers reject hostile zip and STFS inputs (tests/predator_hostile_test.c).

Before the 0.4.0 fixes these read past their buffers (a central directory entry longer than the file, the
EOCD scan's first probe, an STFS header shorter than its name fields) or aborted (a deflated entry
claiming 4 GB). Each case must now return FCI_PRED_ERR_FORMAT (2); a bare EOCD is a valid empty zip (0).
"""

from pathlib import Path
import subprocess

import pytest

import cc_helper

REPO = cc_helper.REPO
CC = cc_helper.find_cc()
EXPECTED = {
    "zip_name_overrun": "2",
    "zip_cd_offset": "2",
    "zip_huge_entry": "2",
    "zip_bare_eocd": "0",
    "stfs_short": "2",
}


@pytest.mark.skipif(not CC, reason="no C compiler on this machine")
def test_hostile_inputs(tmp_path: Path) -> None:
    exe = tmp_path / "predator_hostile_test.exe"
    names = ("fci_predator_zip.c", "fci_predator_stfs.c", "fci_predator_inflate.c", "fci_predator_buf.c")
    srcs = [REPO / "src" / n for n in names] + [REPO / "tests" / "predator_hostile_test.c"]
    build, _ = cc_helper.build_run(srcs, exe, cc=CC, includes=[REPO / "src"])
    assert build.returncode == 0, build.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, run.stdout + run.stderr
    got = dict(line.split() for line in run.stdout.splitlines())
    assert got == EXPECTED
