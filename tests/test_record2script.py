"""tools/record2script.py: host-timed replays from launch, instances, the marked window, a quit, kept folders."""

from pathlib import Path
import subprocess
import sys

TOOL = Path(__file__).resolve().parents[1] / "tools" / "record2script.py"
IDLE = "0014" + "00" * 18
A = "00140000" + "FF" + "00" * 15  # the A button (analog byte 4)


def run(*args):
    return subprocess.run([sys.executable, "-B", str(TOOL), *map(str, args)], capture_output=True, text=True)


RECORDING = f"""# fci-record 3 (test)
instance 1
pad 1000.0 0.0000 0 {A}
pad 1200.0 0.0000 0 {IDLE}
key 1300.0 116 1
key 1350.0 116 0
player 5000.0 10.0000 0000ABCD
state 5000.0 10.0000 1 1 1 0 0000ABCD 00000001 00000001 0 0 0
pad 5100.0 10.5000 0 {A}
pad 5300.0 10.7000 0 {IDLE}
instance 2
pad 800.0 0.0000 0 {A}
pad 900.0 0.0000 0 {IDLE}
vkb 950.0 13
char 940.0 65
mark start 3500.0 3.0000
pad 4000.0 4.0000 0 {A}
aim 4100.0 4.1000 0.5 0.1
mark stop 6000.0 8.0000
state 6000.0 8.0000 1 1 1 0 0000ABCD 00000001 00000001 0 0 0
"""


def test_every_input_is_timed_from_launch(tmp_path):
    rec = tmp_path / "input.rec"
    rec.write_text(RECORDING)
    r = run(rec, tmp_path / "out")
    assert r.returncode == 0, r.stderr
    lines = (tmp_path / "out.replay").read_text().splitlines()
    assert lines[0].startswith("# fci-replay 3")
    assert "instances 2" in lines
    one = lines[lines.index("instance 1") + 1 : lines.index("instance 2")]
    two = lines[lines.index("instance 2") + 1 :]
    # menus and play alike, in host ms from the process's start: no sync, no driver menu steps
    assert one == [
        f"pad 1000.0 0 {A}",
        f"pad 1200.0 0 {IDLE}",
        "key 1300.0 116 1",
        "key 1350.0 116 0",
        f"pad 5100.0 0 {A}",
        f"pad 5300.0 0 {IDLE}",
        "end 5300.0",
    ]
    assert two[0] == "window 3500.0 6000.0"
    assert two[1:5] == [f"pad 800.0 0 {A}", f"pad 900.0 0 {IDLE}", "char 940.0 65", "vkb 950.0 13"]
    assert "aim 4100.0 0.5 0.1" in two
    assert two[-1] == "end 6000.0"
    steps = (tmp_path / "out.steps").read_text().splitlines()
    assert steps[1:] == [f"--opt RECOMP_FCI_PLAYBACK={tmp_path / 'out.replay'}", "wait:replay:11"]


def test_quit_ends_the_replay(tmp_path):
    rec = tmp_path / "input.rec"
    rec.write_text(RECORDING + f"pad 7000.0 7.0000 0 {A}\nquit 7200.0 7.0000\nmark stop 7200.1 7.0000\n")
    r = run(rec, tmp_path / "out", "--capture")
    assert r.returncode == 0, r.stderr
    two = (tmp_path / "out.replay").read_text().splitlines()
    two = two[two.index("instance 2") + 1 :]
    assert two[0] == "window 3500.0 7200.1"
    assert two[-2:] == ["quit 7200.0", "end 7200.1"]
    assert (tmp_path / "out.steps").read_text().splitlines()[-1] == "wait:quit:13"
    assert "no capture" in r.stdout


def test_kept_folder_makes_a_fixture(tmp_path):
    kept = tmp_path / "20261123-180000"
    (kept / "save" / "UDATA").mkdir(parents=True)
    (kept / "save" / "UDATA" / "profile.sav").write_bytes(b"x")
    (kept / "input.rec").write_text(RECORDING)
    fixtures = tmp_path / "fixtures"
    fixtures.mkdir()
    r = run(kept, tmp_path / "bench1", "--fixtures", fixtures)
    assert r.returncode == 0, r.stderr
    assert (fixtures / "bench1" / "UDATA" / "profile.sav").read_bytes() == b"x"
    assert "--save bench1" in (tmp_path / "bench1.steps").read_text().splitlines()


def test_no_input_is_an_error(tmp_path):
    rec = tmp_path / "input.rec"
    rec.write_text("instance 1\nstate 1000.0 0.0000 1 1 1 0 0 0 0 0 0 0\n")
    r = run(rec, tmp_path / "out")
    assert r.returncode != 0
    assert "no input" in r.stderr
