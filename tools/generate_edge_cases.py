#!/usr/bin/env python3
"""Synthetic stress-test maps: worldgen maps pushed to the extremes.

    python3 tools/generate_edge_cases.py                     # 1000 maps into training_maps/
    python3 tools/generate_edge_cases.py -n 200 --out DIR --seed 7 -j 8

Every map starts as a worldgen.py world (same symmetry, spawns and economy
machinery as pg_*.map) and is then pushed along four independent axes:

  shape   ribbons (10x64 / 64x10), tiny and huge squares (10x10 / 64x64),
          the official shapes and random sizes in between
  kelp    zero (every edge open, wrapping torus), natural, mid (10-30% of
          edges) or dense (30-45%: one-wide mazes)
  portals zero, natural or a dense web (at least 8 pairs, one per ~72 tiles)
  pearls  natural, starvation (few spawners, 120-350 round gaps) or feast
          (most tiles respawn every 3-20 rounds)

All edits go through worldgen's symmetric setters and every map is checked:
exactly symmetric, every open tile reachable from every head, no kelp or
portal inside a dragon's body or on its head's edges. The official maps in
maps/ are copied in as official_<name>.map, and they count towards -n.
manifest.csv records each map's axes and measured kelp/portal/pearl levels.
Play them with tools/eval_maps.py --maps-dir training_maps (a sample is plenty).
"""
import argparse
import csv
import os
import random
import shutil
import sys
from collections import deque
from concurrent.futures import ProcessPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)
import worldgen  # noqa: E402

DIRS = worldgen.DIRS

SHAPE_MODES = [('ribbon_wide', 0.13), ('ribbon_tall', 0.13), ('tiny', 0.13), ('huge', 0.08),
               ('official', 0.38), ('random', 0.15)]
KELP_MODES = [('zero', 0.2), ('natural', 0.35), ('mid', 0.15), ('dense', 0.3)]
PORTAL_MODES = [('zero', 0.25), ('natural', 0.4), ('dense', 0.35)]
PEARL_MODES = [('natural', 0.4), ('starve', 0.3), ('feast', 0.3)]


def pick(rng, table):
    return rng.choices([k for k, _ in table], [w for _, w in table])[0]


def shape_for(mode, rng):
    if mode == 'ribbon_wide':
        return (64, 10) if rng.random() < 0.6 else (rng.randint(48, 64), rng.randint(10, 13))
    if mode == 'ribbon_tall':
        return (10, 64) if rng.random() < 0.6 else (rng.randint(10, 13), rng.randint(48, 64))
    if mode == 'tiny':
        return (10, 10) if rng.random() < 0.6 else (rng.randint(10, 14),) * 2
    if mode == 'huge':
        return (64, 64) if rng.random() < 0.6 else (rng.randint(54, 64),) * 2
    if mode == 'official':
        w, h = rng.choice(worldgen.SHAPES)
        return (h, w) if rng.random() < 0.3 else (w, h)
    return rng.randint(10, 64), rng.randint(10, 64)


# ------------------------------------------------------------------ canvas edits

def all_edges(cv):
    return [(o, x, y) for o in 'hv' for y in range(cv.h) for x in range(cv.w)]


def protected_edges(wd):
    """Edges inside any dragon's body (both teams) and round every head."""
    cv = wd.cv
    out = set()
    bodies = []
    for d in wd.dragons:
        bodies += [d, [cv.m(t) for t in d]]
    for body in bodies:
        for a, b in zip(body, body[1:]):
            for d in DIRS:
                if cv.nb(a, d) == b:
                    out.add(cv.edge(a, d))
        for d in DIRS:
            out.add(cv.edge(body[0], d))
    return out | {cv.me(e) for e in out}


def connected(cv, a, b):
    if a == b:
        return True
    seen = {a}
    dq = deque([a])
    while dq:
        t = dq.popleft()
        for d in DIRS:
            n = cv.step(t, d)
            if n is None or n in seen:
                continue
            if n == b:
                return True
            seen.add(n)
            dq.append(n)
    return False


def live_tiles(cv):
    return [t for t in cv.tiles if t not in cv.solid]


def fully_connected(wd):
    cv = wd.cv
    reach = cv.bfs([wd.dragons[0][0]])
    return all(t in reach for t in live_tiles(cv))


def kelp_count(cv):
    return sum(1 for k in cv.kind.values() if k == 1)


def clear_kelp(wd):
    """Zero kelp: an open wrapping torus with no rock."""
    cv = wd.cv
    for e in [e for e, k in cv.kind.items() if k == 1]:
        del cv.kind[e]
    cv.solid.clear()
    cv.closed = False


