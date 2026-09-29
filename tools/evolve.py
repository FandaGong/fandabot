#!/usr/bin/env python3
"""Idle-time genetic tuning of my_bot's live numeric knobs, safe to run beside the studio.

Knobs are discovered from the source, so only values the bot actually reads are tuned:
  - HyperParams fields in my_bot/params.hpp that main.cpp reads (g_params.<name>)
  - numeric defaults of `struct Profile` in my_bot/map_strategy.hpp (inherited by every map
    profile unless it overrides them)

Fitness is exact, not noisy: each candidate plays the CURRENT bot on every map from both sides
with fixed seeds (local games are deterministic), scored wins - losses. Candidates never touch
my_bot/; they live in studio_runs/evolve/. When my_bot's code changes (a Claude change is kept
or reverted), the population restarts from the new code.

    python3 tools/evolve.py --minutes 30     # standalone
    python3 tools/evolve.py --status
"""
import argparse
import glob
import hashlib
import json
import os
import random
import re
import shutil
import subprocess
import time
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BOT = os.path.join(ROOT, "my_bot")
WORK = os.path.join(ROOT, "studio_runs", "evolve")
STATE = os.path.join(WORK, "state.json")
SEEDS = (101,)
POP = 8
JUNK = shutil.ignore_patterns(".unswbc-build", ".DS_Store", "*.bak")
# Knobs that default to 0 (feature off in the general profile) need a scale to search;
# these come from the values the map profiles use.
ZERO_BOUNDS = {"head_contact_penalty": (0.0, 12000.0), "head_near_fraction": (0.0, 0.6),
               "plan_weight": (0.0, 700.0), "lookahead_weight": (0.0, 200.0)}
# Ranges the game rules or the judge's CPU limit impose (default: value x 0.5..1.5,
# ints x 0.7..1.3). A turn spending 100M CPU points kills the dragon, so the CPU
# guards are never tuned unless a config asks for them.
RULE_BOUNDS = {"split_len_small": (4, 6), "split_len_mid": (4, 8), "split_len_large": (4, 10),
               "max_units": (24, 60), "king_min_len": (4, 10), "champ_elect_round": (300, 460),
               "feed_round": (320, 480), "split_until_round": (250, 490), "feed_die_dist": (1, 5),
               "trade_up_gain": (1, 4), "trade_pickup_reach": (1, 6), "lookahead_ms": (4.0, 20.0),
               "lookahead_depth": (2, 4), "denial_sprint_max": (2, 3), "tunnel_cooldown": (0, 8),
               "room_harvest_min_pearls": (2, 6), "harpoon_min_pearls": (2, 5), "tunnel_min_pearls": (2, 5)}
NEVER_TUNED = {"cpu_soft_ms", "lookahead_until_ms"}
FIELD = re.compile(r"^(\s*)(int|double)\s+([a-z_0-9]+)\s*=\s*(-?[0-9.]+)\s*;", re.M)
KNOB_CONFIG = os.path.join(ROOT, "studio_runs", "knobs.json")
# What to tune: set by configure() (the studio's flags) or read from KNOB_CONFIG:
#   {"include": "regex", "exclude": "regex",
#    "bounds": {"name": [lo, hi]}, "fixed": {"name": value}}
# fixed values are written into the bot (set_values) and never mutated.
CONFIG = {"include": None, "exclude": None, "bounds": {}, "fixed": {}}


def configure(include=None, exclude=None, bounds=None, fixed=None, path=KNOB_CONFIG):
    """Merge the knob config file (if any) with explicit settings (which win)."""
    cfg = {"include": None, "exclude": None, "bounds": {}, "fixed": {}}
    if path and os.path.exists(path):
        try:
            f = json.load(open(path))
            cfg.update({k: f[k] for k in ("include", "exclude") if f.get(k)})
            cfg["bounds"].update(f.get("bounds") or {})
            cfg["fixed"].update(f.get("fixed") or {})
        except (OSError, ValueError) as e:
            print(f"[evolve] ignoring {path}: {e}")
    if include:
        cfg["include"] = include
    if exclude:
        cfg["exclude"] = exclude
    cfg["bounds"].update(bounds or {})
    cfg["fixed"].update(fixed or {})
    CONFIG.clear()
    CONFIG.update(cfg)
    return CONFIG


