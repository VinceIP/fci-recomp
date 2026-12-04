"""Unit test for the game-log mirror (fci_game_log.c): the guest-printf formatter and the
log/path filter, run natively against the shipping source.

Compiles src/fci_game_log.c with the host compiler against the test driver (tests/game_log_test.c)
and runs it: the driver lays out a format string and variadic arguments in a guest buffer and
asserts fci_gamelog_vformat formats them (ints, strings, doubles, hex, percent, char) and
fci_gamelog_is_log keeps log lines (with a space) while rejecting the bare paths and piece names
the same vsprintf wrapper builds.

    pytest tests/test_game_log_c.py
"""

from pathlib import Path

import pytest

import cc_helper

REPO = cc_helper.REPO
CC = cc_helper.find_cc()


@pytest.mark.skipif(not CC, reason="no C compiler (cc, gcc or the bundled clang) on this machine")
def test_game_log_c(tmp_path: Path) -> None:
    exe = tmp_path / "game_log_test.exe"
    includes = [REPO / "tests" / "game_log_mock", REPO / "src"]
    build, run = cc_helper.build_run(
        [REPO / "src" / "fci_game_log.c", REPO / "tests" / "game_log_test.c"],
        exe,
        cc=CC,
        includes=includes,
    )
    assert build.returncode == 0, "the game-log check failed to compile:\n" + build.stderr
    assert run.returncode == 0, "the game-log check failed its vectors:\n" + run.stdout + run.stderr
    assert "14 tests, 0 failed" in run.stdout
