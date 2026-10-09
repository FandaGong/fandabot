#pragma once
// Pursuit, in two parts:
//
//   1. Flight: a dragon that must not die (the queen) plays its next few
//      turns forward against every enemy head it knows of (seen now,
//      remembered, or reported by the team). Each turn it takes up to its free
//      steps (ceil(L / 4)); an enemy head covers its free steps a turn plus
//      one burst of paid steps (a segment each, down to 2 long), so a 4-long
//      hunter 3 tiles off kills this turn. A tile an enemy can stand on by the
//      time we end a turn there is a risk, worse the sooner. A line is worth
//      its risks plus where it ends: turns of margin over the nearest hunter,
//      and the water we still reach before any of them.
//   2. Hunt field: walking distance over the whole remembered map (kelp and
//      portals as known) from a target, so a hunter closes along the real way
//      there instead of the straight line.

#include "chamber_tactics.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace pursuit {

using unswbc::Controller;
using unswbc::Direction;
using unswbc::DragonPart;
using unswbc::Position;

struct Threat {
    Position pos;
    int len = 4;  // as far as known (a lower bound)
    int age = 0;  // rounds since it was seen there
};

struct Config {
    int turns = 3;              // our turns played forward
    int free_steps = 1;         // ours a turn
    int paid_steps = 0;         // extra steps the first turn may pay for (a segment each)
    bool first_single = false;  // the first turn is one step (the nest's look ahead)
    bool tail_fixed = false;    // our tail is out of sight: the known part of the body stays put
    bool first_portals = false; // the first turn may cross a portal (its far side is out of sight)
    // This turn's steps stay on tiles we can see (3 tiles round the head):
    // beyond them a body is not in `blocked`, and a 36-long queen with nine
    // free steps fled four tiles west into one of ours she could not see
    // (Autarky v horse, round 495).
    bool first_in_sight = true;
    int min_enemy_len = 4;      // an enemy is taken to be at least this long (its tail may be out of sight)
    int max_burst = 3;
    int burst_bonus = 0;        // steps past the paid burst a hunter may have (a pearl on its way)
    int field_radius = 14;      // tiles an enemy head's reach is followed
    int room_cap = 24;          // tiles counted at a line's end
    double w_caught[3] = {1.0e6, 4.0e5, 1.5e5};  // an enemy can be on our head after turn 1, 2, 3
    double w_boxed = 6.0e5;     // no step left
    double w_margin = 3000.0;   // per turn of margin at the end (up to margin_cap)
    int margin_cap = 6;
    double w_room = 600.0;      // per tile we reach before them
    double w_dist = 60.0;       // per step from the nearest threat (up to field_radius)
    double w_pearl = 400.0;     // per pearl eaten on the way
    double w_paid = 30000.0;    // per segment paid
    std::vector<int16_t> const* pockets = nullptr;  // enclosure() of the map, if known
    int trap_size = 24;         // a line ending in a pocket smaller than this...
    double w_trap = 4000.0;     // ...loses this per tile short
    std::vector<uint8_t> const* exits = nullptr;    // open (not kelp, not portal) sides per tile, if known
    double w_narrow = 0.0;      // a line ending in a one-wide corridor (two exits or fewer: our own body shuts one)
    // A line ending near our own heads (they block hunters and trade with
    // them): this much per tile closer than friend_radius to the nearest.
    double w_friend = 0.0;
    bool room_vs_len = false;   // a line ending with room < our length + 2 counts as boxed
    // Leash: a line ending further than leash steps (walking) from home loses
    // w_leash per step beyond (home: distance per tile, FAR where unknown).
    std::vector<int16_t> const* home = nullptr;
    int leash = 0;
    double w_leash = 0.0;
    int friend_radius = 6;
};

struct Result {
    std::vector<Direction> path;  // this turn's steps (empty: no step at all)
    double value = 0.0;
    std::array<double, 4> first_value{-1e18, -1e18, -1e18, -1e18};  // best line per first step (N, E, S, W)
    int margin = 99;              // enemy turns to our head as it stands (99: none in reach)
    long lines = 0;
};

