#!/usr/bin/env python3
"""Autonomous studio: scrim a top ladder bot, digest the replays, let a headless Claude
fix the biggest recurring cause of losses in my_bot/, verify it, submit it, and check on
the real server whether it helped.

One cycle (back to back, paced only by the server's 60 games/hour limit):
  1. play the focus opponent (a top-ladder team, kept for --focus cycles) on every map;
     its last batch only evaluates the previous change, then the next opponent is picked
  2. download + digest every replay (tools/replay_digest.py)
  3. if the previous cycle submitted a change, these games ARE its evaluation: compare
     with the previous batch on the same maps; if worse, reactivate the old submission
     and roll my_bot/ back
  4. `claude -p` gets the digests plus a side-by-side table of both teams' tactics
     (tools/tactics.py), builds one new behaviour in the main code (copying or countering
     the opponent), and proves it locally (tools/local_check.py, tools/death_view.py);
     changes that only edit numbers are rejected
  5. local regression gate against the pre-edit snapshot on every map (catches breakage)
  6. submit, wait for the server build, make it active; the next batch evaluates it

    python3 autonomous_studio.py --budget-total 10     # loop until $10 of claude spend
    python3 autonomous_studio.py --once --no-claude    # just scrim + digest
    python3 autonomous_studio.py --once --battles 261671   # reuse finished battles

Genetic mode (--genetic) never calls claude and never edits the bot's code. Each cycle one
candidate set of numeric knobs (tools/evolve.py: HyperParams and Profile defaults) is
screened locally against the current bot, submitted, and played against a fixed panel of
leaderboard opponents (--ga-opponents teams x --ga-maps maps). Its fitness is compared with
the current bot's on the same panel (re-measured whenever a new panel is drawn, every
--ga-pop candidates); if it beats it by --ga-min-gain it is written into my_bot/ and stays
active, otherwise the previous submission is reactivated. The candidate is the active
submission while its games run, so ranked ladder games in that window play it too.

    python3 autonomous_studio.py --genetic                       # loop forever
    python3 autonomous_studio.py --genetic --ga-opponents 2 --ga-maps 5 --once

What the genetic search plays against (--ga-against; --genetic never calls an AI, and
--no-ai / --no-claude keeps the plain cycle AI-free too):
  ladder  server games vs a panel of leaderboard bots (above)
  self    local games only, no server and no API key: the candidate vs the current bot,
          the anchor bots (past server-proven versions) and any --ga-local-opponents dirs;
          adopted when it beats them by --ga-self-min on the selection seeds and again on
          fresh seeds (--ga-submit-adopted also submits it)
  both    ladder, plus --ga-self-weight x the candidate's local net win rate vs that panel

Every strategy weight is a knob (tools/evolve.py: HyperParams and Profile fields):
    python3 autonomous_studio.py --list-knobs                    # values, ranges, what is tuned
    python3 autonomous_studio.py --genetic --ga-against self --knobs "feed|trade|fan_out"
    python3 autonomous_studio.py --genetic --skip-knobs "^la_" --knob-bounds feed_pull=2000:12000
    python3 autonomous_studio.py --set feed_round=390 --set trade_pickup_reach=2 --list-knobs
Knob settings may also live in studio_runs/knobs.json:
    {"include": "regex", "exclude": "regex", "bounds": {"name": [lo, hi]}, "fixed": {"name": value}}
(--set / "fixed" values are written into my_bot/ and never mutated.)
"""
import argparse
import datetime as dt
import json
import os
import random
import re
import shutil
import subprocess
import sys
import glob
import time
from collections import namedtuple
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait as wait_futures

import requests

ROOT = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(ROOT, "tools"))
from replay_digest import behaviour_fp, digest  # noqa: E402
import tactics  # noqa: E402
import evolve  # noqa: E402
from evolve import Evolver  # noqa: E402

BOT_DIR = os.path.join(ROOT, "my_bot")
RUNS = os.path.join(ROOT, "studio_runs")
NOTES = os.path.join(RUNS, "NOTES.md")
ISSUES = os.path.join(RUNS, "ISSUES.md")
SCOPE = os.path.join(RUNS, "scope.txt")
GRAVEYARD = os.path.join(RUNS, "GRAVEYARD.md")   # changes the server evaluation rolled back
ANCHORS = os.path.join(RUNS, "anchors")          # past server-proven bots, to catch intransitive drift
MAX_ANCHORS = 3
STATE = os.path.join(RUNS, "state.json")
BASE_URL = "https://game.battlecode.au/api/v1"
DONE = {"completed", "failed", "error", "crashed", "cancelled", "canceled", "aborted", "timeout"}
BUILD_JUNK = shutil.ignore_patterns(".unswbc-build", ".DS_Store", "*.bak")
SCORE = {"WIN": 1.0, "DRAW": 0.5, "LOSS": 0.0}
GAMES_PER_HOUR = 60
EVOLVER = None  # set in main() unless --no-evolve: tunes knobs locally whenever we'd otherwise sleep


def idle(seconds):
    """Wait, spending the time on local genetic tuning when enabled."""
    if EVOLVER is None:
        time.sleep(max(0, seconds))
        return
    EVOLVER.run_until(time.time() + seconds)

# margin = our longest dragon minus theirs at the end (the first tiebreak), for finer comparisons
Game = namedtuple("Game", "gid opp opp_id map map_id outcome margin text")


def log(msg):
    print(f"[{dt.datetime.now():%H:%M:%S}] {msg}", flush=True)


# ------------------------------------------------------------------ API

def load_key():
    key = os.environ.get("BATTLECODE_KEY")
    path = os.path.join(ROOT, ".env")
    if not key and os.path.exists(path):
        for line in open(path):
            if line.strip().startswith("BATTLECODE_KEY"):
                key = line.split("=", 1)[1].strip().strip("'\"")
    if not key or not key.startswith("bc_"):
        sys.exit("BATTLECODE_KEY missing or invalid (expected bc_...) in .env or the environment")
    return key


class Api:
    def __init__(self, key):
        self.s = requests.Session()
        self.s.headers["Authorization"] = f"Bearer {key}"

    def call(self, method, path, retry_429=True, **kw):
        for attempt in range(6):
            r = self.s.request(method, BASE_URL + path, timeout=120, **kw)
            if r.status_code == 429 and not retry_429:
                return r  # caller handles it (e.g. the hourly game limit on POST /battles)
            if r.status_code == 429 or r.status_code >= 500:
                wait = int(r.headers.get("Retry-After", 0) or 0) or 10 * (attempt + 1)
                log(f"  {r.status_code} on {path}; retrying in {wait}s")
                time.sleep(wait)
                continue
            return r
        return r

    def get(self, path):
        r = self.call("GET", path)
        r.raise_for_status()
        return r.json()

    def download(self, path, dest):
        # requests drops the Authorization header on the cross-host redirect to
        # the signed storage URL, which the server requires.
        r = self.call("GET", path, allow_redirects=True)
        if r.status_code != 200:
            return False
        with open(dest, "wb") as f:
            f.write(r.content)
        return True


# ------------------------------------------------------------------ state

def load_state():
    try:
        st = json.load(open(STATE))
    except (OSError, ValueError):
        st = {}
    st.setdefault("cycle", 0)
    st.setdefault("last_faced", {})
    st.setdefault("spent_usd", 0.0)
    st.setdefault("game_times", [])   # when each game we queued was requested (quota pacing)
    st.setdefault("focus", None)      # {"id", "name", "cycles"}
    st.setdefault("pending", None)    # submitted change awaiting its server evaluation
    st.setdefault("skip_maps", [])    # map ids won comfortably vs the focus opponent
    st.setdefault("consecutive_reverts", 0)  # stagnation strikes; >= 3 escalates the prompt
    st.setdefault("consecutive_rejects", 0)  # local rejections in a row; every 2 add a strike
    st.setdefault("carryover", [])    # loss digests from a final (evaluation-only) batch, for the next claude run
    st.setdefault("internal_elo", None)
    st.setdefault("peak_internal_elo", None)
    st.setdefault("elo_history", [])  # [{"cycle", "elo", "opp", "delta"}]
    return st


def save_state(st):
    json.dump(st, open(STATE, "w"), indent=1)


def update_elo(current_elo: float, opp_elo: float, outcomes: list, k_base: float = 32.0) -> tuple:
    """
    Computes Elo update over a batch of games against a single opponent.
    outcomes: list of 'WIN', 'LOSS', 'DRAW'
    Returns: (new_elo, delta)
    """
    if not outcomes:
        return current_elo, 0.0

    # Scale K-factor by batch size so large batches don't cause wild swings:
    # effective_k = k_base / sqrt(n)
    effective_k = k_base / (len(outcomes) ** 0.5)

    # Expected score per game against opponent
    expected_per_game = 1.0 / (1.0 + 10.0 ** ((opp_elo - current_elo) / 400.0))

    total_delta = 0.0
    score_map = {"WIN": 1.0, "DRAW": 0.5, "LOSS": 0.0}

    for outcome in outcomes:
        actual = score_map.get(outcome, 0.0)
        total_delta += effective_k * (actual - expected_per_game)

    new_elo = round(current_elo + total_delta, 1)
    return new_elo, round(total_delta, 1)


def slug(name):
    return re.sub(r"[^a-z0-9]+", "_", name.lower()).strip("_")


