#!/usr/bin/env python3
"""Plays bot X against bot Y on every map, from both sides, and tabulates results.

    python3 tools/eval_maps.py my_bot path/to/baseline [-n GAMES_PER_SIDE] [-m map1,map2] [-j JOBS] [--seed S] [--maps-dir DIR]

With --seed, game k on a map uses seed S+k for BOTH sides, so each pair is an exact mirror.
"""
import argparse, glob, os, re, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

p = argparse.ArgumentParser()
p.add_argument("x"); p.add_argument("y")
p.add_argument("-n", type=int, default=2)
p.add_argument("-m", default="")
p.add_argument("-j", type=int, default=max(1, (os.cpu_count() or 2) - 1))
p.add_argument("--seed", type=int, help="seed game k with S+k on both sides (mirror pairs)")
p.add_argument("--maps-dir", help="play these .map files instead of maps/ (e.g. pearl-timing variants)")
a = p.parse_args()

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
maps = sorted(glob.glob(os.path.join(a.maps_dir or os.path.join(root, "maps"), "*.map")))
if a.m:
    want = set(a.m.split(","))
    maps = [m for m in maps if os.path.splitext(os.path.basename(m))[0] in want]

# compile once each, sequentially, so parallel runs don't race on the build
for bot in (a.x, a.y):
    subprocess.run(["unswbc", "run", "--no-replay", maps[0], bot, bot], capture_output=True, timeout=300)

def play(task):
    m, x_is_a, k = task
    bots = [a.x, a.y] if x_is_a else [a.y, a.x]
    seed = ["--seed", str(a.seed + k)] if a.seed is not None else []
    out = subprocess.run(["unswbc", "run", "--no-replay", *seed, m, *bots], capture_output=True, text=True, timeout=600)
    txt = out.stdout + out.stderr
    line = next((l for l in txt.splitlines()[::-1] if re.search(r"wins|draw", l)), "?")
    win = re.search(r"team (A|B) wins", line)
    if not win:
        res = 0
    else:
        res = 1 if (win.group(1) == "A") == x_is_a else -1
    return m, x_is_a, res, line.strip()

tasks = [(m, s, k) for m in maps for s in (True, False) for k in range(a.n)]
results = {}
with ThreadPoolExecutor(a.j) as ex:
    for m, s, res, line in ex.map(play, tasks):
        results.setdefault(m, []).append((s, res, line))

tw = tl = td = 0
for m in maps:
    rs = results[m]
    w = sum(1 for _, r, _ in rs if r > 0); l = sum(1 for _, r, _ in rs if r < 0); d = len(rs) - w - l
    tw += w; tl += l; td += d
    detail = " | ".join(f"{'A' if s else 'B'}:{'W' if r > 0 else 'L' if r < 0 else 'D'} {re.sub(r'team . wins after ', '', ln)[:34]}" for s, r, ln in rs)
    print(f"{os.path.basename(m):22s} W{w} L{l} D{d}   {detail}")
print(f"TOTAL W{tw} L{tl} D{td}")