namespace detail {

constexpr int WALL = -1;
constexpr int NOT_CACHED = -3;
constexpr int16_t FAR = 999;

template <class World>
struct Flight {
    World const& world;
    Config const& cfg;
    int w, h;
    std::vector<int> nb;            // landing tile per (tile, dir), WALL (kelp, or a portal to nowhere known) or NOT_CACHED
    std::vector<uint8_t> other;     // tiles other dragons hold
    std::vector<uint8_t> occ;       // our segments per tile
    std::vector<uint8_t> pearl;
    std::vector<uint8_t> ally_next; // tiles an allied head may step onto next round
    std::vector<Position> friends;  // allied heads in sight
    std::vector<int16_t> enemy_t;   // enemy turns to stand there
    std::vector<int16_t> enemy_d;   // steps from the nearest threat
    std::vector<int16_t> dist;      // scratch
    std::vector<int> queue;
    std::vector<int> seg;           // our segments, ring buffer, head at seg[head_i]
    std::vector<double> leaf_memo;  // a line's end by head tile (the body's place hardly changes it)
    std::vector<uint8_t> leaf_done;
    int head_i = 0, tail_i = 0, len = 0;
    long lines = 0;
    std::array<double, 4> first_value{-1e18, -1e18, -1e18, -1e18};

    Flight(World const& wd, Config const& cf, int w_, int h_) : world(wd), cfg(cf), w(w_), h(h_) {
        std::size_t const n = static_cast<std::size_t>(w) * h;
        nb.assign(n * 4, NOT_CACHED);
        other.assign(n, 0);
        occ.assign(n, 0);
        pearl.assign(n, 0);
        ally_next.assign(n, 0);
        enemy_t.assign(n, FAR);
        enemy_d.assign(n, FAR);
        dist.assign(n, FAR);
        leaf_memo.assign(n, 0.0);
        leaf_done.assign(n, 0);
    }
    int idx(Position p) const { return p.y * w + p.x; }
    Position pos(int i) const { return Position(i % w, i / w); }
    int step(int t, int d) {
        int& c = nb[static_cast<std::size_t>(t) * 4 + d];
        if (c != NOT_CACHED) return c;
        Position out;
        c = chamber::step(world, pos(t), Direction::get_direction_list()[d], out) == 1 ? idx(out) : WALL;
        return c;
    }
    int cap() const { return static_cast<int>(seg.size()); }
    void push_head(int t) { head_i = (head_i - 1 + cap()) % cap(); seg[head_i] = t; occ[t]++; len++; }
    void pop_head() { occ[seg[head_i]]--; head_i = (head_i + 1) % cap(); len--; }
    int pop_tail() { tail_i = (tail_i - 1 + cap()) % cap(); int const t = seg[tail_i]; occ[t]--; len--; return t; }
    void push_tail(int t) { seg[tail_i] = t; tail_i = (tail_i + 1) % cap(); occ[t]++; len++; }
    bool free_tile(int t) const { return !occ[t] && !other[t]; }

    // An enemy head's reach from `src`: free steps a turn, one burst.
    void spread(Threat const& th) {
        int const elen = std::max(th.len, cfg.min_enemy_len);
        int const speed = (elen + 3) / 4;
        int const burst = std::clamp(elen - 2 + cfg.burst_bonus, 0, cfg.max_burst);
        int const src = idx(th.pos);
        queue.clear();
        dist[src] = 0;
        queue.push_back(src);
        for (std::size_t k = 0; k < queue.size(); ++k) {
            int const u = queue[k];
            int const du = dist[u];
            // Turns to stand on u: at least one, less the rounds it has had since we saw it.
            int const turns = (du == 0 ? 0 : std::max(1, (du - burst + speed - 1) / speed)) - th.age;
            enemy_t[u] = static_cast<int16_t>(std::min<int>(enemy_t[u], turns));
            enemy_d[u] = static_cast<int16_t>(std::min<int>(enemy_d[u], du));
            if (du >= cfg.field_radius) continue;
            for (int d = 0; d < 4; ++d) {
                int const v = step(u, d);
                if (v < 0 || dist[v] != FAR || other[v]) continue;
                dist[v] = static_cast<int16_t>(du + 1);
                queue.push_back(v);
            }
        }
        for (int u : queue) dist[u] = FAR;
    }

