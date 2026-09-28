#!/usr/bin/env python3
"""CMA-ES optimisation of the Macro Commander genome (my_bot/macro_commander.hpp).

    python3 tools/optimize_macro.py                                  # 12 generations x 12 candidates
    python3 tools/optimize_macro.py --generations 2 --population 4   # dry run
    python3 tools/optimize_macro.py --resume                         # continue an interrupted run
    python3 tools/optimize_macro.py --export-only                    # write the current mean into the bot

Each candidate genome is written as the defaults of MacroGenome in a copy of
my_bot/ and plays a frozen snapshot of my_bot/ (taken when the run starts,
default genome) on 25 synthetic maps from training_maps/ (ribbons, dense
mazes, portal webs, open oceans; tools/generate_edge_cases.py) on 2 paired
seeds: the candidate is team A on the first seed and team B on the second,
the same seeds for every candidate. 50 games per candidate.

    fitness = 100 * (wins - losses) + 2 * sum(longest-dragon margin) - 100 * costly traps

where a costly trap is a King blunder: the candidate team's longest living
dragon (length >= 6) dying on kelp or on its own body. History: counting
every kelp/self death (-500 each; 220-270 a game) rewarded not splitting at
all, and counting every such death of length >= 6 (-100 each; ~20 a game,
mostly mid-game workers plus deliberate endgame feeding) still outweighed
wins ~100x and ranked the strongest candidates last. Feeders are shorter than
the champion by definition, so deliberate feeding deaths never count here.
CMA-ES (built in, numpy only) works in a [0,1]^8 box mapped
onto the parameter ranges below and maximises fitness. At the end the
distribution mean -- the converged genome, not the luckiest single sample --
is written into my_bot/macro_commander.hpp.

Run state lives in studio_runs/cmaes/: state.json (resumable after any
generation), log.jsonl (one line per candidate), maps.txt (the map panel).
"""
import argparse
import csv
import fcntl
import json
import math
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
from replay_digest import load, parse_map  # noqa: E402

BOT = os.path.join(ROOT, "my_bot")
HEADER = "macro_commander.hpp"
WORK = os.path.join(ROOT, "studio_runs", "cmaes")
MAPS_DIR = os.path.join(ROOT, "training_maps")
JUNK = shutil.ignore_patterns(".unswbc-build", ".DS_Store", "*.bak")

# (name, type, low, high); defaults are read from the header
SPACE = [
    ("r_expand", "int", 30, 250),
    ("r_endgame", "int", 250, 480),
    ("m_safe_stall", "int", 0, 12),
    ("d_intercept", "int", 2, 24),
    ("w_voronoi", "float", 0.0, 8.0),
    ("w_pearl_predict", "float", 0.0, 20.0),
    ("w_king_avoidance", "float", 0.0, 20000.0),
    ("w_interceptor_pull", "float", 0.0, 10.0),
]
SEEDS = (7001, 7002)
MAX_AREA = 1800
DEATH_WALL, DEATH_SELF = 0, 1
COSTLY_TRAP_LEN = 6


def log(msg):
    print(time.strftime("[%H:%M:%S] ") + msg, flush=True)


# ------------------------------------------------------------------ genome <-> header

FIELD = r"^(\s*)(int|float)(\s+){name}(\s*)=(\s*)(-?[0-9.]+f?)(\s*);"


def read_genome(bot):
    text = open(os.path.join(bot, HEADER)).read()
    g = {}
    for name, typ, _, _ in SPACE:
        m = re.search(FIELD.format(name=name), text, re.M)
        if not m:
            sys.exit(f"{name} not found in {HEADER}")
        g[name] = float(m.group(6).rstrip("f"))
    return g


def fmt(typ, v):
    return str(int(round(v))) if typ == "int" else f"{v:.4f}f"


def write_genome(bot, genome):
    path = os.path.join(bot, HEADER)
    text = open(path).read()
    for name, typ, _, _ in SPACE:
        text, n = re.subn(FIELD.format(name=name),
                          lambda m: f"{m.group(1)}{m.group(2)}{m.group(3)}{name}{m.group(4)}={m.group(5)}"
                                    f"{fmt(typ, genome[name])}{m.group(7)};", text, count=1, flags=re.M)
        assert n == 1, name
    open(path, "w").write(text)


