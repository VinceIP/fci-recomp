"""The damage-blur fci.ini key (B95): gfx-damage-blur, with the pre-rename debug-mystery-blur kept
as an alias that the new key beats when both are set.

    pytest tests/test_damage_blur_key.py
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


def test_config_key_handling() -> None:
    """The new key maps to the RECOMP option in the keys table; the pre-rename key is not in the
    table. fci_config_load reads the alias in the ini loop and applies it as gfx-damage-blur only
    when the new key is absent."""
    src = (REPO / "src" / "fci_config.c").read_text(encoding="utf-8")
    assert re.search(r'\{"gfx-damage-blur",\s*"RECOMP_FCI_BLUR_TEXTURE"\}', src), (
        "fci_config.c keys table is missing gfx-damage-blur"
    )
    assert '"debug-mystery-blur", "RECOMP_FCI_BLUR_TEXTURE"' not in src, (
        "the pre-rename key should be handled in the ini loop, not the keys table"
    )
    assert re.search(r'\(!_stricmp\(key,\s*"debug-mystery-blur"\)\)', src), (
        "fci_config_load no longer reads the debug-mystery-blur alias"
    )
    assert re.search(r"blur_alias\[0\] && !blur_set", src), (
        "the alias is no longer applied only when gfx-damage-blur is absent"
    )


def test_ini_template() -> None:
    """the fci.ini template shows the commented entry under the graphics options, not the debug block."""
    ini = (REPO / "src" / "fci.ini").read_text(encoding="utf-8")
    assert ";gfx-damage-blur = 0" in ini, "fci.ini template is missing ;gfx-damage-blur = 0"
    assert ";debug-mystery-blur" not in ini, "fci.ini template still lists the pre-rename key"
    # the graphics placement: after the player shadow entry, before the Debug block
    assert ini.index(";gfx-player-shadow = 1") < ini.index(";gfx-damage-blur = 0") < ini.index("; Debug:")


def test_settings_menu_row() -> None:
    """the settings menu shows the row under GRAPHICS, next to the player shadow row, with the new
    label and help text."""
    src = (REPO / "src" / "fci_settings_menu.c").read_text(encoding="utf-8")
    m = re.search(r'\{\s*"gfx-damage-blur",\s*"(?P<label>[^"]+)",\s*"(?P<help>[^"]+)",\s*(?P<restart>[01]),', src)
    assert m, "no gfx-damage-blur row in fci_settings_menu.c's settings table"
    assert m["label"] == "DAMAGE BLUR", "wrong label: " + m["label"]
    assert m["help"] == "Blur the screen briefly when you take damage, as the Xbox did.", (
        "wrong help text: " + m["help"]
    )
    assert m["restart"] == "1", "the option is read at launch, so the row must restart"
    assert "MYSTERY BLUR" not in src, "the old MYSTERY BLUR row is still in the settings menu"
    # the row sits in the graphics block: right after the player shadow entry
    assert src.index('"gfx-player-shadow"') < src.index('"gfx-damage-blur"') < src.index('"gfx-object-draw-distance"')


@pytest.mark.skipif(not CC, reason="no C compiler (cc, gcc or the bundled clang) on this machine")
def test_c_alias_rule(tmp_path: Path) -> None:
    """Drive the real fci_config_load (compiled shipping src/fci_config.c) with a test fci.ini:
    the alias alone is applied as gfx-damage-blur; when both keys are set, the new key's value
    wins in either file order. The runtime applies the RECOMP_* args in order, so the last
    RECOMP_FCI_BLUR_TEXTURE arg is the effective one."""
    exe = tmp_path / "damage_blur_test.exe"
    sources = [REPO / "tests" / "damage_blur_test.c"]
    # the windows.h mock is only for the Linux sandbox; on Windows the real headers and CRT are used
    includes = [REPO / "tests" / "config_mock", REPO / "src"] if sys.platform != "win32" else [REPO / "src"]
    # -Wno-format-truncation: gcc's -Wall enables it and it fires on fci_config.c's path-building
    # snprintfs, which the build's clang does not warn about
    build = cc_helper.build_run(
        sources, exe, cc=CC, includes=includes, flags=cc_helper.FLAGS + ["-Wno-format-truncation"]
    )[0]
    assert build.returncode == 0, "the damage-blur key check failed to compile:\n" + build.stderr
    vectors = [
        # (name, fci.ini content, the effective RECOMP_FCI_BLUR_TEXTURE value)
        ("alias-only", "debug-mystery-blur = 0\n", "0"),
        ("new-only", "gfx-damage-blur = 0\n", "0"),
        ("both-new-first", "gfx-damage-blur = 1\ndebug-mystery-blur = 0\n", "1"),
        ("both-alias-first", "debug-mystery-blur = 0\ngfx-damage-blur = 1\n", "1"),
    ]
    for name, ini, expected in vectors:
        # fci_config_load looks for fci.ini next to the executable: run the driver from a
        # directory that holds the test fci.ini
        run_dir = tmp_path / name
        run_dir.mkdir()
        runner = run_dir / exe.name
        shutil.copy2(str(exe), str(runner))
        # the ini path is <exe_dir>\fci.ini (a Windows backslash): on Windows a file beside the
        # exe; on Linux a literal-backslash filename in the parent directory
        if sys.platform == "win32":
            (run_dir / "fci.ini").write_text(ini)
        else:
            (tmp_path / (name + "\\fci.ini")).write_text(ini)
        r = subprocess.run([str(runner)], env=dict(os.environ), timeout=10, capture_output=True)
        assert r.returncode == 0, f"{name}: driver failed:\n{r.stdout.decode()}\n{r.stderr.decode()}"
        m = re.search(r"^VALUE (\S+)\s*$", r.stdout.decode(), re.M)
        assert m, f"{name}: driver printed no value:\n{r.stdout.decode()}"
        assert m.group(1) == expected, f"{name}: expected RECOMP_FCI_BLUR_TEXTURE={expected}, got {m.group(1)}"
    print(f"{len(vectors)} checks, 0 failed")