    // Where a line ends, after our turn t.
    double leaf(int t) {
        lines++;
        int const head = seg[head_i];
        if (leaf_done[head]) return leaf_memo[head];
        int const margin = std::min<int>(enemy_t[head] - t, cfg.margin_cap);
        double v = cfg.w_margin * margin + cfg.w_dist * std::min<int>(enemy_d[head], cfg.field_radius);
        int room = 0;
        queue.clear();
        dist[head] = 0;
        queue.push_back(head);
        for (std::size_t k = 0; k < queue.size() && static_cast<int>(queue.size()) < cfg.room_cap + 8; ++k) {
            int const u = queue[k];
            int const du = dist[u];
            // Ours if we stand there before they can.
            if (t + (du + cfg.free_steps - 1) / cfg.free_steps < enemy_t[u]) room++;
            for (int d = 0; d < 4; ++d) {
                int const v2 = step(u, d);
                if (v2 < 0 || dist[v2] != FAR || !free_tile(v2)) continue;
                dist[v2] = static_cast<int16_t>(du + 1);
                queue.push_back(v2);
            }
        }
        for (int u : queue) dist[u] = FAR;
        v += cfg.w_room * std::min(room, cfg.room_cap);
        if (room < 3) v -= cfg.w_boxed * 0.5;
        // Too little room to hold our body: a coil, then death (a 6-long queen
        // fled into a 7-tile pocket on Australia; a 7-long King into an 8-tile
        // U on Trauma). Was only "boxed" under 3 tiles.
        else if (cfg.room_vs_len && room < std::min(len + 2, cfg.room_cap)) v -= cfg.w_boxed * 0.5;
        if (cfg.pockets) v -= cfg.w_trap * std::max(0, cfg.trap_size - (*cfg.pockets)[head]);
        if (cfg.exits && (*cfg.exits)[head] <= 2) v -= cfg.w_narrow;
        if (cfg.home && cfg.w_leash > 0) {
            int const hd = (*cfg.home)[static_cast<std::size_t>(head)];
            if (hd > cfg.leash) v -= cfg.w_leash * (std::min<int>(hd, 60) - cfg.leash);
        }
        if (cfg.w_friend > 0 && !friends.empty()) {
            Position const at = pos(head);
            int nearest = cfg.friend_radius;
            for (Position const& f : friends) {
                int dx = std::abs(f.x - at.x), dy = std::abs(f.y - at.y);
                dx = std::min(dx, w - dx);
                dy = std::min(dy, h - dy);
                nearest = std::min(nearest, dx + dy);
            }
            v += cfg.w_friend * (cfg.friend_radius - nearest);
        }
        leaf_done[head] = 1;
        leaf_memo[head] = v;
        return v;
    }

    // Our turn t (1 = this one): the best of every path of 1..steps steps.
    // `first` collects turn 1's best path.
    double turn(int t, std::vector<Direction>* first) {
        int const free_n = t == 1 ? cfg.free_steps : std::min(cfg.free_steps, 2);
        int const max_n = t == 1 ? (cfg.first_single ? 1 : free_n + cfg.paid_steps) : free_n;
        double best = -1e18;
        std::vector<Direction> path;
        int first_d = 0;
        Position const origin = pos(seg[head_i]);
        auto walk = [&](auto&& self, int k, double carried) -> void {
            int const head = seg[head_i];
            for (int d = 0; d < 4; ++d) {
                int const n = step(head, d);
                if (n < 0 || !free_tile(n)) continue;
                if (t == 1 && cfg.first_in_sight) {
                    Position const at = pos(n);
                    int dx = std::abs(at.x - origin.x), dy = std::abs(at.y - origin.y);
                    dx = std::min(dx, w - dx);
                    dy = std::min(dy, h - dy);
                    if (std::max(dx, dy) > 3) continue;
                }
                if (t >= 2 && ally_next[n]) continue;
                if (t == 1 && !cfg.first_portals && world.portal(pos(head), Direction::get_direction_list()[d])) continue;
                if (k == 0) first_d = d;
                bool const eats = pearl[n];
                bool const pays = k + 1 > free_n;
                if (pays && len <= 2) continue;
                push_head(n);
                int freed = -1, freed2 = -1;
                if (eats) pearl[n] = 0;
                else if (len > 1 && !cfg.tail_fixed) freed = pop_tail();
                if (pays && len > 2 && !cfg.tail_fixed) freed2 = pop_tail();
                double const got = carried + (eats ? cfg.w_pearl : 0.0) - (pays ? cfg.w_paid : 0.0);
                // Ending the turn here.
                double v = got;
                if (enemy_t[n] <= t) v -= cfg.w_caught[std::min(t, 3) - 1];
                v += t < cfg.turns ? turn(t + 1, nullptr) : leaf(t);
                if (first) path.push_back(Direction::get_direction_list()[d]);
                if (v > best) {
                    best = v;
                    if (first) *first = path;
                }
                if (first) first_value[first_d] = std::max(first_value[first_d], v);
                if (k + 1 < max_n) self(self, k + 1, got);
                if (first) path.pop_back();
                if (freed2 >= 0) push_tail(freed2);
                if (freed >= 0) push_tail(freed);
                if (eats) pearl[n] = 1;
                pop_head();
            }
        };
        walk(walk, 0, 0.0);
        if (best < -1e17) return -cfg.w_boxed * (cfg.turns - t + 1);
        return best;
    }
};

}  // namespace detail

