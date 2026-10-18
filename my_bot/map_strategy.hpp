#pragma once
#include "mapspawn.hpp"
// Map detection, full-map knowledge and strategy selection.
//
// Every dragon runs its own copy of this, so detection is repeated per dragon
// (split children included). A dragon starts on the general strategy and
// switches to a map-specific one as soon as exactly one known map is
// consistent with everything it has seen:
//   * the map size must match,
//   * every visible edge must have the same type (open / kelp / portal).
// Pearl timings are NOT part of a map's identity: since the ladder rebalance
// a map may come in variants with the same kelp and portals but completely
// different spawners and gaps. Where pearls spawn and how often is learned
// from what this dragon sees (see observe()), never read from map_db.
// Verification continues every turn; any contradiction drops the dragon back
// to the general strategy for the rest of the game.

#include "helper.hpp"
#include "map_db.hpp"
#include "map_priors.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace mapstrat {

using unswbc::Controller;
using unswbc::Direction;
using unswbc::Game;
using unswbc::Position;

constexpr int kMaxTiles = 64 * 64;
constexpr int kFar = 1 << 20;

struct Point { int x, y; };

// Tunable behaviour. The defaults reproduce the original (general) bot
// exactly; map profiles override only what they need.
struct Profile {
    const char* name = "general";

    // Splitting: minimum length to split off a 2-long child, by team size.
    // Mid-game the length rule and the unit cap were what held splitting
    // back (6 maps, r100-440: 11k turns a 4-7 long worker could not split
    // for length, 6.8k for the 36-dragon cap). The game allows 64; 56 leaves
    // room for the harpoon and evasion splits.
    // Server: in our losses the opp split almost only at 4 and had 40
    // dragons by r300 to our 24.5 (we waited for 5-6 once we had 10+).
    // Always 4 vs 5/6: 100-80 on all maps (Devil, Schooltime 10-2), but
    // Trauma 2-10 (its profile keeps 5/6).
    int split_len_small = 4;   // fewer than 10 dragons
    int split_len_mid = 4;     // 10..23 dragons
    int split_len_large = 4;   // 24+ dragons
    // On open ground (fewer than division_max_area tiles, kelp on under
    // division_max_kelp of the edges) split one sooner at 10+ and 24+
    // dragons: more heads find and finish the opponent (Default 20/20,
    // Autarky 18/20, mostly by elimination). Big maps go to the tiebreak and
    // mazes wall the extra heads in (Schooltime 9/20, Trauma and Portals 8/20).
    int division_max_area = 1500;
    double division_max_kelp = 0.2;
    // Growth splits of a dragon this long halve it (child = len / 2) instead
    // of shedding a 2 (0: always 2). Copied from cheji bt; vs off: always
    // 90-90, first 30 rounds 89-91. Only maps with a long starter change:
    // Slithery 9-3 / 8-4 (its profile turns it on), Autarky 3-9 twice.
    int halve_split_min_len = 0;
    int halve_split_until = 30;    // ...before this round
    int max_units = 56;
    int split_until_round = 443;

    // Combat.
    bool kamikaze = true;              // short dragons may trade themselves for enemy heads
    int kamikaze_min_units = 1;        // ...but only while the team has at least this many dragons
    // Survival: with this many dragons or fewer nobody trades (hunters
    // included) and every dragon keeps away from enemy heads (flee). cheji bt
    // (2122) fell to 2 dragons and recovered; its deaths at <= 5 units were
    // rarely next to our heads, while our last dragons all died head-to-head
    // (eliminated 7/10). 0: off. Self-play vs off: 6 from r0 66-114 (maps
    // starting with 1-3 dragons never traded), 4 from r40 89-91 (it rarely
    // triggers against ourselves; it is for collapses vs stronger bots).
    int survive_units = 0;
    int survive_from_round = 40;   // not before: maps start with 1-3 dragons
    bool survive_flee = true;      // survivors also flee enemy heads
    int min_trade_units(int round) const {
        return round >= survive_from_round ? std::max(kamikaze_min_units, survive_units + 1) : kamikaze_min_units;
    }
    double head_contact_penalty = 659.1;   // cost of ending next to an enemy head (h2h risk)
    double head_near_fraction = 0.1739;   // fraction of that cost for ending two steps away
    int head_contact_min_len = 4;      // shorter dragons are hunters and ignore the penalty
    bool evasion_split = true;         // split (standing still) when an enemy head is adjacent
    // Squeeze (squeeze.hpp): move our body across an enemy head's last exit.
    // On by default (not part of the original bot): 186-170-4 vs the bot
    // without it over 3x120 mirrored games, best on Devil and Schooltime.
    bool squeeze = true;
    int squeeze_trade_max_len = 3;     // longest dragon that may squeeze where the head can ram it
    // Teamwork: score cost of a step onto an allied head's last free exit.
    double ally_cut_penalty = 60000.0;
    bool ally_cut_hard = true;       // taking an ally's last exit is refused, not just penalised
    // Portal locks (main.cpp): a head on a portal mouth announces itself back
    // through the portal. Ally portal head-to-heads 283 -> 13 in 30 self-play
    // games; win rate vs the same bot without it 179-179-2.
    bool portal_locks = true;
    // Bad portals (main.cpp): the first dragon through a portal warns the
    // team off it when the far side is barren or an enemy head waits there.
    bool portal_probe = true;        // step through a portal only after a clear sonar echo from that edge
    // Portal pockets, by bit: 1 no step into a nook inside; 2 / 4 onto a tooth
    // / the tile before it only when nothing else is left (inside); 8 the same
    // outside, at the way out's landing; 16 no wait for an echo with no other
    // way on. Off: the deaths on portal tiles are the price of the harvest.
    // Queen of Spades v the reference bot, 12 games: all bits 2-10 (deaths on
    // portal tiles 19.8 -> 5.8 a game, pearls eaten inside 231 -> 167); bits
    // 1+4+16 5-7 (13.3, 190); bits 1, 16 alone change nothing (6-6). On the
    // ladder the map is 28-2 as it is: we eat 1.7 times what opponents do in
    // those pockets.
    int pocket_airlock = 0;
    bool portal_last_resort = true; // with every other move fatal, through a portal unless an allied head is known to be on its landing (Queen of Spades: no change, 7-5 v 6-6, deaths on portal tiles 20.6 v 19.8)
    bool portal_warnings = true;
    // Dragons this long don't count an unseen portal as a way out (space
    // check and exits): the far side may be blocked.
    int portal_blind_len = 999;  // was 8: with the sonar probe long dragons through portals 35-25, final longest 42.6 v 37.3
    // Ladder Default (cheji bt, 690006): 3-6 of ours sat in the 30-tile
    // portal box top-left r25-60 (children born inside stayed), eating 14
    // pearls by r100 to their 90 in the centre. A pocket is left to its
    // lowest-id head: others value its tiles at pocket_crowd, and do not
    // grow-split inside it. 1.0 = off.
    double pocket_crowd = 0.2;

    // Multipliers on the general engine's score terms.
    double center_rush = 1.205;
    double lane = 1.324;
    double spawner_pull = 1.224;
    double pearl_pull = 0.9619;
    double portal_pull = 1.155;
    double barren_repel = 1.058;

    // Map-knowledge planner (only active once the map is identified).
    double plan_weight = 0;          // score per BFS step of progress toward the target
    // ...times this. At 450 a step the pull was lost in the other terms
    // (they differ by 1000-2000 between directions): on Australia, whose
    // start is a kelp box with only portals out, both teams' planners named
    // the fountain through the portal and the dragons random-walked in the
    // box (server v aAah: 15 pearls by r50 to their 62, 24% of the map ever
    // visited to their 95%).
    double plan_gain = 1.0;
    double fountain_bias = 0.0;        // extra value per unit spawn rate (fast-respawning tiles)
    double enemy_side_value = 1.0;
    // Planner: tiles about equally far (walking) from both spawns are worth
    // up to 1 + contest_bonus until contest_until. Top-4 ladder series
    // (2026-09-30): they ate 1500-1750 pearls by r100 to our 800-1000,
    // taking the middle (Devil vs Stockfish: 105 of the centre block on our
    // side to our 10) while we farmed the flanks.
    // 2.0: 99-79 and 97-81 on the 89 ladder layouts (3.0: 101-77); planner maps only.
    double contest_bonus = 2.0;
    int contest_width = 6;
    int contest_until = 150;     // value multiplier for tiles the enemy reaches first
    // Portal pockets: tiles no spawn can walk to without crossing a portal.
    // Vision stops at portals, so nobody sees into one from outside; until
    // portal_scout_until an unseen pocket tile is worth this many pearls
    // (other unseen tiles: unseen_prior, ~0.1). Queen of Spades: the opp
    // walks into its pocket on round 8 and raids ours by r20-80, while we
    // arrived at r60-150 and found it eaten.
    double portal_pocket_prior = 0.5;
    int portal_scout_until = 150;
    // Learn each spawner on its mirror tile too (pearl beds are symmetric).
    bool mirror_pearls = true;
    // Whose side a tile is on: walking distance (portals included) from the
    // spawns, not straight-line distance.
    bool walk_sides = true;

    // Dead-end corridors: enter when the corridor holds at least this many
    // expected pearls, eat them, then split at the end so the child (the rear
    // segments, facing back out) escapes. 0 disables.
    int pit_harvest_min_pearls = 0;
    // Harpoon (chamber_tactics.hpp): pearls a one-wide dead end must hold
    // before a long worker walks in (its 2-long head is left behind there).
    int harpoon_min_pearls = 3;
    // Tunnels: pearls a one-wide dead end must hold before any dragon goes in
    // on purpose (L + P >= 4 too), and score per pearl beyond the 2 it costs.
    int tunnel_min_pearls = 3;
    int tunnel_min_pearls_short = 2;  // ...for a dragon of 3 or less (2-long workers walked past Trauma's stocked L all game)
    // Turns past its own length a split child walks before it may enter a
    // dead end (tunnel rotation, main.cpp).
    int tunnel_cooldown = 3;
    // Proven trench (main.cpp, dead-end entry): the fresh-child ban is waived for
    // a dead end that has shown this many spawns to this dragon, or has this
    // many tiles stocked or counting down (0: that test is off).
    // 16 Autarky games v v144: trench pearls 336 v 136 a game, entries 110 v
    // 43, 13-3 (Autarky-only tunnel_cooldown 0 gave 228 v 162); all ladder
    // maps 69-63, Trauma's L harvest unchanged. The spawner test does the
    // work: a child is a new process with no memory, and watching 2 spawns
    // takes longer than the ban lasts (events alone changed no game).
    int trench_good_events = 2;
    int trench_good_spawners = 3;
    int trench_return_after = 0;     // rounds out of sight before a proven trench is a target again (0 = off)
    bool trench_return_always = false; // ...even with other pearls to go for (it competes on distance)
    // Fountains (main.cpp): a tile seen refilling within fountain_gap rounds
    // of being eaten is shared over sonar, and a dragon with no pearl of its
    // own in sight walks towards the nearest one (score per step closer).
    int fountain_gap = 4;
    double fountain_pull = 600.0;
    double fountain_scarce_mult = 4.0;       // the pull times up to this on ground with almost no other spawner (1: off); 4 with density 0.20: 57-45 then 57-79 on the ladder maps, weakhold alone 15-5 then 7-13
    double fountain_scarce_density = 0.10;   // ...spawner share of the tiles seen at or above which the factor is 1
    double fountain_scarce_explored = 0.5;   // ...share of the map seen (mirror counted) from which the factor starts to rise
    double tunnel_value = 6000.0;
    // Rooms (room.hpp): enter one-door rooms only with a proven way out and
    // farm them (off: rooms are left to the old space rules), and the score
    // per pearl for entering a safe room.
    bool rooms = true;
    // Never step into a one-tile hole (main.cpp one_tile_hole), nor into a
    // one-wide dead end in sight to its tip with at most dead_end_max_pearls
    // pearls in it (mark_poor_ends).
    bool no_holes = true;
    int dead_end_max_pearls = -1;   // -1: off. 1 kept dragons out of Autarky's trenches and the Maze dead ends: 0-6, 0-6, weakhold 0-6
    double dead_end_poor_rate = 0.0;  // known map: a dead-end branch spawning fewer pearls a round than this is poor
    // Inside a room with no way out on foot, split at once (both parts
    // proven out, the parent walking on behind the child) before any move
    // that counts on a later split (room.hpp plan).
    // No-safe-move shed (main.cpp, 7): a head shut in by its own body keeps
    // the segments up to the one beside it, so the child's first step frees
    // that tile and the head walks on (it kept 2 and died next round).
    // Tower Defense, 48 games each: heads lost the round after a split in
    // the centre 41 -> 18 a game; 33-15 v the bot without the two.
    bool room_split_first = true;
    bool room_progress = true;       // in a room with a pearl, close on it (split-later proof allowed) or leave; never circle
    bool shed_rescue = true;
    // A dragon this long keeps its head piece at the no-safe-move shed
    // (main.cpp, 7; 0: off): it stands still by splitting 2 off its tail when
    // the body in its way is about to leave (at most shed_wait_turns in a
    // row), and a child just born of a shed does not shed again while it has
    // a free tile to step on.
    int shed_wait_len = 0;  // 8: 52-56 on nine big maps, Portals 2-10 and 6-6; a shed child keeps 7 of 24 after 20 rounds (4 of 19 before)
    int shed_wait_turns = 2;
    int long_keep_round = 0;         // from here a dragon of long_keep_len or more enters and harvests no dead end (0: off; the user prefers the head split in chamber_tactics.hpp harpoon)
    int long_keep_len = 10;
    int shed_only_boxed_len = 8;     // a dragon this long sheds only with no free tile to step on (0: Kings only): 57-51 v without on nine big maps, 39-33 v H4 (without: 36-36)
    int reach_outnumbered_len = 0;   // shorter dragons keep out of enemy reach while locally outnumbered, from this length (0: off); 3: 53-67, v H4 35-45 (without: 40-40)
    int queen_walk = 8;              // nest step: moves of walk on wanted behind it (0: off)
    double queen_walk_weight = 20000.0;  // ...per move short
    int queen_crown_leash = 10;      // the crowned queen keeps within this many steps of her spawn (0: off); 56-52, mostly the same games
    bool shed_no_cascade = true;
    double room_value = 6000.0;
    // Portal guillotine: an expendable worker (length <= max_len) camps the
    // exit of a portal that a visibly longer enemy head (by min_gain) stands
    // at. Coming through, it rams our head (an up-trade) or our neck (it dies).
    // Pearl/spawner/frontier distances follow portals to their real exits
    // (identified maps). Off: the old step onto the tile beside a portal edge.
    bool portal_distances = true;
    double guillotine_bonus = 12000.0;
    int guillotine_max_len = 3;
    int guillotine_min_gain = 2;

