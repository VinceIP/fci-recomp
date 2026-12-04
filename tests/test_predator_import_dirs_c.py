"""The Predator import's start-up folders on a real Windows path (src/fci_predator_import.c).

A save folder like C:\\Users\\<name>\\AppData\\... made the import stop before scanning: creating the
drive root ("C:") fails with access denied, and the folder helper took that as failure (backlog 103, test
build 1124). The import must create <save>\\UDATA\\55530060 from a backslash path, even with an empty drop
folder.

    pytest tests/test_predator_import_dirs_c.py
"""

import os
from pathlib import Path
import struct
import subprocess
import sys

import pytest

import cc_helper

REPO = cc_helper.REPO
CC = cc_helper.find_cc()


def _build(tmp_path: Path) -> Path:
    exe = tmp_path / "imp.exe"
    srcs = sorted((REPO / "src").glob("fci_predator_*.c")) + [REPO / "src" / "fci_turn_wire.c"]
    srcs = [s for s in srcs if s.name != "fci_predator_disc.c"] + [REPO / "tests" / "predator_import_dirs_test.c"]
    flags = ["-O1", "-std=gnu11", "-w", '-DFCI_TITLE_NAME="Far Cry Instincts Evolution"']
    build, _ = cc_helper.build_run(srcs, exe, cc=CC, flags=flags + ["-lbcrypt"])
    assert build.returncode == 0, build.stderr
    return exe


@pytest.mark.skipif(sys.platform != "win32" or not CC, reason="Windows paths and a C compiler")
def test_import_creates_save_root_from_backslash_path(tmp_path: Path) -> None:
    exe = _build(tmp_path)
    drop, save = tmp_path / "drop", tmp_path / "save"
    drop.mkdir()
    save.mkdir()
    env = dict(os.environ, RECOMP_FCI_PREDATOR_DROP=str(drop))
    run = subprocess.run([str(exe), str(save)], capture_output=True, text=True, timeout=60, env=env)
    assert run.returncode == 0, run.stderr
    assert "\\" in str(save)
    assert (save / "UDATA" / "55530060").is_dir(), run.stderr


def _fat(with_shot: bool) -> bytes:
    sizes = [1000, 32800, 2000] if with_shot else [1000, 2000]
    return b"DAT2" + struct.pack("<I", len(sizes)) + b"".join(struct.pack("<III", 0, s, i) for i, s in enumerate(sizes))


def _map(folder: Path, map_id: str, with_shot: bool, tag: bytes) -> None:
    folder.mkdir(parents=True)
    (folder / f"{map_id}.fat").write_bytes(_fat(with_shot))
    for ext in (".fat.sig", ".dat", ".dat.sig"):
        (folder / f"{map_id}{ext}").write_bytes(tag + ext.encode())


@pytest.mark.skipif(sys.platform != "win32" or not CC, reason="Windows paths and a C compiler")
def test_import_refreshes_stale_editor_copies(tmp_path: Path) -> None:
    """The editor lists only its own SyslinkMaps copies; a pre-screenshot copy of a re-converted import is
    replaced from the save (backlog 117), while editor-saved copies and unfixed saves are left alone."""
    exe = _build(tmp_path)
    save = tmp_path / "save"
    udata = save / "UDATA" / "55530060"
    sl = save / "TDATA" / "55530060" / "$K" / "FarCryEditor" / "SyslinkMaps"
    stale, edited, unfixed = "a" * 31, "b" * 31, "c" * 31
    _map(udata / "AAAAAAAAAAAA" / stale, stale, True, b"NEW")
    _map(sl / stale, stale, False, b"OLD")
    _map(udata / "BBBBBBBBBBBB" / edited, edited, True, b"NEW")
    _map(sl / edited, edited, True, b"EDITED")
    _map(udata / "CCCCCCCCCCCC" / unfixed, unfixed, False, b"NEW")
    _map(sl / unfixed, unfixed, False, b"OLD")
    (udata / "predator-imports.txt").write_bytes(
        b"".join(f"{i}{i} ok@3 {s * 12} X:\\p.zip\n".encode() for i, s in enumerate("ABC"))
    )
    # no drop folder: the refresh still runs
    env = dict(os.environ, RECOMP_FCI_PREDATOR_DROP=str(tmp_path / "missing"))
    run = subprocess.run([str(exe), str(save)], capture_output=True, text=True, timeout=60, env=env)
    assert run.returncode == 0, run.stderr
    assert "refreshed 1 editor map copies, 0 failed" in run.stderr, run.stderr
    assert (sl / stale / f"{stale}.dat").read_bytes() == b"NEW.dat"
    assert (sl / stale / f"{stale}.fat").read_bytes() == _fat(True)
    assert (sl / edited / f"{edited}.dat").read_bytes() == b"EDITED.dat"
    assert (sl / unfixed / f"{unfixed}.dat").read_bytes() == b"OLD.dat"
    assert sorted(p.name for p in sl.iterdir()) == sorted([stale, edited, unfixed]), "staging folder left behind"