// body: our segments head first (all of them). blocked: tiles other dragons
// hold. ally_heads: allied heads in sight (the tiles beside them may be taken).
template <class World>
Result flee(World const& world, int w, int h, std::vector<Position> const& body, std::vector<Position> const& blocked,
            std::vector<Position> const& ally_heads, std::vector<Position> const& pearls,
            std::vector<Threat> const& threats, Config const& cfg) {
    Result r;
    detail::Flight<World> s(world, cfg, w, h);
    for (Position const& p : blocked) s.other[s.idx(p)] = 1;
    for (Position const& p : pearls) s.pearl[s.idx(p)] = 1;
    s.friends = ally_heads;
    for (Position const& a : ally_heads) {
        for (int d = 0; d < 4; ++d) {
            int const v = s.step(s.idx(a), d);
            if (v >= 0) s.ally_next[v] = 1;
        }
    }
    for (Threat const& th : threats) {
        s.other[s.idx(th.pos)] = 0;  // its own head does not stop it
        s.spread(th);
    }
    // Enemy heads stand where they were seen: not a step for us.
    for (Threat const& th : threats)
        if (th.age == 0) s.other[s.idx(th.pos)] = 1;
    s.seg.assign(body.size() + static_cast<std::size_t>(cfg.turns) * 8 + 16, 0);
    for (Position const& p : body) s.push_tail(s.idx(p));
    r.margin = s.enemy_t[s.seg[s.head_i]];
    r.value = s.turn(1, &r.path);
    r.first_value = s.first_value;
    r.lines = s.lines;
    return r;
}

// Walking distance to `target` from every tile within max_d (FAR beyond),
// over the whole remembered map; dragons do not block (they move).
template <class World>
void hunt_field(World const& world, int w, int h, Position target, int max_d, std::vector<int16_t>& out) {
    std::size_t const n = static_cast<std::size_t>(w) * h;
    out.assign(n, detail::FAR);
    std::vector<int> queue;
    queue.reserve(n);
    int const src = target.y * w + target.x;
    out[src] = 0;
    queue.push_back(src);
    for (std::size_t k = 0; k < queue.size(); ++k) {
        int const u = queue[k];
        int const du = out[u];
        if (du >= max_d) continue;
        Position const p(u % w, u / w);
        for (Direction d : Direction::get_direction_list()) {
            Position nx;
            if (chamber::step(world, p, d, nx) != 1) continue;
            int const v = nx.y * w + nx.x;
            if (out[v] != detail::FAR) continue;
            out[v] = static_cast<int16_t>(du + 1);
            queue.push_back(v);
        }
    }
}

