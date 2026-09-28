#!/usr/bin/env python3
"""Writes pearl-timing variants of the maps: same kelp, portals and dragons, but
spawners moved and gaps redrawn (kept symmetric, so still fair). Since the ladder
rebalance a map may come in such variants, so the bot must not rely on pearls.

    python3 tools/pearl_variants.py OUT_DIR [--seed S] [--maps m1,m2]
"""
import argparse
import glob
import os
import random

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def mirror(sym, w, h, x, y):
    # Same convention as tools/gen_map_db.py: "y" mirrors x, "x" mirrors y.
    if sym == "y":
        return w - 1 - x, y
    if sym == "x":
        return x, h - 1 - y
    return w - 1 - x, h - 1 - y   # "xy": rotate 180


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--maps", default="")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    rng = random.Random(a.seed)
    want = set(a.maps.split(",")) if a.maps else None
    for path in sorted(glob.glob(os.path.join(ROOT, "maps", "*.map"))):
        name = os.path.splitext(os.path.basename(path))[0]
        if want and name not in want:
            continue
        lines = open(path).read().splitlines()
        w = h = 0
        sym = "xy"
        for l in lines:
            p = l.split()
            if p and p[0] == "MAP":
                w, h = int(p[1]), int(p[2])
            elif p and p[0] == "SYMMETRY":
                sym = p[1]
        # The map's own mix of gaps, dealt out to new places (mirrored pairs
        # share one), so the board keeps its pearl density but every fountain moves.
        gaps = [(int(p[3]), int(p[4])) for p in (l.split() for l in lines) if p and p[0] == "TILE"]
        rng.shuffle(gaps)
        cells = [(x, y) for y in range(h) for x in range(w)]
        rng.shuffle(cells)
        tiles = {}
        k = 0
        for x, y in cells:
            if (x, y) in tiles or k >= len(gaps):
                continue
            tiles[(x, y)] = gaps[k]
            tiles[mirror(sym, w, h, x, y)] = gaps[k]
            k += 1
        out = []
        for l in lines:
            p = l.split()
            if p and p[0] == "TILE":
                continue
            if p and p[0] == "TILE_COUNT":
                out.append(f"TILE_COUNT {len(tiles)}")
                out += [f"TILE {x} {y} {lo} {hi}" for (x, y), (lo, hi) in sorted(tiles.items())]
                continue
            out.append(l)
        open(os.path.join(a.out, os.path.basename(path)), "w").write("\n".join(out) + "\n")
        fast = sum(1 for lo, hi in tiles.values() if lo + hi <= 40)
        print(f"{name}: {len(tiles)} tiles, {fast} fast (gap <= 20 on average)")


if __name__ == "__main__":
    main()
