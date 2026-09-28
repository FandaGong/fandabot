#!/usr/bin/env python3
"""Finds pockets (regions behind a single door tile) on each map and measures how
well a replay harvests the pearls in them.

    python3 tools/pockets.py                          # pockets per map
    python3 tools/pockets.py --replays DIR [--team A]  # plus harvest stats from DIR/*.replay

A pocket is a region of at most --max tiles that is cut off from the rest of the
map by removing one tile (the door). It is a tunnel if it is one tile wide (a path
with the door at one end), else a room. Harvest stats: the average number of
pearls lying uneaten in pockets vs in the open, and who ate the pocket pearls.
"""
import argparse
import glob
import os
import sys
from collections import Counter, defaultdict

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from mapanalyse import portal_edges, rate, step  # noqa: E402
from mapparse import GameMap  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def neighbours(m, pe):
    nb = {}
    for x in range(m.w):
        for y in range(m.h):
            out = set()
            for d in "NESW":
                n = step(m, pe, x, y, d)
                if n is not None and n != (x, y):
                    out.add(n)
            nb[(x, y)] = out
    return nb


def find_pockets(m, max_tiles):
    pe = portal_edges(m)
    nb = neighbours(m, pe)
    pockets = {}
    for door, around in nb.items():
        if len(around) < 2:
            continue
        seen = {door}
        for start in around:
            if start in seen:
                continue
            comp, stack, big = {start}, [start], False
            seen.add(start)
            while stack and not big:
                p = stack.pop()
                for q in nb[p]:
                    if q not in seen:
                        seen.add(q)
                        comp.add(q)
                        stack.append(q)
                        if len(comp) > max_tiles:
                            big = True
                            break
            if big:
                continue
            key = frozenset(comp)
            if key in pockets:
                continue
            edges = sum(len(nb[p] & comp) for p in comp) // 2
            degs = [len(nb[p] & comp) for p in comp]
            entry = [p for p in comp if door in nb[p]]
            linear = edges == len(comp) - 1 and max(degs) <= 2 and len(entry) == 1 and (len(comp) == 1 or len(nb[entry[0]] & comp) == 1)
            kind = "tunnel" if linear else ("room" if edges >= len(comp) else "tree")
            pockets[key] = {"door": door, "kind": kind, "n": len(comp),
                            "rate": sum(rate(m, x, y) for x, y in comp), "doors": len(entry)}
    # keep only maximal pockets (drop ones nested inside a bigger pocket)
    keys = sorted(pockets, key=len, reverse=True)
    kept = []
    for k in keys:
        if not any(k < o for o in kept):
            kept.append(k)
    return {k: pockets[k] for k in kept}


def harvest(replays, pockets_by_map, team):
    from replay_digest import TEAMS, load  # noqa: E402
    from death_view import Sim  # noqa: E402
    res = defaultdict(lambda: Counter())
    for path in replays:
        mname = os.path.basename(path).rsplit("-", 1)[0]
        pk = pockets_by_map.get(mname)
        if pk is None:
            continue
        in_pocket = {}
        for key, info in pk.items():
            for t in key:
                in_pocket[t] = info["kind"]
        root = load(path)
        sim = Sim(root)
        pearls = set()
        r = res[mname]
        rnd = -1
        actor = None
        for ev in root.structlist(3):
            k = ev.u16(0)
            body = ev.struct(0)
            if body is None:
                continue
            if k == 0:
                if rnd >= 0:
                    r["rounds"] += 1
                    for p in pearls:
                        r["waiting_" + in_pocket.get(p, "open")] += 1
                rnd = body.i32(0)
            elif k == 4:
                actor = body.i32(0)
            elif k == 3:
                t = body.struct(0)
                pos = (t.i32(0), t.i32(4))
                if body.bit(0):
                    pearls.add(pos)
                    r["spawn_" + in_pocket.get(pos, "open")] += 1
                elif pos in pearls:
                    pearls.discard(pos)
                    who = sim.team.get(actor, "?")  # pearls vanish while their eater acts
                    r[f"eaten_{in_pocket.get(pos, 'open')}_{'us' if who == team else 'them' if who != '?' else '?'}"] += 1
            elif k == 9:
                did = body.i32(0)
                h, tl = body.struct(0), body.struct(1)
                if h is not None and tl is not None:
                    sim.update(did, (h.i32(0), h.i32(4)), (tl.i32(0), tl.i32(4)))
            elif k == 10:
                pid, cid = body.i32(0), body.i32(4)
                sim.body[pid] = [(p.i32(0), p.i32(4)) for p in body.structlist(0)]
                sim.body[cid] = [(p.i32(0), p.i32(4)) for p in body.structlist(1)]
                sim.team[cid] = TEAMS[body.u16(8)] if body.u16(8) < 2 else sim.team.get(pid)
            elif k == 11:
                sim.body.pop(body.i32(0), None)
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--maps", default=os.path.join(ROOT, "maps"))
    ap.add_argument("--max", type=int, default=20, help="largest pocket in tiles")
    ap.add_argument("--replays", help="folder of MAP-SEED.replay files")
    ap.add_argument("--team", default="A")
    a = ap.parse_args()
    by_map = {}
    for f in sorted(glob.glob(os.path.join(a.maps, "*.map"))):
        m = GameMap(f)
        name = os.path.splitext(m.file)[0]
        pk = find_pockets(m, a.max)
        by_map[name] = pk
        total_rate = sum(rate(m, x, y) for x in range(m.w) for y in range(m.h)) or 1
        kinds = Counter(i["kind"] for i in pk.values())
        prate = sum(i["rate"] for i in pk.values())
        print(f"{name:20s} pockets {dict(kinds)}  pearl rate in pockets {prate:.2f}/round = {100 * prate / total_rate:.0f}% of map")
    if not a.replays:
        return
    res = harvest(sorted(glob.glob(os.path.join(a.replays, "*.replay"))), by_map, a.team)
    print()
    for name, r in sorted(res.items()):
        n = max(r["rounds"], 1)
        wait = {k: r.get("waiting_" + k, 0) / n for k in ("open", "tunnel", "room", "tree")}
        sp = {k: r.get("spawn_" + k, 0) for k in ("tunnel", "room", "tree")}
        eat = {k: r.get(f"eaten_{k}_us", 0) for k in ("tunnel", "room", "tree")}
        eat_t = {k: r.get(f"eaten_{k}_them", 0) for k in ("tunnel", "room", "tree")}
        print(f"{name:20s} avg pearls waiting: " + " ".join(f"{k} {v:.1f}" for k, v in wait.items()) +
              f" | pocket spawns {sp} eaten by {a.team} {eat} by other {eat_t}")


if __name__ == "__main__":
    main()