// Pockets of a known map. A tile every way out of which passes one other
// tile (a cut tile of the move graph, portals included) lies in a pocket: one
// dragon standing in the door seals it. out[t] is the size of the smallest
// pocket holding t (OPEN_WATER if none): 1 for a dead-end tile, small down a
// tunnel or in a walled room with one door. next[t * 4 + d] is the tile a
// step leads to, or -1.
constexpr int16_t OPEN_WATER = 9999;
inline void enclosure(std::vector<int> const& next, int n, std::vector<int16_t>& out) {
    out.assign(static_cast<std::size_t>(n), OPEN_WATER);
    std::vector<int> disc(n, -1), low(n, 0), size(n, 1), parent(n, -1), at(n, 0), order;
    std::vector<uint8_t> skipped(n, 0);
    order.reserve(n);
    std::vector<int> stack;
    struct Cut { int door, child; };
    std::vector<Cut> cuts;
    for (int root = 0; root < n; ++root) {
        if (disc[root] >= 0) continue;
        int const first = static_cast<int>(order.size());
        cuts.clear();
        disc[root] = low[root] = first;
        order.push_back(root);
        stack.push_back(root);
        while (!stack.empty()) {
            int const v = stack.back();
            if (at[v] < 4) {
                int const u = next[static_cast<std::size_t>(v) * 4 + at[v]++];
                if (u < 0 || u == v) continue;
                if (u == parent[v] && !skipped[v]) { skipped[v] = 1; continue; }  // the edge we came by, once
                if (disc[u] >= 0) { low[v] = std::min(low[v], disc[u]); continue; }
                parent[u] = v;
                disc[u] = low[u] = static_cast<int>(order.size());
                order.push_back(u);
                stack.push_back(u);
            } else {
                stack.pop_back();
                int const p = parent[v];
                if (p < 0) continue;
                size[p] += size[v];
                low[p] = std::min(low[p], low[v]);
                if (low[v] >= disc[p]) cuts.push_back({p, v});
            }
        }
        int const comp = static_cast<int>(order.size()) - first;
        for (Cut const& c : cuts) {
            // Behind the door: the child's subtree, or the rest when that is the smaller side.
            int const inside = size[c.child], outside = comp - inside - 1;
            if (inside <= outside || outside <= 0) {
                if (c.door == root && inside == comp - 1) continue;  // the root with one child cuts nothing
                for (int k = disc[c.child]; k < disc[c.child] + inside; ++k)
                    out[order[k]] = static_cast<int16_t>(std::min<int>(out[order[k]], inside));
            } else if (outside < 256) {
                for (int k = first; k < first + comp; ++k) {
                    if ((k >= disc[c.child] && k < disc[c.child] + inside) || order[k] == c.door) continue;
                    out[order[k]] = static_cast<int16_t>(std::min<int>(out[order[k]], outside));
                }
            }
        }
    }
}

// Dead ends of a known map: out[t] is 0 for a tile on some loop of the move
// graph (it is never forced to turn back) and otherwise the steps from t back
// to the nearest such tile: a branch that only ends, however it forks.
inline void dead_end_depth(std::vector<int> const& next, int n, std::vector<int16_t>& out) {
    std::vector<int> deg(n, 0), queue;
    std::vector<uint8_t> gone(n, 0);
    for (int t = 0; t < n; ++t) {
        for (int d = 0; d < 4; ++d) {
            int const u = next[static_cast<std::size_t>(t) * 4 + d];
            if (u >= 0 && u != t) deg[t]++;
        }
        if (deg[t] <= 1) queue.push_back(t);
    }
    for (std::size_t k = 0; k < queue.size(); ++k) {
        int const t = queue[k];
        if (gone[t]) continue;
        gone[t] = 1;
        for (int d = 0; d < 4; ++d) {
            int const u = next[static_cast<std::size_t>(t) * 4 + d];
            if (u < 0 || u == t || gone[u]) continue;
            if (--deg[u] <= 1) queue.push_back(u);
        }
    }
    out.assign(static_cast<std::size_t>(n), 0);
    queue.clear();
    std::vector<uint8_t> seen(n, 0);
    for (int t = 0; t < n; ++t)
        if (!gone[t]) { seen[t] = 1; queue.push_back(t); }
    for (std::size_t k = 0; k < queue.size(); ++k) {
        int const t = queue[k];
        for (int d = 0; d < 4; ++d) {
            int const u = next[static_cast<std::size_t>(t) * 4 + d];
            if (u < 0 || seen[u]) continue;
            seen[u] = 1;
            out[u] = static_cast<int16_t>(out[t] + 1);
            queue.push_back(u);
        }
    }
}

}  // namespace pursuit