    // Hunting: score scale for a short (<= 3) dragon closing on an enemy
    // head worth trading (see hunt_target in main.cpp).
    double hunt_pull = 1.0;
    // Pearl pull multiplier while an enemy head is within 4 of us: take the
    // pearls it is also after first.
    double contested_pearl_boost = 1.6;
    // Endgame feed (main.cpp 2b): from feed_round workers walk to the
    // champion (elected from champ_elect_round) and die within feed_die_dist
    // of its head; a champion report counts for champ_memory_rounds.
    // Per map on the ladder layouts: 380/405 beat 360/380 on Autarky 45-23,
    // Default 48-20, Devil 40-28; 420/440 beat 380/405 198-120 on Autarky,
    // Default, Devil, Trophy, Queen. Earlier timing is in the Schooltime
    // (360/380), Slithery/Trauma (280/300) and Portals (240/260) profiles.
    // Slay Queen update (2026-10-01): at round 500 the longer living queen
    // (dragon 0 / 1) wins. See main.cpp 2b: the queen is the champion from
    // queen_grow_round, flees enemy heads (flee_weight x queen_flee_mult),
    // never trades or sheds its head; the others strike the enemy queen.
    bool queen_rules = true;
    double queen_flee_mult = 3.0;
    bool wedge_split = false;         // a long dragon with only a dead end ahead sheds from the tail or splits mid-body (main.cpp 5d)
    int king_units_short = -1;        // no King (long dragon) before r380 while the team is more than this many units short of max_units: small dragons until the cap (-1: off)
    // Unseen maps (no entry in map_db): the layout is learned as it comes
    // into sight (kelp and portal edges, unknown = open) and the planner
    // runs on it at learn_plan_weight a step, valuing ground by what this
    // dragon has seen spawn. Without it an unseen map is played with no
    // planner at all: 19-49 v the same bot with its map knowledge, 29 pearls
    // by r50 to 47. 0: off.
    double learn_plan_weight = 1500.0;
    // ...every dragon scouts its own way: unseen ground within 60 degrees of
    // its bearing (golden angle x id) is worth learn_sector times as much (1: off).
    double learn_sector = 1.0;
    // Zones (known map): the reachable ground is cut into zone_count zones (the same in
    // every process: farthest-point seeds by walking distance); from zone_from each
    // non-queen dragon values its own zone (picked by id) zone_mult times as much.
    // Against the top teams 36-55% of the map went unseen for 30 rounds (theirs 7-14%):
    // every dragon took the nearest ground, nobody the far ground (0: off).
    bool frontier_everywhere = true;  // with no pearl of ours in sight, walk to the nearest unseen / 60-round stale ground on every map
    int spawn_check_min = 3;    // spawners seen before the look-alike check (0: off)
    int spawn_check_pct = 30;   // ...rejected at this share off the map's beds
    bool known_priors = true;  // ...and the map's pearl table
    double known_plan_weight = 1500.0;  // planner on known maps without their own profile (0: off)
    int zone_count = 0;
    double zone_mult = 3.0;
    int zone_from = 60;
    bool learn_tables = true;       // the tables built from a known map (pocket sizes, dead-end depth, corridor widths) are rebuilt from the learned one as it grows
    bool learn_known_base = false;   // the learned map plays with known_base()'s settings
    bool learn_refill = true;        // ...with refill_spots()
    bool learn_pockets = true;       // ...with pocket_appetite()
    // ...finds are passed on (MSG_RICH on one turning beam, and the symmetry
    // on the same beam every other round): a window holding learn_rich_min
    // spawner tiles or more is rich ground; a dragon that has not seen it
    // values the unseen tiles there (0: off).
    int learn_rich_min = 0;
    // ...and on a team that starts with this many dragons or fewer the queen
    // works like the rest (she is half the team): 0 off.
    int learn_queen_works = 2;
    int learn_queen_until = 6;
    int min_gap = 0;                 // a dead end with fewer tiles than this is never entered while there is another way on (0: off)
    bool queen_min_shed = true;      // ...the queen alone sheds 2 (or what frees her own coil), not half
    bool min_shed = false;            // boxed in, the queen, a King or a champion sheds 2, not half or more (18-14, queen alive 19 v 14)
    bool queen_veto = false;          // no queen move ends within reach of an enemy head in sight if a step or standing still does not (main.cpp queen_veto)
    bool queen_room_veto = false;     // ...nor in a space with fewer tiles to walk on than her length + 3 (queen_space), when another step has more
    int queen_alone_units = 2;        // with this many dragons or fewer the queen plays as a worker (0: off)...
    int queen_alone_until = 5;        // ...until the team is this strong again
    bool queen_spin = true;          // the hold keeps the same tiles and takes the most open block (user, 2026-10-09; untested by request)
    bool queen_no_crevice = true;    // the nest gives no pearl bonus on, and keeps off, a tile with two open sides or fewer or one way on
    bool queen_wall = true;          // teammates treat every tile touching the queen's head (corners too) as kelp
    bool queen_hold = true;          // calm, the queen laps a 2 x k block of open tiles instead of wandering (main.cpp, site 5105)
    int queen_hold_meal = 3;         // ...unless a pearl lies this near (she goes and eats it)
    // Switches for the 2026-10-08 changes that had none (each on = as shipped in v171).
    bool ally_portal_ban = false;     // no teammate takes a portal landing within queen_yield_reach of our queen
    bool pit_entry_seen = false;      // a dead end all in sight: enter only if length + pearls lying or due there reaches 4
    bool yield_slope = false;         // the queen berth costs more the nearer (false: the same on every tile within reach)
    bool queen_portal_escape = true; // boxed in, the queen crosses a portal whose far side is known free before shedding
    bool tip_keep2 = false;           // the tunnel rule never leaves a 3-long head at the tip
    bool queen_meal = false;         // capped part of the game: she eats only pearls that are surely hers and keeps them (main.cpp queen_sure_meal)
    int queen_meal_reach = 3;
    int queen_meal_clear = 8;
    int revisit_after = 0;           // no pearl of ours in sight: walk to remembered spawn tiles not seen for this many rounds (0: off)
    double revisit_weight = 0.6;     // ...at this share of a real pearl's pull
    bool queen_sight_dead_end = true; // the queen refuses dead ends and small pockets she can see (no_go), on any map
    int queen_pocket_max = 8;
    // A 6+ long dragon lying from one dead end to another splits mid-body
    // (the wedge rule's third case alone; Prisoners Dilemma's starter). On
    // the ladder that map went 10-8 in the versions whose starter split at
    // round 0 and 1-7 in those where it did not (3-4 units all game against
    // 13-28). The reference bot does not split there and beats the split
    // 2-6 on the r500 tiebreak, so local runs against it understate this.
    bool wedge_mid = true;
    int wedge_mid_until = 40;        // ...in the opening only, and never a champion (all game it halved 10+ long dragons about 24 times a game after r250 on Schooltime: final longest 45 v 74, 1-7)
    bool split_joint = false;        // no growth split while parent and child would share one closed region (alone 30-18 on six maps against 24-24; in the full build 36-32 and 27-41 where the build without it made 38-30 and 30-38; splits with both halves dead on Queen of Spades 1.9 a game v 1.5: no gain, off)
    bool no_follow_dead_end = false; // no step into a closed region a teammate's head is in or beside (child-only: 19-29 on six maps against 24-24, Islands 2-6, Maze 1-7: off)
    int no_follow_cap = 12;
    int no_follow_age = 3;           // ...only for a split child in its first turns (0: every dragon)
    bool corridor_head_on = false;   // no step into a one-wide corridor whose first occupant ahead is a teammate's head
    bool queen_strike = true;
    // Their queen is followed, not only struck on sight: with no queen in
    // sight a team report of her up to queen_follow_age rounds old is the
    // target, at queen_hunt_pull a step (crown_strike_pull, 2500, lost to
    // the pearl and planner terms). Not into a crowd: with queen_crowd or
    // more other enemy heads within 3 of her she is left alone.
    int queen_follow_age = 4;        // 0: on sight only
    int queen_follow_len = 3;        // ...followers this long at most
    int queen_follow_reach = 12;     // ...and this near the report
    double queen_hunt_pull = 5000.0;
    int queen_crowd = 3;
    // Our queen keeps off tiles with a portal edge (either side of a pair):
    // whatever comes through lands on her or beside her unseen. 16 of 152
    // queen deaths in 250 server games were on one.
    double queen_portal_tile = 30000.0;  // nest and general move: penalty; flight: such tiles count as walls (0: off)
    bool queen_last_check = true;    // a single queen step never ends within 2 of an enemy head in sight, or in a corner, when another step does not (queen_safe_step)
    int queen_guard_reach = 4;       // enemy heads this near our queen are hunted by whoever sees both
    int queen_escape_reach = 6;      // an enemy head this near: the queen runs with its free steps (0 = off)
    int queen_len_cap = 2;           // 0: she eats what she finds from the start (user: no avoiding pearls). 2 until r250 before; uncapped with standby 999: 19-13, queen alive 18 v 14, final length 5.1 v 2.5
    int queen_cap_until = 250;        // -1: the map's feed_round. From here she eats what she finds (uncapped from the start: alive at r250 in 78 games v 94)
    int queen_late_cap = 0;          // ...and past this + 4 afterwards (12: a 10-long queen shut itself in a Maze nook)
    int queen_final_round = 455;     // from here no cap: with both queens alive the longer one wins (lost 6 v 8 and 3 v 12)
    int queen_cap_slack = 2;         // the tail is dropped at cap + slack
    double queen_full_pearl_penalty = 20000.0;  // nest step onto a pearl when she is not hungry
    // Crowned queen (main.cpp 2b): from this round the queen is the champion
    // itself and the team feeds it (-1: the map's champ_elect_round, 0: never,
    // the nest to the end). Self-play v the build without, 48 games on 12
    // maps: from the election round 18-30 (queen alive 17 v 31: too long
    // exposed), from 430 25-23, from 430 with the minimum length 26-22, the
    // queen alive 24 v 25 and 8.1 v 3.2 long on average (15-45 in a third).
    int queen_crown_round = 430;
    int queen_seek_from = 0;         // from here dragons that cannot hear her walk to her last place / spawn and feed her (0 = off); v v135: 350 44-58, feed_round 46-56, 450 47-55 (55-47 v H4)
    int queen_feed_from = 0; // the team feeds the queen (nest, uncapped) from this round (0: from the crown). Mostly inert while her beacon rarely reaches the team (beacon_every_turn 0); with the beacon on, 0 is better
    int queen_crown_min_len = 5;     // shorter: it keeps to the nest (uncapped, fed) until it has grown
    int queen_yield_reach = 5;       // the others keep this far from our queen's head
    double queen_yield_penalty = 40000.0;
    int queen_alert_reach = 9;       // the nest keeps this far from the last enemy the team reported
    int queen_alert_age = 12;
    bool queen_nest = true;          // 5q nest policy (see main.cpp)
    // Schooltime 11-3 and 24-8, Devil 7-7 and 23-13, Trauma 9-5 and 18-18
    // (the only maps where a free 4-long queen starts).
    bool queen_open_split = true;   // off 2026-10-08 (user: the queen never splits in half; she eats now). Was: a 4-long queen gives 2 to the workforce on round 0
    // 5r: dragons this long run from enemy heads with the flight search (0 = off).
    // Reach rule (main.cpp): a dragon this long never ends its turn where a
    // visible enemy head can step onto it next turn (0 = off).
    int reach_min_len = 6;
    int reach_cap = 6;
    bool reach_flee = true;          // already in reach: the escape search runs for any length under the rule
    int reach_flee_paid = 2;         // segments it may pay to get clear
    int long_flee_min_len = 12;      // top 3: rams on our 12+ dragons 21 -> 15 per 30 games (8 with margin 2 lost 64-76 locally)
    int long_flee_margin = 2;        // an enemy head can stand on ours within this many turns
    int long_flee_turns = 3;
    double long_flee_pearl = 4000.0; // per pearl eaten on the way out
    int long_flee_memory = 2;        // rounds a sighting counts
    // 5c: the sprint search's depth and node budget (free steps grow with length).
    int sprint_search_depth = 5;
    int sprint_search_nodes = 3000;
    // Flight search (pursuit.hpp): with an enemy head able to reach the queen
    // within queen_search_margin turns, it plays queen_search_turns of its own
    // turns forward against every enemy head it remembers.
    bool queen_search = true;
    int queen_search_turns = 3;
    int queen_search_margin = 4;
    int queen_search_memory = 4;     // rounds a sighting stays a threat
    double queen_look_weight = 1.0;  // the nest adds each step's three-turn value (0 = off)
    // Pockets of the known map (pursuit::enclosure): the queen keeps out of
    // regions with one door and fewer than queen_trap_size tiles.
    int queen_trap_size = 24;
    double queen_trap_weight = 4000.0;  // per tile short (0 = off)
    double queen_corridor_penalty = 20000.0;  // a tile with two open sides or fewer (a one-wide corridor)
    bool queen_nest_portals = true;  // with no other step the nest crosses a portal whose landing is known and free
    int enemy_memory = 12;           // rounds an enemy head is remembered
    // Hunt paths: assassins and crown strikers walk the real way to their
    // target (through portals, round kelp) and follow a report hunt_memory
    // rounds.
    bool hunt_paths = true;
    int hunt_memory = 6;             // 20 lost Slithery 10-18 to v108 (stale reports drew every assassin); 6: 16-12
    // Spawn priors (map_priors.hpp): which tiles spawn, and how fast, on each
    // ladder map. The planner values unseen tiles by them, and ground that
    // never spawns counts as seen and barren from round 0.
    // Per map (140 games each vs the same bot without, faithful ladder pool):
    // on for Prisoners Dilemma (10-4, 11-3), Devil (9-5), Default (8-6),
    // Schooltime and Slithery (a third more pearls by round 100), Portals
    // (9-5, 8-6); off where it lost: Trophy (2-12, 6-8: both dragons queue
    // at the cup's portal and skip the handles), Trauma (4-10, 6-8), Queen
    // of Spades and Autarky (even).
    bool spawn_priors = false;
    bool map_dead_ends = false;      // steps deeper into a dead-end branch of the known map count as a cul-de-sac
    // Feeders within feed_leave_radius of the champion do not eat (0 = off).
    int feed_leave_radius = 8;       // 77-63 and 74-66 vs without; final longest 21.6 v 19.7
    double feed_leave_penalty = 15000.0;
    double late_arrival_value = 1.0;  // planner value of ground an enemy starter reaches late_arrival_margin sooner (1 = off)
    int late_arrival_until = 40;
    int late_arrival_margin = 3;
    int prior_window = 40;
    // Opening book (maps with priors): the richest open_zones places on the
    // map (spawns a round within open_radius steps on foot, at least
    // open_spacing apart) are shared out among our starters, nearest pair
    // first: one to each portal pocket, the rest in proportion to the
    // zones' worth. Every starter walks
    // straight to its own until it is open_arrive steps away or round
    // open_until. Every dragon works the same table out from the map file,
    // so nothing is said. Without it all of them named the same nearest
    // pocket and the team was still round its spawn at r40 (Australia v dev
    // test 1: their heads in both fields by r20, ours 0-3 there at r60).
    int open_zones = 0;
    int open_until = 70;
    int open_arrive = 3;
    int open_spacing = 8;
    int open_radius = 6;             // a zone's worth: spawns a round within this many steps on foot
    double open_min_share = 0.2;     // ...of the richest zone's, or it is no zone
    double open_away = 0.25;         // once there, ground outside the zone is worth this much until open_until
    int prior_hot = 6;               // rate x4 per 100 rounds from which a tile is preloaded as a spawner
    int queen_nest_max_start = 10;   // a queen that starts longer is a prisoner: legacy play
    int prisoner_release_len = 0;    // ...until it is this short (0 = never)
    bool queen_yield = true;         // the others keep 2 clear of our queen's head, all game
    // Countdowns in sight: a spawn fails under a body, so a step onto a tile
    // due within our length costs smother_penalty (0: the old +15000 for a
    // countdown of 1); a tile due by the time we reach it is a pearl target.
    double smother_penalty = 12000.0;
    int smother_max = 8;
    bool soon_pearls = true;
    int soon_max = 6;
    int soon_wait = 3;              // a tile due this many rounds after we could reach it is still a target (we wait beside it)
    bool queen_berth = true;        // ...and never step onto a tile beside it (hard rule, feeders too)
    int queen_berth_dist = 1;       // ...within this many steps of her head; 2: 31-41 on nine maps and no fewer queens shut in (19 v 17)
    // Her flight and reach rule allow every hunter queen_reach_bonus steps
    // more (a pearl on its way) and up to queen_max_burst paid steps (was 3:
    // an 8-long killed ours from 8 steps). V the hunter sparring bot H4
    // 28-20 (v126 22-26), our queen rammed 11 v 13 times.
    int queen_reach_bonus = 1;
    int queen_max_burst = 8;
    int queen_stall_round = 470;     // from here a boxed queen sheds 2 a turn to outlast the clock
    // The queen keeps to ground far (walking) from the enemy's spawns:
    // score per step of distance, up to queen_home_cap steps.
    double queen_home_pull = 400.0;
    int queen_home_cap = 30;

