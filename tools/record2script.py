"""Turn an input recording (src/fci_record.c) into a test run for tools/game_driver.py.

  python -B tools/record2script.py <recording> <out stem> [--save <fixture>] [--fixtures <dir>] [--capture]

<recording> is a RECOMP_FCI_RECORD file or a folder input-recording kept (input.rec and save\\). Writes
<out stem>.replay, every input of the recording timed in host milliseconds from the process's start (the
controller reports, the mouse aim, keys, the on-screen keyboard's typing, a quit), which RECOMP_FCI_PLAYBACK
replays from launch at the same times, menus included; and <out stem>.steps, the driver's arguments: the save,
the replay, and a wait for its end.

  python -B tools/game_driver.py <name> @<out stem>.steps [--opt RECOMP_FCI_XBR_FPS=120 ...]

The game relaunches itself (a story level start, the map editor): each process is an instance with its own
part of the recording, timed from that process's start. The record key's last start and stop mark the
replay's window, and the replay logs the frame rate over it. A recording that ends by closing the game
(QUIT GAME, Alt+F4) closes it at the same time; the run then waits for that (wait:quit).

--fixtures <dir> copies a kept folder's save into <dir>/<out stem name> and starts the run from it.
"""

import argparse
from pathlib import Path
import shutil


class Part:
    """one instance's lines"""

    def __init__(self, n):
        self.n, self.lines, self.marks, self.quit, self.end = n, [], [], None, 0.0


def parse(path):
    """the recording's parts, one per instance (lines before any instance line are the first's)"""
    parts = [Part(1)]
    for line in Path(path).read_text().splitlines():
        w = line.split()
        if not w or w[0].startswith("#"):
            continue
        p = parts[-1]
        if w[0] == "instance":
            n = int(w[1])
            if n != 1 or p.lines or p.end:
                parts.append(Part(n))
            continue
        ms = float(w[2] if w[0] == "mark" else w[1])
        p.end = max(p.end, ms)
        if w[0] == "pad":  # pad <ms> <game_s> <pad> <report>
            p.lines.append((ms, f"pad {ms:.1f} {w[3]} {w[4]}"))
        elif w[0] == "aim":  # aim <ms> <game_s> <yaw> <pitch>
            p.lines.append((ms, f"aim {ms:.1f} {w[3]} {w[4]}"))
        elif w[0] in ("key", "vkb", "char"):
            p.lines.append((ms, " ".join(w)))
        elif w[0] == "mark":
            p.marks.append((w[1], ms))
        elif w[0] == "quit":
            p.quit = ms
    if not any(p.lines for p in parts):
        raise SystemExit(f"error: {path}: no input recorded")
    return parts


def window(parts):
    """the last start and stop marks: (part, start ms, stop ms), or None"""
    starts = [(p, ms) for p in parts for kind, ms in p.marks if kind == "start"]
    stops = [(p, ms) for p in parts for kind, ms in p.marks if kind == "stop"]
    if not starts or not stops:
        return None
    (p0, t0), (p1, t1) = starts[-1], stops[-1]
    if p0 is not p1 or t1 < t0:
        print("warning: the start and stop marks are not in one instance; no window")
        return None
    return p0, t0, t1


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("recording")
    ap.add_argument("out")
    ap.add_argument("--save", help="the fixture the recording started from (game_driver --save)")
    ap.add_argument("--fixtures", help="copy a kept recording's save into this fixtures folder and use it")
    ap.add_argument("--capture", action="store_true", help="capture a frame at the end")
    a = ap.parse_args()
    out = Path(a.out).resolve()
    rec = Path(a.recording)
    save = a.save
    if rec.is_dir():
        if a.fixtures and (rec / "save").is_dir():
            dest = Path(a.fixtures) / out.name
            if dest.exists():
                raise SystemExit(f"error: {dest} exists")
            shutil.copytree(rec / "save", dest)
            save = out.name
            print(f"{dest}: the recording's save")
        rec = rec / "input.rec"
    parts = parse(rec)
    win = window(parts)
    quits = parts[-1].quit is not None

    lines = [f"# fci-replay 3 from {rec.name}: host ms from each instance's process start"]
    lines.append(f"instances {parts[-1].n}")
    for p in parts:
        lines.append(f"instance {p.n}")
        if win and win[0] is p:
            lines.append(f"window {win[1]:.1f} {win[2]:.1f}")
        lines += [text for _, text in sorted(p.lines, key=lambda x: x[0])]
        if p.quit is not None:
            lines.append(f"quit {p.quit:.1f}")
        lines.append(f"end {p.end:.1f}")
    replay = out.with_suffix(".replay")
    replay.write_text("\n".join(lines) + "\n")

    total = sum(p.end for p in parts) / 1000
    if quits and a.capture:
        print("warning: the recording ends by closing the game; no capture at its end")
    head = [f"# from {rec.name}: {total:.1f} s from launch"]
    head += [f"--save {save}"] if save else []
    head += [f"--opt RECOMP_FCI_PLAYBACK={replay}"]
    if quits:
        tail = [f"wait:quit:{total:.0f}"]
    else:
        tail = [f"wait:replay:{total:.0f}"] + (["capture"] if a.capture else [])
    out.with_suffix(".steps").write_text("\n".join(head + tail) + "\n")
    n_in = sum(1 for ln in lines if ln.startswith(("pad ", "key ", "vkb ", "char ")))
    n_aim = sum(1 for ln in lines if ln.startswith("aim "))
    print(f"{replay}: {len(parts)} instance(s), {n_in} inputs, {n_aim} aim frames, {total:.1f} s")
    if win:
        print(f"  window: instance {win[0].n}, {(win[2] - win[1]) / 1000:.1f} s")
    if quits:
        print("  ends by closing the game (the run waits for it to close)")


if __name__ == "__main__":
    main()