def thin_kelp(wd, target, rng):
    """Remove kelp (never next to rock, never the closed border) down to target."""
    cv = wd.cv
    total = 2 * cv.w * cv.h
    cands = [e for e, k in cv.kind.items() if k == 1 and not cv.is_border(e)
             and not any(s in cv.solid for s in cv.sides(e)) and e <= cv.me(e)]
    rng.shuffle(cands)
    for e in cands:
        if kelp_count(cv) <= target * total:
            break
        cv.put(e, 0)


def thicken_kelp(wd, target, rng, keep):
    """Add symmetric kelp edges while every removed link's ends stay connected
    (which keeps the whole map connected) until target of all edges is kelp."""
    cv = wd.cv
    total = 2 * cv.w * cv.h
    cands = [e for e in all_edges(cv) if cv.kind.get(e, 0) == 0 and e not in keep
             and not cv.is_border(e) and e <= cv.me(e)
             and not any(s in cv.solid for s in cv.sides(e))]
    rng.shuffle(cands)
    kc = kelp_count(cv)
    for e in cands:
        if kc >= target * total:
            break
        if cv.kind.get(e, 0) != 0:
            continue
        pair = {e, cv.me(e)}
        cv.put(e, 1)
        if all(connected(cv, *cv.sides(x)) for x in pair):
            kc += len(pair)
        else:
            for x in pair:
                cv.kind.pop(x, None)


def clear_portals(wd):
    cv = wd.cv
    for e in [e for e, k in cv.kind.items() if k == 2]:
        del cv.kind[e]
    cv.pid.clear()
    cv.partner.clear()
    cv.npid = 0


def add_portals(wd, pairs, rng, keep):
    cv = wd.cv
    cands = [e for e in all_edges(cv) if cv.kind.get(e, 0) == 0 and e not in keep
             and not cv.is_border(e) and not any(s in cv.solid for s in cv.sides(e))]
    tries = 0
    while cv.npid < pairs and tries < 40 * pairs:
        tries += 1
        e1, e2 = rng.sample(cands, 2)
        if e1[0] != e2[0] or cv.kind.get(e1, 0) or cv.kind.get(e2, 0):
            continue
        before = cv.npid
        if not cv.link(e1, e2):
            continue
        if not fully_connected(wd):
            new = [e for e, p in cv.pid.items() if p >= before]
            for e in new:
                del cv.kind[e], cv.pid[e], cv.partner[e]
            cv.npid = before


def renumber_portals(cv):
    ids = {}
    for e in sorted(cv.pid):
        cv.pid[e] = ids.setdefault(cv.pid[e], len(ids))
    cv.npid = len(ids)


def reconnect(wd, keep):
    """Open kelp between the reachable region and any cut-off open tile (portal
    removal can seal worldgen's shrines). Symmetric; skips the closed border."""
    cv = wd.cv
    for _ in range(cv.w * cv.h):
        reach = cv.bfs([wd.dragons[0][0]])
        lost = [t for t in live_tiles(cv) if t not in reach]
        if not lost:
            return True
        opened = False
        for t in lost:
            for d in DIRS:
                e = cv.edge(t, d)
                n = cv.nb(t, d)
                if cv.kind.get(e, 0) == 1 and n in reach and n not in cv.solid and not cv.is_border(e):
                    cv.put(e, 0)
                    opened = True
                    break
            if opened:
                break
        if not opened:
            return False
    return False


