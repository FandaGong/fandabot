"""Prints per-map analytics used to design the map-specific strategies."""
import os, sys
from collections import deque
sys.path.insert(0, os.path.dirname(__file__))
from mapparse import load_all

D = {"N": (0, -1), "E": (1, 0), "S": (0, 1), "W": (-1, 0)}
OPP = {"N": "S", "S": "N", "E": "W", "W": "E"}


def portal_edges(m):
    """portal id -> list of (x, y, side) describing the edge from tile (x, y)'s side."""
    out = {}
    for (x, y), (t, pid) in m.north.items():
        if t == 2:
            out.setdefault(pid, []).append((x, y, "N"))
    for (x, y), (t, pid) in m.west.items():
        if t == 2:
            out.setdefault(pid, []).append((x, y, "W"))
    return out


def step(m, pe, x, y, d):
    """Tile reached by moving d from (x, y), or None if kelp."""
    t, pid = m.edge(x, y, d)
    if t == 1:
        return None
    dx, dy = D[d]
    if t == 2:
        # identify this edge as (tile, N/W) form
        if d in "NW":
            me = (x, y, d)
        else:
            me = ((x + dx) % m.w, (y + dy) % m.h, OPP[d])
        other = [e for e in pe[pid] if e != me]
        if len(other) != 1:
            return None
        ox, oy, side = other[0]
        # partner edge lies on side `side` of (ox, oy); emerge on the d-side of it
        if d in "SE":   # crossing N/W edge from the far side moving S/E lands on (ox, oy)
            return (ox, oy)
        return ((ox + dx) % m.w, (oy + dy) % m.h)
    return ((x + dx) % m.w, (y + dy) % m.h)


def bfs(m, pe, sources, portals=True):
    dist = {s: 0 for s in sources}
    q = deque(sources)
    while q:
        x, y = q.popleft()
        for d in "NESW":
            if not portals and m.edge(x, y, d)[0] == 2:
                continue
            n = step(m, pe, x, y, d)
            if n is not None and n not in dist:
                dist[n] = dist[(x, y)] + 1
                q.append(n)
    return dist


def rate(m, x, y):
    lo, hi = m.gap(x, y)
    return 0.0 if hi == 0 else 2.0 / (lo + hi)


if __name__ == "__main__":
    for m in load_all(sys.argv[1] if len(sys.argv) > 1 else "maps"):
        pe = portal_edges(m)
        heads = {0: [b[0] for t, b in m.dragons if t == 0], 1: [b[0] for t, b in m.dragons if t == 1]}
        dA, dB = bfs(m, pe, heads[0]), bfs(m, pe, heads[1])
        dA_np = bfs(m, pe, heads[0], portals=False)
        tot = m.w * m.h
        ra = sum(rate(m, x, y) for (x, y) in dA if dA[(x, y)] < dB.get((x, y), 1e9))
        rb = sum(rate(m, x, y) for (x, y) in dB if dB[(x, y)] < dA.get((x, y), 1e9))
        rall = sum(rate(m, x, y) for x in range(m.w) for y in range(m.h))
        sep = min(dB.get(h, 1e9) for h in heads[0])
        print(f"== {m.file}: {m.w}x{m.h} sym={m.symmetry} dragons/team={len(heads[0])} len={len(m.dragons[0][1])}")
        print(f"   portals={ {k: v for k, v in sorted(pe.items())} }")
        print(f"   reach A: {len(dA)}/{tot} (no portals {len(dA_np)}), head sep={sep}, pearl/round total={rall:.2f} A-side={ra:.2f} B-side={rb:.2f}")
        # rich tiles closest to A
        rich = sorted(((rate(m, x, y), dA.get((x, y), 999), (x, y)) for x in range(m.w) for y in range(m.h) if rate(m, x, y) > 0), key=lambda t: (-t[0], t[1]))
        top = [r for r in rich if r[0] >= rich[0][0] * 0.99][:60]
        print(f"   best rate {rich[0][0]:.3f}: n={len([r for r in rich if r[0] >= rich[0][0]*0.99])}", "nearestA:", sorted(top, key=lambda t: t[1])[:6])
