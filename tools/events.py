"""Progress for the launcher (launcher/): with fci-recomp.py --events, the steps, their progress, warnings
and errors are also printed as single lines of JSON after "@fci ". Without it nothing is printed here.

  {"event": "plan", "steps": [{"key": "disc", "text": "...", "weight": 10}, ...]}   the steps to come
  {"event": "step", "key": "disc", "text": "..."}                                    one starts
  {"event": "progress", "key": "build", "percent": 40, "part": "game", "text": "..."}
  {"event": "warning" | "error", "text": "..."}
  {"event": "done", "minutes": 12}

PROTOCOL 2 (0.2.4): the release carries Python in python/ and the compiler; there is no "license" event.

RecompLauncher (recomplauncher.json, on when the environment has RECOMPLAUNCHER=1): the same events come
out as its prepare lines instead of "@fci " JSON: "progress <0..1> <text>" from the plan's weights,
"progress 1 Already built" when setup has nothing to do, and "wrong-input <id> <reason>" for a bad disc.
"""

import json
import os
import threading

enabled = False
recomp = os.environ.get("RECOMPLAUNCHER") == "1"
PROTOCOL = 2
_lock = threading.Lock()
_shown = {}
_recomp_plan = []  # (key, weight), from the plan event
_recomp_started = set()  # the keys whose step has started
_recomp_last = -1.0  # the fraction the last "progress" line showed


_step = None  # the key of the step running now


def emit(event, **fields):
    global _step
    if event == "step":
        _step = fields.get("key")
    # a two-disc setup numbers its steps (lift1, lift2); the tools report the plain key
    elif event == "progress" and _step and _step.rstrip("0123456789") == fields.get("key"):
        fields["key"] = _step
    if enabled:
        with _lock:
            if recomp:
                _recomp_event(event, **fields)
                return
            print("@fci " + json.dumps({"event": event, **fields}, ensure_ascii=False), flush=True)


def progress(key, done, total, text=None, part=None):
    """a progress event when the whole percent changed (per key and part)"""
    if not enabled or not total:
        return
    percent = min(100, done * 100 // total)
    if _shown.get((key, part)) != percent:
        _shown[(key, part)] = percent
        extra = {k: v for k, v in (("part", part), ("text", text)) if v}
        emit("progress", key=key, percent=percent, **extra)


def _recomp_fraction(key, share):
    """the plan's fraction: the weights of the started steps, plus key's share of its own weight"""
    total = sum(w for _, w in _recomp_plan)
    if not total:
        return 0.0
    done_w = 0.0
    for k, w in _recomp_plan:
        if k == key:
            done_w += w * share
        elif k in _recomp_started:
            done_w += w
    return done_w / total


def _recomp_event(event, **fields):
    global _recomp_plan, _recomp_started, _recomp_last
    if event == "plan":
        _recomp_plan = [(s["key"], s["weight"]) for s in fields.get("steps", [])]
        _recomp_started = set()
        _recomp_last = -1.0
    elif event == "step":
        _recomp_started.add(fields.get("key"))
        _recomp_line(_recomp_fraction(fields.get("key"), 0.0), fields.get("text", ""))
    elif event == "progress":
        _recomp_line(_recomp_fraction(fields.get("key"), fields.get("percent", 0) / 100.0), fields.get("text", ""))
    elif event == "done":
        _recomp_line(1.0, "Done")


def _recomp_line(f, text):
    """one of RecompLauncher's prepare lines, "progress <0..1> <text>"; a line when the fraction moved"""
    global _recomp_last
    f = min(1.0, max(0.0, f))
    if round(f, 2) <= _recomp_last:
        return
    _recomp_last = round(f, 2)
    shown = "1" if f >= 1.0 else f"{f:.2f}"
    print(f"progress {shown} {text}", flush=True)


def already_built():
    """setup had nothing to do: RecompLauncher's "progress 1 Already built" (that mode only)"""
    if recomp:
        global _recomp_last
        _recomp_last = 1.0
        print("progress 1 Already built", flush=True)


def wrong_input(inp, reason):
    """the input is not what this game needs: "wrong-input <id> <reason>" (that mode only)"""
    if recomp:
        print(f"wrong-input {inp} {reason}", flush=True)
