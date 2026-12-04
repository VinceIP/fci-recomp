"""RecompLauncher support (Q318): the prepare progress mode in tools/events.py, setup's disc slots
(--disc1/--disc2), the "already built" path, tools/play.py, and the recomplauncher.json at the
repository's top (validated against the real schema when it is in build/qwen-in/q318/)"""

import importlib.util
import json
from pathlib import Path
import re
import sys
import types

import pytest

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / "tools"))
import events  # noqa: E402

SCHEMA = REPO / "build" / "qwen-in" / "q318" / "schema.json"


def fci_recomp():
    spec = importlib.util.spec_from_file_location("fci_recomp", REPO / "fci-recomp.py")
    script = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(script)
    return script


def reset_recomp(monkeypatch):
    monkeypatch.setattr(events, "recomp", True)
    monkeypatch.setattr(events, "enabled", True)
    monkeypatch.setattr(events, "_recomp_plan", [])
    monkeypatch.setattr(events, "_recomp_started", set())
    monkeypatch.setattr(events, "_recomp_last", -1.0)
    monkeypatch.setattr(events, "_shown", {})


def test_recomp_progress_lines_from_the_plan_weights(capsys, monkeypatch):
    reset_recomp(monkeypatch)
    events.emit(
        "plan",
        steps=[
            {"key": "disc", "text": "Checking the disc", "weight": 8},
            {"key": "build", "text": "Building", "weight": 2},
        ],
    )
    events.emit("step", key="disc", text="Checking the disc")
    events.progress("disc", 50, 100, "halfway")
    events.emit("step", key="build", text="Building")
    events.progress("build", 1, 2, "one file left")
    events.emit("done", minutes=1)
    out = capsys.readouterr().out.splitlines()
    assert out == [
        "progress 0.00 Checking the disc",
        "progress 0.40 halfway",
        "progress 0.80 Building",
        "progress 0.90 one file left",
        "progress 1 Done",
    ]
    assert not any(line.startswith("@fci ") for line in out)


def test_recomp_never_goes_below_the_last_shown_fraction(capsys, monkeypatch):
    reset_recomp(monkeypatch)
    events.emit(
        "plan",
        steps=[
            {"key": "a", "text": "A", "weight": 98},
            {"key": "b", "text": "B", "weight": 2},
        ],
    )
    events.emit("step", key="a", text="A")
    events.progress("a", 99, 100, "late in a")  # 0.98 * 0.99
    events.emit("step", key="b", text="B")
    events.progress("b", 1, 100, "early in b")  # 0.98 + 0.02 * 0.01: rounds to 0.98, no line
    events.progress("b", 50, 100, "half of b")  # 0.98 + 0.02 * 0.5
    out = capsys.readouterr().out.splitlines()
    assert out == [
        "progress 0.00 A",
        "progress 0.97 late in a",
        "progress 0.98 B",
        "progress 0.99 half of b",
    ]


def test_recomp_already_built(capsys, monkeypatch):
    reset_recomp(monkeypatch)
    events.already_built()
    assert capsys.readouterr().out.splitlines() == ["progress 1 Already built"]


def test_recomp_wrong_input(capsys, monkeypatch):
    reset_recomp(monkeypatch)
    events.wrong_input("disc", "not a supported release")
    assert capsys.readouterr().out.splitlines() == ["wrong-input disc not a supported release"]


def test_no_recomp_lines_without_the_mode(capsys, monkeypatch):
    monkeypatch.setattr(events, "recomp", False)
    monkeypatch.setattr(events, "enabled", True)
    monkeypatch.setattr(events, "_shown", {})
    events.emit("step", key="disc", text="x")
    events.progress("disc", 1, 2, "y")
    events.already_built()
    events.wrong_input("disc", "z")
    out = capsys.readouterr().out
    assert "@fci " in out
    assert not any(line.startswith(("progress ", "wrong-input ")) for line in out.splitlines())


def test_progress_takes_the_numbered_step(capsys, monkeypatch):
    """a two-disc plan numbers its steps; the tools' plain progress key lands on the running one"""
    monkeypatch.setattr(events, "recomp", False)
    monkeypatch.setattr(events, "enabled", True)
    monkeypatch.setattr(events, "_shown", {})
    monkeypatch.setattr(events, "_step", None)
    events.emit("step", key="lift2", text="x")
    events.progress("lift", 1, 2)
    events.emit("step", key="build", text="y")
    events.progress("build", 1, 2)
    keys = [json.loads(line[5:])["key"] for line in capsys.readouterr().out.splitlines() if '"progress"' in line]
    assert keys == ["lift2", "build"]