    // Enemy intel (MSG_ENEMY_INTEL): every enemy head we see goes out by
    // sonar with its id, place and length (exact when all of it was in
    // sight); teammates keep the longest estimate per id, so a dragon that
    // sees only a head knows how long the body behind it is.
    // Timed space: the safety flood fill counts a body tile as open once the
    // segment will have left by the time we get there (was: every body a wall).
    // 1: everywhere (46-56 v v136: dragons crowd into tight spots), 2: only
    // to choose the step when every move was refused, 0: off.
    int timed_space = 2;
    // Walk lookahead: moves searched ahead for a way on from each step (0: off).
    // A step with none is refused when another step has one; between two
    // short walks each move of difference costs walk_short_penalty.
    int walk_lookahead = 8;
    double walk_short_penalty = 20000.0;
    // A growth split needs this long a walk on for the child (0: off).
    int split_child_walk = 0;
    // ...and this long a walk on for the part that stays (0: off).
    // The walk grows on the pearls it steps on, and a dead end beside our
    // own body is a way on through the shed (main.cpp walk_depth).
    // Both off: on Tower Defense they halve the heads lost after a split
    // again (18 -> 7 a game) but hold back a third of the growth splits;
    // 19-29 v the bot without them, 25-23 v the one before (it: 33-15).
    int split_parent_walk = 0;
    bool walk_growth = false;
    // The crown beacon goes out on every turn, not only turns that reach the
    // general move; our queen's reports are relayed up to queen_max_hops.
    // 2: every dragon sends it on every turn (v137: 24-78 v the top three
    // against ~31% before, though 114-90 v v136 locally); 1: only the queen
    // herself on every turn (her nest and flight turns end early); 0: off.
    // Server v the top three (51 games each): v136 17 and 16 wins; mode 2 (v137) 11 and 13; mode 1 (v138) 9.
    int beacon_every_turn = 2;
    bool default_info_beam = false;  // ...and without a beacon, pearls / the last enemy on turns ending early (48-54 v v137)
    int queen_max_hops = 12;
    // Hearing the queen is not obeying her: her reports get their own record,
    // the longest other dragon still crowns itself (standby champion) and
    // the team feeds the queen while she is heard of within queen_alive_age,
    // the champion only once she is gone.
    bool split_champion = true;
    int queen_alive_age = 30;
    // 10 alone 51-51 v v141; with the leash 58-44.
    int standby_min_len = 10;        // with the queen heard nobody else stands as champion: long dragons feed her first (10 before)
    bool enemy_intel = true;
    int intel_memory = 25;           // rounds a length estimate is trusted
    bool intel_trust_sight = false;   // an enemy wholly in view keeps the length we see
    int intel_len_age = 1000;           // rounds a longer length from an earlier sighting outlives a partial one
    // The five knobs above (trade_guard_max_len 4, strike_count_paid, strike_feeder_free
    // off, strike_sure_len, intel_len_age 3 / intel_trust_sight) cut long-on-short
    // rams 167 -> 13 per 88 games but every combination lost to v147 in self-play
    // (40-47, 37-51, 38-50, 38-50, 35-53): with them we start 26 head-to-heads a
    // game instead of 41. Left at the v147 values.
    // Trade strike (5t): land on any enemy head this turn's free steps plus
    // paid steps reach, when what it is worth beats what we lose:
    // their length - ours, half the drops for whoever is nearer them, their
    // queen, their longest late on, a head near our queen.
    bool trade_strike = true;
    // Any dragon but our queen lands on their queen's head when this turn's
    // free and paid steps (down to 2 long) reach it (main.cpp, before 5t).
    bool queen_kill = true;
    // Excursion: a worker with none of the pearls in sight to itself walks the
    // real way (known map) towards the rich ground (ladder spawn rate at least
    // rich_frac of the best), rich_pull per step, until rich_until. Tower
    // Defense: in 7 of 15 server games no dragon of ours left the spiral box
    // by r120 while theirs held the centre 8-17 strong.
    double rich_pull = 0.0;
    double rich_frac = 0.75;          // rich = spawn rate in the top quarter of spawning tiles
    int rich_until = 150;
    // v v140: 54-48 (queen fled into a 7-tile pocket on Australia, a King into an 8-tile U on Trauma).
    bool flee_room_len = true;      // flight search: ending with less room than our body counts as boxed
    // v v140: 56-46 alone (multi-step turns 8-15% -> 26-29%; the top teams ~50%); Portals 2-4 and 0-6, off there.
    double split_max_density = 1.0;  // no growth split when this share of the tiles in sight hold our own dragons (1 = off)
    double short_one_exit_penalty = 0.0;  // a 2-4 long dragon stepping onto a tile with at most one onward exit (0: the old 143)
    int tree_pocket_len = 3;         // dragons up to this long are kept out of loop-free pockets (was 3 only)
    int tree_pocket_pearls = 0;      // ...unless the pocket holds this many pearls (0: only length + pearls >= 4)
    bool free_travel = true;
    bool free_travel_explore = true;   // ...and with no pearl in sight, straight on for the remaining free steps (edge maps: multi-step turns 38% -> 56%, +3% pearls; ladder maps 50-52 v v142)        // after the chosen step, spend the remaining free steps along the path to our nearest pearl / champion
    bool trade_strict = true;        // (edge maps 25-18, ladder maps 54-48 v the build without) ordinary-move trades only for their queen, a head trade_strict_gain longer, or drops a teammate reaches first
    int trade_strict_gain = 4;
    int trade_short_len = 0;         // a dragon this short also trades onto any longer head (0 = off)
    int grow_from_round = 0;         // growers (main.cpp, growth split): 0 = off
    int grow_one_in = 5;
    // Foraging queen: no nest; she eats and moves like a worker (flight and
    // the other queen rules stay), never growth-splits, and sheds back to
    // queen_len_cap at cap + slack (5-6 long: two free steps a turn).
    bool queen_forage = false;  // v145 v dev test 1: 5-29, queen dead by r113-141 (nest: r170-190) and eating 6 a game
    bool trade_drop_guard = true;   // count reported heads near the drops; drops not ours count as a full loss; retire the old 5b strike
    int trade_strike_max_steps = 8;
    double trade_min_gain = 2.0;
    double trade_supported_gain = 0.0;  // the bar for a strike with more of our heads than theirs within 3 of it (= trade_min_gain: off); 0: 73-63, v H4 45-23 (off 40-28), head-to-heads started 8.8 v 6.6 a game; 1.0: 72-64, 41-27
    int trade_endgame_round = 380;   // from here their longest is worth its length again
    double trade_queen_value = 40.0;
    double trade_guard_value = 12.0; // an enemy head within queen_guard_reach of our queen
    int trade_guard_max_len = 0;     // ...only for a dragon this short (0 = any)
    bool strike_count_paid = false;  // sprint segments paid on the way to a trade strike count as lost
    bool strike_sure_len = false;     // the strike counts the enemy's visible length; shared reports only when 2 rounds fresh and in place
    bool strike_feeder_free = true;  // a feeder's own length costs nothing in a trade strike
    int queen_room_need = 0;         // teammates never take a step that leaves our queen fewer free tiles than this (0 = off)
    // Guards: up to queen_guards short dragons near our queen keep
    // queen_guard_dist from her, and go to meet an enemy head that comes near.
    // Torpedo, blitz, shed tiers: each even alone v v139 (37-31, 35-33, 33-35 in 68),
    // together 46-56 with the final queen 5.0 v 9.3 long: off.
    bool queen_torpedo = false;       // their queen reported by sonar becomes the hunt target (assassins walk to her)
    bool intel_blitz = false;         // the trade strike may end one step past our sight on a head reported last round (value halved)
    bool queen_guard_phalanx = false; // with no hunter about, guards hold 2 tiles ahead of her head (she must be in sight)
    bool queen_shed_tiers = false;    // her sheds keep 17/13/9/5 (free-step thresholds), not the front half
    int queen_snowball_len = 0;       // early cap raised to this (9: three free steps a turn), 0 = off
    double queen_snowball_pull = 3.0; // ...and her nest pulls this much harder towards pearls until then
    // v v141: 8 -> 56-46 and 54-48 (queen alive 44 v 38 twice); 6 -> 47-54; 12 -> 45-56.
    int queen_leash = 8;              // the queen keeps within this many steps (walking) of her spawn (0 = off)
    double queen_leash_weight = 3000.0;   // nest: per step beyond
    double queen_leash_flight = 2000.0;   // flight search: per step beyond, at a line's end
    int queen_guard_min_units = 4;    // no guards in a smaller team (Tower Defense: the one worker guarded the box all game)
    int queen_guards = 2; // with the beacon on: 42-60 v v136 while hearing her silenced the standby champion; with split_champion 58-44, queen alive 56 v 41 (no guards 48-54)
    int queen_guard_dist = 3;
    bool queen_guard_hover = false;  // true: they also hover at queen_guard_dist (v H4 54-48 against 61-41 without: they crowd her)
    int queen_guard_range = 8;       // dragons this far (or nearer) from her may guard
    int queen_guard_max_len = 8;
    int queen_guard_heard_age = 8;   // rounds a heard queen position counts (guards and strikes)
    // SOS: with an enemy head within queen_sos_reach the queen's beacon says
    // so (bit 24), and up to queen_sos_guards dragons within queen_sos_range
    // of her (and up to queen_sos_max_len long) come to meet the hunter.
    int queen_sos_reach = 0;          // 0 = off; 6 (v132) v the top three 16-35 against v131 21-30, queen killed head-to-head 27 v 21 times
    int queen_sos_guards = 6;
    int queen_sos_range = 12;
    int queen_sos_max_len = 12;
    double queen_guard_weight = 3000.0;
    // The queen keeps away from enemy heads teammates reported (out of her sight).
    double queen_intel_weight = 5000.0;
    int queen_intel_age = 6;
    double queen_friend_weight = 0.0;  // flight: per tile nearer than 6 to an allied head; 1500 lost 43-59 v v131 (queen alive 36 v 45), 54-47 v H4
    // Free steps (ceil(L / 4) a turn): a path whose steps are all free and
    // that eats a pearl is taken (5c).
    double corridor_yield_penalty = 8000.0;  // a step into a one-wide corridor with an older head of ours within 2 (0 = off): 27-21 v H4, 25-23 v v126
    bool free_sprint = true;
    bool free_sprint_champion = false;  // free-step eating for the champion where free_sprint is off
    int champ_elect_round = 420;
    int feed_round = 440;
    // Grow phase (main.cpp 2b; 0: off): from grow_round a dragon of
    // grow_min_len or more is the champion and stops splitting, and one
    // dragon in grow_feed_one_in (by id) feeds it; everyone from feed_round.
    // One in 4 from 280, 12 games a map v the build without (self-play):
    // wins even (83-85) with the team total kept, the longest at r400 / r499
    // Around UNSW 21 v 17 / 39 v 28, Australia 16 v 13 / 35 v 27, Schooltime
    // 30 v 24 (from 200: 35 v 28), Default 12 v 8, Trauma 12 v 9; nothing on
    // weakhold and Autarky. One in 2: longer at r400 (UNSW 26 v 17) but the
    // total falls 10-40% and the longest at r499 with it (34 v 43).
    int grow_round = 0;              // -1: off, and long_value_rule leaves it off
    int grow_feed_one_in = 4;
    int grow_min_len = 8;
    // Long-dragon value of an identified map sets grow_round where the
    // profile leaves it 0 (MapStrategy::long_value): a long dragon pays where
    // it is hard to find (open water, a heavy maze or a big map) and where
    // pearls are scarce. Value 0.72+ grows from 200, 0.45+ from 280, less: off.
    // Off: with it the longest is longer at r400 (Schooltime 35 v 28,
    // Slithery 59 v 51, Around UNSW 20 v 15) but not at r499, and 156 games
    // on 13 maps v the build without went 64-92 (Islands 2-10, weakhold
    // 2-10, Slithery 3-9, Schooltime 4-8).
    bool long_value_rule = false;
    int champ_memory_rounds = 60;
    int feed_die_dist = 3;
    // A teammate whose body boxes our queen in dies on its own neck to free her (main.cpp,
    // user 2026-10-15): she has fewer than queen_clear_space free tiles, and
    // queen_clear_free or more (or open water out of sight) without its body.
    bool queen_clear = true;
    int queen_clear_space = 4;
    int queen_clear_free = 10;
    // Aggression gauge (main.cpp 2b): the queen's beacon says whether enemy
    // heads have been within gauge_radius of her in the last gauge_memory
    // rounds; from gauge_from a hostile team keeps its drones and lets her
    // grow uncrowned in the nest, a quiet one crowns and feeds as usual.
    int gauge_radius = 6;            // 0: off. 6 / memory 30 / from 300: 40-32 v without (weakhold 6-0), v H4 38-10 (without 37-11); 10 / 60: 38-34; from 150: 31-41
    int gauge_memory = 30;
    int gauge_from = 300;
    int feed_quiet_radius = 0;       // no feeding with an enemy head seen within this many steps of us or the champion (0: off)
    int feed_quiet_age = 20;         // ...in this many rounds
    // Flee (main.cpp 3b): a dragon this long (not feeding) pays
    // flee_weight x (5 - d)^2 per visible enemy head
    // within 4 tiles of where it would step. 0: off.
    int flee_min_len = 8;
    // Workers keep clear of the longest ally in sight from champ_elect_round
    // even where the King is off.
    bool yield_to_champion = true;
    double flee_weight = 3000.0;  // 6000: 56-52, 3000: 60-48 vs the old bot
    // A feeder only dies for a champion reported within this many rounds
    // (60: as before; 15 went 50-46 vs the old bot, not adopted).
    int feed_report_age = 60;
    int feed_keep_off = 3;            // feeders eat no pearl this near the champion's head (0: off)
    double feed_pull = 6000.0;         // score per tile closer to the champion
    // Trades (hunt_target): an up-trade needs the enemy trade_up_gain longer;
    // otherwise one of our heads must be within trade_pickup_reach of the drops
    // and nearer than every other enemy head.
    int trade_up_gain = 2;
    // Assassins (main.cpp): from assassin_from_round, a short dragon (not the
    // King, champion or a feeder) walks to the last reported long enemy head
    // (>= assassin_min_enemy_len visible) and trades heads with it. Losses on
    // length had the opp end on 1-2 long dragons against our 20-40 short ones.
    // Crown strike (main.cpp 5a): from crown_strike_round a dragon that is
    // not our longest trades heads with the enemy's longest (>= min_len and
    // within margin of ours), stepping or sprinting onto it or walking to it.
    int crown_strike_round = 350;   // 0: off
    int crown_strike_min_len = 6;
    int crown_strike_margin = 6;
    double crown_strike_pull = 2500.0;
    int assassin_from_round = 250;
    int assassin_max_len = 5;
    int assassin_min_enemy_len = 6;
    int assassin_min_units = 8;
    double assassin_pull = 2500.0;   // score per tile closer to the target
    int assassin_sighting_age = 6;   // rounds a report stays worth walking to
    int trade_pickup_reach = 3;
    // Local superiority trades (hunt_target): with trade_edge_min_units+
    // dragons, a head is worth trading when our heads within 4 of it outnumber
    // theirs by 1 + trade_local_edge. 0: off. 1 vs 0 (with drop rush):
    // 99-81, 98-80; Slithery 7-17 over both (its profile keeps it off).
    int trade_local_edge = 1;
    int trade_edge_min_units = 8;
    // Rooms: pearls a room must hold for a harvest that may leave its last
    // staying part behind (room.hpp entry_pearls).
    int room_harvest_min_pearls = 3;
    // Fan-out strength and reach (ally heads within this many tiles).
    double fan_out_weight = 2600.0;
    int fan_out_radius = 6;
    // Look-ahead line values (lookahead.hpp Config).
    double la_w_length = 10.0;
    double la_w_territory = 1.0;
    double la_w_contact = 60.0;
    double la_w_near = 15.0;
    double la_w_boxed = 40.0;
    double la_w_trapped = 500.0;

