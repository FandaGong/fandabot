#pragma once
// Look-ahead: a time-boxed search over our own next moves.
//
// From each candidate first step it plays our dragon forward move by move,
// with the engine's rules for us: a head may not step onto any segment (our
// own tail included: it leaves only after the check), a pearl grows us (the
// tail stays), and the tail frees a tile every other step. Everything else is
// held still, pessimistically: other dragons' parts are walls, and each enemy
// head could be on any tile within t steps of it by step t (a risk, not a
// wall: it may go elsewhere). A dead end is death, unless we are 4+ long by
// then: a split gets out of it (harpoon, airlock), for a small loss.
//
// Iterative deepening: depth 2, 3, ... until the time budget runs out; the
// deepest depth searched in full for every first step is the one used, so the
// search is as deep as the turn's spare time allows (the engine gives a turn
// about 25 ms).
//
// Moves come from a World with the chamber_tactics.hpp step semantics
// (portals followed to known exits; an unknown exit ends the line, neutral).

#include "chamber_tactics.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <vector>

namespace look {

using unswbc::Controller;
using unswbc::Direction;
using unswbc::Position;
using Clock = std::chrono::steady_clock;

struct Config {
    Clock::time_point deadline;
    bool avoid_enemy_heads = true;  // hunters that want head-to-heads switch this off
    int max_depth = 24;
};

struct Result {
    int depth = 0;                 // deepest depth searched in full (0: none)
    std::array<double, 4> value{};  // per first step (N, E, S, W); only for requested ones
    long nodes = 0;
};

namespace detail {

constexpr int UNKNOWN_EXIT = -2;
constexpr int WALL = -1;
constexpr int NOT_CACHED = -3;

template <class World>
struct Search {
    World const& world;
    Controller const& ct;
    int w, h;
    std::vector<int> nb;           // w*h*4 landing tile, WALL, UNKNOWN_EXIT or NOT_CACHED
    std::vector<uint8_t> other;    // tiles held by other dragons' parts
    std::vector<uint8_t> occ;      // our segments per tile
    std::vector<uint8_t> pearl;
    std::vector<int16_t> enemy_t;  // steps an enemy head needs to reach the tile (ignoring bodies)
    std::vector<int> seg;          // ring buffer of our segments, head at seg[head_i]
    int head_i = 0, tail_i = 0, len = 0;
    bool tail_known = true;
    bool avoid_enemy = true;
    Clock::time_point deadline;
    long nodes = 0;
    bool timed_out = false;

    Search(World const& wd, Controller const& c, int w_, int h_) : world(wd), ct(c), w(w_), h(h_) {
        nb.assign(static_cast<std::size_t>(w) * h * 4, NOT_CACHED);
        other.assign(static_cast<std::size_t>(w) * h, 0);
        occ.assign(static_cast<std::size_t>(w) * h, 0);
        pearl.assign(static_cast<std::size_t>(w) * h, 0);
        enemy_t.assign(static_cast<std::size_t>(w) * h, 999);
    }

    int idx(Position p) const { return p.y * w + p.x; }
    Position pos(int i) const { return Position(i % w, i / w); }

    int step(int t, int d) {
        int& c = nb[static_cast<std::size_t>(t) * 4 + d];
        if (c != NOT_CACHED) return c;
        Position out;
        int const st = chamber::step(world, pos(t), Direction::get_direction_list()[d], out);
        c = st < 0 ? WALL : st == 0 ? UNKNOWN_EXIT : idx(out);
        return c;
    }

    int cap() const { return static_cast<int>(seg.size()); }
    void push_head(int t) {
        head_i = (head_i - 1 + cap()) % cap();
        seg[head_i] = t;
        occ[t]++;
        len++;
    }
    int pop_head() {
        int const t = seg[head_i];
        occ[t]--;
        head_i = (head_i + 1) % cap();
        len--;
        return t;
    }
    int pop_tail() {
        tail_i = (tail_i - 1 + cap()) % cap();
        int const t = seg[tail_i];
        occ[t]--;
        len--;
        return t;
    }
    void push_tail(int t) {
        seg[tail_i] = t;
        tail_i = (tail_i + 1) % cap();
        occ[t]++;
        len++;
    }

