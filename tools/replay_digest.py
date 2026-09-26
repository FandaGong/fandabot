#!/usr/bin/env python3
"""Turns a battlecode .replay into a compact text digest an LLM can read cheaply.

Replays are packed Cap'n Proto messages (schema lifted from the unswbc replay
viewer). A raw replay is megabytes; the digest is ~1-2k tokens and keeps what
matters for improving a bot: how each side's dragons died, when they split,
sprinted, ate, how much of the map they covered, and how the standings moved.

    python3 tools/replay_digest.py game.replay [--me A|B]
"""
import argparse
import struct
import sys
from collections import Counter, defaultdict

# ---------------------------------------------------------------- capnp reader

def unpack(data):
    """Cap'n Proto packed encoding -> raw bytes."""
    out = bytearray()
    i, n = 0, len(data)
    while i < n:
        tag = data[i]; i += 1
        if tag == 0:
            out += bytes(8 * (data[i] + 1)); i += 1
            continue
        if tag == 0xFF:
            out += data[i:i + 8]; i += 8
            cnt = data[i] * 8; i += 1
            out += data[i:i + cnt]; i += cnt
            continue
        for b in range(8):
            if tag & (1 << b):
                out.append(data[i]); i += 1
            else:
                out.append(0)
    return bytes(out)


class Msg:
    def __init__(self, raw):
        nseg = struct.unpack_from("<I", raw, 0)[0] + 1
        sizes = struct.unpack_from(f"<{nseg}I", raw, 4)
        off = 4 + 4 * nseg
        off += (-off) % 8
        self.segs = []
        for s in sizes:
            self.segs.append(raw[off:off + 8 * s]); off += 8 * s

    def word(self, seg, w):
        return struct.unpack_from("<Q", self.segs[seg], 8 * w)[0]

    def resolve(self, seg, w):
        """Pointer at (seg, word) -> (seg, target_word, pointer_word) following far pointers."""
        p = self.word(seg, w)
        if p == 0:
            return None
        if p & 3 == 2:  # far
            double = (p >> 2) & 1
            pad = (p >> 3) & ((1 << 29) - 1)
            sid = p >> 32
            if not double:
                return self.resolve(sid, pad)
            land = self.word(sid, pad)
            tag = self.word(sid, pad + 1)
            tseg = land >> 32
            tw = (land >> 3) & ((1 << 29) - 1)
            return tseg, tw, tag
        off = (p >> 2) & ((1 << 30) - 1)
        if off & (1 << 29):
            off -= 1 << 30
        return seg, w + 1 + off, p