def test_one_disc_keeps_the_plain_steps(capsys, monkeypatch):
    """BuildGame.cmd's setup <disc> and FCI Launcher see disc, tools, lift, build as before"""
    script = fci_recomp()
    title = fake_title("instincts", "Far Cry Instincts")
    title.install = "FarCryInstincts"
    monkeypatch.setattr(script, "setup_jobs", lambda a: [("src", title)])
    monkeypatch.setattr(script, "check_python", lambda: None)
    plans = []
    monkeypatch.setattr(script, "plan_steps", lambda steps: plans.append(steps) or (_ for _ in ()).throw(SystemExit(0)))
    with pytest.raises(SystemExit):
        script.setup(Args(disc="d", editor=False, install=None, work="w", jobs=None))
    assert [k for k, _, _ in plans[0]] == ["disc", "tools", "lift", "build"]
    assert plans[0][0][1] == script.STEPS["disc"][0]


def fake_title(key, name):
    return types.SimpleNamespace(key=key, name=name, title_id="55530008", folder="F", game_exe="F.exe")


class Args:
    def __init__(self, **kw):
        self.disc = None
        self.disc1 = None
        self.disc2 = None
        self.__dict__.update(kw)


def test_setup_jobs_takes_the_slots_and_the_plain_disc(monkeypatch):
    script = fci_recomp()
    seen = []

    def open_disc(path):
        seen.append(path)
        key = {"d1": "instincts", "d2": "evolution", "plain": "instincts"}[path]
        return path, fake_title(key, key.title())

    monkeypatch.setattr(script, "open_disc", open_disc)
    jobs = script.setup_jobs(Args(disc1="d1", disc2="d2", disc="plain"))
    assert [t.key for _, t in jobs] == ["instincts", "evolution"]  # the duplicate is skipped
    assert seen == ["d1", "d2", "plain"]


def test_setup_jobs_checks_the_title_for_its_slot(capsys, monkeypatch):
    script = fci_recomp()
    monkeypatch.setattr(events, "recomp", True)
    evo = fake_title("evolution", "Far Cry Instincts Evolution")
    monkeypatch.setattr(script, "open_disc", lambda path: (path, evo))
    with pytest.raises(SystemExit):
        script.setup_jobs(Args(disc1="d1"))
    assert (
        "wrong-input disc1 this is Far Cry Instincts Evolution; disc1 is for Far Cry Instincts"
        in capsys.readouterr().out
    )


def test_setup_jobs_with_no_disc(capsys, monkeypatch):
    script = fci_recomp()
    with pytest.raises(SystemExit) as e:
        script.setup_jobs(Args())
    assert "give a disc" in str(e.value)


def current_tree(tmp_path, script, title, work, tc):
    """a title that nothing_to_do calls current: fci.ini, exe and game files in install, current
    lift and build in work"""
    install = tmp_path / title.folder
    (install / "game").mkdir(parents=True)
    (install / "game" / "default.xbe").write_bytes(b"the game")
    (install / "fci.ini").write_text("")
    (install / title.game_exe).write_bytes(b"exe")
    import build
    import lift

    lifted = script.parts_dir(work, title, "lift", "default.xbe")
    built = script.parts_dir(work, title, "build", "default.xbe")
    lifted.mkdir(parents=True)
    (built / "bin").mkdir(parents=True)
    (lifted / "lift.json").write_text(json.dumps({"inputs_sha256": lift.inputs_digest("default.xbe", title)}))
    (built / "bin" / "fci-whole.exe").write_bytes(b"exe")
    (built / "build.json").write_text(json.dumps({"inputs_sha256": build.inputs_digest(lifted, tc)}))
    return install


def test_all_current_needs_every_title(tmp_path, monkeypatch):
    import titles

    script = fci_recomp()
    work = tmp_path / "build"
    work.mkdir()
    tc = {"release": "r", "sha256": "s"}
    fci, evo = titles.TITLES["instincts"], titles.TITLES["evolution"]
    i1, i2 = current_tree(tmp_path, script, fci, work, tc), current_tree(tmp_path, script, evo, work, tc)
    info = [(["game"], fci, i1, None), (["game"], evo, i2, None)]
    assert script.all_current(info, work, tc) is True
    (i2 / "fci.ini").unlink()  # Evolution's options file is gone: its setup would write it
    assert script.all_current(info, work, tc) is False


INI_FILE = REPO / "src" / "fci.ini"


def ini_keys():
    keys = set()
    for line in INI_FILE.read_text(encoding="utf-8").splitlines():
        line = line.lstrip(";").strip()
        if "=" in line:
            keys.add(line.split("=", 1)[0].strip())
    return keys


def load_doc():
    return json.loads((REPO / "recomplauncher.json").read_text(encoding="utf-8"))


def test_recomplauncher_json_validates_against_the_schema():
    if not SCHEMA.is_file():
        pytest.skip("the schema is not in build/qwen-in/q318/")
    jsonschema = pytest.importorskip("jsonschema")

    jsonschema.validate(load_doc(), json.loads(SCHEMA.read_text(encoding="utf-8")))


