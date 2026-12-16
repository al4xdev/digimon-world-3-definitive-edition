#!/usr/bin/env python3
"""Replays what a person did in a window run, headless: the `inputs` of a `--record FILE` JSON, from boot.

This is how a human and an agent share a play session: the person plays once with --record, the agent replays it to
the exact screen (and then debugs there through the MCP, see docs/CONTRIBUTING.md "Debugging with an agent").

Record (the card is copied first: the replay needs the very card the run started with, never the live one):

    mkdir -p .dumps/rec
    cp ~/.local/share/dw2003/card1.mcd .dumps/rec/c1.mcd
    cp ~/.local/share/dw2003/card1.def.json .dumps/rec/c1.def.json     # the expansion save, next to the card
    build/port-sdl/dw2003 --disc iso/dw2003.cue --window --memcard1 .dumps/rec/c1.mcd --record .dumps/rec/run.json

(the record is written when the window closes). Replay:

    python3 tools/replay_record.py .dumps/rec/run.json --card .dumps/rec/c1.mcd \\
        --state .dumps/rec/there.state --shot .dumps/rec/there.ppm [--until FRAME] [--env K=V]

--state saves a state of build/port/dw2003 (the MCP's `game_start` binary) at the end, so the MCP's `state_load`
continues from where the person stopped. --until stops at an earlier frame of the record. The settings are the
person's (~/.local/share/dw2003/settings.json, or --settings) with the window off, so the mods match the run.
Needs a built build/port/dw2003 and the extracted disc; no packages beyond the standard library.
"""
import argparse
import json
import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "psxstack/tools/mcp"))
from game import Game  # noqa: E402


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("record")
    ap.add_argument("--card", required=True, help="the card copy the run started with")
    ap.add_argument("--bin", default=str(ROOT / "build/port/dw2003"))
    ap.add_argument("--until", type=int, help="stop at this frame (default: the last input + 60)")
    ap.add_argument("--state", help="save a state here at the end")
    ap.add_argument("--shot", help="save a screenshot (PPM) here at the end")
    ap.add_argument("--env", action="append", default=[], help="K=V for the game")
    ap.add_argument("--settings", default=str(Path.home() / ".local/share/dw2003/settings.json"))
    a = ap.parse_args()

    inputs = json.loads(Path(a.record).read_text()).get("inputs", [])
    if not inputs:
        sys.exit("the record has no inputs (a --script run, or the window closed before the first press)")
    cfg = json.loads(Path(a.settings).read_text())
    cfg["video"] = {"window": False}
    cfg["audio"] = {"mute": True}
    cfg["memcard1"] = str(Path(a.card).resolve())
    cfg["memcard2"] = "none"
    tmp = Path(a.record).with_suffix(".replay-settings.json")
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
        if a.shot:
            g.screenshot(a.shot)
        if a.state:
            g.save_state(str(Path(a.state).resolve()))
            print("state", a.state)
    finally:
        g.stop()


if __name__ == "__main__":
    main()