    // Fan-out: heads steer away from nearby allied heads (main.cpp 6c).
    // Packs of our own small dragons boxing each other in were a third of
    // our deaths (4 games); it was on for Trauma only.
    bool fan_out = true;  // off 2026-10-08: 39-25 v on over 64 games (we start more of the trades: 1013 v 909), v H4 26-22 either way

    // Look-ahead (lookahead.hpp): search our own next moves as deep as the
    // time allows, and add weight x the best line's value to each move.
    // Times are the bot's own clock, which on the judge is virtual: 1 ms per
    // million CPU points, and a turn that spends 100M points dies. The rest
    // of a turn costs ~35M points at the median and up to ~80M at p99, so
    // the search takes what is left under a margin.
    double cpu_soft_ms = 50.0;  // past this, optional costly proofs are skipped (safe defaults)
    bool lookahead = true;
    // Server turns peaked at 62-86M instructions (Portals, Slithery) and one
    // hit the 100M limit (Stockfish Portals 706266): the look-ahead is timed
    // by the clock, the limit counts instructions. 15/55 -> 12/45 -> 8/30
    // (autoscrims at 12 ms: turns plateau at 72-77M, 5 of 165 hit 100M;
    // 8/30 played 333-331 vs 12/45 on 333 layouts).
    double lookahead_ms = 8.0;         // at most this much of the turn...
    double lookahead_until_ms = 30.0;  // ...and never past this far into it
    double lookahead_trap_penalty = 150000.0;  // a step every line of which dies
    int lookahead_depth = 3;             // moves imagined (2 always, 3 while time allows)
    // Drop rush (main.cpp 2b): a pearl on a tile a dragon lay on last round is
    // a death drop; within drop_reach steps we walk to it (score per step
    // closer, bonus for eating it). cheji bt ate 78 trade-drop pearls a game
    // to our 30. Drops count for drop_max_age rounds.
    int drop_reach = 6;
    double drop_pull = 3000.0;
    double drop_bonus = 20000.0;
    // Generated maps (400 games, off vs on): drop rush looked to pay with
    // light kelp (1-15% of edges: off 26-48) and cost in mazes (30%+: off
    // 72-62), but gating it at 0.3 left mazes at 63-71: noise. Drop rush
    // only below this kelp density (share seen so far); 1.0 = everywhere.
    double drop_max_kelp = 1.0;
    int drop_max_age = 12;
    // Wingman: vs cheji bt our nearest other head drifted from 5.0 to 7.0
    // tiles off a trade over its last 6 rounds (fan-out and ally repulsion
    // push heads apart); theirs held at 4.5-5 and ate 2.2x the drops. An
    // allied head within wingman_engage of an enemy head is engaged; dragons
    // shorter than wingman_max_len drop fan-out/repulsion from it and close
    // to 2 tiles off that enemy head (from wingman_reach).
    bool wingman = true;  // 96-84 vs off (Trauma 2-10: off there); drop eats 158 vs 147
    int wingman_engage = 3;
    int wingman_max_len = 8;
    int wingman_reach = 6;
    double wingman_pull = 2000.0;
    // Refuse losing trades (main.cpp 3b'): dragons shorter than flee_min_len
    // keep refuse_trade_reach off an enemy head whose trade would not pay.
    // 3000/2: 100-96 on ladder layouts (our trade-drop eats 198 vs 173),
    // 166-132 on 150 generated maps. 6000/3: 89-107 (gives up ground).
    double refuse_trade_weight = 3000.0;
    int refuse_trade_reach = 2;
    int refuse_trade_from = 0;  // not before this round (the opening race)
    // Denial sprints: most steps in a sprint through pearls (2 = the old
    // snatch only).
    int denial_sprint_max = 3;

    // King & Hive. The longest dragon the beacon knows of (the King) never
    // splits except to survive, grazes only open water and, late on and well
    // ahead, coils on its own tail to run the clock; every other dragon is a
    // worker that splits, harvests pockets and keeps clear of the King.
    bool king = true;
    // Pull, per tile, towards the nearest ground that may hold pearls (a known
    // spawner or an unseen tile) when no pearl of ours is in sight: out of
    // regions seen empty (Devil's starting box). 0 turns it off.
    double value_pull = 600.0;
    int value_zone = 4;  // ...only this far or more from any such ground (a dead zone)
    int king_from_round = 250;           // crown + beacon from here (endgame champion from 380 regardless). 100: a 16-long King by r180 of a 12-unit team that never grew (Autarky v larp); 250 v 100: 70-62, v H4 50-18 against 45-23
    // Shorter dragons are never crowned. At most split_len_mid: workers split
    // at that length, so at 8 almost no dragon ever got long enough and there
    // was no King (longest 5-10 from r200 to r400 on half the maps).
    int king_min_len = 5;  // = split_len_mid
    int king_space_margin = 8;           // King enters no region smaller than its length + this
    double king_eject_child_frac = 1.0;  // doomed King's split: child = frac * length (>= 1 means length - 2)
    double king_repel = 6000.0;          // worker penalty for ending within 2 of the King's head or path
    int tail_rule_min_len = 10;          // workers this long (the King always) never cut off their tail
    int ouroboros_from_round = 350;      // King stops hunting and coils from here...
    int ouroboros_margin = 4;            // ...when this much longer than any enemy it has seen
    int ouroboros_min_len = 12;

    // Macro scaling (macro_scaling.hpp); defaults are the original behaviour.
    int chamber_airlock = 1;             // free tiles a dragon looping in a pocket keeps ahead of its tail
    double voronoi_weight = 1.0;         // multiplier on the pull towards our Voronoi share of pearls

    bool operator==(Profile const&) const = default;
    // Same behaviour, whatever the name.
    bool same_settings(Profile const& o) const {
        Profile a = *this, b = o;
        a.name = b.name = nullptr;
        return a == b;
    }
};

// Map-specific profiles live in map_profiles.hpp.
inline Profile const& general_profile();

inline Profile const* profile_for(char const* map_key);

namespace detail {

inline int wrap(int v, int n) { return ((v % n) + n) % n; }

inline int dir_index(Direction d) {
    switch (d.value) {
        case Direction::NORTH: return 0;
        case Direction::EAST: return 1;
        case Direction::SOUTH: return 2;
        default: return 3;
    }
}

inline Direction dir_from_index(int i) {
    static Direction const dirs[4] = {Direction::NORTH, Direction::EAST, Direction::SOUTH, Direction::WEST};
    return dirs[i & 3];
}

constexpr int kDx[4] = {0, 1, 0, -1};
constexpr int kDy[4] = {-1, 0, 1, 0};

}  // namespace detail

// Static knowledge of one identified map, with a portal-aware move graph.
class KnownMap {
public:
    mapdb::MapInfo const* info = nullptr;
    int w = 0, h = 0;
    // For each tile and direction: destination tile after moving, or -1 for kelp.
    std::vector<int> next;
    std::vector<uint8_t> edge_type;   // [tile * 4 + dir]: 0 open, 1 kelp, 2 portal

    void load(mapdb::MapInfo const& m) {
        info = &m;
        w = m.w;
        h = m.h;
        int const n = w * h;
        edge_type.assign(n * 4, 0);
        next.assign(n * 4, -1);

        std::vector<int> north_pid(n, -1), west_pid(n, -1);
        for (int i = 0; i < m.num_portals; ++i) {
            auto const& p = m.portals[i];
            (p.side == 'N' ? north_pid : west_pid)[p.y * w + p.x] = p.id;
        }
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                int const t = y * w + x;
                for (int d = 0; d < 4; ++d) {
                    int et, pid;
                    edge_at(x, y, d, et, pid, north_pid, west_pid);
                    edge_type[t * 4 + d] = uint8_t(et);
                    if (et == 1) continue;
                    int nx = detail::wrap(x + detail::kDx[d], w);
                    int ny = detail::wrap(y + detail::kDy[d], h);
                    if (et == 2 && !portal_exit(x, y, d, pid, nx, ny)) continue;
                    next[t * 4 + d] = ny * w + nx;
                }
            }
        }
    }

    int idx(int x, int y) const { return detail::wrap(y, h) * w + detail::wrap(x, w); }

    // Tile a mirror image of (x, y) under the map's symmetry.
    Point mirror(int x, int y) const {
        switch (info->symmetry) {
            case 'X': return {w - 1 - x, y};
            case 'Y': return {x, h - 1 - y};
            default: return {w - 1 - x, h - 1 - y};
        }
    }