def test_recomplauncher_json_has_the_fields():
    doc = load_doc()
    assert doc["format"] == 1
    assert doc["name"]
    assert doc["repo"] == "VinceIP/fci-recomp"
    for field in ("inputs", "prepare", "start", "config", "settings", "groups", "exit_codes", "games"):
        assert field in doc, field
    games = {g["id"]: g for g in doc["games"]}
    assert set(games) == {"fci", "evo"}
    for g in doc["games"]:
        assert re.fullmatch(r"[a-z0-9]{1,16}", g["id"])
        assert re.fullmatch(r"[0-9a-f]{8}", g["title_id"].lower())
        for field in ("name", "args", "inputs", "saves"):
            assert field in g, field
    inputs = {i["id"]: i for i in doc["inputs"]}
    assert set(inputs) == {"disc1", "disc2"}
    for i in doc["inputs"]:
        assert i["role"] == "disc"
        assert i["optional"] is True
        assert {f["type"] for f in i["formats"]} == {"file", "folder"}
        assert i["check"] == {"file": "default.xbe", "xdvdfs": "default.xbe"}
        assert "extract" not in i  # setup reads the disc images itself (tools/disc.py)
    p = doc["prepare"]
    assert p["env"].get("RECOMPLAUNCHER") == "1"
    assert p["program"] == ["python/python.exe"]
    assert p["args"] == ["fci-recomp.py", "setup", "--disc1={input:disc1}", "--disc2={input:disc2}"]
    assert p["label"] and p["done"]
    assert doc["start"]["program"] == ["python/pythonw.exe"]
    assert doc["start"]["args"] == ["tools/play.py"]
    assert [c["id"] for c in doc["config"]] == ["fci", "evo"]
    assert [c["format"] for c in doc["config"]] == ["ini", "ini"]
    assert doc["exit_codes"].get("0") == "ok"


def test_recomplauncher_json_matches_the_titles():
    import titles

    doc = load_doc()
    games = {g["id"]: g for g in doc["games"]}
    for gid, key in (("fci", "instincts"), ("evo", "evolution")):
        t, g = titles.TITLES[key], games[gid]
        assert g["name"] == t.name
        assert g["title_id"].lower() == t.title_id
        assert g["args"] == [gid]  # tools/play.py's game id
        assert g["inputs"] == [f"disc{1 if key == 'instincts' else 2}"]
        assert g["saves"]  # the title's save folder (research/docs/options.md)
    assert games["fci"]["saves"] == ["{config}/fci-recomp/profile"]
    assert games["evo"]["saves"] == ["{config}/fci-recomp/evolution/profile"]
    for gid, key in (("fci", "instincts"), ("evo", "evolution")):
        t = titles.TITLES[key]
        assert any(d == f"{t.folder}/{t.game_exe}" for d in doc["prepare"]["done"]), gid
        assert any(c["file"][0]["path"] == f"{t.folder}/fci.ini" for c in doc["config"]), gid


def test_recomplauncher_settings_are_fci_ini_keys():
    doc = load_doc()
    keys = ini_keys()
    assert keys  # the parse found the file's keys
    config_ids = {c["id"] for c in doc["config"]}
    group_ids = {g["id"] for g in doc["groups"]}
    for s in doc["settings"]:
        assert s["id"] in keys, s["id"]
        assert s["in"] in config_ids
        assert s["group"] in group_ids
        assert s["label"] and s["help"]
        assert len(s["choices"]) >= 2
        for c in s["choices"]:
            (key,) = c["set"].keys()
            assert key == s["id"]
            assert key in keys


def test_the_release_zip_carries_recomplauncher_json():
    import package

    # tools/package.py archives the tracked files at the repository's top; the json and tools/play.py
    # are among them
    assert (REPO / "recomplauncher.json").is_file()
    assert (REPO / "tools" / "play.py").is_file()
    for name in ("recomplauncher.json", "tools/play.py"):
        assert name not in package.EXCLUDE


def test_play_py_starts_the_title_from_its_install_folder(tmp_path, monkeypatch):
    spec = importlib.util.spec_from_file_location("fci_play", REPO / "tools" / "play.py")
    play = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(play)
    import titles

    assert play.GAMES == {"fci": "instincts", "evo": "evolution"}
    for gid, key in play.GAMES.items():
        t = titles.TITLES[key]
        assert play.exe_for(gid) == REPO / t.folder / t.game_exe
    assert play.main(["play.py", "nope"]) == 2  # not a game id
    monkeypatch.setattr(play, "exe_for", lambda name: tmp_path / "not-built.exe")
    assert play.main(["play.py", "fci"]) == 2  # the exe is not there yet
