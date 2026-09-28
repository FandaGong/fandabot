#!/usr/bin/env python3
"""Plays my_bot locally on fixed seeds and prints the same metrics as the server digests,
so a fix can be shown to work (e.g. "wall deaths at (12,14) on Stronghold are gone").

    python3 tools/local_check.py -m stronghold,trophy              # my_bot vs the opponent bot
    python3 tools/local_check.py -m stronghold --compare OLD_DIR   # same seeds, old bot vs new bot
    python3 tools/local_check.py -m devil --sandbox                # judge CPU pricing: catches timeouts

The opponent defaults to $STUDIO_BASELINE (the pre-edit snapshot the studio sets) or my_bot itself.
my_bot plays as team A; each map is played with seeds --seed, --seed+1, ... (-n games).
Replays are kept so tools/death_view.py can inspect them.
"""
import argparse
import glob
import os
import re
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from replay_digest import behaviour_fp, digest  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def replay_name(tag, bot, opp, mp, seed):
    """Unique per run even when bot folders share a name (e.g. two my_bot dirs):
    the NEW/OLD tag leads, e.g. old_my_bot_vs_my_bot_trophy_3.replay."""
    name = lambda b: os.path.basename(os.path.normpath(b))
    return f"{tag.lower()}_{name(bot)}_vs_{name(opp)}_{os.path.splitext(os.path.basename(mp))[0]}_{seed}.replay"


def play(tag, bot, opp, mp, seed, out, sandbox):
    path = os.path.join(out, replay_name(tag, bot, opp, mp, seed))
    cmd = ["unswbc", "run", mp, bot, opp, "-o", path, "--seed", str(seed), "--no-logs", "--no-draw"]
    if sandbox:
        cmd.append("--sandbox")
    r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=1200)
    if not os.path.exists(path):
        return path, "run failed: " + (r.stdout + r.stderr).strip()[-300:]
    text, _ = digest(path, "A", brief=True)
    return path, text


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-m", "--maps", default="", help="comma list of map names from maps/ (default: all)")
    ap.add_argument("--bot", default=os.path.join(ROOT, "my_bot"))
    ap.add_argument("--opp", default=os.environ.get("STUDIO_BASELINE") or os.path.join(ROOT, "my_bot"))
    ap.add_argument("--compare", help="also play this bot (e.g. the old version) on the same seeds")
    ap.add_argument("-n", type=int, default=1, help="games (seeds) per map")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--sandbox", action="store_true")
    ap.add_argument("-j", type=int, default=max(1, (os.cpu_count() or 2) - 1))
    a = ap.parse_args()

    import gen_map_db
    if not gen_map_db.is_current():
        print("WARNING: my_bot/map_db.hpp is out of date with maps/ (run python3 tools/gen_map_db.py);"
              " maps missing from it are never identified and their profiles never apply", file=sys.stderr)
    maps = sorted(glob.glob(os.path.join(ROOT, "maps", "*.map")))
    if a.maps:
        want = {m.strip().lower() for m in a.maps.split(",")}
        maps = [m for m in maps if os.path.splitext(os.path.basename(m))[0].lower() in want]
    if not maps:
        sys.exit("no matching maps in maps/")
    out = os.path.join(ROOT, "studio_runs", "local", time.strftime("%Y%m%d-%H%M%S"))
    os.makedirs(out, exist_ok=True)

    bots = [("NEW", a.bot)] + ([("OLD", a.compare)] if a.compare else [])
    # build each bot once before running in parallel
    for _, b in bots + [("OPP", a.opp)]:
        subprocess.run(["unswbc", "run", "--no-replay", maps[0], b, b], cwd=ROOT, capture_output=True, timeout=600)
    tasks = [(lab, b, m, a.seed + k) for m in maps for k in range(a.n) for lab, b in bots]
    with ThreadPoolExecutor(a.j) as ex:
        results = list(ex.map(lambda t: (t, play(t[0], t[1], a.opp, t[2], t[3], out, a.sandbox)), tasks))
    print(f"opponent: {os.path.relpath(a.opp, ROOT)}   replays: {os.path.relpath(out, ROOT)} (my bot is team A)")
    fps = {(lab, m, seed): behaviour_fp(path) for (lab, _, m, seed), (path, _) in results if os.path.exists(path)}
    for (lab, b, m, seed), (path, text) in results:
        same = ""
        if lab == "OLD" and fps.get(("NEW", m, seed)) and fps.get(("NEW", m, seed)) == fps.get(("OLD", m, seed)):
            same = "  (play IDENTICAL to NEW: the change has no effect here)"
        print(f"\n--- {lab} {os.path.basename(m)} seed {seed}  [{os.path.relpath(path, ROOT)}]{same}")
        print(re.sub(r" \| I am team A", "", text))


if __name__ == "__main__":
    main()