    // Best value reachable from here with `left` more steps; the head is at
    // step t (the first step being 1).
    double dfs(int t, int left) {
        if ((++nodes & 127) == 0 && Clock::now() > deadline) timed_out = true;
        if (timed_out) return 0;
        int const head = seg[head_i];
        if (left == 0) {
            int free_nb = 0;
            for (int d = 0; d < 4; ++d) {
                int const n = step(head, d);
                if (n == UNKNOWN_EXIT || (n >= 0 && !occ[n] && !other[n])) free_nb++;
            }
            return 0.3 * free_nb;
        }
        double best = -1e18;
        bool moved = false;
        for (int d = 0; d < 4; ++d) {
            int const n = step(head, d);
            if (n == WALL) continue;
            if (n == UNKNOWN_EXIT) {  // a portal with an unknown exit: the line ends here, alive
                moved = true;
                best = std::max(best, 1.0 * left);
                continue;
            }
            if (occ[n] || other[n]) continue;
            moved = true;
            double v = 1.0;  // alive one more step
            int const tt = t + 1;
            if (avoid_enemy && enemy_t[n] <= tt && tt <= 3) v -= (enemy_t[n] <= 1 ? 6.0 : 2.0);
            bool const eats = pearl[n] != 0;
            push_head(n);
            int freed = -1;
            if (eats) {
                pearl[n] = 0;
                v += 3.0 * std::pow(0.93, tt);
            } else if (tail_known) {
                freed = pop_tail();
            }
            v += dfs(tt, left - 1);
            if (freed >= 0) push_tail(freed);
            if (eats) pearl[n] = 1;
            pop_head();
            best = std::max(best, v);
            if (timed_out) return 0;
        }
        if (!moved) {
            // Boxed in: a split gets a 4+ long dragon out for a segment or two.
            return len >= 4 ? -10.0 : -100.0 - left;
        }
        return best;
    }
};

}  // namespace detail

// firsts[d]: whether to score first step d (N, E, S, W). body/n: our
// segments head first as far as known (n < len: the tail is out of sight and
// is held still). pearls: tiles holding a pearl. enemy_heads: to rate risk.
template <class World>
Result search(Controller const& ct, World const& world, int w, int h, Position const* body, int n, int len,
              std::vector<Position> const& pearls, std::vector<Position> const& enemy_heads,
              std::array<bool, 4> const& firsts, Config const& cfg) {
    Result r;
    detail::Search<World> s(world, ct, w, h);
    s.deadline = cfg.deadline;
    s.avoid_enemy = cfg.avoid_enemy_heads;
    s.tail_known = n >= len;
    for (auto const& tile : ct.get_tiles()) {
        auto const* part = tile.get_dragon();
        if (part && part->get_id() != ct.get_id()) s.other[s.idx(tile.get_position())] = 1;
    }
    for (Position const& p : pearls) s.pearl[s.idx(p)] = 1;
    // Enemy reach: BFS on the move graph from each enemy head.
    {
        std::vector<int> q;
        for (Position const& e : enemy_heads) {
            int const i = s.idx(e);
            if (s.enemy_t[i] == 0) continue;
            s.enemy_t[i] = 0;
            q.push_back(i);
        }
        for (std::size_t k = 0; k < q.size(); ++k) {
            int const u = q[k];
            if (s.enemy_t[u] >= 4) continue;
            for (int d = 0; d < 4; ++d) {
                int const v = s.step(u, d);
                if (v < 0 || s.enemy_t[v] <= s.enemy_t[u] + 1) continue;
                s.enemy_t[v] = static_cast<int16_t>(s.enemy_t[u] + 1);
                q.push_back(v);
            }
        }
    }
    int const known = std::min(n, len);
    s.seg.assign(static_cast<std::size_t>(known + cfg.max_depth + 4), 0);
    s.head_i = 0;
    s.tail_i = 0;
    s.len = 0;
    for (int k = 0; k < known; ++k) s.push_tail(s.idx(body[k]));
    int const head = s.seg[s.head_i];

    std::array<double, 4> cur{};
    for (int depth = 1; depth <= cfg.max_depth; ++depth) {
        for (int d = 0; d < 4; ++d) {
            cur[d] = 0;
            if (!firsts[d]) continue;
            int const nx = s.step(head, d);
            if (nx == detail::UNKNOWN_EXIT) {
                cur[d] = depth;
                continue;
            }
            if (nx < 0 || s.occ[nx] || s.other[nx]) {
                cur[d] = -100.0 - depth;
                continue;
            }
            double v = 1.0;
            if (s.avoid_enemy && s.enemy_t[nx] <= 1) v -= 6.0;
            bool const eats = s.pearl[nx] != 0;
            s.push_head(nx);
            int freed = -1;
            if (eats) {
                s.pearl[nx] = 0;
                v += 3.0 * 0.93;
            } else if (s.tail_known) {
                freed = s.pop_tail();
            }
            v += s.dfs(1, depth - 1);
            if (freed >= 0) s.push_tail(freed);
            if (eats) s.pearl[nx] = 1;
            s.pop_head();
            cur[d] = v;
            if (s.timed_out) break;
        }
        if (s.timed_out) break;
        r.value = cur;
        r.depth = depth;
    }
    r.nodes = s.nodes;
    return r;
}

}  // namespace look
