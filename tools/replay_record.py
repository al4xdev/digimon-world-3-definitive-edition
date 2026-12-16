#!/usr/bin/env python3
"""Replays what a person did in a window run, headless: the `inputs` of a `--record` JSON, from boot.

This is how a human and an agent share a play session (docs/CONTRIBUTING.md "Debugging with an agent"):

    scripts/play-session.sh               # the person plays on a throwaway copy of their own setup; close the window
    python3 tools/replay_record.py .dumps/session/latest [--until FRAME] [--env K=V]

play-session.sh keeps `start/` (settings + saves as the run began, no cloud-sync file), `run.json` (the record) and
`frames.log` (the live frame log) in the session folder. The replay copies `start/` to `replay/` (the game writes its
saves, so never on `start/`), runs build/port/dw2003 headless with the person's own settings (window off, so the mods
match), repeats the inputs, then writes `replay/there.state` (the MCP's `state_load` continues from it: the state
belongs to this binary, rebuild and replay again) and `replay/there.ppm`. --until stops at an earlier frame.
Needs the built build/port/dw2003 and the extracted disc; standard library only.
"""
import argparse
import json
import os
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "psxstack/tools/mcp"))
from game import Game  # noqa: E402


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("session", help="a folder made by scripts/play-session.sh")
    ap.add_argument("--bin", default=str(ROOT / "build/port/dw2003"))
    ap.add_argument("--until", type=int, help="stop at this frame (default: the last input + 60)")
    ap.add_argument("--env", action="append", default=[], help="K=V for the game")
    a = ap.parse_args()

    sess = Path(a.session).resolve()
    rep = sess / "replay"
    shutil.rmtree(rep, ignore_errors=True)
    shutil.copytree(sess / "start", rep)
    inputs = json.loads((sess / "run.json").read_text()).get("inputs", [])
    if not inputs:
        sys.exit("the record has no inputs (a --script run, or the window closed before the first press)")
    tmp = rep / "settings.json"
    cfg = json.loads(tmp.read_text())
    cfg["video"] = {"window": False}
    cfg["audio"] = {"mute": True}
    tmp.write_text(json.dumps(cfg))

    env = dict(os.environ, SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="offscreen")
    env.update(e.split("=", 1) for e in a.env)
    cmd = [a.bin, "--disc", str(ROOT / "iso/dw2003.cue"), "--cd-speed", "instant", "--fps", "0",
           "--config", str(tmp), "--script-mods"]
    g = Game.spawn(cmd, cwd=str(ROOT), env=env, hold=True, timeout=60)
    try:
        cur = 1
        for ev in inputs:
            if ev["frame"] > cur:
                cur = g.step(ev["frame"] - cur)
            g.pad(ev["buttons"], frames=0)  # held until the next input
        end = a.until if a.until else inputs[-1]["frame"] + 60
        if end > cur:
            cur = g.step(end - cur)
        st = g.status()
        print("frame", cur, "stage", st.get("stage"), "map", hex(st.get("map", 0)))
        g.screenshot(str(rep / "there.ppm"))
        g.save_state(str(rep / "there.state"))
        print("state", rep / "there.state")
    finally:
        g.stop()


if __name__ == "__main__":
    main()
