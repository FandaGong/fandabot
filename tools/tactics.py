#!/usr/bin/env python3
"""Measures HOW each team plays, side by side, so an opponent's strategy can be copied.

For every move it looks at the board the dragon saw and classifies the decision:
  - encounters: enemy head within 2 tiles -> did it move toward it, by length vs that enemy
  - pearls: a pearl within 3 tiles -> did the move close the distance
  - exploration: did the head enter a tile its team had never visited
  - splits: parent length, child length, whether a pearl or enemy was near
  - spread: mean distance from each head to the nearest allied head (swarm spacing)

    python3 tools/tactics.py game1.replay:A game2.replay:B ...    # replay:my side
"""
import os
import sys
from collections import Counter, defaultdict

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from death_view import OFF, Sim  # noqa: E402
from replay_digest import DIRS, TEAMS, load  # noqa: E402


def analyse(path, me, acc):
    root = load(path)
    sim = Sim(root)
    sim.me = me
    W, H = sim.W, sim.H

    def dist(a, b):
        dx = abs(a[0] - b[0]); dy = abs(a[1] - b[1])
        return min(dx, W - dx) + min(dy, H - dy)

    visited = {"A": set(), "B": set()}
    for did, b in sim.body.items():
        visited[sim.team[did]].add(b[0])
    rnd = 0
    lab = lambda t: "ME" if t == me else "OPP"  # noqa: E731
    for ev in root.structlist(3):
        kind = ev.u16(0)
        body = ev.struct(0)
        if body is None:
            continue
        if kind == 0:
            rnd = body.i32(0)
            if rnd in (50, 150, 300):
                for t in TEAMS:
                    heads = [b[0] for d, b in sim.body.items() if sim.team.get(d) == t and b]
                    if len(heads) > 1:
                        nn = [min(dist(h, o) for o in heads if o is not h) for h in heads]
                        acc[lab(t)][f"spread_r{rnd}"].append(sum(nn) / len(nn))
        elif kind == 3:
            t3 = body.struct(0)
            pos = (t3.i32(0), t3.i32(4))
            (sim.pearls.add if body.bit(0) else sim.pearls.discard)(pos)
        elif kind == 4:
            did = body.i32(0)
            act = body.struct(0)
            sim.last_steps[did] = ([DIRS[d] for d in act.u16list(0)] if act is not None and act.u16(0) == 0 else [])
        elif kind == 9:
            did = body.i32(0)
            h, tl = body.struct(0), body.struct(1)
            old = sim.body.get(did)
            t = sim.team.get(did)
            if h is None or tl is None or not old or t is None:
                continue
            new_head = (h.i32(0), h.i32(4))
            cur, L, A = old[0], len(old), acc[lab(t)]
            ph = "early" if rnd < 100 else "mid" if rnd < 300 else "late"
            # encounters: nearest enemy head within 2
            best = None
            for o, ob in sim.body.items():
                if ob and sim.team.get(o) != t:
                    d0 = dist(cur, ob[0])
                    if d0 <= 2 and (best is None or d0 < best[0]):
                        best = (d0, ob[0], len(ob))
            if best:
                d1 = dist(new_head, best[1])
                rel = "shorter" if L < best[2] else "equal" if L == best[2] else "longer"
                act = "approach" if d1 < best[0] else "retreat" if d1 > best[0] else "hold"
                A["enc"][(rel, act)] += 1
            # pearl pursuit
            near = [p for p in sim.pearls if dist(cur, p) <= 3]
            if near:
                d0 = min(dist(cur, p) for p in near)
                d1 = min(dist(new_head, p) for p in near)
                A["pearl"]["closer" if d1 < d0 else "not"] += 1
            # exploration
            A["novel"][(ph, new_head not in visited[t])] += 1
            visited[t].add(new_head)
            steps = [s for s in sim.last_steps.get(did, []) if s in OFF]
            if len(steps) > 1:
                A["sprint"]["enemy<=3" if best and best[0] <= 3 else "calm"] += 1
            sim.last_steps[did] = steps
            sim.update(did, new_head, (tl.i32(0), tl.i32(4)))
        elif kind == 10:
            pid, cid = body.i32(0), body.i32(4)
            pb = [(p.i32(0), p.i32(4)) for p in body.structlist(0)]
            cb = [(p.i32(0), p.i32(4)) for p in body.structlist(1)]
            t = TEAMS[body.u16(8)] if body.u16(8) < 2 else sim.team.get(pid)
            A = acc[lab(t)]
            A["split_sizes"][(len(pb) + len(cb), len(cb))] += 1
            head = pb[0] if pb else None
            if head:
                A["split_ctx"]["pearl<=3" if any(dist(head, p) <= 3 for p in sim.pearls) else "no pearl"] += 1
                enemy = any(ob and sim.team.get(o) != t and dist(head, ob[0]) <= 3 for o, ob in sim.body.items())
                A["split_ctx"]["enemy<=3" if enemy else "safe"] += 1
                A["split_phase"]["early" if rnd < 100 else "mid" if rnd < 300 else "late"] += 1
            sim.body[pid], sim.body[cid] = pb, cb
            sim.team[cid] = t
        elif kind == 11:
            sim.body.pop(body.i32(0), None)