def sync_maps(api):
    """Write any live server map missing from maps/ so local testing covers it."""
    maps = api.get("/maps")
    live = [m for m in maps if m.get("active", True)]
    added = False
    for m in live:
        path = os.path.join(ROOT, "maps", slug(m["name"]) + ".map")
        if m.get("mapText") and not os.path.exists(path):
            with open(path, "w") as f:
                f.write(m["mapText"])
            log(f"  synced new map {m['name']} -> maps/{os.path.basename(path)}")
            added = True
    if added:
        # Without this the bot never identifies the new map (no map knowledge, no profile).
        r = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "gen_map_db.py")], cwd=ROOT,
                           capture_output=True, text=True)
        log(f"  map_db: {(r.stdout + r.stderr).strip()}")
    return live


def choose_focus(api, me, st, a):
    """Keep one opponent for a.focus cycles so before/after batches are comparable;
    move on early once we beat it (>= half the maps)."""
    f = st["focus"]
    if f and st.get("pending"):
        return f  # the submitted change must be judged against this same opponent first
    if f and f["cycles"] < a.focus and not f.get("beaten") and f.get("reverts", 0) < 2:
        return f
    if f and f.get("reverts", 0) >= 2:
        log(f"  {f['name']} caused {f['reverts']} reverts in a row; rotating early")
    lb = api.get("/leaderboard")
    others = [t for t in lb if t.get("id") != me and t.get("hasBot", True)]
    mine = next((t for t in lb if t.get("id") == me), None)
    if a.elo_band > 0 and mine and mine.get("elo") is not None:
        # teams just ahead of us: close enough that games are competitive and the mistakes are fixable
        my_elo = mine["elo"]
        band = a.elo_band
        pool = []
        while not pool and band <= 400:
            pool = [t for t in others if my_elo < t.get("elo", 0) <= my_elo + band]
            band += 50
        if band - 50 > a.elo_band:
            log(f"  nobody within {a.elo_band} elo above us ({my_elo}); widened to {band - 50}")
        pool = pool or others[:a.top]
    else:
        pool = others[:a.top]
    if f:
        pool = [t for t in pool if t["id"] != f["id"]] or pool
    pool.sort(key=lambda t: st["last_faced"].get(str(t["id"]), 0))
    t = pool[0]
    st["focus"] = {"id": t["id"], "name": t["name"], "rank": t.get("rank"), "elo": t.get("elo"), "cycles": 0}
    st["skip_maps"] = []
    ours = f", we are {mine.get('elo')}" if mine else ""
    log(f"  new focus opponent: #{t.get('rank')} {t['name']} (elo {t.get('elo')}{ours}) from {len(pool)} candidates")
    return st["focus"]


def wait_for_quota(st, n):
    """Sleep only as long as needed for n more games to fit in the rolling hourly limit."""
    now = time.time()
    st["game_times"] = [t for t in st["game_times"] if now - t < 3600]
    over = len(st["game_times"]) + n - GAMES_PER_HOUR
    if over > 0:
        wait = st["game_times"][over - 1] + 3600 - now + 5
        log(f"  hourly game limit: waiting {wait / 60:.1f} min for {n} games to fit")
        idle(wait)
        st["game_times"] = [t for t in st["game_times"] if time.time() - t < 3600]


def plan_batch(st, focus, map_ids, a):
    """Pick the maps to play now. If they don't all fit in the hourly limit, play the most
    critical ones immediately instead of waiting:
      1. the maps a pending map-specific change targets (needed to judge it)
      2. losses/draws vs this opponent, narrowest first (the ones a change can flip)
      3. maps not yet played vs this opponent
      4. narrow wins (could be lost again)
    Only waits if fewer than --min-batch games fit."""
    now = time.time()
    st["game_times"] = [t for t in st["game_times"] if now - t < 3600]
    free = GAMES_PER_HOUR - len(st["game_times"])
    if len(map_ids) <= free:
        return map_ids
    if free < a.min_batch:
        wait_for_quota(st, min(a.min_batch, len(map_ids)))
        free = GAMES_PER_HOUR - len(st["game_times"])
    last = focus.get("last", {})
    targets = set((st.get("pending") or {}).get("scope") or [])
    names = focus.get("map_names", {})

    def priority(mid):
        if slug(names.get(str(mid), "")) in targets:
            return -1000
        r = last.get(str(mid))
        if r is None:
            return 50
        outcome, margin = r
        return abs(margin) if outcome != "WIN" else 100 + margin

    batch = sorted(map_ids, key=priority)[:max(free, 1)]
    log(f"  {free} games free in the hourly limit; playing the {len(batch)} most critical of {len(map_ids)} maps")
    return batch


def sync_quota(api, st):
    """Make the hourly game ledger at least as full as the server's own record. Games queued
    outside this process (another run, the website, a crashed cycle) otherwise go uncounted and
    the server answers 429."""
    try:
        recent = api.get("/battles?limit=200")
    except Exception as e:  # noqa: BLE001 - fall back to the local ledger
        log(f"  could not read battle history for quota sync: {e}")
        return
    now = time.time()
    server = []
    for b in recent:
        if b.get("ranked"):
            continue  # ladder matches aren't requested by us
        try:
            at = dt.datetime.fromisoformat(b["at"].replace("Z", "+00:00")).timestamp()
        except (KeyError, ValueError):
            continue
        if now - at < 3600:
            server += [at] * len(b.get("results") or [])
    local = [t for t in st["game_times"] if now - t < 3600]
    if len(server) > len(local):
        log(f"  quota sync: server shows {len(server)} games in the last hour, ledger had {len(local)}")
        st["game_times"] = sorted(server)
    else:
        st["game_times"] = local


def queue_batch(api, focus, map_ids, st):
    for attempt in range(4):
        wait_for_quota(st, len(map_ids))
        r = api.call("POST", "/battles", retry_429=False,
                     json={"teamId": focus["id"], "ranked": False, "mapIds": map_ids})
        if r.status_code in (200, 201):
            ids = r.json().get("ids", [])
            st["game_times"] += [time.time()] * len(ids)
            st["last_faced"][str(focus["id"])] = time.time()
            log(f"  queued {len(ids)} games vs {focus['name']}")
            return ids
        log(f"  could not challenge {focus['name']}: {r.status_code} {r.text[:150]}")
        if attempt == 3 or r.status_code not in (400, 403, 409, 429):
            break
        if r.status_code == 429:
            # the server's limit is the truth: wait as long as it says (or 5 min), tuning meanwhile
            wait = int(r.headers.get("Retry-After", 0) or 0) or 300
            log(f"  server game limit reached; waiting {wait / 60:.1f} min")
            idle(wait)
        else:
            idle(300)  # e.g. a battle still pending against this opponent
    return []


def wait_for(api, battle_ids, timeout):
    """POST /battles returns one id per game, and each id's detail lists the whole series,
    so fetch one detail per series and skip ids it already covers.

    Polls adaptively: 5 s at first, +4 s per poll up to 20 s. With the evolver on, each wait is
    one evolution step instead (~35 s): a shorter window than a step would just idle the CPU,
    and server batches take minutes anyway."""
    start, interval = time.time(), 5
    while True:
        details, covered = {}, set()
        for b in battle_ids:
            if b in covered:
                continue
            d = api.get(f"/battles/{b}")
            details[b] = d
            covered |= {g["id"] for g in d.get("games", [])}
        pending = [g for d in details.values() for g in d.get("games", []) if g.get("status") not in DONE]
        if not pending:
            return details
        if time.time() - start > timeout:
            log(f"  timed out with {len(pending)} games unfinished; using what finished")
            return details
        wait = next((d.get("wait") for d in details.values() if d.get("wait")), None)
        log(f"  {len(pending)} games still running{f' (queue: {wait})' if wait else ''}")
        if EVOLVER is not None:
            EVOLVER.step()
        else:
            time.sleep(interval)
            interval = min(20, interval + 4)


def harvest(api, details, me, run_dir, map_ids=None):
    """Download + digest every finished game into Game records.

    The series detail already carries what we need: sides are fixed per series (match.teamAId)
    and each game lists its mapName, which map_ids ({name: id}, from /maps) resolves. A game is
    fetched individually only when its map can't be resolved that way."""
    map_ids = map_ids or {}
    os.makedirs(os.path.join(run_dir, "replays"), exist_ok=True)
    games, seen = [], set()
    for bid, d in details.items():
        for g in d.get("games", []):
            gid = g["id"]
            if not g.get("hasReplay") or gid in seen:
                continue
            seen.add(gid)
            map_id = map_ids.get(g.get("mapName"))
            m = d["match"] if map_id is not None else api.get(f"/battles/{gid}")["match"]
            if map_id is None:
                map_id = m["mapId"]
            side = "A" if m["teamAId"] == me else "B"
            opp_is_b = d["match"]["teamAId"] == me
            opp = d["teamBName"] if opp_is_b else d["teamAName"]
            opp_id = d["match"]["teamBId"] if opp_is_b else d["match"]["teamAId"]
            path = os.path.join(run_dir, "replays", f"{gid}.replay")
            if not os.path.exists(path) and not api.download(f"/battles/{gid}/replay", path):
                log(f"  replay {gid} download failed")
                continue
            try:
                text, outcome = digest(path, side)
            except Exception as e:  # noqa: BLE001 - a bad replay should not kill the cycle
                log(f"  could not digest {gid}: {e}")
                continue
            if m is not d["match"] and m.get("log"):
                text += f"\nserver log: {str(m['log'])[:300]}"
            mapname = re.search(r"map=(.+?) \d+x\d+", text)
            fin = re.search(r"final: ME n=\d+ longest=(\d+) .*OPP n=\d+ longest=(\d+)", text)
            games.append(Game(gid, opp, opp_id, mapname.group(1) if mapname else "?", map_id, outcome,
                              int(fin.group(1)) - int(fin.group(2)) if fin else 0,
                              f"### game {gid} on {mapname.group(1) if mapname else '?'} "
                              f"(replay: {os.path.relpath(path, ROOT)}, me={side})\n{text}"))
    return games