private:
    void edge_at(int x, int y, int d, int& type, int& pid,
                 std::vector<int> const& north_pid, std::vector<int> const& west_pid) const {
        // Edges are stored as the north and west side of each tile.
        int ex = x, ey = y;
        bool north = (d == 0 || d == 2);
        if (d == 2) ey = detail::wrap(y + 1, h);
        if (d == 1) ex = detail::wrap(x + 1, w);
        char const code = info->edges[ey * w + ex] - '0';
        type = north ? code % 3 : code / 3;
        pid = north ? north_pid[ey * w + ex] : west_pid[ey * w + ex];
    }

    // Where the head lands after crossing portal `pid` from (x, y) in direction d.
    bool portal_exit(int x, int y, int d, int pid, int& nx, int& ny) const {
        bool const north = (d == 0 || d == 2);
        int ex = x, ey = y;
        if (d == 2) ey = detail::wrap(y + 1, h);
        if (d == 1) ex = detail::wrap(x + 1, w);
        for (int i = 0; i < info->num_portals; ++i) {
            auto const& p = info->portals[i];
            if (p.id != pid || (p.side == 'N') != north) continue;
            if (p.x == ex && p.y == ey) continue;  // this is the edge we are entering
            // The partner edge is the north/west side of (p.x, p.y). Moving
            // south/east lands on that tile, north/west on the tile beyond it.
            if (d == 1 || d == 2) {
                nx = p.x;
                ny = p.y;
            } else {
                nx = detail::wrap(p.x + detail::kDx[d], w);
                ny = detail::wrap(p.y + detail::kDy[d], h);
            }
            return true;
        }
        return false;
    }
};

class Strategist {
public:
    // Call once per turn, straight after unswbc::update().
    void begin_turn(Controller const& ct, Game const& game) {
        round_ = game.get_round_num();
        just_identified_ = false;
        just_lost_ = false;
        if (!initialised_) init(ct, game);
        if (state_ != State::Failed && !learned_) detect(ct);
        if (state_ == State::Failed && !learned_ && general_profile().learn_plan_weight > 0) start_learning(ct, game);
        if (learned_) learn(ct);
        if (state_ == State::Known) {
            observe(ct);
            plan(ct);
        }
    }

#ifdef LONG_GROW
    // Experiment build: the grow phase starts at LONG_GROW on every map.
    Profile const& profile() const {
        static Profile t;
        t = *active();
        t.grow_round = LONG_GROW;
#ifdef LONG_ONE_IN
        t.grow_feed_one_in = LONG_ONE_IN;
#endif
        return t;
    }
#else
    Profile const& profile() const { return *active(); }
#endif
    // The profile detection picked (map profile or general), ignoring the macro model.
    Profile const& base_profile() const { return *profile_; }
    // Macro model (main.cpp, macro_classifier.hpp): a blended profile that
    // stands in once the map is ruled out as a known one, or on every map when
    // `everywhere` (the training harness). Null turns it off.
    void set_macro_profile(Profile const* p, bool everywhere) {
        macro_ = p;
        macro_everywhere_ = everywhere;
    }
    bool map_known() const { return state_ == State::Known; }
    // Still narrowing down candidates (a fresh split child re-detects).
    bool detecting() const { return state_ == State::Detecting; }
    // The profile in use is final: the map is known or ruled out, or every
    // remaining candidate plays the same settings (e.g. a child born in the
    // pens Stronghold and Trauma share, which may never see their mazes).
    bool settled() const { return state_ != State::Detecting || shared_profile_; }
    // True only once this exact map (maps/ file name) has been identified.
    bool on_map(char const* key) const {
        return state_ == State::Known && std::strcmp(map_.info->key, key) == 0;
    }
    // on_map(key), or still detecting with `key` among the candidates.
    bool may_be_map(char const* key) const {
        if (state_ == State::Known) return on_map(key);
        if (state_ != State::Detecting) return false;
        for (int c = 0; c < num_candidates_; ++c)
            if (std::strcmp(mapdb::kMaps[candidates_[c]].key, key) == 0) return true;
        return false;
    }
    bool just_identified() const { return just_identified_; }
    // True on the turn a previously identified map was contradicted: any
    // knowledge preloaded from it should be discarded.
    bool just_lost() const { return just_lost_; }
    KnownMap const& known() const { return map_; }

    std::string label() const {
        if (state_ == State::Known) return std::string("map:") + map_.info->key + " strat:" + active()->name;
        if (state_ == State::Failed) return "map:unknown strat:general";
        return "map:? (" + std::to_string(num_candidates_) + " candidates) strat:general";
    }

    bool known_kelp(int x, int y, Direction d) const {
        return map_known() && map_.edge_type[map_.idx(x, y) * 4 + detail::dir_index(d)] == 1;
    }
    bool known_portal(int x, int y, Direction d) const {
        return map_known() && map_.edge_type[map_.idx(x, y) * 4 + detail::dir_index(d)] == 2;
    }
    // Learned: a tile this dragon has seen reporting a pearl countdown.
    bool known_spawner(int x, int y) const { return map_known() && spawner_[map_.idx(x, y)] == 1; }
    // Learned spawns per round at a tile (0 if not a spawner or never seen).
    float spawn_rate(int t) const {
        // Not seen yet: what the ladder games say about this tile (map_priors.hpp).
        if (spawner_[t] < 0) return has_prior_ ? prior_[t] : 0.f;
        if (spawner_[t] != 1) return 0.f;
        if (gap_n_[t] == 0 && has_prior_ && prior_[t] > 0) return prior_[t];
        float const gap = gap_n_[t] > 0 ? gap_sum_[t] / gap_n_[t] : mean_gap();
        return 1.f / std::max(gap, 1.f);
    }
    // Ladder prior for a tile, in spawns per round: -1 without a table.
    float prior_rate(int x, int y) const { return has_prior_ ? prior_[map_.idx(x, y)] : -1.f; }
    // Walking distance on the known map (portals included) to the nearest
    // tile whose ladder spawn rate is in the top (1 - frac) of spawning tiles.
    bool rich_field(float frac, std::vector<int16_t>& out) const {
        if (!map_known() || !has_prior_) return false;
        int const n = map_.w * map_.h;
        // Rich: at least the frac-quantile of the tiles that spawn at all (the
        // richest single tile is a 1-tile fountain nook on Tower Defense).
        std::vector<float> rates;
        for (int i = 0; i < n; ++i) if (prior_[i] > 0.f) rates.push_back(prior_[i]);
        if (rates.empty()) return false;
        std::sort(rates.begin(), rates.end());
        float const mx = rates[std::min(rates.size() - 1, static_cast<std::size_t>(frac * static_cast<double>(rates.size())))];
        out.assign(static_cast<std::size_t>(n), int16_t{30000});
        std::vector<int> queue;
        queue.reserve(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i)
            if (prior_[i] >= mx) { out[static_cast<std::size_t>(i)] = 0; queue.push_back(i); }
        for (std::size_t k = 0; k < queue.size(); ++k) {
            int const u = queue[k];
            for (int d = 0; d < 4; ++d) {
                int const v = map_.next[static_cast<std::size_t>(u) * 4 + d];
                if (v < 0 || out[static_cast<std::size_t>(v)] <= out[static_cast<std::size_t>(u)] + 1) continue;
                out[static_cast<std::size_t>(v)] = static_cast<int16_t>(out[static_cast<std::size_t>(u)] + 1);
                queue.push_back(v);
            }
        }
        return true;
    }

    // Tile the head lands on when moving d (follows portals when the map is known).
    Position landing(Position head, Direction d) const {
        if (map_known()) {
            int const t = map_.next[map_.idx(head.x, head.y) * 4 + detail::dir_index(d)];
            if (t >= 0) return Position(t % map_.w, t / map_.w);
        }
        return head.add_dir(d);
    }

    // Extra score for moving in direction d: planner progress plus the
    // head-contact penalty. Zero on the general strategy.
    double move_bonus(Controller const& ct, Direction d) const {
        double bonus = 0.0;
        Position const land = landing(ct.get_position(), d);

        if (map_known() && active()->plan_weight > 0 && target_ >= 0) {
            int const g = goal_dist_[map_.idx(land.x, land.y)];
            bonus -= active()->plan_weight * active()->plan_gain * std::min(g, 60);
        }

        // Short dragons are hunters, unless they are all the team has left.
        bool const hunter = ct.get_length() < active()->head_contact_min_len &&
                            ct.get_unit_count() >= active()->min_trade_units(round_);
        if (active()->head_contact_penalty > 0 && !hunter) {
            // (Scaling by length lost Trophy 87 rounds vs a win: keep it flat.)
            double const pen = active()->head_contact_penalty;
            for (Position const& e : enemy_heads_) {
                if (adjacent(land, e)) {
                    bonus -= pen;
                } else if (active()->head_near_fraction > 0 && within_two(land, e)) {
                    bonus -= pen * active()->head_near_fraction;
                }
            }
        }
        return bonus;
    }

    int target() const { return target_; }
    // Learned map: the symmetries still standing (0 on a known map, whose
    // symmetry is given), a teammate's word on it, and the image of a tile
    // (where the enemy's counterpart of anything of ours is).
    // Rich ground heard of or seen (learned maps): windows with many spawner tiles.
    void hear_rich(Position p, int count) {
        if (!learned_ || count <= 0) return;
        for (auto& r : rich_) {
            if (std::abs(r.x - p.x) <= 3 && std::abs(r.y - p.y) <= 3) { if (count > r.count) r = {p.x, p.y, count}; return; }
        }
        if (rich_.size() < 12) { rich_.push_back({p.x, p.y, count}); return; }
        auto weakest = std::min_element(rich_.begin(), rich_.end(), [](Rich const& a2, Rich const& b2) { return a2.count < b2.count; });
        if (weakest->count < count) *weakest = {p.x, p.y, count};
    }
    bool learning() const { return learned_; }
    int rich_count() const { return int(rich_.size()); }
    void rich_at(int k, Position& p, int& count) const { p = Position(rich_[k].x, rich_[k].y); count = rich_[k].count; }
    float rich_value(int t) const {
        float best = 0.f;
        int const x = t % map_.w, y = t / map_.w;
        for (auto const& r : rich_) {
            int dx = std::abs(r.x - x), dy = std::abs(r.y - y);
            dx = std::min(dx, map_.w - dx);
            dy = std::min(dy, map_.h - dy);
            if (std::max(dx, dy) <= 3) best = std::max(best, std::min(0.8f, float(r.count) / 20.f));
        }
        return best;
    }
    // Learned map: counts up every time new kelp or a portal changes the layout.
    int layout_version() const { return layout_version_; }
    int symmetry_mask() const { return learned_ ? sym_mask_ : 0; }
    void hear_symmetry(int mask) {
        if (!learned_ || (sym_mask_ & mask) == 0 || (sym_mask_ & mask) == sym_mask_) return;
        sym_mask_ &= mask;
        sym_changed_ = true;
    }
    Position enemy_mirror(Position p) const {
        if (!map_known() || (learned_ && (sym_mask_ & (sym_mask_ - 1)) != 0)) return Position(-1, -1);
        Point const q = map_.mirror(p.x, p.y);
        return Position(q.x, q.y);
    }
    // Walking distance from the enemy's spawns to p (-1 if unknown).
    // Which team letter holds the map file's team 0: 1 = A, 0 = B, -1 = not
    // known for sure (a split child that has neither seen an original
    // dragon nor heard).
    int a_is_file0() const { return (map_known() && side_known_) ? ((file_team_ == 0) == my_letter_a_ ? 1 : 0) : -1; }
    // True when the side turned out to be the other one (home and away swapped).
    bool learn_side(bool a_is_file0) {
        if (!map_known() || side_known_) return false;
        side_known_ = true;
        int const ft = (my_letter_a_ == a_is_file0) ? 0 : 1;
        if (ft == file_team_) return false;
        file_team_ = ft;
        std::swap(home_, away_);
        std::swap(home_walk_, away_walk_);
        return true;
    }
    // An original dragon in sight settles it: its id gives its file team.
    bool learn_from_original(int id, bool letter_a) {
        if (!map_known() || side_known_ || !map_.info) return false;
        for (int i = 0; i < map_.info->num_spawns; ++i)
            if (map_.info->spawns[i].id == id) return learn_side((map_.info->spawns[i].team == 0) == letter_a);
        return false;
    }
    int num_originals() const { return (map_known() && map_.info) ? map_.info->num_spawns : 0; }
    // Where our queen (dragon 0 or 1 of our file team) started: false unless
    // the map and our side are known.
    bool queen_home(int& x, int& y) const {
        if (!map_known() || !side_known_ || !map_.info) return false;
        for (int i = 0; i < map_.info->num_spawns; ++i) {
            auto const& s = map_.info->spawns[i];
            if (s.team == file_team_ && s.id <= 1) { x = s.x; y = s.y; return true; }
        }
        return false;
    }
    int home_dist_at(Position p) const {
        if (!map_known() || home_.empty()) return -1;
        int const d = home_walk_[map_.idx(p.x, p.y)];
        return d >= kFar ? -1 : d;
    }
    int away_dist_at(Position p) const {
        if (!map_known() || away_.empty()) return -1;
        int const d = away_walk_[map_.idx(p.x, p.y)];
        return d >= kFar ? -1 : d;
    }
    // Walking distance from p to the plan's target (kFar without one).
    int goal_dist_at(Position p) const {
        if (!map_known() || target_ < 0) return kFar;
        return goal_dist_[map_.idx(p.x, p.y)];
    }

    bool may_trade(Controller const& ct) const {
        return active()->kamikaze && ct.get_unit_count() >= active()->min_trade_units(round_);
    }

    // Pearls a len-long dragon also eats on the way back out of the dead end
    // entered by moving d from head (0 if it is not one): the harpoon leaves
    // its head at the end and the body reverses out from where the tail was,
    // over tiles our body left free a while. Tile q (1-based) is covered from
    // round q to q + len - 1 and the reversing head reaches it at round
    // 2 * depth - len + 1 - q, so it had that long, less the cover, to respawn.
    // Fast spawners make a tunnel worth far more than what lies in it now
    // (Portals: two 9-deep tunnels spawn ~2 pearls a round each).
    double pit_return_pearls(Position head, Direction d, int len) const {
        if (!map_known()) return 0;
        int tiles[40];
        int depth = 0;
        int prev = map_.idx(head.x, head.y);
        int cur = map_.next[prev * 4 + detail::dir_index(d)];
        while (cur >= 0 && depth < 40) {
            if (blocked_[cur]) return 0;
            tiles[depth++] = cur;
            int exits = 0, nxt = -1;
            for (int k = 0; k < 4; ++k) {
                int const n = map_.next[cur * 4 + k];
                if (n < 0 || n == prev || blocked_[n]) continue;
                ++exits;
                nxt = n;
            }
            if (exits == 0) break;
            if (exits > 1) return 0;
            prev = cur;
            cur = nxt;
        }
        if (cur < 0 || depth == 40) return 0;
        double pearls = 0;
        for (int q = 1; q <= depth; ++q) {
            int const free_rounds = (2 * depth - len + 1 - q) - (q + len);
            if (free_rounds <= 0) continue;
            pearls += 0.8 * std::min(1.0, double(free_rounds) * spawn_rate(tiles[q - 1]));
        }
        return pearls;
    }