def decode(z):
    """[0,1]^8 (clipped) -> genome dict; r_endgame kept at least 20 rounds after r_expand."""
    g = {}
    for (name, typ, lo, hi), v in zip(SPACE, np.clip(z, 0.0, 1.0)):
        x = lo + float(v) * (hi - lo)
        g[name] = int(round(x)) if typ == "int" else round(x, 4)
    g["r_endgame"] = max(g["r_endgame"], g["r_expand"] + 20)
    return g


def encode(g):
    return np.array([(g[name] - lo) / (hi - lo) for name, _, lo, hi in SPACE])


# ------------------------------------------------------------------ CMA-ES (Hansen's tutorial, numpy)

class CMAES:
    def __init__(self, mean, sigma, lam):
        n = len(mean)
        self.n, self.lam = n, lam
        self.mu = lam // 2
        w = np.log(self.mu + 0.5) - np.log(np.arange(1, self.mu + 1))
        self.w = w / w.sum()
        self.mueff = 1.0 / (self.w ** 2).sum()
        self.cc = (4 + self.mueff / n) / (n + 4 + 2 * self.mueff / n)
        self.cs = (self.mueff + 2) / (n + self.mueff + 5)
        self.c1 = 2 / ((n + 1.3) ** 2 + self.mueff)
        self.cmu = min(1 - self.c1, 2 * (self.mueff - 2 + 1 / self.mueff) / ((n + 2) ** 2 + self.mueff))
        self.damps = 1 + 2 * max(0, math.sqrt((self.mueff - 1) / (n + 1)) - 1) + self.cs
        self.chin = math.sqrt(n) * (1 - 1 / (4 * n) + 1 / (21 * n * n))
        self.mean = np.array(mean, float)
        self.sigma = float(sigma)
        self.C = np.eye(n)
        self.pc = np.zeros(n)
        self.ps = np.zeros(n)
        self.gen = 0

    def _eig(self):
        C = np.triu(self.C) + np.triu(self.C, 1).T
        d, B = np.linalg.eigh(C)
        d = np.sqrt(np.maximum(d, 1e-20))
        return B, d

    def ask(self, rng):
        B, d = self._eig()
        return [self.mean + self.sigma * B @ (d * rng.standard_normal(self.n)) for _ in range(self.lam)]

    def tell(self, xs, losses):
        """Minimises losses."""
        order = np.argsort(losses)
        xsel = np.array([xs[i] for i in order[:self.mu]])
        old = self.mean
        self.mean = self.w @ xsel
        B, d = self._eig()
        invsqrt = B @ np.diag(1 / d) @ B.T
        y = (self.mean - old) / self.sigma
        self.ps = (1 - self.cs) * self.ps + math.sqrt(self.cs * (2 - self.cs) * self.mueff) * invsqrt @ y
        self.gen += 1
        hsig = (np.linalg.norm(self.ps) / math.sqrt(1 - (1 - self.cs) ** (2 * self.gen)) / self.chin
                < 1.4 + 2 / (self.n + 1))
        self.pc = (1 - self.cc) * self.pc + hsig * math.sqrt(self.cc * (2 - self.cc) * self.mueff) * y
        art = (xsel - old) / self.sigma
        self.C = ((1 - self.c1 - self.cmu) * self.C
                  + self.c1 * (np.outer(self.pc, self.pc) + (not hsig) * self.cc * (2 - self.cc) * self.C)
                  + self.cmu * art.T @ np.diag(self.w) @ art)
        self.sigma *= math.exp((self.cs / self.damps) * (np.linalg.norm(self.ps) / self.chin - 1))

    def state(self):
        return dict(mean=self.mean.tolist(), sigma=self.sigma, C=self.C.tolist(), pc=self.pc.tolist(),
                    ps=self.ps.tolist(), gen=self.gen, lam=self.lam)

    @classmethod
    def restore(cls, st):
        es = cls(st["mean"], st["sigma"], st["lam"])
        es.C, es.pc, es.ps, es.gen = np.array(st["C"]), np.array(st["pc"]), np.array(st["ps"]), st["gen"]
        return es


# ------------------------------------------------------------------ map panel