# ------------------------------------------------------------------ claude

PROMPT = """You are improving our UNSW Battlecode C++ bot in my_bot/ so it beats top-ladder bots. We lose to them \
for the same few reasons every cycle, and earlier cycles only tuned numbers in the per-map profiles, which did not \
help. Your job is to change HOW the bot plays: introduce new strategies and behaviours in the main code \
(my_bot/main.cpp and the core logic it calls), and copy what the stronger opponent demonstrably does better. \
Changes that only edit numeric parameters are rejected automatically.

## What the opponent does differently
The table below measures both teams' decisions over this batch (same metrics for ME and OPP). Every gap is a \
candidate behaviour to copy or counter, e.g. how often they move toward an enemy head at each length difference, \
where and when they split, whether they sprint and when, how far their heads spread, how often they enter \
unexplored tiles. Use it together with the issue list to decide what to build.

{tactics}

## General vs map-specific changes
You may build either kind, but declare which by writing {scope} before you finish:
- `general`: the all-purpose bot changes; it must help across maps.
- `maps: key1,key2` (keys = maps/ file names, e.g. `stronghold`): a strategy for those maps only. Gate every \
line of it behind `g_strat.on_map("key")` (true only once that exact map is identified) or put it in that map's \
profile code path, so the general bot and every other map play move-for-move identically. The studio verifies \
this with fixed-seed games on every map and rejects the change if any other map's play changed, or if the target \
maps' play didn't. Good uses: a route through a specific maze/portal layout, an opening for a known spawn, a \
map-specific role split.

## Process
1. Choose one behaviour to implement (a new decision rule, planner, role, or tactic in the core logic), aimed at \
the highest-impact recurring issue or opponent advantage. Say which metric it should move.
2. See it before coding:
   - `python3 tools/death_view.py <replay> --me A|B [--dragon ID | -n 3]` draws the board at a death; \
`--round R --at x,y` draws any moment, so you can watch how the opponent handles the same situation.
   - `python3 tools/tactics.py <replay>:A|B ...` recomputes the table above for chosen games.
   - Grep for the relevant functions in main.cpp and read only those. Understand the current decision flow first.
3. Implement it in the main code. Keep every turn well under 25 ms: bounded loops only; after adding per-turn work, \
run one `python3 tools/local_check.py -m big_empty --sandbox` and confirm no timeouts.
4. Prove it: `python3 tools/local_check.py -m <3+ maps incl. where it failed (or the target maps)> --compare {baseline}` (same seeds; \
my_bot vs the pre-edit bot) and `python3 tools/tactics.py` on the new local replays must show the targeted \
behaviour/metric moved the intended way, and results not worse. If not, iterate; if you can't make it work, revert \
your edits. An unproven change is worse than none.
5. A regression gate over all maps runs after you finish, and the next server batch against this same opponent \
decides whether the change is kept, so don't run tools/eval_maps.py.

## Rules
- Don't submit, don't use git, don't edit helper.hpp or anything outside my_bot/ except the two notes files.
- Game rules are at the top of README.md; the owner's observations at the bottom. Read only what you need.
- Bot files: my_bot/main.cpp, map_strategy.hpp, map_profiles.hpp, params.hpp, map_db.hpp (generated: \
`python3 tools/gen_map_db.py`). You may restructure, add functions, or add new files in my_bot/.

## Finish
- Rewrite {issues}: a ranked list (max 12 lines) of recurring root causes / opponent advantages, each with \
status (open / tried cN: result / fixed) and evidence. Keep it accurate; the next cycle starts from it.
- Append to {notes} (max 6 lines, dated, cycle {cycle}): behaviour added, why, local proof numbers.
- Reply with 2-3 sentences: what you built and the proof.

## Graveyard (Banned Tactics - DO NOT REPEAT)
These recent concepts failed server evaluation and were rolled back:
{graveyard_entries}
Do NOT propose tactical variants of the above ideas unless you explicitly solve the stated failure mode.

## Issue list ({issues})
{issue_list}

## Recent notes (most recent last)
{history}

## This cycle: vs {opp} (ladder #{rank}, elo {elo}){eval_note}
{results}

## Digests (games we lost or drew; all digests: {report})
{digests}
"""

ALLOWED = ["Read", "Grep", "Glob", "Edit", "Write",
           "Bash(unswbc run:*)", "Bash(python3 tools/replay_digest.py:*)", "Bash(python3 tools/death_view.py:*)",
           "Bash(python3 tools/local_check.py:*)", "Bash(python3 tools/tactics.py:*)", "Bash(python3 tools/gen_map_db.py:*)"]


def tail(path, n):
    try:
        return "".join(open(path).readlines()[-n:]).strip() or "(none yet)"
    except OSError:
        return "(none yet)"


def run_claude(prompt, run_dir, baseline, a):
    # --strict-mcp-config / --disable-slash-commands / --tools keep MCP servers, skills and unused
    # built-in tools out of the context, roughly halving the fixed per-turn token overhead.
    cmd = ["claude", "-p", prompt, "--model", a.model, "--output-format", "json",
           "--max-turns", str(a.max_turns), "--max-budget-usd", str(a.budget),
           "--permission-mode", "acceptEdits", "--no-session-persistence",
           "--strict-mcp-config", "--disable-slash-commands",
           "--tools", "Read", "Edit", "Write", "Grep", "Glob", "Bash",
           "--allowedTools", *ALLOWED]
    if a.effort:
        cmd += ["--effort", a.effort]
    env = dict(os.environ, STUDIO_BASELINE=baseline)  # tools/local_check.py plays against this by default
    log(f"  running claude ({a.model}, max {a.max_turns} turns, ${a.budget} cap)...")
    out = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=a.claude_timeout, env=env)
    with open(os.path.join(run_dir, "claude.json"), "w") as f:
        f.write(out.stdout)
    if out.stderr.strip():
        with open(os.path.join(run_dir, "claude.stderr"), "w") as f:
            f.write(out.stderr)
    try:
        res = json.loads(out.stdout)
    except ValueError:
        log(f"  claude returned no JSON (exit {out.returncode}): {out.stderr[:300]}")
        return None, 0.0
    cost = float(res.get("total_cost_usd") or 0)
    log(f"  claude done: {res.get('num_turns')} turns, ${cost:.2f}, subtype={res.get('subtype')}")
    if res.get("result"):
        log(f"  claude: {res['result'].strip()[:400]}")
    return res.get("result", ""), cost


# ------------------------------------------------------------------ gate

def snapshot(dest):
    shutil.copytree(BOT_DIR, dest, ignore=BUILD_JUNK)


def restore(src):
    for name in os.listdir(BOT_DIR):
        p = os.path.join(BOT_DIR, name)
        if name in (".unswbc-build", ".DS_Store") or name.endswith(".bak"):
            continue
        if not os.path.exists(os.path.join(src, name)):
            shutil.rmtree(p) if os.path.isdir(p) else os.remove(p)
    shutil.copytree(src, BOT_DIR, dirs_exist_ok=True, ignore=BUILD_JUNK)


SOURCES = (".cpp", ".hpp", ".h", ".c", ".cc", ".hh")


def code_of(path):
    """File content with C/C++ comments and whitespace removed, so comment-only edits don't count."""
    text = open(path, errors="replace").read()
    if path.endswith(SOURCES):
        text = re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S)
    return re.sub(r"\s+", "", text)


def changed(baseline):
    """True if my_bot/ differs from the snapshot in actual code (not just comments/whitespace)."""
    names = lambda d: {os.path.relpath(os.path.join(dp, f), d)  # noqa: E731
                       for dp, dirs, fs in os.walk(d) if ".unswbc-build" not in dp
                       for f in fs if f.endswith(SOURCES) or f == "bot.toml"}
    old, new = names(baseline), names(BOT_DIR)
    if old != new:
        return True
    return any(code_of(os.path.join(baseline, f)) != code_of(os.path.join(BOT_DIR, f)) for f in old)


def parameter_only(baseline):
    """True if every code difference is a changed number (i.e. pure parameter tuning)."""
    norm = lambda path: re.sub(r"\b\d+(\.\d+)?[fFuUlL]*\b", "#", code_of(path))  # noqa: E731
    for dp, _, fs in os.walk(baseline):
        for f in fs:
            if f.endswith(SOURCES):
                b = os.path.join(dp, f)
                m = os.path.join(BOT_DIR, os.path.relpath(b, baseline))
                if not os.path.exists(m) or norm(b) != norm(m):
                    return False
    return not any(f.endswith(SOURCES) and not os.path.exists(os.path.join(baseline, f)) for f in os.listdir(BOT_DIR))