    // Walks the forced corridor entered by moving d from head. Returns the
    // expected pearls in it if it is a dead end, -1 otherwise (or if unknown).
    double pit_pearls(Position head, Direction d) const {
        if (!map_known()) return -1;
        int prev = map_.idx(head.x, head.y);
        int cur = map_.next[prev * 4 + detail::dir_index(d)];
        if (cur < 0) return -1;
        double pearls = 0.0;
        for (int steps = 1; steps <= 40; ++steps) {
            if (blocked_[cur]) return -1;
            pearls += expected(cur, steps);
            int exits = 0, nxt = -1;
            for (int k = 0; k < 4; ++k) {
                int const n = map_.next[cur * 4 + k];
                if (n < 0 || n == prev || blocked_[n]) continue;
                ++exits;
                nxt = n;
            }
            if (exits == 0) return pearls;
            if (exits > 1) return -1;
            prev = cur;
            cur = nxt;
        }
        return -1;
    }

private:
    enum class State { Detecting, Known, Failed };

    void init(Controller const& ct, Game const& game) {
        initialised_ = true;
        my_id_ = ct.get_id();
        auto const [w, h] = game.get_map_size();
        spawn_w_ = w;
        spawn_seen_.assign(static_cast<std::size_t>(w * h), 0);
        spawn_list_.clear();
        num_candidates_ = 0;
        for (int i = 0; i < mapdb::kNumMaps; ++i) {
            if (mapdb::kMaps[i].w == w && mapdb::kMaps[i].h == h) candidates_[num_candidates_++] = i;
        }
        if (num_candidates_ == 0) state_ = State::Failed;
#ifdef BLIND_TEST
        num_candidates_ = 0;
        state_ = State::Failed;  // test build: every map is unseen
#endif
    }

    // --- The learned map (Profile::learn_plan_weight) ----------------------
    // One edge of a tile as the engine shows it: 0 open, 1 kelp, 2 portal.
    bool learn_edge(int x, int y, bool north, int type, int pid) {
        int const t = detail::wrap(y, l_info_.h) * l_info_.w + detail::wrap(x, l_info_.w);
        int const code = l_edges_[t] - '0';
        int n = code % 3, w = code / 3;
        int& slot = north ? n : w;
        bool changed = false;
        if (slot != type) { slot = type; l_edges_[t] = char('0' + n + 3 * w); changed = true; }
        if (type == 2) {
            int const px = t % l_info_.w, py = t / l_info_.w;
            char const side = north ? 'N' : 'W';
            bool have = false;
            for (auto const& p : l_ports_) have |= p.x == px && p.y == py && p.side == side;
            if (!have) { l_ports_.push_back({int8_t(px), int8_t(py), side, int16_t(pid)}); changed = true; }
        }
        return changed;
    }
    bool learn_tiles(Controller const& ct) {
        bool changed = false;
        for (auto const& tile : ct.get_tiles()) {
            Position const p = tile.get_position();
            for (int d = 0; d < 4; ++d) {
                auto const& e = tile.get_edge(detail::dir_from_index(d));
                int const type = e.is_portal() ? 2 : (!e.is_passable() ? 1 : 0);
                int const pid = type == 2 ? int(e.get_portal_id()) : -1;
                // N and W belong to this tile; S is the north side of the
                // tile below, E the west side of the tile to the right.
                if (d == 0) changed |= learn_edge(p.x, p.y, true, type, pid);
                else if (d == 3) changed |= learn_edge(p.x, p.y, false, type, pid);
                else if (d == 2) changed |= learn_edge(p.x, p.y + 1, true, type, pid);
                else changed |= learn_edge(p.x + 1, p.y, false, type, pid);
            }
        }
        l_info_.edges = l_edges_.c_str();
        l_info_.num_portals = int(l_ports_.size());
        l_info_.portals = l_ports_.data();
        // Symmetry: a map is a rotation by 180 degrees or a reflection. A
        // tile in sight whose image under one of the three has been seen
        // with other edges rules that one out.
        int mask = sym_mask_;
        for (auto const& tile : ct.get_tiles()) {
            Position const p = tile.get_position();
            int const t = p.y * l_info_.w + p.x;
            l_seen_[t] = 1;
            for (int k = 0; k < 3; ++k) {
                if (!(mask >> k & 1)) continue;
                Point const m = mirror_by(k, p.x, p.y);
                int const mi = m.y * l_info_.w + m.x;
                if (mi == t || !l_seen_[mi]) continue;
                for (int d = 0; d < 4; ++d) {
                    bool const flip = k == 0 || (k == 1 ? (d == 0 || d == 2) : (d == 1 || d == 3));
                    if (l_edge(p.x, p.y, d) != l_edge(m.x, m.y, flip ? d ^ 2 : d)) { mask &= ~(1 << k); break; }
                }
            }
        }
        if (mask != 0 && mask != sym_mask_) { sym_mask_ = mask; sym_changed_ = true; }
        return changed;
    }
    // Image of (x, y) under symmetry k: 0 rotation, 1 reflection top-bottom
    // ('Y'), 2 reflection left-right ('X').
    Point mirror_by(int k, int x, int y) const {
        return {k == 1 ? x : l_info_.w - 1 - x, k == 2 ? y : l_info_.h - 1 - y};
    }
    // Edge type on side d (0 N, 1 E, 2 S, 3 W) of a tile of the learned map.
    int l_edge(int x, int y, int d) const {
        int const w = l_info_.w, h = l_info_.h;
        if (d == 0) return (l_edges_[y * w + x] - '0') % 3;
        if (d == 3) return (l_edges_[y * w + x] - '0') / 3;
        if (d == 2) return (l_edges_[detail::wrap(y + 1, h) * w + x] - '0') % 3;
        return (l_edges_[y * w + detail::wrap(x + 1, w)] - '0') / 3;
    }
    // The symmetry in force: the first still standing (rotation, then
    // top-bottom, then left-right: 18 of the 22 ladder and old maps rotate).
    void apply_symmetry() {
        int const k = (sym_mask_ & 1) ? 0 : (sym_mask_ & 2) ? 1 : 2;
        l_info_.symmetry = "RYX"[k];
        int const n = l_info_.w * l_info_.h;
        mirror_.assign(n, 0);
        for (int t = 0; t < n; ++t) {
            Point const q = mirror_by(k, t % l_info_.w, t / l_info_.w);
            mirror_[t] = q.y * l_info_.w + q.x;
        }
        // The planner is not given their side (away_ stays empty): on a
        // guess its sides and contest ground were wrong on every map that
        // does not rotate (Schooltime: 64 pearls by r100 to 254 without),
        // and once certain it was level at best (Default 34 v 51). The
        // symmetry is for enemy_mirror(): where their counterpart of
        // anything of ours is.
        away_.clear();
        sym_changed_ = false;
    }
    void start_learning(Controller const& ct, Game const& game) {
        auto const [w, h] = game.get_map_size();
        l_edges_.assign(std::size_t(w) * h, '0');
        l_ports_.clear();
        l_info_ = mapdb::MapInfo{"learned", "learned", w, h, 'R', l_edges_.c_str(), 0, nullptr, 0, nullptr, 0.f, 0};
        l_seen_.assign(std::size_t(w) * h, 0);
        sym_mask_ = 7;
        learn_tiles(ct);
        learned_ = true;
        identify(ct, l_info_);
        // An original dragon stands on its spawn: that is home, and its
        // image is where the enemy's counterpart started.
        if (round_ <= 1) home_.push_back({ct.get_position().x, ct.get_position().y});
        apply_symmetry();
        walk_from(home_, home_walk_, true);
        walk_from(away_, away_walk_, true);
        l_profile_ = general_profile();
        l_profile_.name = "learned";
        l_profile_.plan_weight = l_profile_.learn_plan_weight;
        // The building blocks the hand-made map profiles share, as switches
        // for the learned map (what the known maps get by name).
        if (l_profile_.learn_known_base) {  // known_base(): long dragons keep off enemy heads, no panic split, no trading the last pair
            l_profile_.head_contact_penalty = 9000.0;
            l_profile_.head_near_fraction = 0.2;
            l_profile_.head_contact_min_len = 4;
            l_profile_.evasion_split = false;
            l_profile_.kamikaze_min_units = 2;
        }
        if (l_profile_.learn_refill) {      // refill_spots(): Maze, Autarky, Tower Defense
            l_profile_.fountain_pull = 2500.0;
            l_profile_.fountain_gap = 12;
        }
        if (l_profile_.learn_pockets) {     // pocket_appetite(): Trauma, Islands
            l_profile_.tunnel_min_pearls = 2;
            l_profile_.tunnel_min_pearls_short = 1;
            l_profile_.harpoon_min_pearls = 2;
            l_profile_.room_harvest_min_pearls = 2;
            l_profile_.tunnel_value = 12000.0;
        }
        profile_ = &l_profile_;
    }
    // New kelp or a new portal in sight: the move graph and what hangs on it.
    void learn(Controller const& ct) {
        bool const changed = learn_tiles(ct);
        if (just_identified_ || (!changed && !sym_changed_)) return;
        if (sym_changed_) apply_symmetry();
        map_.load(l_info_);
        ++layout_version_;
        walk_from(home_, home_walk_, true);
        walk_from(away_, away_walk_, true);
    }

    static bool tile_consistent(mapdb::MapInfo const& m, unswbc::Tile const& tile) {
        Position const p = tile.get_position();
        int const t = p.y * m.w + p.x;
        char const here = m.edges[t] - '0';
        char const south = m.edges[detail::wrap(p.y + 1, m.h) * m.w + p.x] - '0';
        char const east = m.edges[p.y * m.w + detail::wrap(p.x + 1, m.w)] - '0';
        int const expect[4] = {here % 3, east / 3, south % 3, here / 3};
        for (int d = 0; d < 4; ++d) {
            auto const& e = tile.get_edge(detail::dir_from_index(d));
            int const got = e.is_portal() ? 2 : (!e.is_passable() ? 1 : 0);
            if (got != expect[d]) return false;
        }
        return true;
    }

    void detect(Controller const& ct) {
        // Spawners in sight (a countdown shows): a look-alike map with the same size and
        // spawns but its own pearl beds (Troll Australia: 45% of its spawners are not
        // Australia's) is told apart by them; real maps vary up to 17% (mapspawn.hpp).
        for (auto const& tile : ct.get_tiles()) {
            if (tile.get_pearl_time() < 0) continue;
            Position const p = tile.get_position();
            int const t = p.y * spawn_w_ + p.x;
            if (spawn_w_ > 0 && t >= 0 && t < int(spawn_seen_.size()) && !spawn_seen_[t]) { spawn_seen_[t] = 1; spawn_list_.push_back(t); }
        }
        int kept = 0;
        for (int c = 0; c < num_candidates_; ++c) {
            auto const& m = mapdb::kMaps[candidates_[c]];
            bool ok = true;
            for (auto const& tile : ct.get_tiles()) {
                if (!tile_consistent(m, tile)) { ok = false; break; }
            }
            if (ok && general_profile().spawn_check_min > 0 && int(spawn_list_.size()) >= general_profile().spawn_check_min) {
                if (char const* bits = mapspawn::find(m.key)) {
                    int off = 0;
                    for (int t : spawn_list_) off += bits[t] != '1';
                    if (off * 100 >= general_profile().spawn_check_pct * int(spawn_list_.size())) ok = false;
                }
            }
            if (ok) candidates_[kept++] = candidates_[c];
        }
        num_candidates_ = kept;

        if (num_candidates_ == 0) {
            just_lost_ = (state_ == State::Known);
            state_ = State::Failed;
            profile_ = &general_profile();
            target_ = -1;
            return;
        }
        // Ouroboros plays as an unseen map: the learned planner beat the known one 10-0
        // in self-play, and the known build went 1-11 to 3-9 there on the server.
        if (num_candidates_ == 1 && std::strcmp(mapdb::kMaps[candidates_[0]].key, "ouroboros") == 0) {
            num_candidates_ = 0;
            state_ = State::Failed;
            profile_ = &general_profile();
            target_ = -1;
            return;
        }
        if (num_candidates_ == 1 && state_ == State::Detecting) {
            identify(ct, mapdb::kMaps[candidates_[0]]);
            return;
        }
        if (state_ == State::Detecting) {
            // Candidates that all play the same settings can use them now;
            // map knowledge still waits for identification.
            Profile const* shared = profile_for(mapdb::kMaps[candidates_[0]].key);
            for (int c = 1; shared && c < num_candidates_; ++c) {
                Profile const* p = profile_for(mapdb::kMaps[candidates_[c]].key);
                if (!p || !p->same_settings(*shared)) shared = nullptr;
            }
            shared_profile_ = shared != nullptr;
            profile_ = shared ? shared : &general_profile();
        }
    }

    // How much a long dragon is worth on this map, 0..1: half how hard it is
    // to find (open water: under 12% kelp edges; a heavy maze: over 21%; or
    // simply big: 1500+ tiles), half how scarce pearls are (spawns per 100
    // tiles a round, from the ladder priors; 1.3 or more counts as plenty).
    static double long_value(mapdb::MapInfo const& m) {
        auto unit = [](double v) { return std::clamp(v, 0.0, 1.0); };
        double const kelp = m.kelp_density, area = static_cast<double>(m.w) * m.h;
        double const hide = std::max({unit((0.12 - kelp) / 0.04), unit((kelp - 0.21) / 0.04), unit((area - 1500.0) / 1000.0)});
        double scarce = 0.5;  // no priors: unknown
        if (mapprior::Table const* t = mapprior::find(m.key)) {
            long sum = 0;
            for (int i = 0; i < t->n; ++i) sum += t->rate[i];
            scarce = unit(1.3 - static_cast<double>(sum) / (4.0 * area));
        }
        return 0.5 * hide + 0.5 * scarce;
    }