def all_fields(bot):
    """{name: (file, type, value)} for every numeric HyperParams / Profile field."""
    out = {}
    params = os.path.join(bot, "params.hpp")
    if os.path.exists(params):
        for _, typ, name, val in FIELD.findall(open(params).read()):
            out[name] = ("params.hpp", typ, float(val))
    ms = open(os.path.join(bot, "map_strategy.hpp")).read()
    block = re.search(r"struct Profile \{(.*?)\n\};", ms, re.S)
    if block:
        for _, typ, name, val in FIELD.findall(block.group(1)):
            out[name] = ("map_strategy.hpp", typ, float(val))
    return out


def set_values(bot, values):
    """Write {name: value} into the bot's knob definitions (any numeric field, tuned or
    not). Returns the names it could not find."""
    fields = all_fields(bot)
    missing = [n for n in values if n not in fields]
    knobs = [(fields[n][0], n, fields[n][1], fields[n][2], 0, 0) for n in values if n in fields]
    apply(bot, knobs, {n: float(v) for n, v in values.items() if n in fields})
    return missing


def code_hash(bot):
    h = hashlib.sha1()
    for p in sorted(glob.glob(os.path.join(bot, "*.[ch]pp"))):
        h.update(re.sub(r"\s+", "", open(p).read()).encode())
    return h.hexdigest()[:16]


def discover(bot):
    """[(file, name, type, value, lo, hi)] for every live numeric knob."""
    main = open(os.path.join(bot, "main.cpp")).read()
    src = "".join(open(p).read() for p in glob.glob(os.path.join(bot, "*.[ch]pp")))
    knobs = []
    params = os.path.join(bot, "params.hpp")
    if os.path.exists(params):
        for _, typ, name, val in FIELD.findall(open(params).read()):
            if re.search(rf"g_params\.{name}\b", main):
                knobs.append(("params.hpp", name, typ, float(val)))
    # Profile fields main.cpp's macro overlay (apply_macro) assigns outright are
    # replaced every turn, so tuning their defaults changes nothing.
    shadowed = set(re.findall(r"\bp\.([a-z_0-9]+)\s*=\s*c\.", main))
    ms = open(os.path.join(bot, "map_strategy.hpp")).read()
    block = re.search(r"struct Profile \{(.*?)\n\};", ms, re.S)
    if block:
        for _, typ, name, val in FIELD.findall(block.group(1)):
            if name in shadowed:
                continue
            if len(re.findall(rf"\b{name}\b", src)) > 1:  # read somewhere besides its definition
                knobs.append(("map_strategy.hpp", name, typ, float(val)))
    # Zero-default fields are read too (e.g. lookahead_weight): offer those with a scale.
    fields = all_fields(bot)
    seen = {k[1] for k in knobs}
    for name, (f, typ, v) in fields.items():
        if name not in seen and v == 0 and name in ZERO_BOUNDS and name not in shadowed and \
                len(re.findall(rf"\b{name}\b", src)) > 1:
            knobs.append((f, name, typ, v))
    cfg = CONFIG
    out = []
    for f, name, typ, v in knobs:
        if name in cfg["fixed"]:
            continue
        if cfg["include"] and not re.search(cfg["include"], name):
            continue
        if cfg["exclude"] and re.search(cfg["exclude"], name):
            continue
        if name in NEVER_TUNED and name not in cfg["bounds"]:
            continue
        if name in cfg["bounds"]:
            lo, hi = map(float, cfg["bounds"][name])
        elif name in RULE_BOUNDS:
            lo, hi = map(float, RULE_BOUNDS[name])
        elif v == 0:
            if name not in ZERO_BOUNDS:
                continue
            lo, hi = ZERO_BOUNDS[name]
        else:
            lo, hi = sorted((v * 0.5, v * 1.5)) if typ == "double" else sorted((v * 0.7, v * 1.3))
            if typ == "int":
                lo, hi = min(lo, v - 1), max(hi, v + 1)
            if "round" in name:  # games last 500 rounds
                hi = min(hi, 500)
        lo, hi = min(lo, v), max(hi, v)  # the current value is always inside
        out.append((f, name, typ, v, lo, hi))
    return out