def verify_compiles(bot_dir, timeout=90):
    """Build the bot and play one short local game. Returns (ok, compiler/runtime message)."""
    try:
        r = subprocess.run(["unswbc", "run", "--no-replay", os.path.join(ROOT, "maps", "default_small.map"),
                            bot_dir, bot_dir], cwd=ROOT, capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return False, f"build + short game did not finish within {timeout}s"
    out = r.stdout + r.stderr
    if re.search(r"team [AB] wins|draw", out):
        return True, ""
    errs = [l for l in out.splitlines() if re.search(r"error|fatal", l, re.I)]
    return False, "\n".join(errs[:15] or out.strip().splitlines()[-15:])


def read_scope():
    """None for a general change, else the set of map keys a map-specific change targets."""
    try:
        text = open(SCOPE).read().strip().lower()
    except OSError:
        return None
    if not text.startswith("maps:"):
        return None
    keys = {k.strip() for k in text[5:].replace(" ", ",").split(",") if k.strip()}
    known = {os.path.splitext(os.path.basename(m))[0].lower() for m in glob.glob(os.path.join(ROOT, "maps", "*.map"))}
    return {k for k in keys if k in known} or None


def isolation_check(baseline, a, scope=None):
    """Which maps does the change alter? Plays the old and new bot against the old one with the
    same seeds; local games are deterministic, so differing fingerprints mean changed play.

    General change: stops at the first map whose play changed (that is all we need to know).
    Map-specific change: plays the target maps plus --iso-controls random other maps (0 = all),
    and stops as soon as a control map changes (the change leaks into the general bot)."""
    out = os.path.join(RUNS, "local", "isolation-" + time.strftime("%Y%m%d-%H%M%S"))
    os.makedirs(out, exist_ok=True)
    key = lambda m: os.path.splitext(os.path.basename(m))[0].lower()  # noqa: E731
    all_maps = sorted(glob.glob(os.path.join(ROOT, "maps", "*.map")))
    if scope:
        others = [m for m in all_maps if key(m) not in scope]
        if a.iso_controls and a.iso_controls < len(others):
            others = random.sample(others, a.iso_controls)
        maps = [m for m in all_maps if key(m) in scope] + others
    else:
        maps = all_maps
    for bot in (BOT_DIR, baseline):  # build once each before running in parallel
        subprocess.run(["unswbc", "run", "--no-replay", maps[0], bot, bot], cwd=ROOT, capture_output=True, timeout=600)

    procs, stop = set(), [False]

    def play(task):
        tag, bot, mp, seed = task
        if stop[0]:
            return tag, mp, seed, None
        path = os.path.join(out, f"{tag}-{os.path.basename(mp)}-{seed}.replay")
        p = subprocess.Popen(["unswbc", "run", mp, bot, baseline, "-o", path, "--seed", str(seed), "--no-logs",
                              "--no-draw", "--no-indicator"], cwd=ROOT,
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs.add(p)
        try:
            p.wait(timeout=1200)
        finally:
            procs.discard(p)
        return tag, mp, seed, behaviour_fp(path) if not stop[0] and os.path.exists(path) else None

    tasks = [(tag, bot, m, seed) for m in maps for seed in (11, 12) for tag, bot in (("new", BOT_DIR), ("old", baseline))]
    fps, affected = {}, set()
    with ThreadPoolExecutor(max_workers=3) as ex:
        pending = {ex.submit(play, t) for t in tasks}
        while pending and not stop[0]:
            done, pending = wait_futures(pending, return_when=FIRST_COMPLETED)
            for f in done:
                tag, mp, seed, fp = f.result()
                fps[(tag, mp, seed)] = fp
                other = fps.get(("old" if tag == "new" else "new", mp, seed), "missing")
                if other != "missing" and fp != other:
                    affected.add(key(mp))
                    if not scope or key(mp) not in scope:
                        stop[0] = True  # general: proven to have an effect; scoped: leak found
                        break  # later results in this batch may come from killed games
        if stop[0]:
            for f in pending:
                f.cancel()
            for p in list(procs):
                p.kill()
    return affected


def batch_tactics(games):
    """Side-by-side behaviour table for the whole batch (see tools/tactics.py)."""
    acc = tactics.new_acc()
    for g in games:
        m = re.search(r"\(replay: (\S+), me=([AB])\)", g.text)
        if m:
            try:
                tactics.analyse(os.path.join(ROOT, m.group(1)), m.group(2), acc)
            except Exception as e:  # noqa: BLE001
                log(f"  tactics failed on {m.group(1)}: {e}")
    return tactics.report(acc)


def gate(baseline, a, scope=None):
    """Breakage check: the new bot must build and not clearly lose the all-maps series to the
    old one. Self-play can't show gains against top bots, so the bar is 'not clearly worse';
    the next server batch is the real test."""
    # (the build itself was already checked by verify_compiles)
    # --seed makes each A game and its side-swapped B game share a seed: true mirror pairs,
    # so map asymmetry and pearl luck cancel out instead of biasing the result
    n = a.gate_games if not scope else max(2, a.gate_games * 2)
    cmd = [sys.executable, os.path.join(ROOT, "tools", "eval_maps.py"), BOT_DIR, baseline, "-n", str(n),
           "--seed", str(a.gate_seed)]
    if scope:  # other maps play identically (isolation check), so only the targets can differ
        cmd += ["-m", ",".join(sorted(scope))]
    e = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=3600)
    m = re.search(r"TOTAL W(\d+) L(\d+) D(\d+)", e.stdout)
    if not m:
        return False, "eval failed: " + (e.stdout + e.stderr)[-400:]
    w, l, d = map(int, m.groups())
    report = f"local gate vs previous bot: W{w} L{l} D{d}\n{e.stdout.strip()}"
    if w - l < -a.gate_slack:
        return False, report
    # anchor league: also must not collapse against the latest server-proven bot
    have = anchors()
    if have and not same_code(have[-1], baseline):
        anchor = have[-1]
        e2 = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "eval_maps.py"), BOT_DIR, anchor,
                             "-n", "1", "-m", "default_small,stronghold", "--seed", str(a.gate_seed)],
                            cwd=ROOT, capture_output=True, text=True, timeout=1800)
        m2 = re.search(r"TOTAL W(\d+) L(\d+) D(\d+)", e2.stdout)
        if m2:
            w2, l2, d2 = map(int, m2.groups())
            report += f"\nanchor check vs {os.path.basename(anchor)}: W{w2} L{l2} D{d2}"
            if w2 == 0 and d2 == 0 and l2 > 0:
                return False, (f"REJECTED: regressed against historical anchor {os.path.basename(anchor)} "
                               f"(lost all {l2} games)\n" + report)
    return True, report


# ------------------------------------------------------------------ memory: graveyard, anchors, stagnation

def graveyard_entries(n=5):
    """The last n reverted concepts, verbatim, for the prompt."""
    try:
        text = open(GRAVEYARD).read()
    except OSError:
        return "(none yet)"
    entries = [e.strip() for e in re.split(r"\n(?=- \[CYCLE )", text) if e.strip().startswith("- [CYCLE")]
    return "\n".join(entries[-n:]) or "(none yet)"


def bury(p, verdict_nums, opponent):
    bs, as_, bm, am = verdict_nums
    concept = " ".join((p.get("concept") or "unrecorded change").split())[:300]
    with open(GRAVEYARD, "a") as f:
        f.write(f"- [CYCLE {p['cycle']}] CONCEPT: {concept}\n"
                f"  OUTCOME: Reverted (score {bs:g} -> {as_:g}, margin {bm:+d} -> {am:+d})\n"
                f"  FAILURE LESSON: Local self-play passed, but lost on ladder vs {opponent}. Do not re-implement "
                f"this tactical variant without addressing server death causes.\n")


def anchors():
    """Anchor dirs, oldest first."""
    if not os.path.isdir(ANCHORS):
        return []
    ds = [d for d in os.listdir(ANCHORS) if re.fullmatch(r"anchor_v\d+", d)]
    return [os.path.join(ANCHORS, d) for d in sorted(ds, key=lambda d: int(d.split("_v")[1]))]


def same_code(d1, d2):
    files = lambda d: sorted(f for f in os.listdir(d) if f.endswith(SOURCES))  # noqa: E731
    return files(d1) == files(d2) and all(code_of(os.path.join(d1, f)) == code_of(os.path.join(d2, f))
                                          for f in files(d1))


def add_anchor(src, cycle):
    """Snapshot src as anchors/anchor_v{cycle}; keep the MAX_ANCHORS most recent."""
    os.makedirs(ANCHORS, exist_ok=True)
    have = anchors()
    if have and same_code(have[-1], src):
        return
    dest = os.path.join(ANCHORS, f"anchor_v{cycle}")
    if not os.path.exists(dest):
        shutil.copytree(src, dest, ignore=BUILD_JUNK)
        log(f"  new anchor bot: {os.path.relpath(dest, ROOT)}")
    for old in anchors()[:-MAX_ANCHORS]:
        shutil.rmtree(old, ignore_errors=True)


def strike_local_reject(st):
    """A local rejection (build, number-only, isolation, gate). Two in a row = one stagnation strike."""
    st["consecutive_rejects"] += 1
    if st["consecutive_rejects"] >= 2:
        st["consecutive_rejects"] = 0
        st["consecutive_reverts"] += 1
    save_state(st)


ESCALATION = """================================================================================
CRITICAL ALERT: Tactical micro-patches have stalled ({n} consecutive reverts).
You are FORBIDDEN from adding minor heuristic tweaks or simple if/else condition checks.
You MUST implement ONE of the following fundamental algorithmic upgrades:
  1. VORONOI / TERRITORY PARTITIONING: Multi-source BFS from all snake heads to calculate guaranteed cell control and steer toward safe territory.
  2. FLOOD-FILL TRAP DETECTOR: Check if the chamber size ahead is strictly smaller than dragon length; path around bottlenecks.
  3. 2-PLY MINIMAX / LOOKAHEAD: For adjacent head encounters, simulate all 4 legal enemy moves to guarantee a non-losing collision outcome before stepping.
  4. GLOBAL FLOW-FIELD / HEATMAP: Replace repeated point BFS with a single Dijkstra flow field updated each turn.
Check first whether the bot already has a partial version of the system you pick (Grep main.cpp /
map_strategy.hpp) and build on it rather than duplicating it. The 25 ms/turn limit still applies:
verify with `local_check --sandbox` on big_empty.
Declare which major system you are building in your summary.
================================================================================

"""


