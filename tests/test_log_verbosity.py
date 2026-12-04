"""Logging in fci.ini (backlog 112/113): log-verbosity 2 (Verbose) also turns on the game's own log and the
controller log, an explicit developer key still wins, and the shipped template offers only the player set.

    pytest tests/test_log_verbosity.py
"""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

import pytest

import cc_helper

REPO = cc_helper.REPO
CC = cc_helper.find_cc()


def test_template_offers_the_player_set() -> None:
    ini = (REPO / "src" / "fci.ini").read_text(encoding="utf-8")
    keys = set(re.findall(r"^;?([a-z][a-z0-9-]*)\s*=", ini, re.M))
    assert {"log-verbosity", "log-limit", "log-dir"} <= keys
    assert not keys & {"log", "log-input", "game-log"}, "developer keys stay out of the shipped fci.ini"
    block = ini[ini.index("; How much to log.") : ini.index(";log-verbosity")]
    assert re.findall(r"^; (\d) - (\w+)", block, re.M) == [("0", "none"), ("1", "standard"), ("2", "verbose")]


@pytest.mark.skipif(not CC, reason="no C compiler (cc, gcc or the bundled clang) on this machine")
def test_verbose_turns_on_the_developer_logs(tmp_path: Path) -> None:
    exe = tmp_path / "log_verbosity_test.exe"
    includes = [REPO / "tests" / "config_mock", REPO / "src"] if sys.platform != "win32" else [REPO / "src"]
    build = cc_helper.build_run(
        [REPO / "tests" / "damage_blur_test.c"],
        exe,
        cc=CC,
        includes=includes,
        flags=cc_helper.FLAGS + ["-Wno-format-truncation"],
    )[0]
    assert build.returncode == 0, build.stderr
    vectors = [
        # (name, fci.ini, the last RECOMP_FCI_GAME_LOG and RECOMP_INPUT_LOG values)
        ("standard", "log-verbosity = 1\n", ("none", "none")),
        ("verbose", "log-verbosity = 2\n", ("1", "1")),
        ("verbose-input-off", "log-verbosity = 2\nlog-input = 0\n", ("1", "0")),
        ("fixed-log", "log = x.log\n", ("1", "1")),
        ("standard-game-log", "game-log = 1\n", ("1", "none")),
    ]
    for name, ini, expected in vectors:
        run_dir = tmp_path / name
        run_dir.mkdir()
        runner = run_dir / exe.name
        shutil.copy2(str(exe), str(runner))
        if sys.platform == "win32":
            (run_dir / "fci.ini").write_text(ini)
        else:
            (tmp_path / (name + "\\fci.ini")).write_text(ini)
        got = []
        for prefix in ("RECOMP_FCI_GAME_LOG=", "RECOMP_INPUT_LOG="):
            r = subprocess.run(
                [str(runner), prefix], env=dict(os.environ), timeout=10, capture_output=True, cwd=run_dir
            )
            assert r.returncode == 0, f"{name}: {r.stdout.decode()}{r.stderr.decode()}"
            m = re.search(r"^VALUE (\S+)\s*$", r.stdout.decode(), re.M)
            assert m, f"{name}: {r.stdout.decode()}"
            got.append(m.group(1))
        assert tuple(got) == expected, f"{name}: expected {expected}, got {tuple(got)}"
