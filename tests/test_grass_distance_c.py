"""gfx-grass-distance (src/fci_grass.c): the grass draw's distance is the option when set and the level's
own otherwise. Levels ask for 30 or less (the loader clamps, and an environment copy on load overwrites the
loaded value), so the option replaces the read in the draw (tools/compile.py sub_0047E470, the Evolution
profile sub_00340880). The template offers up to
96.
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
def test_distance(tmp_path: Path) -> None:
    exe = tmp_path / "grass_test.exe"
    build = subprocess.run(
        [CC, *cc_helper.FLAGS, str(REPO / "tests" / "grass_test.c"), str(REPO / "src" / "fci_grass.c"), "-o", str(exe)],
        capture_output=True,
        text=True,
    )
    assert build.returncode == 0, build.stderr
    vectors = [
        # (RECOMP_FCI_GRASS_DISTANCE, the level's value, the distance drawn)
        (None, "30", "30"),  # unset: the level's own
        ("0", "20", "20"),  # 0, the template's "original": the level's own
        ("64", "30", "64"),  # set: the option, above the level's
        ("40", "30", "40"),
        ("96", "64", "96"),
        ("20", "30", "20"),  # set below the level's: still the option
        ("5000", "30", "30"),  # out of range: ignored
        ("junk", "30", "30"),
    ]
    for option, level, expected in vectors:
        env = {k: v for k, v in os.environ.items() if k != "RECOMP_FCI_GRASS_DISTANCE"}
        if option is not None:
            env["RECOMP_FCI_GRASS_DISTANCE"] = option
        run = subprocess.run([str(exe), level], capture_output=True, text=True, env=env, timeout=30)
        assert run.returncode == 0, run.stderr
        assert run.stdout.strip() == expected, (option, level, run.stdout, run.stderr)
        assert "[FCI] grass:" in run.stderr  # the log says which distance is in use
    run = subprocess.run([str(exe), "search"], capture_output=True, text=True, timeout=30)
    assert (run.returncode, run.stdout.strip()) == (0, "same")


def test_template_and_hooks() -> None:
    ini = (REPO / "src" / "fci.ini").read_text(encoding="utf-8")
    block = ini[ini.index("; How far grass is drawn") : ini.index(";gfx-grass-distance")]
    assert re.findall(r"(?m)^; (\d+) - ", block) == ["0", "40", "50", "64", "80", "96"]
    assert "fci_grass_view_distance(MEMF(edi + 0xA80))" in (REPO / "tools" / "compile.py").read_text(encoding="utf-8")
    evo = (REPO / "data" / "evolution" / "default.profile.json").read_text(encoding="utf-8")
    assert "fci_grass_view_distance(MEMF(eax + 0xA80))" in evo
    # the larger sector budget: every access to the slot table goes through fci_grass_slots.c (both titles)
    compile_py = (REPO / "tools" / "compile.py").read_text(encoding="utf-8")
    for name in ("sub_0024BB80", "sub_0024C040", "sub_0024C1A0"):
        assert f'"{name}"' in compile_py
    for name in ("sub_001B5346", "sub_001B5735", "sub_001B57EF", "sub_001B581C"):
        assert f'"{name}"' in evo
    # the loader hook is gone: its value is overwritten on load, so it never reached the draw
    assert "fci_grass_view_cap" not in evo