# ------------------------------------------------------------------ submit + evaluate

def submit_and_activate(api, name, desc, a, bot_dir=BOT_DIR):
    """Upload bot_dir (my_bot/), wait for the server build, make sure it is the playing version.
    Returns (previous active submission, new submission, error)."""
    prev = next((s for s in api.get("/submissions") if s.get("status") == "active"), None)
    sub = subprocess.run(["unswbc", "submit", bot_dir, "-n", name, "-d", desc],
                         cwd=ROOT, capture_output=True, text=True)
    if sub.returncode != 0:
        return prev, None, "upload: " + (sub.stdout + sub.stderr).strip()[-300:]
    log(f"  uploaded {name}; waiting for the server build")
    start, activated = time.time(), False
    while time.time() - start < a.build_timeout:
        s = next((x for x in api.get("/submissions") if x.get("name") == name), None)
        status = s and s.get("status")
        if status == "active":
            return prev, s, None
        if status == "failed":
            logtxt = api.get(f"/submissions/{s['id']}").get("buildLog") or ""
            return prev, None, "server build failed: " + str(logtxt)[-300:]
        if status == "idle" and not activated:
            api.call("POST", f"/submissions/{s['id']}/activate")
            activated = True
        time.sleep(10)
    return prev, None, "timed out waiting for the server build"


def compare(before, after):
    """Compare only (opponent, map) pairs present in both batches.
    Returns (verdict line, per-game table, before score, after score, before margin, after margin)."""
    key = lambda g: (g.opp_id, g.map_id)  # noqa: E731
    b = {key(g): g for g in before}
    pairs = [(b[key(g)], g) for g in after if key(g) in b]
    rows = [f"    {n.map}: {o.outcome} ({o.margin:+d}) -> {n.outcome} ({n.margin:+d})" for o, n in pairs]
    bs = sum(SCORE[o.outcome] for o, _ in pairs)
    as_ = sum(SCORE[n.outcome] for _, n in pairs)
    bm = sum(o.margin for o, _ in pairs)
    am = sum(n.margin for _, n in pairs)
    verdict = f"score {bs:g} -> {as_:g} of {len(pairs)}, longest-dragon margin {bm:+d} -> {am:+d}"
    return verdict, "\n".join(rows), bs, as_, bm, am


def evaluate_pending(api, st, games, stamp, a):
    """The batch just played ran the change submitted last cycle; keep it or roll it back."""
    p = st["pending"]
    st["pending"] = None
    if not p:
        return ""
    before = [Game(0, "", *g, "") for g in p["games"]]
    if not before or not any(g.opp_id == before[0].opp_id for g in games):
        log("  previous change can't be compared (different opponent); keeping it")
        return ""
    if p.get("scope"):  # a map-specific change can only have changed its target maps
        target = set(p["scope"])
        before = [g for g in before if slug(g.map) in target]
        games = [g for g in games if slug(g.map) in target]
        if not before or not games:
            log("  previous map-specific change's maps weren't played this batch; keeping it")
            return ""
    verdict, table, bs, as_, bm, am = compare(before, games)
    worse = as_ < bs - a.eval_tolerance or (as_ <= bs and am < bm - a.margin_tolerance)
    reverted = False
    if worse:
        api.call("POST", f"/submissions/{p['prev_sub']}/activate")
        if os.path.isdir(p["baseline"]):
            restore(p["baseline"])
        reverted = True
    outcome = "REVERTED (server + local)" if reverted else "kept"
    log(f"  server evaluation of last change: {verdict} -> {outcome}\n{table}")
    focus = st.get("focus") or {}
    opponent = p.get("opponent") or focus.get("name", "?")
    if reverted:
        bury(p, (bs, as_, bm, am), opponent)
        st["consecutive_reverts"] += 1
        focus["reverts"] = focus.get("reverts", 0) + 1
    else:
        st["consecutive_reverts"] = 0
        st["consecutive_rejects"] = 0
        focus["reverts"] = 0
        n = len([g for g in games if any(o.map_id == g.map_id and o.opp_id == g.opp_id for o in before)])
        if n and as_ * 2 >= n and am > 0:  # clear server win: remember this bot as an anchor
            add_anchor(BOT_DIR, p["cycle"])
    with open(NOTES, "a") as f:
        f.write(f"- {stamp} server evaluation of c{p['cycle']} change vs same opponent/maps: {verdict} -> {outcome}\n"
                f"{table}\n\n")
    return (f"\nThese games were played by last cycle's change, which the server evaluation {outcome}: {verdict}. "
            + ("my_bot/ has been rolled back to before it, so the digests show the rejected version."
               if reverted else ""))


# ------------------------------------------------------------------ evolved parameters

def try_evolved(api, st, run_dir, stamp, games, a):
    """Submit the idle-time evolution champion as this cycle's change, if it earned it:
    it must beat the current bot by --evolve-min on the selection seeds AND again on fresh seeds."""
    if EVOLVER is None or a.no_submit:
        return
    champ, knobs = EVOLVER.champion(a.evolve_min)
    if not champ:
        b = EVOLVER.best()
        log(f"  no evolved champion yet (best {b['fitness']:+d} of {b['games']} games)" if b else
            "  no evolved candidates yet")
        return
    log(f"  validating evolved champion (W{champ['w']} L{champ['l']}) on fresh seeds...")
    w, l = EVOLVER.validate(champ["genome"], knobs)
    if w - l < a.evolve_min:
        log(f"  evolved champion failed fresh-seed validation (W{w} L{l}); not adopted")
        champ["failed_validation"] = True  # a lucky pick; let the next best compete
        EVOLVER.save()
        return
    baseline = os.path.join(run_dir, "baseline_bot")
    if not os.path.isdir(baseline):
        snapshot(baseline)
    from evolve import apply as apply_genome
    apply_genome(BOT_DIR, knobs, champ["genome"])
    diff = ", ".join(f"{k[1]} {k[3]:g}->{champ['genome'][k[1]]:g}" for k in knobs
                     if abs(champ["genome"][k[1]] - k[3]) > 1e-9)
    log(f"  adopting evolved parameters (validated W{w} L{l}): {diff}")
    prev, new, err = submit_and_activate(api, f"studio-{stamp}-evo", f"evolved parameters: {diff}"[:300], a)
    if err:
        restore(baseline)
        log(f"  submission failed ({err}); rolled back")
        return
    EVOLVER.adopted()
    with open(NOTES, "a") as f:
        f.write(f"- {stamp} c{st['cycle']} adopted idle-time evolved parameters (local vs previous bot: selection "
                f"W{champ['w']} L{champ['l']}, fresh seeds W{w} L{l}): {diff}\n\n")
    if prev:
        st["pending"] = {"cycle": st["cycle"], "prev_sub": prev["id"], "baseline": baseline, "scope": None,
                         "concept": f"idle-time evolved parameters: {diff}",
                         "opponent": (st.get("focus") or {}).get("name"),
                         "games": [[g.opp_id, g.map, g.map_id, g.outcome, g.margin] for g in games]}
    save_state(st)


# ------------------------------------------------------------------ cycle