class S:
    """A struct view: data section + pointer section."""
    __slots__ = ("m", "seg", "dw", "dsz", "psz")

    def __init__(self, m, seg, dw, dsz, psz):
        self.m, self.seg, self.dw, self.dsz, self.psz = m, seg, dw, dsz, psz

    def _get(self, fmt, byte, size):
        if byte + size > self.dsz * 8:
            return 0
        return struct.unpack_from(fmt, self.m.segs[self.seg], self.dw * 8 + byte)[0]

    def u16(self, b): return self._get("<H", b, 2)
    def i32(self, b): return self._get("<i", b, 4)
    def u32(self, b): return self._get("<I", b, 4)
    def u64(self, b): return self._get("<Q", b, 8)
    def u8(self, b): return self._get("<B", b, 1)

    def bit(self, n):
        return bool(self._get("<B", n // 8, 1) >> (n % 8) & 1)

    def _ptr(self, i):
        if i >= self.psz:
            return None
        return self.m.resolve(self.seg, self.dw + self.dsz + i)

    def struct(self, i):
        r = self._ptr(i)
        if r is None:
            return None
        seg, tw, p = r
        return S(self.m, seg, tw, (p >> 32) & 0xFFFF, p >> 48)

    def text(self, i):
        r = self._ptr(i)
        if r is None:
            return ""
        seg, tw, p = r
        n = p >> 35
        return self.m.segs[seg][tw * 8:tw * 8 + n].rstrip(b"\0").decode("utf-8", "replace")

    def u16list(self, i):
        r = self._ptr(i)
        if r is None:
            return []
        seg, tw, p = r
        n = p >> 35
        return list(struct.unpack_from(f"<{n}H", self.m.segs[seg], tw * 8))

    def structlist(self, i):
        r = self._ptr(i)
        if r is None:
            return []
        seg, tw, p = r
        tag = self.m.word(seg, tw)
        n = (tag >> 2) & ((1 << 30) - 1)
        dsz, psz = (tag >> 32) & 0xFFFF, tag >> 48
        step = dsz + psz
        return [S(self.m, seg, tw + 1 + k * step, dsz, psz) for k in range(n)]


def load(path):
    with open(path, "rb") as f:
        m = Msg(unpack(f.read()))
    root = m.resolve(0, 0)
    seg, tw, p = root
    return S(m, seg, tw, (p >> 32) & 0xFFFF, p >> 48)

# ---------------------------------------------------------------- game model

DIRS = "NESW"
DEATH = ["wall", "self", "other-body", "head-to-head", "invalid-action"]
TEAMS = "AB"


def parse_map(text):
    info = {"w": 0, "h": 0, "name": "?", "sym": "?", "dragons": [], "spawn_tiles": 0,
            "kelp": 0, "portals": 0}
    for line in text.splitlines():
        p = line.split()
        if not p:
            continue
        k = p[0]
        if k == "MAP":
            info["w"], info["h"] = int(p[1]), int(p[2])
        elif k == "MAP_NAME":
            info["name"] = line[len("MAP_NAME"):].strip()
        elif k == "SYMMETRY":
            info["sym"] = p[1]
        elif k == "TILE" and len(p) >= 5 and int(p[4]) > 0:
            info["spawn_tiles"] += 1
        elif k == "EDGE" and len(p) >= 3:
            if p[2] == "1":
                info["kelp"] += 1
            elif p[2] == "2":
                info["portals"] += 1
        elif k in ("DRAGON", "SNAKE"):
            team, ln = int(p[1]), int(p[2])
            xs = list(map(int, p[3:]))
            info["dragons"].append((TEAMS[team], ln, (xs[0], xs[1])))
    return info


def behaviour_fp(path):
    """Fingerprint of every decision in a game (moves, splits, deaths). Local games are
    deterministic for a given seed, so equal fingerprints mean identical play."""
    import hashlib
    h = hashlib.sha1()
    for ev in load(path).structlist(3):
        k = ev.u16(0)
        b = ev.struct(0)
        if b is None:
            continue
        if k == 4:
            a = b.struct(0)
            h.update(struct.pack("<i", b.i32(0)))
            h.update(bytes(a.u16list(0)) if a is not None and a.u16(0) == 0 else
                     struct.pack("<i", a.i32(4)) if a is not None and a.u16(0) == 1 else b"-")
        elif k in (10, 11):
            h.update(struct.pack("<Bi", k, b.i32(0)))
    return h.hexdigest()


def phase(r):
    return "early" if r < 100 else "mid" if r < 300 else "late" if r < 450 else "end"


def digest(path, me=None, max_lines=None, brief=False):
    root = load(path)
    mp = parse_map(root.text(0))
    events = root.structlist(3)
    res = root.struct(4)
    W, H = mp["w"], mp["h"]

    team, length, head = {}, {}, {}
    born = {}
    for i, (t, ln, pos) in enumerate(mp["dragons"]):
        team[i], length[i], head[i], born[i] = t, ln, pos, 0

    rnd, cur = 0, None
    deaths = []                       # (round, team, len, reason, pos, nearest enemy head dist)
    splits = defaultdict(list)        # team -> [(round, parent_len_before, child_len)]
    sprints = Counter()               # team -> count
    sprint_steps = Counter()
    sprint_calm = Counter()           # sprints with no enemy head within 4 tiles
    eaten = defaultdict(Counter)      # team -> phase -> pearls
    visited = {"A": set(), "B": set()}
    coverage = {}                     # round -> (A%, B%)
    tle = Counter(); exceeded = Counter()
    max_instr = Counter()
    engine_logs = []
    timeline = []                     # (round, A:(n,total,longest), B:...)
    first_split = {}
    lead_changes = []
    last_leader = None
    peak = {"A": (0, 0), "B": (0, 0)}  # longest ever (len, round)

    def torus(a, b):
        dx = abs(a[0] - b[0]); dy = abs(a[1] - b[1])
        return min(dx, W - dx) + min(dy, H - dy)

    def nearest_enemy(did):
        t = team[did]; h = head.get(did)
        best = None
        for o, ot in team.items():
            if ot != t and o in length and o in head:
                d = torus(h, head[o])
                if best is None or d < best:
                    best = d
        return best

    def standings():
        out = {}
        for t in TEAMS:
            ls = [length[d] for d in length if team[d] == t]
            out[t] = (len(ls), sum(ls), max(ls) if ls else 0)
        return out

    for d, (_, _, pos) in enumerate(mp["dragons"]):
        visited[team[d]].add(pos)

    for ev in events:
        kind = ev.u16(0)
        body = ev.struct(0)
        if body is None:
            continue
        if kind == 0:  # round start
            rnd = body.i32(0)
            st = standings()
            for t in TEAMS:
                if st[t][2] > peak[t][0]:
                    peak[t] = (st[t][2], rnd)
            la, lb = st["A"][2], st["B"][2]
            leader = "A" if la > lb else "B" if lb > la else None
            if leader and leader != last_leader and rnd > 0:
                lead_changes.append((rnd, leader, la, lb))
                last_leader = leader
            if rnd % 50 == 0:
                timeline.append((rnd, st))
            if rnd in (50, 100, 200, 300):
                coverage[rnd] = tuple(round(100 * len(visited[t]) / (W * H)) for t in TEAMS)
        elif kind == 1:  # turn start
            cur = body.i32(0)
        elif kind == 3:  # tile change
            if not body.bit(0) and cur in length:
                length[cur] += 1
                eaten[team[cur]][phase(rnd)] += 1
        elif kind == 4:  # dragon action
            did = body.i32(0)
            if did not in team:
                continue
            t = team[did]
            if body.bit(32):
                tle[t] += 1
            ins = body.struct(1)
            if ins is not None:
                max_instr[t] = max(max_instr[t], ins.u64(0))
                if ins.bit(64):
                    exceeded[t] += 1
            act = body.struct(0)
            if act is not None and act.u16(0) == 0:
                steps = act.u16list(0)
                if len(steps) > 1:
                    sprints[t] += 1
                    sprint_steps[t] += len(steps)
                    length[did] = max(1, length[did] - (len(steps) - 1))
                    ne = nearest_enemy(did)
                    if ne is None or ne > 4:
                        sprint_calm[t] += 1
        elif kind == 5:  # engine log
            did = body.i32(0)
            if len(engine_logs) < 12:
                engine_logs.append((rnd, team.get(did, "?"), did, body.text(0)[:160]))
        elif kind == 9:  # dragon update
            did = body.i32(0)
            h = body.struct(0)
            if h is not None and did in team:
                head[did] = (h.i32(0), h.i32(4))
                visited[team[did]].add(head[did])
        elif kind == 10:  # split
            pid, cid = body.i32(0), body.i32(4)
            t = TEAMS[body.u16(8)] if body.u16(8) < 2 else team.get(pid, "?")
            pb, cb = body.structlist(0), body.structlist(1)
            before = length.get(pid, len(pb) + len(cb))
            team[cid] = t
            length[pid], length[cid] = len(pb), len(cb)
            if cb:
                head[cid] = (cb[0].i32(0), cb[0].i32(4))
            born[cid] = rnd
            splits[t].append((rnd, before, len(cb)))
            first_split.setdefault(t, rnd)
        elif kind == 11:  # death
            did = body.i32(0)
            reason = body.u16(4)
            if did in length:
                pos = head.get(did)
                deaths.append((rnd, team[did], length[did], DEATH[reason] if reason < 5 else str(reason),
                               pos, nearest_enemy(did), rnd - born.get(did, 0), did))
                del length[did]

    # ------------------------------------------------------------ render
    if me is None:
        me = "A"
    op = "B" if me == "A" else "A"
    lab = {me: "ME", op: "OPP"}
    winner = None
    end_reason = "?"
    fa = fb = (0, 0, 0)
    if res is not None:
        end_reason = ["team eliminated", "round limit"][res.u16(2)] if res.u16(2) < 2 else "?"
        winner = TEAMS[res.u16(6)] if res.u16(4) == 1 else None
        ta, tb = res.struct(0), res.struct(1)
        if ta is not None and tb is not None:
            fa = (ta.i32(0), ta.i32(4), ta.i32(8)); fb = (tb.i32(0), tb.i32(4), tb.i32(8))
    fin = {"A": fa, "B": fb}
    outcome = "DRAW" if winner is None else ("WIN" if winner == me else "LOSS")

    L = []
    L.append(f"map={mp['name']} {W}x{H} sym={mp['sym']} kelp_edges={mp['kelp']} portal_edges={mp['portals']} "
             f"pearl_tiles={mp['spawn_tiles']} rounds={rnd} | I am team {me} | result {outcome} ({end_reason})")
    L.append(f"final: ME n={fin[me][0]} longest={fin[me][1]} total={fin[me][2]} | "
             f"OPP n={fin[op][0]} longest={fin[op][1]} total={fin[op][2]}")
    tracked = standings()
    if tracked[me][1] != fin[me][2] or tracked[op][1] != fin[op][2]:
        L.append(f"(note: length tracker drifted; tracked totals ME {tracked[me][1]} OPP {tracked[op][1]})")
    L.append(f"peak longest: ME {peak[me][0]}@r{peak[me][1]}  OPP {peak[op][0]}@r{peak[op][1]}")
    L.append("timeline (round: n/total/longest):")
    for r, st in timeline:
        L.append(f"  r{r:3d}  ME {st[me][0]}/{st[me][1]}/{st[me][2]}   OPP {st[op][0]}/{st[op][1]}/{st[op][2]}")
    if lead_changes:
        L.append("longest-dragon lead changes: " + ", ".join(
            f"r{r}->{lab[t]}({a if t == 'A' else b} vs {b if t == 'A' else a})" for r, t, a, b in lead_changes[:10]))
    if coverage:
        L.append("map coverage by heads (% tiles visited): " + "  ".join(
            f"r{r}: ME {c[TEAMS.index(me)]}% OPP {c[TEAMS.index(op)]}%" for r, c in sorted(coverage.items())))
    for t in (me, op):
        e = eaten[t]
        L.append(f"{lab[t]} pearls eaten: early {e['early']} mid {e['mid']} late {e['late']} end {e['end']}")
    for t in (me, op):
        sp = splits[t]
        early = sum(1 for s in sp if s[0] < 100)
        sizes = Counter(s[1] for s in sp)
        L.append(f"{lab[t]} splits: {len(sp)} total, {early} before r100, first r{first_split.get(t, '-')}, "
                 f"parent len at split {dict(sorted(sizes.items()))}")
    for t in (me, op):
        L.append(f"{lab[t]} sprints: {sprints[t]} ({sprint_steps[t]} steps), {sprint_calm[t]} with no enemy head within 4")
    for t in (me, op):
        dd = [d for d in deaths if d[1] == t]
        by = Counter(d[3] for d in dd)
        lost = sum(d[2] for d in dd)
        L.append(f"{lab[t]} deaths: {len(dd)} (segments lost {lost}) " + ", ".join(f"{k}={v}" for k, v in by.most_common()))
    hot = Counter((d[3], d[4]) for d in deaths if d[1] == me and d[3] in ("wall", "self", "invalid-action"))
    rep = [(k, v) for k, v in hot.most_common(8) if v >= 2]
    if rep:
        L.append("MY repeated death spots (cause@head pos x count): " +
                 ", ".join(f"{c}@{p}x{v}" for (c, p), v in rep))
    big = [d for d in deaths if d[1] == me and (d[2] >= 4 or d[3] in ("self", "invalid-action")
                                                or (d[3] == "wall" and hot[(d[3], d[4])] < 2))]
    if big:
        L.append("MY notable deaths (round, len, cause, head pos, nearest enemy head dist, age, dragon id):")
        for d in big[:15]:
            L.append(f"  r{d[0]} len{d[2]} {d[3]} at {d[4]} enemy@{d[5]} age{d[6]} d{d[7]}")
        if len(big) > 15:
            L.append(f"  ... {len(big) - 15} more")
    obig = [d for d in deaths if d[1] == op and d[2] >= 5]
    if obig:
        L.append("OPP big-dragon deaths: " + ", ".join(f"r{d[0]} len{d[2]} {d[3]}" for d in obig[:8]))
    if tle[me] or exceeded[me]:
        L.append(f"!! MY TIMEOUTS: tle={tle[me]} instruction-limit-exceeded={exceeded[me]} (max instr {max_instr[me]})")
    L.append(f"max instructions/turn: ME {max_instr[me]} OPP {max_instr[op]}")
    mine = [x for x in engine_logs if x[1] == me]
    if mine:
        L.append("engine logs for my dragons:")
        for r, _, did, txt in mine[:6]:
            L.append(f"  r{r} d{did}: {txt}")
    if brief:  # one-screen summary for local A/B checks
        keep = ("map=", "final:", "map coverage", "ME splits", "ME deaths", "OPP deaths", "MY repeated", "!! MY")
        L = [x for x in L if x.startswith(keep)]
    if max_lines:
        L = L[:max_lines]
    return "\n".join(L), outcome


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("replay")
    ap.add_argument("--me", choices=["A", "B"], default="A")
    a = ap.parse_args()
    text, _ = digest(a.replay, a.me)
    print(text)


if __name__ == "__main__":
    sys.exit(main())