def describe(bot):
    """Lines listing every numeric knob: value, tuned range or why it is not tuned."""
    tuned = {k[1]: k for k in discover(bot)}
    lines = []
    for name, (f, typ, v) in sorted(all_fields(bot).items(), key=lambda x: (x[1][0], x[0])):
        if name in tuned:
            _, _, _, _, lo, hi = tuned[name]
            state = f"tuned {lo:g}..{hi:g}"
        elif name in CONFIG["fixed"]:
            state = f"fixed at {CONFIG['fixed'][name]:g}"
        elif name in NEVER_TUNED:
            state = "not tuned (CPU guard)"
        else:
            state = "not tuned (unread, overlaid, filtered or 0)"
        lines.append(f"{f:17s} {name:28s} {typ:6s} {fmt(typ, v):>10s}  {state}")
    return lines


def fmt(typ, v):
    return str(int(round(v))) if typ == "int" else f"{v:.6g}"


def apply(bot, knobs, genome):
    """Write genome values into a bot copy (only the knob definitions change)."""
    by_file = {}
    for f, name, typ, *_ in knobs:
        if name in genome:
            by_file.setdefault(f, []).append((name, typ))
    for f, items in by_file.items():
        path = os.path.join(bot, f)
        text = open(path).read()
        for name, typ in items:
            text = re.sub(rf"^(\s*)(int|double)(\s+){name}(\s*)=(\s*)-?[0-9.]+(\s*);",
                          lambda m: f"{m.group(1)}{m.group(2)}{m.group(3)}{name}{m.group(4)}={m.group(5)}"
                                    f"{fmt(typ, genome[name])}{m.group(6)};",
                          text, count=1, flags=re.M)
        with open(path, "w") as fh:
            fh.write(text)


def propose(knobs, evaluated, key="fitness"):
    """Next genome: mutate the best, or tournament + BLX-alpha crossover among the best
    (higher `key` is better), then Gaussian-mutate 2-4 knobs. Mutation shrinks per generation."""
    base = {k[1]: k[3] for k in knobs}
    ev = sorted((e for e in evaluated if not e.get("failed_validation")), key=lambda e: -e[key])
    gen = len(ev) // POP
    sigma = max(0.25, 1.0 - 0.1 * gen)
    if len(ev) < 2 or random.random() < 0.3:
        parent = ev[0]["genome"] if ev and ev[0][key] > 0 else base
        child = dict(parent)
    else:
        top = ev[:max(2, min(len(ev), POP))]
        pa, pb = (max(random.sample(top, min(3, len(top))), key=lambda e: e[key])["genome"] for _ in range(2))
        child = {}
        for _, name, _, _, lo, hi in knobs:
            a, b = pa.get(name, base[name]), pb.get(name, base[name])
            d = abs(a - b)
            child[name] = min(hi, max(lo, random.uniform(min(a, b) - 0.15 * d, max(a, b) + 0.15 * d)))
    for _, name, typ, _, lo, hi in random.sample(knobs, k=min(len(knobs), random.randint(2, 4))):
        v = child.get(name, base[name]) + random.gauss(0, sigma * (hi - lo) / 6)
        child[name] = min(hi, max(lo, v))
    return {k: (round(v) if next(kk[2] for kk in knobs if kk[1] == k) == "int" else round(v, 4))
            for k, v in child.items()}


def score_local(cand, ref, seeds, jobs, maps=None):
    """Play bot dir cand vs bot dir ref on every map in maps/ (or the given .map paths),
    both sides: list of +1/0/-1."""
    maps = maps or sorted(glob.glob(os.path.join(ROOT, "maps", "*.map")))
    for b in (cand, ref):
        subprocess.run(["unswbc", "run", "--no-replay", maps[0], b, b], cwd=ROOT, capture_output=True, timeout=600)

    def play(t):
        mp, seed, cand_is_a = t
        bots = [cand, ref] if cand_is_a else [ref, cand]
        r = subprocess.run(["unswbc", "run", "--no-replay", "--seed", str(seed), mp, *bots],
                           cwd=ROOT, capture_output=True, text=True, timeout=900)
        w = re.search(r"team (A|B) wins", r.stdout + r.stderr)
        return 0 if not w else (1 if (w.group(1) == "A") == cand_is_a else -1)

    tasks = [(m, s, side) for m in maps for s in seeds for side in (True, False)]
    with ThreadPoolExecutor(jobs) as ex:
        return list(ex.map(play, tasks))