def cycle(api, me, a):
    st = load_state()
    st["cycle"] += 1
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M")
    run_dir = os.path.join(RUNS, f"{stamp}-c{st['cycle']}")
    os.makedirs(run_dir, exist_ok=True)
    log(f"=== cycle {st['cycle']} -> {os.path.relpath(run_dir, ROOT)}")

    if st["internal_elo"] is None:
        try:
            server_elo = api.get("/me")["team"].get("elo")
        except Exception:  # noqa: BLE001
            server_elo = None
        st["internal_elo"] = float(server_elo) if server_elo is not None else 1500.0
        st["peak_internal_elo"] = st["internal_elo"]
        log(f"  internal elo initialised at {st['internal_elo']:.0f}")
        save_state(st)

    live = sync_maps(api)
    if a.battles:
        focus = st["focus"] or {"id": None, "name": "?", "cycles": 0}
        battle_ids = a.battles
    else:
        focus = choose_focus(api, me, st, a)
        map_ids = [m["id"] for m in live]
        if a.maps and a.maps < len(map_ids):
            map_ids = random.sample(map_ids, a.maps)
        # maps won comfortably last time vs this opponent are skipped to save the hourly quota
        batch = [m for m in map_ids if m not in st["skip_maps"]] or map_ids
        if len(batch) < len(map_ids):
            log(f"  skipping {len(map_ids) - len(batch)} map(s) already won by >= {a.safe_margin}")
        focus.setdefault("map_names", {}).update({str(m["id"]): m["name"] for m in live})
        sync_quota(api, st)
        batch = plan_batch(st, focus, batch, a)
        battle_ids = queue_batch(api, focus, batch, st)
        save_state(st)
    if not battle_ids:
        log("no battles queued this cycle")
        return True
    details = wait_for(api, battle_ids, a.wait_timeout)
    games = harvest(api, details, me, run_dir, {m["name"]: m["id"] for m in live})
    if not games:
        log("no replays harvested")
        return True

    focus["cycles"] = focus.get("cycles", 0) + 1
    wins = sum(1 for g in games if g.outcome == "WIN")
    # latest known result per map vs this opponent (batches may be partial)
    focus.setdefault("last", {}).update({str(g.map_id): [g.outcome, g.margin] for g in games})
    known = focus["last"].values()
    focus["beaten"] = len(known) >= a.min_batch and sum(o == "WIN" for o, _ in known) * 2 >= len(known)
    st["skip_maps"] = sorted(set(st["skip_maps"]) | {g.map_id for g in games
                                                     if g.outcome == "WIN" and g.margin >= a.safe_margin})
    results = "\n".join(f"- {g.map}: {g.outcome} (longest-dragon margin {g.margin:+d})" for g in games)
    log(f"  {wins}/{len(games)} won vs {focus['name']}\n{results}")
    if focus.get("elo") is not None:
        new_elo, delta = update_elo(st["internal_elo"], float(focus["elo"]), [g.outcome for g in games])
        st["internal_elo"] = new_elo
        st["peak_internal_elo"] = max(st["peak_internal_elo"] or new_elo, new_elo)
        st["elo_history"].append({"cycle": st["cycle"], "elo": new_elo, "opp": focus["name"], "delta": delta})
        log(f"  internal elo {new_elo:.0f} ({delta:+.1f} vs {focus['name']} @ {focus['elo']}), "
            f"peak {st['peak_internal_elo']:.0f}")
        results += f"\n(internal elo now {new_elo:.0f}, {delta:+.1f} this batch; peak {st['peak_internal_elo']:.0f})"
    with open(os.path.join(run_dir, "report.md"), "w") as f:
        f.write(f"# cycle {st['cycle']} vs {focus['name']}\n\n{results}\n\n" + "\n\n".join(g.text for g in games) + "\n")
    eval_note = evaluate_pending(api, st, games, stamp, a)
    save_state(st)

    if a.no_claude:
        return True
    losses = sorted((g for g in games if g.outcome != "WIN"), key=lambda g: (g.outcome == "DRAW", g.margin))
    if (not a.battles and (focus["cycles"] >= a.focus or focus.get("reverts", 0) >= 2
                           or (focus["beaten"] and not losses))):
        # this batch only judged the last change; rotate so the next change starts fresh vs a new opponent.
        # Its losses still get reviewed: they go into the next claude run.
        log(f"  done with {focus['name']} ({'beaten' if focus['beaten'] else f'{a.focus} cycles'}); "
            "rotating opponent next cycle"
            + (f"; carrying {min(len(losses), a.max_digests)} loss digest(s) into the next review" if losses else ""))
        st["carryover"] = [f"(vs {focus['name']}, previous opponent) " + g.text for g in losses[:a.max_digests]]
        save_state(st)
        return True
    if focus["beaten"] and losses:
        log(f"  beat {focus['name']} overall but lost {len(losses)} map(s); reviewing those before rotating")
    carry = st["carryover"]
    if wins == len(games) and not carry and not a.always_improve:
        log("  won every game; skipping claude this cycle")
        try_evolved(api, st, run_dir, stamp, games, a)
        return True
    if a.budget_total and st["spent_usd"] >= a.budget_total:
        log(f"  total budget ${a.budget_total} reached (spent ${st['spent_usd']:.2f}); stopping")
        return False

    baseline = os.path.join(run_dir, "baseline_bot")
    snapshot(baseline)
    # most severe first: losses before draws, then by longest-dragon margin (worst first)
    worst = losses
    digests = "\n\n".join(g.text for g in worst[:a.max_digests])
    if carry:
        digests += ("\n\n## Unreviewed losses from the previous opponent's final batch\n"
                    + "\n\n".join(carry[:3]))
    if len(worst) > a.max_digests:
        digests += (f"\n\n[{len(worst) - a.max_digests} additional game digests omitted for brevity; "
                    f"see {os.path.relpath(os.path.join(run_dir, 'report.md'), ROOT)} for full logs]")
    log("  measuring both teams' tactics...")
    tact = batch_tactics(games)
    with open(os.path.join(run_dir, "tactics.txt"), "w") as f:
        f.write(tact + "\n")
    prompt = PROMPT.format(graveyard_entries=graveyard_entries(5), tactics=tact, scope=os.path.relpath(SCOPE, ROOT), 
        baseline=os.path.relpath(baseline, ROOT), notes=os.path.relpath(NOTES, ROOT),
        issues=os.path.relpath(ISSUES, ROOT), issue_list=tail(ISSUES, 30), history=tail(NOTES, 30),
        cycle=st["cycle"], opp=focus["name"], rank=focus.get("rank", "?"), elo=focus.get("elo", "?"),
        eval_note=eval_note, results=results, digests=digests,
        report=os.path.relpath(os.path.join(run_dir, "report.md"), ROOT))
    if st["consecutive_reverts"] >= 3:
        log(f"  {st['consecutive_reverts']} stagnation strikes: escalating to architectural-overhaul mode")
        prompt = ESCALATION.format(n=st["consecutive_reverts"]) + prompt
    if os.path.exists(SCOPE):
        os.remove(SCOPE)
    st["carryover"] = []  # handed to claude now
    save_state(st)
    try:
        summary, cost = run_claude(prompt, run_dir, baseline, a)
    except subprocess.TimeoutExpired:
        summary, cost = None, 0.0
        log("  claude timed out")
    st["spent_usd"] = round(st["spent_usd"] + cost, 4)
    save_state(st)

    if not changed(baseline):
        log("  claude made no code changes (comment-only edits are ignored)")
        restore(baseline)
        try_evolved(api, st, run_dir, stamp, games, a)
        return True
    ok, err = verify_compiles(BOT_DIR)
    if not ok:
        restore(baseline)
        log(f"  REJECTED: the edited bot does not build/run; rolled back\n{err}")
        with open(NOTES, "a") as f:
            f.write(f"- {stamp} c{st['cycle']} change REJECTED: it does not compile/run:\n"
                    + "\n".join("    " + l for l in err.splitlines()[:6]) + "\n\n")
        strike_local_reject(st)
        try_evolved(api, st, run_dir, stamp, games, a)
        return True
    if parameter_only(baseline) and not a.allow_tuning:
        restore(baseline)
        log("  REJECTED: the change only edits numbers (parameter tuning); rolled back")
        with open(NOTES, "a") as f:
            f.write(f"- {stamp} c{st['cycle']} change REJECTED: it only tuned numeric parameters. "
                    "Build a new behaviour in the main code instead.\n\n")
        strike_local_reject(st)
        return True
    scope = read_scope()
    log(f"  declared scope: {', '.join(sorted(scope)) if scope else 'general'}; checking which maps' play changed...")
    affected = isolation_check(baseline, a, scope)
    log(f"  play changed on: {', '.join(sorted(affected)) or 'no map'}")
    problem = None
    if not affected:
        problem = "the change doesn't alter play on any map with the test seeds"
    elif scope and affected - scope:
        problem = (f"map-specific change for {', '.join(sorted(scope))} also changed play on "
                   f"{', '.join(sorted(affected - scope))}; gate it behind g_strat.on_map(...)")
    elif scope and not affected & scope:
        problem = f"map-specific change doesn't alter play on its target maps ({', '.join(sorted(scope))})"
    if problem:
        restore(baseline)
        log(f"  REJECTED: {problem}; rolled back")
        with open(NOTES, "a") as f:
            f.write(f"- {stamp} c{st['cycle']} change REJECTED: {problem}.\n\n")
        strike_local_reject(st)
        return True
    ok, why = gate(baseline, a, scope)
    with open(os.path.join(run_dir, "gate.txt"), "w") as f:
        f.write(why)
    head = why.splitlines()[0]
    if not ok:
        restore(baseline)
        log(f"  REJECTED ({head}); bot rolled back")
        with open(NOTES, "a") as f:
            f.write(f"- {stamp} local gate REJECTED the c{st['cycle']} change ({head}); rolled back.\n\n")
        strike_local_reject(st)
        try_evolved(api, st, run_dir, stamp, games, a)
        return True
    log(f"  local gate passed ({head})")
    if a.no_submit:
        return True
    desc = (summary or "autonomous studio update").strip().replace("\n", " ")[:300]
    prev, new, err = submit_and_activate(api, f"studio-{stamp}", desc, a)
    if err:
        restore(baseline)
        log(f"  submission failed ({err}); local bot rolled back")
        with open(NOTES, "a") as f:
            f.write(f"- {stamp} server submission failed ({err[:120]}); change rolled back.\n\n")
        return True
    log(f"  submission {new['id']} is live; the next batch vs {focus['name']} evaluates it")
    if prev:
        st["pending"] = {"cycle": st["cycle"], "prev_sub": prev["id"], "baseline": baseline,
                         "scope": sorted(scope) if scope else None,
                         "concept": (summary or "unrecorded change").strip(), "opponent": focus["name"],
                         "games": [[g.opp_id, g.map, g.map_id, g.outcome, g.margin] for g in games]}
    save_state(st)
    return True

# ------------------------------------------------------------------ genetic mode (--genetic)

GA_DIR = os.path.join(RUNS, "ga")
GA_STATE = os.path.join(GA_DIR, "state.json")


def ga_load():
    try:
        return json.load(open(GA_STATE))
    except (OSError, ValueError):
        return {}


def ga_save(g):
    os.makedirs(GA_DIR, exist_ok=True)
    json.dump(g, open(GA_STATE, "w"), indent=1)


