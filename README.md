# fandabot
for unsw battlecode

## Map-specific strategies

Every dragon starts on the **general strategy** (the original bot) and switches
to a **map-specific strategy** as soon as it can prove which map it is on.

| File | What it holds |
| --- | --- |
| `map_db.hpp` | Generated from `../maps/*.map`: size, symmetry, kelp/portal edges, per-tile spawn gaps, spawn points. |
| `map_strategy.hpp` | Detection, full-map knowledge (portal-aware move graph, pearl timers) and the planner. |
| `map_profiles.hpp` | The general profile plus one hand-tuned profile per map. |
| `main.cpp` | The original engine, with small hooks that read the active profile. |

### Detection
Candidates are the known maps with the same width/height. Every turn each
visible tile is checked against each candidate (edge types, whether the tile
spawns pearls, countdown <= max_gap). When exactly one candidate is left the
dragon switches profile (usually on round 0; split children re-detect on their
first turn). Checking continues all game; any contradiction drops the dragon
back to the general strategy. Maps of an unknown size never leave it.

### What a map profile changes
* Full kelp/spawner layout is loaded into the engine, so safety checks see
  walls outside the 7x7 window.
* A planner picks a target using the known spawn timers (including the
  mirror tile's shared countdown) and routes through portals.
* Map tactics, e.g. pit harvesting on stronghold/trauma (enter the one-wide
  fountain corridor, eat, split at the dead end so the child escapes).
* Parameters: split thresholds, head-contact avoidance, kamikaze rules, how
  much to value fountains or our own half.

### Adding or changing maps
1. Put the `.map` file in `../maps/`.
2. `python3 tools/gen_map_db.py` (regenerates `map_db.hpp`).
3. Optionally add a profile in `map_profiles.hpp` (keyed by file name without
   `.map`); without one the map still gets full-map knowledge but uses the
   general parameters.

`tools/mapanalyse.py` prints reachability, portal links and pearl yields per
map; `tools/eval_maps.py BOT OPPONENT` plays every map from both sides.

Note: the hooks inside `main()` sit in the `LOCAL_AI_SANDBOX` block that
`autonomous_studio.py` rewrites; a rewrite that drops them silently turns the
map strategies off (search for `g_strat` / `P.`).
