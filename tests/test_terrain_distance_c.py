"""gfx-terrain-distance (src/fci_terrain.c): the level's streaming table byte for each terrain sector passes
through fci_terrain_sector_gate (tools/compile.py sub_004768A0, the Evolution profile sub_0033A387), which
sets bit 0 (request the full sector) within the radius: metres rounded up to 64 m sectors, "full" the whole
level, 0 or unset the original table alone (re/notes/TERRAIN-DISTANCE.md).
"""

import os
from pathlib import Path
import re
import subprocess
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import cc_helper  # noqa: E402

REPO = Path(__file__).resolve().parents[1]
CC = cc_helper.find_cc()


@pytest.mark.skipif(not CC, reason="no C compiler (cc, gcc or the bundled clang) on this machine")
def test_gate(tmp_path: Path) -> None:
    exe = tmp_path / "terrain_test.exe"
    build = subprocess.run(
        [CC, *cc_helper.FLAGS, str(REPO / "tests" / "terrain_test.c"), str(REPO / "src" / "fci_terrain.c")]
        + ["-o", str(exe)],
        capture_output=True,
        text=True,
    )
    assert build.returncode == 0, build.stderr
    vectors = [
        # (RECOMP_FCI_TERRAIN_DISTANCE, sector offset col/row, table byte, live change, byte seen)
        (None, "5", "0", "08", None, "08"),  # unset: the table's own byte
        ("0", "1", "1", "00", None, "00"),  # original
        ("full", "15", "-15", "08", None, "09"),  # the whole level
        ("256", "4", "0", "08", None, "09"),  # 256 m: 4 sectors
        ("256", "5", "0", "08", None, "08"),
        ("256", "-4", "-4", "00", None, "01"),
        ("200", "4", "0", "00", None, "01"),  # rounded up to whole sectors
        ("512", "8", "-8", "02", None, "03"),
        ("junk", "1", "0", "00", None, "00"),  # unparsable: original
        ("-5", "0", "1", "00", None, "00"),
        ("0", "3", "0", "00", "RECOMP_FCI_TERRAIN_DISTANCE=full", "01"),  # the menu's live change
        ("full", "3", "0", "00", "RECOMP_FCI_TERRAIN_DISTANCE=0", "00"),
        ("full", "3", "0", "00", "RECOMP_FCI_GRASS_DISTANCE=0", "01"),  # another key: not ours
    ]
    for option, dc, dr, flags, live, expected in vectors:
        env = {k: v for k, v in os.environ.items() if k != "RECOMP_FCI_TERRAIN_DISTANCE"}
        if option is not None:
            env["RECOMP_FCI_TERRAIN_DISTANCE"] = option
        args = [str(exe), dc, dr, flags] + ([live] if live else [])
        run = subprocess.run(args, capture_output=True, text=True, env=env, timeout=30)
        assert run.returncode == 0, run.stderr
        assert run.stdout.strip() == expected, (option, dc, dr, flags, live, run.stdout, run.stderr)
        assert "[FCI] terrain:" in run.stderr  # the log says which distance is in use


def test_template_menu_and_hooks() -> None:
    ini = (REPO / "src" / "fci.ini").read_text(encoding="utf-8")
    block = ini[ini.index("; How far the terrain keeps") : ini.index(";gfx-terrain-distance")]
    assert re.findall(r"(?m)^; (\w+) - ", block) == ["0", "256", "512", "full"]
    menu = (REPO / "src" / "fci_settings_menu.c").read_text(encoding="utf-8")
    assert '{"full|FULL", "0|ORIGINAL", "256|256 M", "512|512 M"}' in menu
    assert "fci_terrain_set(kv)" in menu
    assert "fci_terrain_sector_gate(" in (REPO / "tools" / "compile.py").read_text(encoding="utf-8")
    evo = (REPO / "data" / "evolution" / "default.profile.json").read_text(encoding="utf-8")
    assert '"sub_0033A387"' in evo and "fci_terrain_sector_gate(" in evo
