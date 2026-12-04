"""The in-game settings page (src/fci_settings_menu.c) against the fci.ini template (backlog 115)."""

from pathlib import Path
import re

REPO = Path(__file__).resolve().parent.parent
ROW = re.compile(
    r'\{\s*"(?P<key>[a-z0-9-]+)",\s*"(?P<label>[^"]+)",\s*"[^"]*",\s*'
    r"(?P<restart>[01]),\s*\{(?P<values>[^}]*)\}"
)


def rows() -> dict:
    src = (REPO / "src" / "fci_settings_menu.c").read_text(encoding="utf-8")
    out = {}
    for m in ROW.finditer(src):
        values = [v.split("|")[0] for v in re.findall(r'"([^"]*)"', m["values"])]
        out[m["key"]] = (m["label"], int(m["restart"]), values)
    return out


def test_every_row_is_an_ini_option_with_its_values() -> None:
    ini = (REPO / "src" / "fci.ini").read_text(encoding="utf-8")
    table = rows()
    assert len(table) > 20, "the settings table didn't parse"
    for key, (_label, _restart, values) in table.items():
        m = re.search(r"(?m)^;" + re.escape(key) + r" = ", ini)
        assert m, key + " is in the menu but not in fci.ini"
        # the help block above the option lists its values as "; <value> - ..."
        block = ini[ini.rfind("\n\n", 0, m.start()) : m.start()]
        listed = re.findall(r"(?m)^; ([a-z0-9.:]+) - ", block)
        if listed:
            for v in values:
                assert v in listed, f"{key}: the menu offers {v}, which fci.ini doesn't document"


def test_rows_added_for_115() -> None:
    table = rows()
    assert table["gfx-water"] == ("WATER", 1, ["0", "1", "2", "3"])
    assert table["gfx-water-reflection"] == ("WATER REFLECTION", 1, ["1", "2", "3", "4"])
    # read once at start, so they need a restart
    assert table["audio-reverb"] == ("ROOM REVERB", 1, ["1", "0"])
    assert table["input-recording"] == ("INPUT RECORDING", 1, ["0", "1"])