    void identify(Controller const& ct, mapdb::MapInfo const& m) {
        state_ = State::Known;
        just_identified_ = true;
        map_.load(m);
        Profile const* p = profile_for(m.key);
        profile_ = p ? p : &general_profile();
        // A known map without a profile of its own (the 14 maps added after the
        // Qualifier) plays the planner the learned maps play (known_plan_weight a
        // step): identifying them had switched their planner off (0 on general).
        if (!p && general_profile().known_plan_weight > 0) {
            known_profile_ = general_profile();
            known_profile_.name = "known-planner";
            known_profile_.plan_weight = known_profile_.known_plan_weight;
            // ...with the map's real pearl table (map_priors.hpp, from the server's map files):
            // Trolley Problem v aAah our starters sat by spawn, 20 steps from a field that
            // spawns every 2-12 rounds a tile, while theirs ran to it (4 pearls by r75 to 41).
            known_profile_.spawn_priors = known_profile_.known_priors;
            profile_ = &known_profile_;
        }
        if (profile_->long_value_rule && profile_->grow_round == 0) {
            double const v = long_value(m);
            int const from = v >= 0.72 ? 200 : v >= 0.45 ? 280 : 0;
            if (from > 0) {
                tuned_ = *profile_;
                tuned_.grow_round = from;
                profile_ = &tuned_;
            }
        }

        int const n = m.w * m.h;
        seen_round_.assign(n, -1);
        last_seen_.assign(n, -1);
        counted_.assign(n, 0);
        spawn_due_.assign(n, -1);
        pearl_.assign(n, 0);
        head_dist_.assign(n, kFar);
        goal_dist_.assign(n, kFar);
        blocked_.assign(n, 0);
        value_.assign(n, 0.f);
        spawner_.assign(n, -1);
        gap_sum_.assign(n, 0.f);
        gap_n_.assign(n, 0);
        prior_.assign(n, 0.f);
        has_prior_ = false;
        if (mapprior::Table const* tb = profile_->spawn_priors ? mapprior::find(m.key) : nullptr; tb && tb->n == n) {
            has_prior_ = true;
            for (int t = 0; t < n; ++t) prior_[t] = float(tb->rate[t]) / 400.f;
        }

        // Which side of the map file are we? Original dragons know for sure from
        // their id; split children fall back to the team letter (team 0 = A).
        // (The server deals dragon 0 to either letter, so for a child the
        // letter is only a guess until it sees an original dragon or hears
        // the side over sonar: learn_side.)
        my_letter_a_ = ct.get_team() == unswbc::Team::A;
        file_team_ = my_letter_a_ ? 0 : 1;
        side_known_ = false;
        for (int i = 0; i < m.num_spawns; ++i) {
            auto const& s = m.spawns[i];
            Position const head = ct.get_position();
            if (s.id == my_id_ && round_ <= 1 && head.x == s.x && head.y == s.y) { file_team_ = s.team; side_known_ = true; }
        }
        home_.clear();
        away_.clear();
        for (int i = 0; i < m.num_spawns; ++i) {
            if (m.spawns[i].team == file_team_) home_.push_back({m.spawns[i].x, m.spawns[i].y});
            else away_.push_back({m.spawns[i].x, m.spawns[i].y});
        }
        closed_.assign(n, -1);
        mirror_.assign(n, 0);
        for (int t = 0; t < n; ++t) {
            Point const q = map_.mirror(t % m.w, t / m.w);
            mirror_[t] = map_.idx(q.x, q.y);
        }
        walk_from(home_, home_walk_, true);
        walk_from(away_, away_walk_, true);
        make_zones(profile_->zone_count);
        // Portal pockets: small regions (on foot) that a spawn reaches only
        // through a portal. (Big ones, like Trauma's maze, get seen anyway.)
        std::vector<Point> all = home_;
        all.insert(all.end(), away_.begin(), away_.end());
        std::vector<int> on_foot;
        walk_from(all, on_foot, false);
        pocket_id_.assign(n, -1);
        std::vector<int> comp;
        for (int s = 0; s < n; ++s) {
            if (on_foot[s] < kFar || home_walk_[s] >= kFar || pocket_id_[s] != -1) continue;
            comp.assign(1, s);
            pocket_id_[s] = s;
            for (std::size_t i = 0; i < comp.size(); ++i) {
                for (int d = 0; d < 4; ++d) {
                    int const nt = map_.next[comp[i] * 4 + d];
                    if (nt < 0 || pocket_id_[nt] != -1 || map_.edge_type[comp[i] * 4 + d] == 2) continue;
                    pocket_id_[nt] = s;
                    comp.push_back(nt);
                }
            }
            if (int(comp.size()) > kPocketMax)
                for (int t : comp) pocket_id_[t] = -2;  // too big: not a pocket (but visited)
        }
        for (auto& f : pocket_id_) f = std::max(f, -1);
        assign_opening(m);
    }

    // The opening book (Profile::open_zones): open_zone_ is this dragon's
    // tile, or -1 (the queen, a split child, no priors).
    void assign_opening(mapdb::MapInfo const& m) {
        open_zone_ = open_home_ = -1;
        Profile const& P = *profile_;
        if (P.open_zones <= 0 || !has_prior_ || my_id_ <= 1) return;
        int my_team = -1;
        for (int i = 0; i < m.num_spawns; ++i)
            if (m.spawns[i].id == my_id_) my_team = m.spawns[i].team;
        if (my_team < 0) return;
        int const n = m.w * m.h;
        // Spawns a round within open_radius steps on foot of each tile.
        std::vector<float> dens(n, 0.f);
        std::vector<int> near, depth;
        std::vector<int> mark(n, -1);
        for (int t = 0; t < n; ++t) {
            if (prior_[t] <= 0) continue;
            near.assign(1, t);
            depth.assign(1, 0);
            mark[t] = t;
            for (std::size_t i = 0; i < near.size(); ++i) {
                dens[near[i]] += prior_[t];
                if (depth[i] >= P.open_radius) continue;
                for (int d = 0; d < 4; ++d) {
                    int const nt = map_.next[near[i] * 4 + d];
                    if (nt < 0 || mark[nt] == t || map_.edge_type[near[i] * 4 + d] == 2) continue;
                    mark[nt] = t;
                    near.push_back(nt);
                    depth.push_back(depth[i] + 1);
                }
            }
        }
        std::vector<int> zones;
        std::vector<char> off(n, 0);
        float top = 0.f;
        for (int k = 0; k < P.open_zones; ++k) {
            int best = -1;
            for (int t = 0; t < n; ++t)
                if (!off[t] && dens[t] > 0 && (best < 0 || dens[t] > dens[best])) best = t;
            if (best < 0) break;
            if (k == 0) top = dens[best];
            else if (dens[best] < P.open_min_share * top) break;
            zones.push_back(best);
            for (int t = 0; t < n; ++t) {
                int dx = std::abs(t % m.w - best % m.w), dy = std::abs(t / m.w - best / m.w);
                dx = std::min(dx, m.w - dx);
                dy = std::min(dy, m.h - dy);
                if (std::max(dx, dy) <= P.open_spacing) off[t] = 1;
            }
        }
        std::vector<std::vector<int>> zdist(zones.size());
        for (std::size_t z = 0; z < zones.size(); ++z)
            walk_from({{zones[z] % m.w, zones[z] / m.w}}, zdist[z], true);
        std::vector<int> ids, at;
        for (int i = 0; i < m.num_spawns; ++i) {
            if (m.spawns[i].team != my_team || m.spawns[i].id <= 1) continue;
            ids.push_back(m.spawns[i].id);
            at.push_back(map_.idx(m.spawns[i].x, m.spawns[i].y));
        }
        // Seats: one in a pocket (it holds one harvester), the rest shared
        // by worth (largest remainder; cap + 1 on a second pass for anyone
        // left over).
        std::vector<int> seats(zones.size(), 0);
        int open_n = int(ids.size());
        double open_sum = 0.0;
        for (std::size_t z = 0; z < zones.size(); ++z) {
            if (pocket_id_[zones[z]] >= 0) { seats[z] = 1; --open_n; }
            else open_sum += dens[zones[z]];
        }
        if (open_sum > 0 && open_n > 0) {
            int left = open_n;
            std::vector<double> rest(zones.size(), -1.0);
            for (std::size_t z = 0; z < zones.size(); ++z) {
                if (pocket_id_[zones[z]] >= 0) continue;
                double const want = open_n * dens[zones[z]] / open_sum;
                seats[z] = int(want);
                rest[z] = want - seats[z];
                left -= seats[z];
            }
            while (left-- > 0) {
                std::size_t bz = 0;
                for (std::size_t z = 1; z < zones.size(); ++z) if (rest[z] > rest[bz]) bz = z;
                ++seats[bz];
                rest[bz] = -1.0;
            }
        }
        std::vector<int> given(ids.size(), -1), load(zones.size(), 0);
        for (int extra = 0; extra <= 1; ++extra) {
            for (;;) {
                int bs = -1, bz = -1, bd = kFar;
                for (std::size_t si = 0; si < ids.size(); ++si) {
                    if (given[si] >= 0) continue;
                    for (std::size_t z = 0; z < zones.size(); ++z) {
                        if (load[z] >= seats[z] + extra) continue;
                        if (zdist[z][at[si]] < bd) { bd = zdist[z][at[si]]; bs = int(si); bz = int(z); }
                    }
                }
                if (bs < 0) break;
                given[bs] = bz;
                ++load[bz];
            }
        }
        for (std::size_t si = 0; si < ids.size(); ++si)
            if (ids[si] == my_id_ && given[si] >= 0) open_zone_ = open_home_ = zones[given[si]];
    }
    static constexpr int kPocketMax = 32;

    // Multi-source walking distances from `src` over the move graph (through
    // portals, or only on foot).
    void walk_from(std::vector<Point> const& src, std::vector<int>& dist, bool portals) const {
        dist.assign(map_.w * map_.h, kFar);
        std::vector<int> queue;
        for (Point const& s : src) {
            int const t = map_.idx(s.x, s.y);
            if (dist[t] == 0) continue;
            dist[t] = 0;
            queue.push_back(t);
        }
        for (std::size_t head = 0; head < queue.size(); ++head) {
            int const cur = queue[head];
            for (int d = 0; d < 4; ++d) {
                int const nt = map_.next[cur * 4 + d];
                if (nt < 0 || dist[nt] != kFar) continue;
                if (!portals && map_.edge_type[cur * 4 + d] == 2) continue;
                dist[nt] = dist[cur] + 1;
                queue.push_back(nt);
            }
        }
    }

    bool within_two(Position a, Position b) const {
        for (int d = 0; d < 4; ++d) {
            if (adjacent(landing(a, detail::dir_from_index(d)), b)) return true;
        }
        return false;
    }

    bool adjacent(Position a, Position b) const {
        for (int d = 0; d < 4; ++d) {
            Position const n = landing(a, detail::dir_from_index(d));
            if (n == b) return true;
        }
        return false;
    }

    // Update pearl knowledge from the visible window.
  public:
    // A teammate reported (x, y) barren: no spawner (unless we saw one).
    void note_barren(int x, int y) {
        if (!map_known()) return;
        int const t = map_.idx(x, y);
        if (spawner_[t] < 0) {
            spawner_[t] = 0;
            if (!counted_[t]) {
                counted_[t] = 1;
                seen_tiles_++;
            }
        }
    }

    // A teammate found the far side of a portal bad (MSG_PORTAL_BAD): until
    // `until`, plans do not cross onto `land` (leaving is still fine).
    // A pocket is closed as a whole: it may have a landing per crossing
    // direction (Queen of Spades: two).
    void close_landing(Position land, int until) {
        if (!map_known()) return;
        int const t = map_.idx(land.x, land.y);
        closed_[t] = std::max(closed_[t], until);
        if (pocket_id_[t] < 0) return;
        for (int u = 0; u < map_.w * map_.h; ++u)
            if (pocket_id_[u] == pocket_id_[t]) closed_[u] = std::max(closed_[u], until);
    }
    // Tile in a portal pocket (see portal_pocket_prior).
    bool portal_pocket(int x, int y) const { return map_known() && pocket_id_[map_.idx(x, y)] >= 0; }
    // a and b are the same tile, or in the same portal pocket.
    bool same_landing(Position a, Position b) const {
        if (a == b) return true;
        if (!map_known()) return false;
        int const pa = pocket_id_[map_.idx(a.x, a.y)];
        return pa >= 0 && pa == pocket_id_[map_.idx(b.x, b.y)];
    }

  private:
    void observe(Controller const& ct) {
        enemy_heads_.clear();
        std::fill(blocked_.begin(), blocked_.end(), 0);
        for (auto const& tile : ct.get_tiles()) {
            Position const p = tile.get_position();
            int const t = map_.idx(p.x, p.y);
            seen_round_[t] = round_;
            if (auto const* part = tile.get_dragon()) {
                blocked_[t] = 1;
                if (part->get_team() != ct.get_team() && part->is_head()) enemy_heads_.push_back(p);
            }
            int const pt = tile.get_pearl_time();
            bool const had = pearl_[t] && last_seen_[t] == round_ - 1;
            if (tile.has_pearl() || pt >= 0) spawner_[t] = 1;
            else if (spawner_[t] < 0) spawner_[t] = 0;
            // The engine only accepts maps whose pearl beds are symmetric, so
            // the mirror tile is empty too, or spawns too. A spawner is only
            // copied into a portal pocket, where nobody can look from outside:
            // elsewhere a never-seen mirror spawner reads as a full pearl, and
            // the mirrors of our side lie in theirs (it drew dragons across:
            // Default 2/12, Trophy and Schooltime 4/12 vs the bot without).
            int const m = mirror_[t];
            if (spawner_[m] < 0 && active()->mirror_pearls && (spawner_[t] == 0 || pocket_id_[m] >= 0))
                spawner_[m] = spawner_[t];
            if (tile.has_pearl()) {
                pearl_[t] = 1;
            } else {
                pearl_[t] = 0;
                if (pt >= 0) {
                    spawn_due_[t] = round_ + pt;
                    // Eaten since last round: the fresh countdown is the gap drawn.
                    if (had) {
                        gap_sum_[t] += float(pt + 1);
                        gap_n_[t]++;
                        if (active()->mirror_pearls && pocket_id_[mirror_[t]] >= 0 && gap_n_[mirror_[t]] < gap_n_[t]) {
                            gap_sum_[mirror_[t]] += float(pt + 1);
                            gap_n_[mirror_[t]]++;
                        }
                        all_gap_sum_ += float(pt + 1);
                        all_gap_n_++;
                    }
                }
            }
            last_seen_[t] = round_;
            if (spawner_[t] >= 0 && !counted_[t]) {
                counted_[t] = 1;
                seen_tiles_++;
                seen_spawners_ += spawner_[t] == 1;
            }
        }
    }

