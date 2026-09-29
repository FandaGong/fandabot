#pragma once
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

#include <algorithm>
#include <array>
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
    int split_len_small = 4;   // fewer than 10 dragons
    int split_len_mid = 5;     // 10..23 dragons
    int split_len_large = 6;   // 24+ dragons
    int max_units = 56;
    int split_until_round = 443;

    // Combat.
    bool kamikaze = true;              // short dragons may trade themselves for enemy heads
    int kamikaze_min_units = 1;        // ...but only while the team has at least this many dragons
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
    // Portal locks (main.cpp): a head on a portal mouth announces itself back
    // through the portal. Ally portal head-to-heads 283 -> 13 in 30 self-play
    // games; win rate vs the same bot without it 179-179-2.
    bool portal_locks = true;

    // Multipliers on the general engine's score terms.
    double center_rush = 1.205;
    double lane = 1.324;
    double spawner_pull = 1.224;
    double pearl_pull = 0.9619;
    double portal_pull = 1.155;
    double barren_repel = 1.058;

    // Map-knowledge planner (only active once the map is identified).
    double plan_weight = 0;          // score per BFS step of progress toward the target
    double fountain_bias = 0.0;        // extra value per unit spawn rate (fast-respawning tiles)
    double enemy_side_value = 0.8256;     // value multiplier for tiles the enemy reaches first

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
    // Turns past its own length a split child walks before it may enter a
    // dead end (tunnel rotation, main.cpp).
    int tunnel_cooldown = 3;
    double tunnel_value = 6000.0;
    // Forced towards a kelp tunnel with < 2 pearls, a len <= 4 dragon dies
    // outside instead of entering (self-play: 1/16 vs 9/16 without; off).
    bool tunnel_die_outside = false;
    // Rooms (room.hpp): enter one-door rooms only with a proven way out and
    // farm them (off: rooms are left to the old space rules), and the score
    // per pearl for entering a safe room.
    bool rooms = true;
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
    int champ_elect_round = 380;
    int feed_round = 405;
    int champ_memory_rounds = 60;
    int feed_die_dist = 3;
    double feed_pull = 6000.0;         // score per tile closer to the champion
    // Trades (hunt_target): an up-trade needs the enemy trade_up_gain longer;
    // otherwise one of our heads must be within trade_pickup_reach of the drops
    // and nearer than every other enemy head.
    int trade_up_gain = 2;
    int trade_pickup_reach = 3;
    // Rooms: pearls a room must hold for a harvest that may leave its last
    // staying part behind (room.hpp entry_pearls).
    int room_harvest_min_pearls = 3;
    // Fan-out strength and reach (ally heads within this many tiles).
    double fan_out_weight = 2600.0;
    int fan_out_radius = 6;
    // Look-ahead gut check (lookahead.hpp Config), used when lookahead_weight > 0.
    double la_w_length = 10.0;
    double la_w_territory = 1.0;
    double la_w_contact = 60.0;
    double la_w_near = 15.0;
    double la_w_boxed = 40.0;
    double la_w_trapped = 500.0;

    // Fan-out: heads steer away from nearby allied heads (main.cpp 6c).
    // Packs of our own small dragons boxing each other in were a third of
    // our deaths (4 games); it was on for Trauma only.
    bool fan_out = true;

    // Look-ahead (lookahead.hpp): search our own next moves as deep as the
    // time allows, and add weight x the best line's value to each move.
    // Times are the bot's own clock, which on the judge is virtual: 1 ms per
    // million CPU points, and a turn that spends 100M points dies. The rest
    // of a turn costs ~35M points at the median and up to ~80M at p99, so
    // the search takes what is left under a margin.
    double cpu_soft_ms = 50.0;  // past this, optional costly proofs are skipped (safe defaults)
    bool lookahead = true;
    double lookahead_ms = 15.0;        // at most this much of the turn...
    double lookahead_until_ms = 55.0;  // ...and never past this far into it
    double lookahead_trap_penalty = 150000.0;  // a step every line of which dies
    int lookahead_depth = 3;             // moves imagined (2 always, 3 while time allows)
    // Per gut-check point below the best step. 0: the look-ahead only vetoes
    // steps every line of which dies. Sandbox, 12 seeded games vs the veto
    // alone: 150 won 1/12 (vs 9/12), 15 lost one of 8 the veto won; the tuned
    // scores above already weigh length, room and enemy heads, and a second
    // opinion on top pulled moves off them.
    double lookahead_weight = 0.0;
    // Kamikaze sprint (a 2-3 long dragon sprints 2 steps onto a longer
    // enemy head). It read enemy lengths that were always 0, so it never
    // fired; once they were real it bled the team out (eliminated on Trophy
    // and Devil where the bot without it won). Off.
    bool kamikaze_sprint = false;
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
    int king_from_round = 100;           // crown + beacon from here (endgame champion from 380 regardless)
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
        if (state_ != State::Failed) detect(ct);
        if (state_ == State::Known) {
            observe(ct);
            plan(ct);
        }
    }

    Profile const& profile() const { return *active(); }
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
        if (spawner_[t] != 1) return 0.f;
        float const gap = gap_n_[t] > 0 ? gap_sum_[t] / gap_n_[t] : mean_gap();
        return 1.f / std::max(gap, 1.f);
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
            bonus -= active()->plan_weight * std::min(g, 60);
        }

        // Short dragons are hunters, unless they are all the team has left.
        bool const hunter = ct.get_length() < active()->head_contact_min_len &&
                            ct.get_unit_count() >= active()->kamikaze_min_units;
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

    bool may_trade(Controller const& ct) const {
        return active()->kamikaze && ct.get_unit_count() >= active()->kamikaze_min_units;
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
        num_candidates_ = 0;
        for (int i = 0; i < mapdb::kNumMaps; ++i) {
            if (mapdb::kMaps[i].w == w && mapdb::kMaps[i].h == h) candidates_[num_candidates_++] = i;
        }
        if (num_candidates_ == 0) state_ = State::Failed;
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
        int kept = 0;
        for (int c = 0; c < num_candidates_; ++c) {
            auto const& m = mapdb::kMaps[candidates_[c]];
            bool ok = true;
            for (auto const& tile : ct.get_tiles()) {
                if (!tile_consistent(m, tile)) { ok = false; break; }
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

    void identify(Controller const& ct, mapdb::MapInfo const& m) {
        state_ = State::Known;
        just_identified_ = true;
        map_.load(m);
        Profile const* p = profile_for(m.key);
        profile_ = p ? p : &general_profile();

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

        // Which side of the map file are we? Original dragons know for sure from
        // their id; split children fall back to the team letter (team 0 = A).
        file_team_ = ct.get_team() == unswbc::Team::A ? 0 : 1;
        for (int i = 0; i < m.num_spawns; ++i) {
            auto const& s = m.spawns[i];
            Position const head = ct.get_position();
            if (s.id == my_id_ && round_ <= 1 && head.x == s.x && head.y == s.y) file_team_ = s.team;
        }
        home_.clear();
        for (int i = 0; i < m.num_spawns; ++i) {
            if (m.spawns[i].team == file_team_) home_.push_back({m.spawns[i].x, m.spawns[i].y});
            else away_.push_back({m.spawns[i].x, m.spawns[i].y});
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
                dist[nt] = dist[cur] + 1;
                queue[tail++] = nt;
            }
        }
    }

    // Expected pearls at tile t if we arrive in `eta` rounds.
    float expected(int t, int eta) const {
        if (spawner_[t] == 0) return 0.f;
        if (spawner_[t] < 0) return unseen_prior();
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

        // Visible allies claim the pearls they are closer to.
        std::vector<Position> allies;
        for (auto const& tile : ct.get_tiles()) {
            auto const* part = tile.get_dragon();
            if (part && part->is_head() && part->get_team() == ct.get_team() && part->get_id() != my_id_) {
                allies.push_back(tile.get_position());
            }
        }

        int const n = map_.w * map_.h;
        for (int t = 0; t < n; ++t) {
            value_[t] = (head_dist_[t] < kFar && !blocked_[t]) ? expected(t, head_dist_[t]) : 0.f;
            if (value_[t] > 0 && P.fountain_bias > 0) value_[t] *= 1.f + float(P.fountain_bias) * spawn_rate(t);
        }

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
            if (P.enemy_side_value != 1.0 && !away_.empty()) {
                int dh = kFar, da = kFar;
                for (Point const& s : home_) dh = std::min(dh, torus(s.x, s.y, x, y));
                for (Point const& s : away_) da = std::min(da, torus(s.x, s.y, x, y));
                if (da < dh) v *= P.enemy_side_value;
            }
            if (t == last_target_) v *= 1.15;  // stickiness against dithering
            double const score = v / (d + 3.0);
            if (score > best) { best = score; best_t = t; }
        }

        target_ = best_t;
        last_target_ = best_t;
        if (target_ >= 0) bfs(target_, goal_dist_, false);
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
    int candidates_[mapdb::kNumMaps] = {};
    int num_candidates_ = 0;
    int my_id_ = 0;
    int round_ = 0;
    int file_team_ = 0;
    Profile const* profile_ = &general_profile();
    Profile const* macro_ = nullptr;
    bool macro_everywhere_ = false;
    Profile const* active() const {
        return macro_ && (macro_everywhere_ || state_ == State::Failed) ? macro_ : profile_;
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
    int target_ = -1;
    int last_target_ = -1;
};

}  // namespace mapstrat