def pick_maps(n, seed):
    """n synthetic maps covering ribbons, dense mazes, portal webs and open oceans
    (at most MAX_AREA tiles: a game on a 64x64 with 7 dragons a side takes minutes). Official maps are excluded: tuned
    profiles govern them and the commander stays off there."""
    man = os.path.join(MAPS_DIR, "manifest.csv")
    if not os.path.exists(man):
        sys.exit("training_maps/ missing: run python3 tools/generate_edge_cases.py first")
    rows = [r for r in csv.DictReader(open(man)) if r["file"].startswith("edge_") and r["shape"] != "huge"
            and int(r["w"]) * int(r["h"]) <= MAX_AREA and os.path.exists(os.path.join(MAPS_DIR, r["file"]))]
    rng = random.Random(seed)
    rng.shuffle(rows)
    cats = [
        ("ribbon", lambda r: r["shape"].startswith("ribbon")),
        ("dense maze", lambda r: r["kelp"] == "dense"),
        ("portal web", lambda r: r["portals"] == "dense"),
        ("open ocean", lambda r: r["kelp"] == "zero"),
    ]
    chosen, used = [], set()
    per = [n // len(cats) + (i < n % len(cats)) for i in range(len(cats))]
    for (label, test), k in zip(cats, per):
        pool = [r for r in rows if test(r) and r["file"] not in used]
        for r in pool[:k]:
            used.add(r["file"])
            chosen.append(dict(r, category=label))
    return chosen


# ------------------------------------------------------------------ games

def build(bot, probe):
    r = subprocess.run(["unswbc", "run", "--no-replay", "--seed", "1", probe, bot, bot],
                       cwd=ROOT, capture_output=True, text=True, timeout=900)
    out = r.stdout + r.stderr
    if "wins" not in out and "draw" not in out.lower():
        raise RuntimeError(f"{bot} failed to build/run: {out[-800:]}")


def play(cand, base, mp, seed, cand_team):
    """One game; returns dict(margin, win, traps, rounds) from the candidate's side, or None on a crash."""
    bots = [cand, base] if cand_team == "A" else [base, cand]
    fd, path = tempfile.mkstemp(suffix=".replay", dir=os.path.join(WORK, "tmp"))
    os.close(fd)
    why = ""
    try:
        r = subprocess.run(["unswbc", "run", mp, *bots, "-o", path, "--seed", str(seed), "--no-logs", "--no-draw",
                            "--no-indicator"], cwd=ROOT, capture_output=True, text=True, timeout=1800)
        why = (r.stdout + r.stderr).strip()[-600:]
        if os.path.getsize(path) == 0:
            crash_log(mp, seed, cand_team, f"no replay (exit {r.returncode}): {why}")
            return None
        root = load(path)
        info = parse_map(root.text(0))
        owner = {i: t for i, (t, _, _) in enumerate(info["dragons"])}
        length = {i: ln for i, (_, ln, _) in enumerate(info["dragons"])}
        traps = rnd = 0
        cur = None
        # Lengths tracked as tools/replay_digest.py does: eats, sprints, splits.
        for ev in root.structlist(3):
            kind, b = ev.u16(0), ev.struct(0)
            if b is None:
                continue
            if kind == 0:
                rnd = b.i32(0)
            elif kind == 1:
                cur = b.i32(0)
            elif kind == 3:
                if not b.bit(0) and cur in length:
                    length[cur] += 1
            elif kind == 4:
                did, act = b.i32(0), b.struct(0)
                if did in length and act is not None and act.u16(0) == 0:
                    steps = len(act.u16list(0))
                    if steps > 1:
                        length[did] = max(1, length[did] - (steps - 1))
            elif kind == 10:
                pid, cid = b.i32(0), b.i32(4)
                owner[cid] = "AB"[b.u16(8)] if b.u16(8) < 2 else owner.get(pid, "?")
                length[pid], length[cid] = len(b.structlist(0)), len(b.structlist(1))
            elif kind == 11:
                did = b.i32(0)
                L = length.get(did, 0)
                if (owner.get(did) == cand_team and b.u16(4) in (DEATH_WALL, DEATH_SELF)
                        and L >= COSTLY_TRAP_LEN):
                    # Only the King: the team's longest living dragon (ties count).
                    top = max(l for x, l in length.items() if owner.get(x) == cand_team)
                    traps += L >= top
                length.pop(did, None)
        res = root.struct(4)
        if res is None:
            crash_log(mp, seed, cand_team, f"replay has no result: {why}")
            return None
        winner = "AB"[res.u16(6)] if res.u16(4) == 1 else None
        ta, tb = res.struct(0), res.struct(1)
        longest = {"A": ta.i32(4) if ta else 0, "B": tb.i32(4) if tb else 0}
        opp = "B" if cand_team == "A" else "A"
        return dict(margin=longest[cand_team] - longest[opp], win=int(winner == cand_team),
                    loss=int(winner == opp), traps=traps, rounds=rnd)
    except Exception as e:  # noqa: BLE001 - one bad game must not stop the run
        crash_log(mp, seed, cand_team, f"{type(e).__name__}: {e} | engine: {why}")
        return None
    finally:
        if os.path.exists(path):
            os.remove(path)


def crash_log(mp, seed, team, msg):
    with open(os.path.join(WORK, "crashes.log"), "a") as f:
        f.write(f"{time.strftime('%H:%M:%S')} {os.path.basename(mp)} seed {seed} cand={team}: {msg}\n")


def fitness(results):
    ok = [r for r in results if r is not None]
    wins, losses = sum(r["win"] for r in ok), sum(r["loss"] for r in ok)
    return 100.0 * (wins - losses) + 2.0 * sum(r["margin"] for r in ok) - 100.0 * sum(r["traps"] for r in ok)


# ------------------------------------------------------------------ main loop

def evaluate_generation(genomes, maps, base, jobs, gen):
    cands = []
    for k, g in enumerate(genomes):
        d = os.path.join(WORK, "cands", f"g{gen:02d}_c{k:02d}")
        shutil.rmtree(d, ignore_errors=True)
        shutil.copytree(BOT, d, ignore=JUNK)
        write_genome(d, g)
        cands.append(d)
    probe = os.path.join(ROOT, "maps", "arena.map")
    with ThreadPoolExecutor(jobs) as ex:
        list(ex.map(lambda d: build(d, probe), cands))
    tasks = [(k, m, s, "A" if i == 0 else "B") for k in range(len(cands)) for m in maps
             for i, s in enumerate(SEEDS)]
    done = [0]
    t0 = time.time()

    def run(t):
        k, m, s, side = t
        mp = os.path.join(MAPS_DIR, m["file"])
        r = play(cands[k], base, mp, s, side)
        if r is None:  # transient failures (e.g. out of processes mid-swarm): one retry, then count it
            time.sleep(5)
            r = play(cands[k], base, mp, s, side)
            crash_log(mp, s, side, "retry " + ("succeeded" if r else "FAILED again: counted as crashed"))
        done[0] += 1
        if done[0] % max(1, len(tasks) // 10) == 0:
            el = time.time() - t0
            log(f"    {done[0]}/{len(tasks)} games ({el / 60:.1f} min, ~{el / done[0] * (len(tasks) - done[0]) / 60:.0f} min left)")
        return k, m["file"], s, side, r

    per = [[] for _ in cands]
    with ThreadPoolExecutor(jobs) as ex:
        for k, mf, s, side, r in ex.map(run, tasks):
            per[k].append(dict(map=mf, seed=s, side=side, result=r))
    for d in cands:
        shutil.rmtree(d, ignore_errors=True)
    return per


def export(genome):
    write_genome(BOT, genome)
    log(f"wrote the genome into my_bot/{HEADER}: " + ", ".join(f"{k}={v}" for k, v in genome.items()))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--generations", type=int, default=12)
    ap.add_argument("--population", type=int, default=12)
    ap.add_argument("--maps", type=int, default=25)
    ap.add_argument("--sigma", type=float, default=0.2, help="initial step size in the [0,1] box")
    ap.add_argument("-j", type=int, default=max(1, (os.cpu_count() or 2) - 1))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--resume", action="store_true")
    ap.add_argument("--no-export", action="store_true", help="do not write the result into my_bot/")
    ap.add_argument("--export-only", action="store_true")
    a = ap.parse_args()

    state_path = os.path.join(WORK, "state.json")
    if a.export_only:
        st = json.load(open(state_path))
        export(decode(np.array(st["es"]["mean"])))
        return

    os.makedirs(os.path.join(WORK, "tmp"), exist_ok=True)
    # One run at a time: two runs share cands/ and baseline/ and delete each
    # other's bots mid-game (every game of the victim then fails).
    lock = open(os.path.join(WORK, "run.lock"), "w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        sys.exit("another optimize_macro.py run is using studio_runs/cmaes/ (stop it first)")
    for f in os.listdir(os.path.join(WORK, "tmp")):  # replays left by a killed run
        os.remove(os.path.join(WORK, "tmp", f))
    base = os.path.join(WORK, "baseline")
    if a.resume and os.path.exists(state_path):
        st = json.load(open(state_path))
        es = CMAES.restore(st["es"])
        maps = st["maps"]
        log(f"resuming at generation {es.gen + 1}/{st['generations']}")
        a.generations = st["generations"]
    else:
        for f in ("log.jsonl", "state.json"):
            if os.path.exists(os.path.join(WORK, f)):
                os.remove(os.path.join(WORK, f))
        shutil.rmtree(base, ignore_errors=True)
        shutil.copytree(BOT, base, ignore=JUNK)
        start = read_genome(BOT)
        es = CMAES(encode(start), a.sigma, a.population)
        maps = pick_maps(a.maps, a.seed)
        st = {"generations": a.generations, "maps": maps, "best": None, "history": []}
        with open(os.path.join(WORK, "maps.txt"), "w") as f:
            f.writelines(f"{m['file']}  {m['w']}x{m['h']}  {m['category']}  kelp={m['kelp_frac']} "
                         f"portals={m['portal_pairs']}\n" for m in maps)
        log(f"baseline: snapshot of my_bot/ (genome {start}); {len(maps)} maps: "
            + ", ".join(f"{c} {sum(m['category'] == c for m in maps)}"
                        for c in ("ribbon", "dense maze", "portal web", "open ocean")))
    build(base, os.path.join(ROOT, "maps", "arena.map"))
    rng = np.random.default_rng(a.seed + es.gen)

    while es.gen < a.generations:
        gen = es.gen + 1
        xs = es.ask(rng)
        genomes = [decode(x) for x in xs]
        log(f"generation {gen}/{a.generations}: {len(genomes)} candidates x {len(maps) * len(SEEDS)} games "
            f"(sigma {es.sigma:.3f})")
        per = evaluate_generation(genomes, maps, base, a.j, gen)
        fits, crashes = [], 0
        with open(os.path.join(WORK, "log.jsonl"), "a") as f:
            for k, (g, games) in enumerate(zip(genomes, per)):
                res = [x["result"] for x in games]
                fit = fitness(res)
                crashed = sum(r is None for r in res)
                crashes += crashed
                ok = [r for r in res if r]
                rec = dict(gen=gen, cand=k, genome=g, fitness=fit, games=len(res), crashed=crashed,
                           wins=sum(r["win"] for r in ok), losses=sum(r["loss"] for r in ok),
                           margin=sum(r["margin"] for r in ok), traps=sum(r["traps"] for r in ok))
                f.write(json.dumps(rec) + "\n")
                fits.append(fit)
                log(f"  c{k:02d} fitness {fit:+8.0f}  W{rec['wins']} L{rec['losses']} margin {rec['margin']:+d} "
                    f"traps {rec['traps']}" + (f"  CRASHED {crashed}" if crashed else ""))
                if st["best"] is None or fit > st["best"]["fitness"]:
                    st["best"] = rec
        es.tell(xs, [-f for f in fits])
        mean_g = decode(es.mean)
        st["history"].append(dict(gen=gen, best=max(fits), median=float(np.median(fits)), crashes=crashes,
                                   mean_genome=mean_g, sigma=es.sigma))
        st["es"] = es.state()
        json.dump(st, open(state_path, "w"), indent=1)
        log(f"generation {gen} done: best {max(fits):+.0f}, median {np.median(fits):+.0f}, crashed games {crashes}; "
            f"mean genome now {mean_g}")

    final = decode(es.mean)
    log(f"converged mean genome: {final}")
    log(f"best single candidate: fitness {st['best']['fitness']:+.0f} {st['best']['genome']}")
    if not a.no_export:
        export(final)


if __name__ == "__main__":
    main()