    float mean_gap() const { return all_gap_n_ > 0 ? all_gap_sum_ / float(all_gap_n_) : 30.f; }
    // Chance an unseen tile holds a pearl: the spawner share seen so far.
    float unseen_prior() const {
        float const share = seen_tiles_ >= 40 ? float(seen_spawners_) / float(seen_tiles_) : 0.2f;
        return 0.5f * share;
    }

    void bfs(int source, std::vector<int>& dist, bool respect_blocked) const {
        std::fill(dist.begin(), dist.end(), kFar);
        static int queue[kMaxTiles];
        int head = 0, tail = 0;
        dist[source] = 0;
        queue[tail++] = source;
        while (head < tail) {
            int const cur = queue[head++];
            for (int d = 0; d < 4; ++d) {
                int const nt = map_.next[cur * 4 + d];
                if (nt < 0 || dist[nt] != kFar) continue;
                if (respect_blocked && blocked_[nt]) continue;
                if (closed_[nt] >= round_ && map_.edge_type[cur * 4 + d] == 2) continue;
                dist[nt] = dist[cur] + 1;
                queue[tail++] = nt;
            }
        }
    }

    // Expected pearls at tile t if we arrive in `eta` rounds.
    float expected(int t, int eta) const {
        if (spawner_[t] == 0) return 0.f;
        if (spawner_[t] < 0) {
            float pocket = 0.f;
            if (pocket_id_[t] >= 0 && round_ < active()->portal_scout_until) pocket = float(active()->portal_pocket_prior);
            if (has_prior_) {
                // A pearl has lain there since it spawned unless someone ate
                // it: the chance one came in the last prior_window rounds.
                if (prior_[t] <= 0) return pocket;
                float const window = float(std::min(round_ + eta, active()->prior_window));
                return std::max(pocket, std::min(0.9f, 1.f - std::exp(-prior_[t] * window)));
            }
            if (pocket > 0) return pocket;
            return learned_ && !rich_.empty() ? std::max(unseen_prior(), rich_value(t)) : unseen_prior();
        }
        if (pearl_[t]) return round_ - seen_round_[t] <= 20 ? 1.f : 0.7f;
        int const arrive = round_ + eta;
        if (spawn_due_[t] >= 0) {
            if (arrive >= spawn_due_[t]) return seen_round_[t] == round_ || arrive - spawn_due_[t] < 30 ? 0.9f : 0.75f;
            // A near-due tile is worth waiting beside.
            return spawn_due_[t] - arrive <= 2 ? 0.4f : 0.f;
        }
        // A spawner whose countdown we missed: chance it has spawned by arrival.
        return 0.8f * std::min(1.f, float(arrive - seen_round_[t]) * spawn_rate(t));
    }

    void plan(Controller const& ct) {
        Profile const& P = *active();
        target_ = -1;
        if (P.plan_weight <= 0) return;

        Position const head = ct.get_position();
        int const h_idx = map_.idx(head.x, head.y);
        bfs(h_idx, head_dist_, true);

        // Opening book: straight to our own zone.
        if (open_zone_ >= 0) {
            if (round_ >= P.open_until || head_dist_[open_zone_] <= P.open_arrive) {
                open_zone_ = -1;  // there (open_home_ keeps us in the zone until open_until)
            } else if (head_dist_[open_zone_] < kFar) {
                target_ = open_zone_;
                last_target_ = target_;
                bfs(target_, goal_dist_, false);
                return;
            }
        }

        // Visible allies claim the pearls they are closer to.
        std::vector<Position> allies;
        // Pockets holding one of our heads with a lower id: that one farms it.
        std::vector<int> taken_pockets;
        for (auto const& tile : ct.get_tiles()) {
            auto const* part = tile.get_dragon();
            if (part && part->is_head() && part->get_team() == ct.get_team() && part->get_id() != my_id_) {
                allies.push_back(tile.get_position());
                int const pk = pocket_id_[map_.idx(tile.get_position().x, tile.get_position().y)];
                if (P.pocket_crowd < 1.0 && pk >= 0 && part->get_id() < my_id_) taken_pockets.push_back(pk);
            }
        }

        int const n = map_.w * map_.h;
        for (int t = 0; t < n; ++t) {
            value_[t] = (head_dist_[t] < kFar && !blocked_[t]) ? expected(t, head_dist_[t]) : 0.f;
            if (value_[t] > 0 && P.fountain_bias > 0) value_[t] *= 1.f + float(P.fountain_bias) * spawn_rate(t);
        }

        bool const scout = learned_ && P.learn_sector != 1.0 && my_id_ > 1;
        double const sc_a = my_id_ * 2.39996323, sc_x = std::cos(sc_a), sc_y = std::sin(sc_a);
        double best = 0.0;
        int best_t = -1;
        for (int t = 0; t < n; ++t) {
            int const d = head_dist_[t];
            if (d == 0 || d >= kFar) continue;
            int const x = t % map_.w, y = t / map_.w;
            // Value of the tile plus what is walkable around it, so patches beat
            // lone pearls (graph neighbours: a fountain behind kelp doesn't count).
            double v = value_[t];
            double near = 0.0;
            for (int d1 = 0; d1 < 4; ++d1) {
                int const n1 = map_.next[t * 4 + d1];
                if (n1 < 0) continue;
                near += value_[n1] * 0.35;
                for (int d2 = 0; d2 < 4; ++d2) {
                    int const n2 = map_.next[n1 * 4 + d2];
                    if (n2 >= 0 && n2 != t) near += value_[n2] * 0.075;
                }
            }
            v += near;
            if (v <= 0.05) continue;

            for (Position const& a : allies) {
                int const ad = torus(a.x, a.y, x, y);
                if (ad + 1 < d) { v *= 0.3; break; }
            }
            // Whose side: walking distance from the spawns, portals included
            // (Queen of Spades: our portal's pocket lies in their half).
            if (P.enemy_side_value != 1.0 && !away_.empty()) {
                bool theirs;
                if (P.walk_sides) {
                    theirs = away_walk_[t] < home_walk_[t];
                } else {
                    int dh = kFar, da = kFar;
                    for (Point const& s : home_) dh = std::min(dh, torus(s.x, s.y, x, y));
                    for (Point const& s : away_) da = std::min(da, torus(s.x, s.y, x, y));
                    theirs = da < dh;
                }
                if (theirs) v *= P.enemy_side_value;
            }
            // Contest the middle first (contest_bonus): ground both sides
            // reach about as fast is taken by whoever gets there; our own
            // back field keeps.
            if (P.contest_bonus > 0 && round_ < P.contest_until && !away_.empty() &&
                home_walk_[t] < kFar && away_walk_[t] < kFar) {
                int const diff = std::abs(home_walk_[t] - away_walk_[t]);
                if (diff < P.contest_width) v *= 1.0 + P.contest_bonus * (1.0 - double(diff) / P.contest_width);
            }
            // Opening: ground the enemy's starters walk to sooner than we do
            // is eaten before we arrive (Trophy: calc's lower dragon is in
            // the cup by round 12 through the portal; our upper one walked
            // 20 tiles there and was rammed, its own handle left unfarmed).
            if (P.late_arrival_value < 1.0 && round_ < P.late_arrival_until && !away_.empty() && away_walk_[t] < kFar &&
                away_walk_[t] + P.late_arrival_margin <= d)
                v *= P.late_arrival_value;
            if (pocket_id_[t] >= 0 && std::find(taken_pockets.begin(), taken_pockets.end(), pocket_id_[t]) != taken_pockets.end())
                v *= P.pocket_crowd;
            if (open_home_ >= 0 && round_ < P.open_until) {
                int dx = std::abs(x - open_home_ % map_.w), dy = std::abs(y - open_home_ / map_.w);
                dx = std::min(dx, map_.w - dx);
                dy = std::min(dy, map_.h - dy);
                if (std::max(dx, dy) > P.open_spacing) v *= P.open_away;
            }
            if (scout && spawner_[t] < 0) {
                int dx = x - head.x, dy = y - head.y;
                if (dx > map_.w / 2) dx -= map_.w; else if (dx < -map_.w / 2) dx += map_.w;
                if (dy > map_.h / 2) dy -= map_.h; else if (dy < -map_.h / 2) dy += map_.h;
                if (dx * sc_x + dy * sc_y >= 0.5 * std::sqrt(double(dx * dx + dy * dy))) v *= P.learn_sector;
            }
            if (my_zone_ >= 0 && round_ >= P.zone_from && zone_[t] == my_zone_) v *= P.zone_mult;
            if (t == last_target_) v *= 1.15;  // stickiness against dithering
            double const score = v / (d + 3.0);
            if (score > best) { best = score; best_t = t; }
        }

        target_ = best_t;
        last_target_ = best_t;
        if (target_ >= 0) bfs(target_, goal_dist_, false);
    }

    // Zones: farthest-point seeds over the walking graph (portals included), each
    // reachable tile owned by its nearest seed. Deterministic: every process of the
    // team cuts the same zones, and a dragon's id picks its own.
    void make_zones(int Z) {
        int const n = map_.w * map_.h;
        zone_.assign(n, -1);
        my_zone_ = -1;
        if (Z <= 1 || my_id_ <= 1 || int(home_walk_.size()) != n) return;
        std::vector<int> best(n, kFar), d2(n), queue(n);
        int seed = -1;
        for (int t = 0; t < n && seed < 0; ++t) if (home_walk_[t] < kFar || away_walk_[t] < kFar) seed = t;
        for (int k = 0; k < Z && seed >= 0; ++k) {
            std::fill(d2.begin(), d2.end(), kFar);
            int head = 0, tail = 0;
            d2[seed] = 0; queue[tail++] = seed;
            while (head < tail) {
                int const cur = queue[head++];
                if (d2[cur] < best[cur]) { best[cur] = d2[cur]; zone_[cur] = k; }
                for (int d = 0; d < 4; ++d) {
                    int const nt = map_.next[cur * 4 + d];
                    if (nt < 0 || d2[nt] != kFar) continue;
                    d2[nt] = d2[cur] + 1;
                    queue[tail++] = nt;
                }
            }
            int far = -1, far_d = 0;
            for (int t = 0; t < n; ++t) if (best[t] < kFar && best[t] > far_d) { far_d = best[t]; far = t; }
            seed = far_d >= 3 ? far : -1;
            zones_ = k + 1;
        }
        if (zones_ > 1) my_zone_ = int((unsigned(my_id_) * 2654435761u >> 16) % unsigned(zones_));
    }

    int torus(int x1, int y1, int x2, int y2) const {
        int dx = std::abs(x1 - x2), dy = std::abs(y1 - y2);
        return std::min(dx, map_.w - dx) + std::min(dy, map_.h - dy);
    }

    bool initialised_ = false;
    State state_ = State::Detecting;
    bool shared_profile_ = false;
    bool just_identified_ = false;
    bool just_lost_ = false;
    int spawn_w_ = 0;
    std::vector<uint8_t> spawn_seen_;
    std::vector<int> spawn_list_;
    int candidates_[mapdb::kNumMaps] = {};
    int num_candidates_ = 0;
    int my_id_ = 0;
    int round_ = 0;
    int file_team_ = 0;
    bool my_letter_a_ = true;
    bool side_known_ = false;
    Profile const* profile_ = &general_profile();
    Profile known_profile_;  // known map without a profile: the planner on (known_plan_weight)
    Profile tuned_;  // the map's profile with grow_round from long_value()
    Profile const* macro_ = nullptr;
    bool macro_everywhere_ = false;
    Profile const* active() const {
        Profile const* p = macro_ && (macro_everywhere_ || state_ == State::Failed) ? macro_ : profile_;
        return p;
    }
    KnownMap map_;

    std::vector<int> seen_round_, spawn_due_;
    std::vector<uint8_t> pearl_, blocked_;
    // Learned pearl knowledge (the map file's timings are not trusted).
    std::vector<int8_t> spawner_;      // -1 never seen, 0 no, 1 spawns pearls
    std::vector<float> gap_sum_;       // respawn gaps seen per tile
    std::vector<int> gap_n_, last_seen_;
    std::vector<uint8_t> counted_;
    float all_gap_sum_ = 0.f;
    int all_gap_n_ = 0, seen_tiles_ = 0, seen_spawners_ = 0;
    std::vector<int> head_dist_, goal_dist_;
    std::vector<float> value_;
    std::vector<Position> enemy_heads_;
    std::vector<Point> home_, away_;
    std::vector<int> home_walk_, away_walk_, closed_, mirror_;
    std::vector<int> pocket_id_;  // portal pocket (its first tile), or -1
    std::vector<int> zone_;
    int zones_ = 0, my_zone_ = -1;
    std::vector<float> prior_;    // ladder spawn rate per tile (spawns per round), see map_priors.hpp
    bool has_prior_ = false;
    int target_ = -1;
    int last_target_ = -1;
    bool learned_ = false;
    int layout_version_ = 0;
    struct Rich { int x, y, count; };
    std::vector<Rich> rich_;
    std::vector<uint8_t> l_seen_;
    int sym_mask_ = 7;  // symmetries not yet ruled out: bit 0 rotation, 1 top-bottom, 2 left-right
    bool sym_changed_ = false;
    std::string l_edges_;
    std::vector<mapdb::PortalEdge> l_ports_;
    mapdb::MapInfo l_info_{};
    Profile l_profile_;
    int open_zone_ = -1, open_home_ = -1;
};

}  // namespace mapstrat
