#!/usr/bin/env python3
"""Shows the board around a dragon's death in a replay, so the cause can be seen, not guessed.

    python3 tools/death_view.py game.replay --me A              # my most telling deaths (default 3)
    python3 tools/death_view.py game.replay --me A --dragon 57  # one dragon's death
    python3 tools/death_view.py game.replay --me A --round 120 --at 12,14   # any moment/place

Legend: @ dying head (tried moves listed), M/m my head/body, E/e enemy head/body,
o pearl, . empty; walls between tiles: | and --- kelp, ~ and ~~~ portal. Coordinates
are printed on the axes. The board is drawn as it was when the dying dragon took its turn.
"""
import argparse
import os
import sys
from collections import deque

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from replay_digest import DEATH, DIRS, TEAMS, load  # noqa: E402

OFF = {"N": (0, -1), "E": (1, 0), "S": (0, 1), "W": (-1, 0)}


def parse(text):
    W = H = 0
    hedge, vedge, dragons = {}, {}, []
    for line in text.splitlines():
        p = line.split()
        if not p:
            continue
        if p[0] == "MAP":
            W, H = int(p[1]), int(p[2])
        elif p[0] == "EDGE":
            idx, typ = int(p[1]), int(p[2])
            row, col = divmod(idx, W + 1)
            if row % 2 == 0:
                hedge[(col % W, (row // 2) % H)] = typ
            else:
                vedge[(col % W, (row - 1) // 2)] = typ
        elif p[0] in ("DRAGON", "SNAKE"):
            xs = list(map(int, p[3:]))
            dragons.append((TEAMS[int(p[1])], [(xs[i], xs[i + 1]) for i in range(0, len(xs), 2)]))
    return W, H, hedge, vedge, dragons


class Sim:
    def __init__(self, root):
        self.W, self.H, self.hedge, self.vedge, init = parse(root.text(0))
        self.team = {i: t for i, (t, _) in enumerate(init)}
        self.body = {i: list(b) for i, (_, b) in enumerate(init)}
        self.pearls = set()
        self.hist = {i: deque(maxlen=8) for i in self.body}
        self.last_steps = {}
        self.drift = 0
        self.updates = 0

    def step(self, pos, d):
        dx, dy = OFF[d]
        return ((pos[0] + dx) % self.W, (pos[1] + dy) % self.H)

    def edge(self, x, y, side):
        W, H = self.W, self.H
        if side == "N":
            return self.hedge.get((x, y % H), 0)
        if side == "S":
            return self.hedge.get((x, (y + 1) % H), 0)
        if side == "W":
            return self.vedge.get((x % W, y), 0)
        return self.vedge.get(((x + 1) % W, y), 0)

    def update(self, did, head, tail):
        old = self.body.get(did)
        if not old:
            return
        steps = self.last_steps.get(did, [])
        heads, cur = [], old[0]
        for d in steps[:-1]:
            cur = self.step(cur, d)
            heads.append(cur)
        heads.append(head)
        new = heads[::-1] + old
        self.updates += 1
        if tail in new:
            new = new[:new.index(tail) + 1]
        else:
            self.drift += 1
            new = new[:len(old)]
        self.body[did] = new
        self.hist.setdefault(did, deque(maxlen=8)).extend(steps)

    def render(self, cx, cy, r, focus=None):
        W, H = self.W, self.H
        cells = {}
        for did, b in self.body.items():
            for i, pos in enumerate(b):
                mine = self.team.get(did) == self.me
                ch = ("M" if mine else "E") if i == 0 else ("m" if mine else "e")
                cells[pos] = ch
        if focus in self.body and self.body[focus]:
            cells[self.body[focus][0]] = "@"
        xs = [(cx + dx) % W for dx in range(-r, r + 1)] if W > 2 * r else list(range(W))
        ys = [(cy + dy) % H for dy in range(-r, r + 1)] if H > 2 * r else list(range(H))
        out = ["     " + "".join(f"{x:>3} " for x in xs)]
        wall = {0: "   ", 1: "---", 2: "~~~"}
        side = {0: " ", 1: "|", 2: "~"}
        for y in ys:
            out.append("     " + "".join("+" + wall[self.edge(x, y, "N")] for x in xs) + "+")
            row = f"{y:>4} "
            for x in xs:
                c = cells.get((x, y)) or ("o" if (x, y) in self.pearls else ".")
                row += side[self.edge(x, y, "W")] + f" {c} "
            row += side[self.edge(xs[-1], y, "E")]
            out.append(row)
        out.append("     " + "".join("+" + wall[self.edge(x, ys[-1], "S")] for x in xs) + "+")
        return "\n".join(out)


def run(path, me, dragon=None, at=None, at_round=None, n=3, radius=6):
    root = load(path)
    sim = Sim(root)
    sim.me = me
    rnd, cur = 0, None
    lengths = {}
    views, seen_spots = [], set()
    for ev in root.structlist(3):
        kind = ev.u16(0)
        body = ev.struct(0)
        if body is None:
            continue
        if kind == 0:
            rnd = body.i32(0)
            if at_round is not None and rnd == at_round and at:
                views.append((f"round {rnd} around {at}", sim.render(at[0], at[1], radius)))
                break
        elif kind == 1:
            cur = body.i32(0)
        elif kind == 3:
            t = body.struct(0)
            pos = (t.i32(0), t.i32(4))
            (sim.pearls.add if body.bit(0) else sim.pearls.discard)(pos)
        elif kind == 4:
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
            sim.hist[cid] = deque(maxlen=8)
        elif kind == 11:
            did = body.i32(0)
            reason = DEATH[body.u16(4)] if body.u16(4) < 5 else str(body.u16(4))
            b = sim.body.get(did, [])
            if b and at is None:
                want = False
                if dragon is not None:
                    want = did == dragon
                elif sim.team.get(did) == me:
                    spot = (reason, b[0])
                    big = len(b) >= 4
                    want = (reason in ("self", "invalid-action") or big or reason == "wall") and spot not in seen_spots
                    if want:
                        seen_spots.add(spot)
                if want:
                    prio = 0 if reason in ("self", "invalid-action") else 1 if len(b) >= 4 else 2
                    tried = ",".join(sim.last_steps.get(did, [])) or "?"
                    prev = " ".join(list(sim.hist.get(did, []))[-6:]) or "-"
                    title = (f"r{rnd} dragon {did} ({'ME' if sim.team.get(did) == me else 'OPP'}) len {len(b)} "
                             f"died: {reason} at head {b[0]}; tried {tried}; previous moves {prev}")
                    views.append((prio, rnd, title, sim.render(b[0][0], b[0][1], radius, focus=did)))
                    if dragon is not None:
                        break
            sim.body.pop(did, None)
    if at is None:
        views.sort(key=lambda v: (v[0], v[1]))
        views = [(t, r) for _, _, t, r in views[:n]]
    note = ""
    if sim.updates and sim.drift / sim.updates > 0.02:
        note = f"(body reconstruction drifted on {sim.drift}/{sim.updates} moves; bodies near portals may be approximate)\n"
    return note + "\n\n".join(f"== {t}\n{r}" for t, r in views) if views else note + "no matching death found"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("replay")
    ap.add_argument("--me", choices=["A", "B"], default="A")
    ap.add_argument("--dragon", type=int)
    ap.add_argument("--round", type=int)
    ap.add_argument("--at", help="x,y centre (with --round)")
    ap.add_argument("-n", type=int, default=3, help="deaths to show in auto mode")
    ap.add_argument("-r", "--radius", type=int, default=6)
    a = ap.parse_args()
    at = tuple(map(int, a.at.split(","))) if a.at else None
    print(run(a.replay, a.me, a.dragon, at, a.round, a.n, a.radius))


if __name__ == "__main__":
    main()
