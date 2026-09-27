#!/usr/bin/env python3
"""Counts deaths caused by a dragon's own team: walking into an ally's body, a
head-to-head with an ally, or being boxed in (every exit blocked) where an ally
closed at least one exit.

    python3 tools/ally_deaths.py game.replay [more.replay ...] [--team A|B|both] [-v]

-v prints each ally-caused death with its board (like death_view.py).
"""
import argparse
import os
import sys
from collections import Counter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from death_view import OFF, Sim  # noqa: E402
from replay_digest import DEATH, DIRS, TEAMS, load  # noqa: E402


def exits(sim, head):
    """(direction, tile, blocker) for each step from head; blocker is 'wall',
    (dragon id, is_head) or None."""
    out = []
    for d in "NESW":
        if sim.edge(head[0], head[1], d):
            out.append((d, None, "wall"))
            continue
        t = sim.step(head, d)
        occ = None
        for did, b in sim.body.items():
            if t in b:
                occ = (did, b[0] == t)
                break
        out.append((d, t, occ))
    return out


def analyse(path, teams, verbose):
    root = load(path)
    sim = Sim(root)
    sim.me = "A"
    rnd = 0
    res = Counter()
    pending_h2h = []  # deaths in the current action, to pair head-to-heads
    for ev in root.structlist(3):
        kind = ev.u16(0)
        body = ev.struct(0)
        if body is None:
            continue
        if kind == 0:
            rnd = body.i32(0)
        elif kind == 3:
            t = body.struct(0)
            pos = (t.i32(0), t.i32(4))
            (sim.pearls.add if body.bit(0) else sim.pearls.discard)(pos)
        elif kind == 4:
            pending_h2h = []
            did = body.i32(0)
            act = body.struct(0)
            if act is not None and act.u16(0) == 0:
                sim.last_steps[did] = [DIRS[d] for d in act.u16list(0)]
            elif act is not None and act.u16(0) == 1:
                sim.last_steps[did] = [f"split{act.i32(4)}"]
            else:
                sim.last_steps[did] = []
        elif kind == 9:
            did = body.i32(0)
            h, t = body.struct(0), body.struct(1)
            if h is not None and t is not None:
                steps = [s for s in sim.last_steps.get(did, []) if s in OFF]
                sim.last_steps[did] = steps
                sim.update(did, (h.i32(0), h.i32(4)), (t.i32(0), t.i32(4)))
        elif kind == 10:
            pid, cid = body.i32(0), body.i32(4)
            sim.body[pid] = [(p.i32(0), p.i32(4)) for p in body.structlist(0)]
            sim.body[cid] = [(p.i32(0), p.i32(4)) for p in body.structlist(1)]
            sim.team[cid] = TEAMS[body.u16(8)] if body.u16(8) < 2 else sim.team.get(pid)
        elif kind == 11:
            did = body.i32(0)
            reason = DEATH[body.u16(4)] if body.u16(4) < 5 else str(body.u16(4))
            b = sim.body.get(did, [])
            team = sim.team.get(did)
            if not b:
                sim.body.pop(did, None)
                continue
            head = b[0]
            steps = [s for s in sim.last_steps.get(did, []) if s in OFF]
            label = None
            if reason == "head-to-head":
                # Pair with the other head in this action.
                if not pending_h2h:
                    pending_h2h.append((did, team))
                else:
                    pid, pteam = pending_h2h.pop()
                    kind_ = "h2h-ally" if team == pteam else "h2h-enemy"
                    for xt in (team, pteam):
                        if xt in teams:
                            res[(xt, kind_)] += 1
                    if kind_ == "h2h-ally" and team in teams:
                        label = f"h2h with ally {pid}"
            elif team in teams:
                ex = exits(sim, head)
                neck = b[1] if len(b) > 1 else None
                free = [e for e in ex if e[2] is None and e[1] != neck]
                target = None
                if steps:
                    cur = head
                    for s in steps:
                        cur = sim.step(cur, s)
                    target = cur
                owner = None
                if target is not None:
                    for oid, ob in sim.body.items():
                        if oid != did and target in ob:
                            owner = oid
                            break
                ally_block = any(isinstance(e[2], tuple) and e[2][0] != did and sim.team.get(e[2][0]) == team for e in ex if e[1] != neck)
                if not free and not steps:
                    kind_ = "boxed-ally" if ally_block else "boxed"
                elif not free:
                    kind_ = "boxed-ally" if ally_block else "boxed"
                elif owner is not None and sim.team.get(owner) == team:
                    kind_ = "hit-ally-body"
                elif owner is not None:
                    kind_ = "hit-enemy-body"
                else:
                    kind_ = reason
                res[(team, kind_)] += 1
                if kind_ in ("boxed-ally", "hit-ally-body"):
                    label = f"{kind_} (tried {','.join(steps) or sim.last_steps.get(did)}; owner {owner})"
            if label and verbose:
                print(f"== {os.path.basename(path)} r{rnd} dragon {did} ({team}) len {len(b)}: {label}")
                print(sim.render(head[0], head[1], 4, focus=did))
            sim.body.pop(did, None)
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("replays", nargs="+")
    ap.add_argument("--team", default="both", choices=["A", "B", "both"])
    ap.add_argument("-v", action="store_true")
    a = ap.parse_args()
    teams = {"A", "B"} if a.team == "both" else {a.team}
    tot = Counter()
    for p in a.replays:
        r = analyse(p, teams, a.v)
        tot.update(r)
    by_kind = Counter()
    for (_, k), v in tot.items():
        by_kind[k] += v
    n = sum(by_kind.values())
    print(f"deaths analysed: {n}")
    for k, v in by_kind.most_common():
        print(f"  {k:16s} {v:5d}  {100 * v / max(n, 1):5.1f}%")


if __name__ == "__main__":
    main()