def ga_panel_opponents(api, me, a):
    """--ga-opponents teams from the ladder: the elo band just above us, else the top."""
    lb = api.get("/leaderboard")
    others = [t for t in lb if t.get("id") != me and t.get("hasBot", True)]
    mine = next((t for t in lb if t.get("id") == me), None)
    pool = []
    if a.elo_band > 0 and mine and mine.get("elo") is not None:
        band = a.elo_band
        while len(pool) < a.ga_opponents and band <= 400:
            pool = [t for t in others if mine["elo"] < t.get("elo", 0) <= mine["elo"] + band]
            band += 50
    if len(pool) < a.ga_opponents:
        pool += [t for t in others[:a.top] if t not in pool]
    pool = pool[:a.ga_opponents]
    return [{"id": t["id"], "name": t["name"], "elo": t.get("elo")} for t in pool]


def ga_play_panel(api, me, panel, live, run_dir, st):
    """Play every panel opponent on the panel maps. Returns (fitness, games)."""
    ids = []
    for opp in panel["opponents"]:
        ids += queue_batch(api, opp, panel["maps"], st)
        save_state(st)
    if not ids:
        return None, []
    details = wait_for(api, ids, 3600)
    games = harvest(api, details, me, run_dir, {m["name"]: m["id"] for m in live})
    # wins (draw = half) plus a small longest-dragon tiebreak, per game so partial batches compare
    fit = sum(SCORE[g.outcome] + 0.01 * g.margin for g in games) / max(1, len(games))
    return round(fit, 4), games


def ga_local_panel(a):
    """Local opponents for self-play fitness: the current bot, the anchors (past
    server-proven bots) and --ga-local-opponents dirs."""
    panel = [BOT_DIR] + anchors() + [os.path.abspath(d) for d in (a.ga_local_opponents or [])]
    seen, out = set(), []
    for d in panel:
        if os.path.isdir(d) and d not in seen:
            seen.add(d)
            out.append(d)
    return out


def ga_local_maps(a):
    maps = sorted(glob.glob(os.path.join(ROOT, "maps", "*.map")))
    if a.ga_self_maps and a.ga_self_maps < len(maps):
        maps = random.Random(a.ga_self_maps).sample(maps, a.ga_self_maps)  # fixed pick: comparable
    return maps


def local_fitness(cand, a, seeds):
    """(net wins, games) of bot dir cand vs every local panel bot, both sides."""
    jobs = max(1, (os.cpu_count() or 2) - 1)
    net = games = 0
    maps = ga_local_maps(a)
    for opp in ga_local_panel(a):
        res = evolve.score_local(cand, opp, seeds, jobs, maps)
        net += sum(res)
        games += len(res)
    return net, games


def ga_self_cycle(a):
    """--ga-against self: one candidate, scored by local games only."""
    st = load_state()
    st["cycle"] += 1
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M")
    save_state(st)
    g = ga_load()
    base = evolve.code_hash(BOT_DIR) + ":self:" + json.dumps(evolve.CONFIG, sort_keys=True)
    if g.get("base") != base:
        knobs = evolve.discover(BOT_DIR)
        g = {"base": base, "knobs": knobs, "evaluated": [], "gen": 0}
        panel = ga_local_panel(a)
        log(f"=== genetic (self): tuning {len(knobs)} knobs vs {len(panel)} local bots "
            f"({', '.join(os.path.relpath(d, ROOT) for d in panel)}) on {len(ga_local_maps(a))} maps")
    knobs = g["knobs"]
    if not knobs:
        log("  no knobs to tune (check --knobs / --skip-knobs)")
        return False
    genome = evolve.propose(knobs, g["evaluated"], key="fitness")
    cand = os.path.join(GA_DIR, "candidate")
    shutil.rmtree(cand, ignore_errors=True)
    shutil.copytree(BOT_DIR, cand, ignore=BUILD_JUNK)
    evolve.apply(cand, knobs, genome)
    diff = ", ".join(f"{k[1]} {k[3]:g}->{genome[k[1]]:g}" for k in knobs if abs(genome[k[1]] - k[3]) > 1e-9)
    log(f"=== genetic (self) candidate {len(g['evaluated']) + 1}: {diff or 'no change'}")
    net, games = local_fitness(cand, a, tuple(a.ga_self_seeds))
    g["evaluated"].append({"genome": genome, "fitness": net, "games": games, "at": time.time()})
    ga_save(g)
    best = max(e["fitness"] for e in g["evaluated"])
    log(f"  local net {net:+d} over {games} games (best so far {best:+d}, adopt at >= {a.ga_self_min})")
    if net < a.ga_self_min:
        return True
    fresh = tuple(s + 1000 for s in a.ga_self_seeds)
    net2, games2 = local_fitness(cand, a, fresh)
    log(f"  fresh seeds: net {net2:+d} over {games2} games")
    if net2 < a.ga_self_min:
        g["evaluated"][-1]["failed_validation"] = True
        ga_save(g)
        return True
    evolve.apply(BOT_DIR, knobs, genome)
    add_anchor(BOT_DIR, st["cycle"])
    log(f"  ADOPTED into my_bot/: {diff}")
    with open(NOTES, "a") as f:
        f.write(f"- {stamp} genetic (self-play): adopted {diff} (local net {net:+d}/{games}, fresh {net2:+d}/{games2})\n\n")
    if a.ga_submit_adopted and not a.no_submit:
        api = Api(load_key())
        prev, new, err = submit_and_activate(api, f"ga-self-{stamp}", f"self-play genetic: {diff}"[:300], a)
        log(f"  submission failed ({err})" if err else f"  submitted and active ({new and new['id']})")
    ga_save({})
    return True


def ga_cycle(api, me, a):
    st = load_state()
    st["cycle"] += 1
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M")
    run_dir = os.path.join(RUNS, f"{stamp}-ga{st['cycle']}")
    os.makedirs(run_dir, exist_ok=True)
    save_state(st)
    g = ga_load()
    base = evolve.code_hash(BOT_DIR)
    if g.get("base") != base:
        knobs = evolve.discover(BOT_DIR)
        g = {"base": base, "knobs": knobs, "evaluated": [], "panel": None, "gen": 0}
        log(f"=== genetic: new base code; tuning {len(knobs)} knobs against the ladder")
    knobs = g["knobs"]
    live = sync_maps(api)
    sync_quota(api, st)

    # New generation: draw a panel and measure the current bot on it.
    in_gen = [e for e in g["evaluated"] if e.get("gen") == g["gen"]]
    if g["panel"] is None or len(in_gen) >= a.ga_pop:
        g["gen"] += 1
        opps = ga_panel_opponents(api, me, a)
        maps = [m["id"] for m in live]
        maps = random.sample(maps, min(a.ga_maps, len(maps)))
        g["panel"] = {"opponents": opps, "maps": maps}
        names = {m["id"]: m["name"] for m in live}
        log(f"=== genetic gen {g['gen']}: panel {', '.join(o['name'] for o in opps)} on "
            f"{', '.join(names[m] for m in maps)}; measuring the current bot")
        active = next((x for x in api.get("/submissions") if x.get("status") == "active"), None)
        fit, games = ga_play_panel(api, me, g["panel"], live, os.path.join(run_dir, "incumbent"), st)
        if fit is None:
            log("  could not play the panel; retrying next cycle")
            g["panel"] = None
            ga_save(g)
            return True
        g["incumbent"] = {"sub": active and active["id"], "fitness": fit}
        log(f"  current bot: fitness {fit:+.3f} over {len(games)} games")
        ga_save(g)

    # Propose, screen locally, then spend server games.
    genome = evolve.propose(knobs, g["evaluated"], key="delta")
    cand = os.path.join(GA_DIR, "candidate")
    shutil.rmtree(cand, ignore_errors=True)
    shutil.copytree(BOT_DIR, cand, ignore=BUILD_JUNK)
    evolve.apply(cand, knobs, genome)
    diff = ", ".join(f"{k[1]} {k[3]:g}->{genome[k[1]]:g}" for k in knobs if abs(genome[k[1]] - k[3]) > 1e-9)
    log(f"=== genetic gen {g['gen']} candidate {len(in_gen) + 1}/{a.ga_pop}: {diff or 'no change'}")
    self_rate = 0.0
    if a.ga_against == "both":
        net, games = local_fitness(cand, a, tuple(a.ga_self_seeds))
        self_rate = net / max(1, games)
        log(f"  local self-play vs {len(ga_local_panel(a))} bots: net {net:+d} over {games} games")
    if a.ga_prefilter is not None:
        res = evolve.score_local(cand, BOT_DIR, (101,), max(1, (os.cpu_count() or 2) - 1))
        net = sum(res)
        log(f"  local screen vs current bot: W{res.count(1)} L{res.count(-1)} (net {net:+d}, need >= {a.ga_prefilter})")
        if net < a.ga_prefilter:
            g["evaluated"].append({"genome": genome, "delta": -1.0, "gen": g["gen"], "screened_out": True})
            ga_save(g)
            return True
    if a.no_submit:
        log("  --no-submit: stopping before the server games")
        return True
    prev, new, err = submit_and_activate(api, f"ga-{stamp}", f"genetic candidate: {diff}"[:300], a, cand)
    if err:
        log(f"  candidate submission failed ({err})")
        if prev:
            api.call("POST", f"/submissions/{prev['id']}/activate")
        return True
    fit, games = ga_play_panel(api, me, g["panel"], live, run_dir, st)
    inc = g["incumbent"]
    if fit is None:
        log("  candidate's panel games did not run; reactivating the current bot")
        if inc.get("sub"):
            api.call("POST", f"/submissions/{inc['sub']}/activate")
        return True
    delta = round(fit - inc["fitness"] + a.ga_self_weight * self_rate, 4)
    g["evaluated"].append({"genome": genome, "delta": delta, "fitness": fit, "gen": g["gen"], "sub": new["id"]})
    log(f"  candidate fitness {fit:+.3f} vs current {inc['fitness']:+.3f} (delta {delta:+.3f}) over {len(games)} games")
    if delta >= a.ga_min_gain:
        evolve.apply(BOT_DIR, knobs, genome)
        add_anchor(BOT_DIR, st["cycle"])
        log(f"  ADOPTED: written into my_bot/ and left active ({diff})")
        with open(NOTES, "a") as f:
            f.write(f"- {stamp} genetic: adopted {diff} (panel fitness {inc['fitness']:+.3f} -> {fit:+.3f} vs "
                    f"{', '.join(o['name'] for o in g['panel']['opponents'])})\n\n")
        g = {}  # the code hash changed: next cycle starts a fresh population around the new values
    else:
        if inc.get("sub"):
            api.call("POST", f"/submissions/{inc['sub']}/activate")
        log("  not better; current bot reactivated")
    ga_save(g)
    return True