class Evolver:
    def __init__(self, log=print, jobs=None):
        self.log = log
        self.jobs = jobs or max(1, (os.cpu_count() or 2) - 1)
        os.makedirs(WORK, exist_ok=True)
        self.st = self._load()

    def _load(self):
        try:
            return json.load(open(STATE))
        except (OSError, ValueError):
            return {}

    def save(self):
        json.dump(self.st, open(STATE, "w"), indent=1)

    def _sync(self):
        """(Re)start the population whenever my_bot's code has changed."""
        h = code_hash(BOT) + ":" + hashlib.sha1(json.dumps(CONFIG, sort_keys=True).encode()).hexdigest()[:8]
        if self.st.get("base") == h:
            return
        knobs = discover(BOT)
        self.st = {"base": h, "knobs": knobs, "evaluated": [], "gen": 0}
        ref = os.path.join(WORK, "reference")
        shutil.rmtree(ref, ignore_errors=True)
        shutil.copytree(BOT, ref, ignore=JUNK)
        self.save()
        self.log(f"  [evolve] new base code; tuning {len(knobs)} live knobs: "
                 + ", ".join(k[1] for k in knobs))

    def _next_genome(self):
        return propose(self.st["knobs"], self.st["evaluated"])

    def _score(self, knobs, genome, seeds):
        """Play genome vs the reference (current bot) on every map, both sides. Returns results."""
        cand = os.path.join(WORK, "candidate")
        shutil.rmtree(cand, ignore_errors=True)
        shutil.copytree(BOT, cand, ignore=JUNK)
        apply(cand, knobs, genome)
        return score_local(cand, os.path.join(WORK, "reference"), seeds, self.jobs)

    def step(self):
        """Evaluate one new candidate (~35 s on 12 cores). Returns its fitness."""
        self._sync()
        knobs = self.st["knobs"]
        if not knobs:
            return None
        genome = self._next_genome()
        res = self._score(knobs, genome, SEEDS)
        fit = sum(res)
        entry = {"genome": genome, "fitness": fit, "games": len(res),
                 "w": res.count(1), "l": res.count(-1), "at": time.time()}
        base = self.st.get("base")
        self._sync()  # base may have changed while we played; then this result is stale
        if self.st.get("base") == base and self.st["knobs"] == knobs:
            self.st["evaluated"].append(entry)
            self.save()
            best = self.best()
            self.log(f"  [evolve] candidate {len(self.st['evaluated'])}: W{entry['w']} L{entry['l']} vs current bot "
                     f"(best so far {best['fitness']:+d})")
        return fit

    def run_until(self, deadline, est=90):
        while time.time() + est < deadline:
            t = time.time()
            self.step()
            est = max(30, time.time() - t)
        rest = deadline - time.time()
        if rest > 0:
            time.sleep(rest)

    def best(self):
        ev = [e for e in self.st.get("evaluated") or [] if not e.get("failed_validation")]
        return max(ev, key=lambda e: e["fitness"]) if ev else None

    def champion(self, min_fitness):
        """The best candidate for the current code if it beat the current bot by min_fitness."""
        self._sync()
        b = self.best()
        return (b, self.st["knobs"]) if b and b["fitness"] >= min_fitness else (None, None)

    def validate(self, genome, knobs, seeds=(202, 303)):
        """Re-test a champion on fresh seeds it was never selected on (guards against lucky picks)."""
        res = self._score(knobs, genome, seeds)
        return res.count(1), res.count(-1)

    def adopted(self):
        """Forget the population after its champion becomes the bot (the code hash changes anyway)."""
        self.st = {}
        self.save()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--minutes", type=float, default=0)
    ap.add_argument("--status", action="store_true")
    a = ap.parse_args()
    ev = Evolver()
    if a.status or not a.minutes:
        ev._sync()
        b = ev.best()
        print(f"{len(ev.st.get('evaluated', []))} candidates evaluated; best: {b and b['fitness']} "
              f"{b and b['genome']}")
        return
    ev.run_until(time.time() + a.minutes * 60)


if __name__ == "__main__":
    main()