def reshape_pearls(wd, mode, rng):
    cv = wd.cv
    canon = [t for t in cv.tiles if cv.is_canon(t) and t not in cv.solid]

    def setg(t, g):
        wd.gap[t] = g
        wd.gap[cv.m(t)] = g

    if mode == 'starve':
        spawners = [t for t in canon if wd.gap[t][1] > 0]
        keep = set(rng.sample(spawners, max(1, len(spawners) * 2 // 5))) if spawners else set()
        if not keep:
            keep = set(rng.sample(canon, max(1, len(canon) // 20)))
        for t in canon:
            if t in keep:
                lo = rng.randint(120, 220)
                setg(t, (lo, lo + rng.randint(40, 130)))
            else:
                setg(t, (0, 0))
    elif mode == 'feast':
        frac = rng.uniform(0.5, 0.85)
        for t in canon:
            if rng.random() < frac:
                lo = rng.randint(3, 8)
                setg(t, (lo, lo + rng.randint(2, 12)))


# ------------------------------------------------------------------ one map

def build(job):
    i, seed, out = job
    rng = random.Random(seed * 7919 + 17)
    axes = dict(shape=pick(rng, SHAPE_MODES), kelp=pick(rng, KELP_MODES),
                portals=pick(rng, PORTAL_MODES), pearls=pick(rng, PEARL_MODES))
    for attempt in range(8):
        w, h = shape_for(axes['shape'], rng)
        kw = dict(w=w, h=h)
        if axes['kelp'] == 'zero':
            kw['closed'] = False
        if w * h <= 196:
            kw['landmark'] = 'none'
        try:
            wd = worldgen.generate(seed * 101 + attempt, 2, **kw)
        except Exception:
            continue
        cv = wd.cv
        keep = protected_edges(wd)
        total = 2 * cv.w * cv.h
        if axes['kelp'] == 'zero':
            clear_kelp(wd)
        elif axes['kelp'] == 'mid':
            target = rng.uniform(0.10, 0.30)
            if kelp_count(cv) > target * total:
                thin_kelp(wd, target, rng)
            else:
                thicken_kelp(wd, target, rng, keep)
        elif axes['kelp'] == 'dense':
            thicken_kelp(wd, rng.uniform(0.30, 0.45), rng, keep)
        if axes['portals'] == 'zero':
            clear_portals(wd)
        elif axes['portals'] == 'dense':
            add_portals(wd, max(8, (cv.w * cv.h) // 72), rng, keep)
        if not reconnect(wd, keep) or not fully_connected(wd):
            continue
        renumber_portals(cv)
        reshape_pearls(wd, axes['pearls'], rng)
        try:
            wd.check()
        except AssertionError:
            continue
        wd.name = 'Edge %d %s' % (i, wd.name)
        path = os.path.join(out, 'edge_%04d.map' % i)
        with open(path, 'w') as f:
            f.write(wd.text())
        spawners = [g for g in wd.gap.values() if g[1] > 0]
        row = dict(file=os.path.basename(path), w=cv.w, h=cv.h, **axes,
                   kelp_frac=round(kelp_count(cv) / total, 4), portal_pairs=cv.npid,
                   spawners=len(spawners),
                   mean_gap=round(sum((a + b) / 2 for a, b in spawners) / len(spawners), 1) if spawners else 0,
                   dragons_per_side=len(wd.dragons), seed=seed)
        return row
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('-n', type=int, default=1000, help='total maps, official copies included')
    ap.add_argument('--out', default=os.path.join(ROOT, 'training_maps'))
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('-j', type=int, default=max(1, (os.cpu_count() or 2) - 1))
    a = ap.parse_args()

    os.makedirs(a.out, exist_ok=True)
    for f in os.listdir(a.out):
        if f.endswith('.map'):
            os.remove(os.path.join(a.out, f))
    rows = []
    for f in sorted(os.listdir(os.path.join(ROOT, 'maps'))):
        if f.endswith('.map'):
            shutil.copy(os.path.join(ROOT, 'maps', f), os.path.join(a.out, 'official_' + f))
            rows.append(dict(file='official_' + f, shape='official_map'))
    want = a.n - len(rows)
    made, k = 0, 0
    with ProcessPoolExecutor(a.j) as ex:
        while made < want:
            jobs = [(made + t, a.seed + k + t, a.out) for t in range(want - made)]
            k += len(jobs)
            for r in ex.map(build, jobs):
                if r is not None:
                    rows.append(r)
                    made += 1
                    if made % 50 == 0:
                        print(f'  {made}/{want} synthetic maps', flush=True)
            # failed jobs leave index gaps; renumber so files run 0..want-1
            got = sorted(r['file'] for r in rows if r['file'].startswith('edge_'))
            for n, f in enumerate(got):
                g = 'edge_%04d.map' % n
                if f != g:
                    os.rename(os.path.join(a.out, f), os.path.join(a.out, g))
                    next(r for r in rows if r['file'] == f)['file'] = g
    fields = ['file', 'w', 'h', 'shape', 'kelp', 'portals', 'pearls', 'kelp_frac', 'portal_pairs',
              'spawners', 'mean_gap', 'dragons_per_side', 'seed']
    with open(os.path.join(a.out, 'manifest.csv'), 'w', newline='') as f:
        wr = csv.DictWriter(f, fieldnames=fields)
        wr.writeheader()
        wr.writerows(rows)
    syn = [r for r in rows if r['file'].startswith('edge_')]
    print(f'wrote {len(rows)} maps to {os.path.relpath(a.out, ROOT)}/ ({len(rows) - len(syn)} official, {len(syn)} synthetic)')
    for axis in ('shape', 'kelp', 'portals', 'pearls'):
        c = {}
        for r in syn:
            c[r[axis]] = c.get(r[axis], 0) + 1
        print(f'  {axis:8s} ' + '  '.join(f'{k} {v}' for k, v in sorted(c.items())))
    kf = sorted(r['kelp_frac'] for r in syn)
    pp = sorted(r['portal_pairs'] for r in syn)
    print(f'  kelp fraction {kf[0]:.2f}..{kf[-1]:.2f}   portal pairs {pp[0]}..{pp[-1]}')


if __name__ == '__main__':
    main()