def pct(a, b):
    return f"{100 * a / b:.0f}%" if b else "-"


def report(acc):
    out = []
    for who in ("ME", "OPP"):
        A = acc[who]
        out.append(f"[{who}]")
        enc = A["enc"]
        for rel in ("shorter", "equal", "longer"):
            n = sum(enc[(rel, x)] for x in ("approach", "hold", "retreat"))
            if n:
                out.append(f"  enemy head <=2, we are {rel:7s} (n={n}): approach {pct(enc[(rel, 'approach')], n)}")
        pe = A["pearl"]
        out.append(f"  pearl <=3 visible: move closes distance {pct(pe['closer'], pe['closer'] + pe['not'])}")
        nv = A["novel"]
        out.append("  moves into never-visited tiles: " + ", ".join(
            f"{ph} {pct(nv[(ph, True)], nv[(ph, True)] + nv[(ph, False)])}" for ph in ("early", "mid", "late")))
        sp = {k: sum(v) / len(v) for k, v in A.items() if k.startswith("spread_") and v}
        if sp:
            out.append("  mean distance to nearest ally head: " + ", ".join(
                f"{k[7:]} {v:.1f}" for k, v in sorted(sp.items(), key=lambda x: int(x[0][8:]))))
        ss = A["split_sizes"]
        tot = sum(ss.values())
        if tot:
            common = ", ".join(f"{p}->{p - c}+{c}: {pct(n, tot)}" for (p, c), n in ss.most_common(5))
            ctx, phs = A["split_ctx"], A["split_phase"]
            out.append(f"  splits (n={tot}, parent->kept+child): {common}")
            out.append(f"  split context: pearl<=3 {pct(ctx['pearl<=3'], tot)}, enemy<=3 {pct(ctx['enemy<=3'], tot)}; "
                       f"phase early/mid/late {phs['early']}/{phs['mid']}/{phs['late']}")
        s = A["sprint"]
        if s:
            out.append(f"  sprints: {sum(s.values())}, with enemy head <=3: {pct(s['enemy<=3'], sum(s.values()))}")
    return "\n".join(out)


def new_acc():
    return {w: defaultdict(Counter, {k: [] for k in ("spread_r50", "spread_r150", "spread_r300")})
            for w in ("ME", "OPP")}


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    acc = new_acc()
    for arg in sys.argv[1:]:
        path, _, side = arg.rpartition(":")
        if not path:
            path, side = arg, "A"
        analyse(path, side, acc)
    print(report(acc))


if __name__ == "__main__":
    main()