# ------------------------------------------------------------------ main

def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--once", action="store_true", help="run a single cycle")
    p.add_argument("--focus", type=int, default=2,
                   help="batches per opponent: change(s) then a final evaluation batch; rotates early "
                        "if beaten or after 2 reverts in a row (default %(default)s)")
    p.add_argument("--maps", type=int, default=0, help="random maps per batch (0 = all live maps)")
    p.add_argument("--elo-band", type=int, default=50,
                   help="pick opponents rated up to this much above us (0 = use the top ladder instead)")
    p.add_argument("--top", type=int, default=10, help="with --elo-band 0: pick from this many top ladder teams")
    p.add_argument("--battles", type=int, nargs="*", help="reuse these battle ids instead of queueing")
    p.add_argument("--model", default=os.environ.get("STUDIO_MODEL", "sonnet"))
    p.add_argument("--effort", default=os.environ.get("STUDIO_EFFORT", ""), help="claude effort level (low/medium/high)")
    p.add_argument("--max-turns", type=int, default=40)
    p.add_argument("--max-digests", type=int, default=5, help="most severe loss/draw digests put in the prompt")
    p.add_argument("--budget", type=float, default=3.0, help="USD cap per claude run")
    p.add_argument("--budget-total", type=float, default=0, help="stop after this much total claude spend (USD)")
    p.add_argument("--claude-timeout", type=int, default=3600)
    p.add_argument("--wait-timeout", type=int, default=3600)
    p.add_argument("--gate-games", type=int, default=1, help="local games per map per side in the gate")
    p.add_argument("--gate-seed", type=int, default=21, help="base seed for the gate's mirrored game pairs")
    p.add_argument("--iso-controls", type=int, default=2,
                   help="non-target maps sampled to verify a map-specific change stays isolated (0 = all)")
    p.add_argument("--gate-slack", type=int, default=3, help="local gate fails if losses exceed wins by more")
    p.add_argument("--eval-tolerance", type=float, default=0,
                   help="revert if the server batch scores more than this many wins below the previous one")
    p.add_argument("--margin-tolerance", type=int, default=15,
                   help="...or scores no better and the summed longest-dragon margin drops by more than this")
    p.add_argument("--min-batch", type=int, default=3,
                   help="fewest games worth playing; below this, wait for the hourly limit to free up")
    p.add_argument("--safe-margin", type=int, default=5,
                   help="skip maps already won vs the focus opponent by at least this longest-dragon margin")
    p.add_argument("--build-timeout", type=int, default=1200, help="seconds to wait for the server build")
    p.add_argument("--sleep", type=int, default=0, help="extra seconds between cycles (pacing is automatic)")
    p.add_argument("--no-claude", "--no-ai", dest="no_claude", action="store_true",
                   help="never call an AI: scrim + digest (+ idle-time genetic tuning unless --no-evolve)")
    p.add_argument("--no-submit", action="store_true")
    p.add_argument("--allow-tuning", action="store_true", help="accept Claude changes that only edit numbers")
    p.add_argument("--no-evolve", action="store_true", help="just sleep while waiting instead of genetic tuning")
    p.add_argument("--evolve-min", type=int, default=4,
                   help="evolved params must beat the current bot by this many net local wins (twice) to be used")
    p.add_argument("--always-improve", action="store_true", help="call claude even after a clean sweep")
    p.add_argument("--genetic", action="store_true",
                   help="no claude: tune numeric knobs by genetic search scored on server games vs ladder opponents")
    p.add_argument("--ga-opponents", type=int, default=3, help="--genetic: leaderboard teams in the panel")
    p.add_argument("--ga-maps", type=int, default=4, help="--genetic: maps per panel opponent")
    p.add_argument("--ga-pop", type=int, default=6, help="--genetic: candidates per panel (then a new panel)")
    p.add_argument("--ga-min-gain", type=float, default=0.1,
                   help="--genetic: adopt a candidate that beats the current bot by this much panel fitness "
                        "(fitness = mean win score per game + 0.01 x longest-dragon margin)")
    p.add_argument("--ga-prefilter", type=int, default=-2,
                   help="--genetic: skip candidates whose local net wins vs the current bot fall below this")
    p.add_argument("--ga-against", choices=["ladder", "self", "both"], default="ladder",
                   help="--genetic: score candidates on server games vs ladder bots, on local games vs "
                        "itself/anchors/--ga-local-opponents (no server), or both")
    p.add_argument("--ga-local-opponents", nargs="*", default=[],
                   help="extra bot dirs for local self-play fitness (e.g. copies of other bots)")
    p.add_argument("--ga-self-seeds", type=int, nargs="+", default=[101], help="seeds for local fitness games")
    p.add_argument("--ga-self-maps", type=int, default=0, help="maps per local fitness run (0 = all)")
    p.add_argument("--ga-self-min", type=int, default=4,
                   help="--ga-against self: adopt at this local net win margin (and again on fresh seeds)")
    p.add_argument("--ga-self-weight", type=float, default=0.5,
                   help="--ga-against both: weight of the local net win rate added to the ladder delta")
    p.add_argument("--ga-submit-adopted", action="store_true",
                   help="--ga-against self: also submit an adopted candidate to the server")
    p.add_argument("--list-knobs", action="store_true",
                   help="print every numeric knob with its value and tuned range, then exit")
    p.add_argument("--knobs", help="tune only knobs whose name matches this regex")
    p.add_argument("--skip-knobs", help="never tune knobs whose name matches this regex")
    p.add_argument("--knob-bounds", nargs="+", action="extend", default=[], metavar="NAME=LO:HI",
                   help="search range overrides")
    p.add_argument("--set", nargs="+", action="extend", default=[], metavar="NAME=VALUE",
                   help="write these knob values into my_bot/ first, and keep them fixed")
    p.add_argument("--knob-config", default=evolve.KNOB_CONFIG, help="json knob config (see above)")
    p.add_argument("--no-ga-prefilter", dest="ga_prefilter", action="store_const", const=None,
                   help="--genetic: send every candidate to the server")
    a = p.parse_args()
    a.focus = max(2, a.focus)  # the last batch per opponent evaluates only, so 2 is the minimum

    os.makedirs(RUNS, exist_ok=True)
    bounds, fixed = {}, {}
    for spec in a.knob_bounds:
        name, rng = spec.split("=", 1)
        lo, hi = rng.split(":")
        bounds[name] = (float(lo), float(hi))
    for spec in a.set:
        name, val = spec.split("=", 1)
        fixed[name] = float(val)
    evolve.configure(include=a.knobs, exclude=a.skip_knobs, bounds=bounds, fixed=fixed, path=a.knob_config)
    if evolve.CONFIG["fixed"]:
        missing = evolve.set_values(BOT_DIR, evolve.CONFIG["fixed"])
        if missing:
            sys.exit(f"unknown knobs: {', '.join(missing)} (see --list-knobs)")
        log("fixed knobs written into my_bot/: " + ", ".join(f"{k}={v:g}" for k, v in evolve.CONFIG["fixed"].items()))
    if a.list_knobs:
        print("\n".join(evolve.describe(BOT_DIR)))
        return
    if a.genetic:
        a.no_claude = True
    if a.genetic and a.ga_against == "self":
        if not anchors():
            add_anchor(BOT_DIR, 1)
        while True:
            try:
                go = ga_self_cycle(a)
            except KeyboardInterrupt:
                raise
            except Exception as e:  # noqa: BLE001 - keep the loop alive
                log(f"cycle crashed: {e!r}")
                go = True
                time.sleep(10)
            if a.once or not go:
                return
    if shutil.which("claude") is None and not a.no_claude:
        sys.exit("`claude` CLI not found on PATH")
    if not anchors():
        add_anchor(BOT_DIR, 1)
    global EVOLVER
    if not a.no_evolve and not a.genetic:  # in --genetic the ladder GA owns tuning
        EVOLVER = Evolver(log=log)
    api = Api(load_key())
    me = api.get("/me")["team"]["id"]
    log(f"team {me}; model {a.model}")
    while True:
        go = True
        try:
            go = ga_cycle(api, me, a) if a.genetic else cycle(api, me, a)
        except KeyboardInterrupt:
            raise
        except Exception as e:  # noqa: BLE001 - keep the loop alive
            log(f"cycle crashed: {e!r}")
            time.sleep(60)
        if a.once or not go:
            break
        if a.sleep:
            time.sleep(a.sleep)


if __name__ == "__main__":
    main()
