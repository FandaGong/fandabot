#pragma once
// Squeeze: move (or sprint) so that every step an enemy head can take next
// kills it: kelp, a dragon's body, or a head (a head-to-head kills both,
// whatever the lengths). Our body across the tile in front of a head that is
// hugging kelp, or across the mouth of the pocket it is in, is the classic
// case; any mix of kelp, our body and other bodies that closes the last exit
// counts.
//
// Engine rules this relies on (checked with scripted bots on custom maps):
//   * Dragons act one at a time, in id order, every round; a split child gets
//     the next id. So the enemy's next move sees our body as it is after this
//     move, and every dragon acting in between (the "window") may have moved.
//   * A moving head is checked before its tail leaves: stepping onto any
//     segment, its own tail included, kills it. No action at all kills it too.
//   * A boxed dragon of length 4+ can survive by splitting (the head stands
//     still). A boxed dragon of length 2-3 cannot split and dies.
//   * A sprint of n steps costs n-1 segments; the body after it is the path,
//     then the old body, cut to the new length.
//
// Only parts that are sure to still be there when the enemy moves count as
// walls: our body after this move, the enemy's own body, and other dragons'
// parts, except the last few segments of a dragon acting in the window
// (its tail moves away, up to 3 tiles for a 2-step sprint).
//
// Map knowledge comes from a World with:
//   Step step(Position, Direction, Position& out)   WALL, LAND (out set) or UNKNOWN

#include "helper.hpp"

#include <algorithm>
#include <vector>

namespace squeeze {

using unswbc::Controller;
using unswbc::Direction;
using unswbc::DragonPart;
using unswbc::Position;
using unswbc::Tile;

enum class Step { WALL, LAND, UNKNOWN };

constexpr int MAX_TRACE = 64;
constexpr int WINDOW_TAIL = 3;  // tail tiles a dragon acting before the enemy may free

struct Config {
    bool may_trade = false;  // this dragon may be lost to a head-to-head
    int trade_max_len = 3;   // ...if at most this long after the move
    bool allow_sprint = true;
};

struct Plan {
    std::vector<Direction> moves;  // empty: no squeeze worth making
    int target_id = -1;
    Position target{-1, -1};
    double value = 0;
    bool kill = false;        // the target cannot split out of it
    bool trade_risk = false;  // the target can ram our new head instead
};

// A dragon's segments head first, as far as vision follows them. A body
// segment faces the segment in front of it. tail_known: the trace ended with
// every neighbour of its last segment in sight, so that segment is the tail.
struct Trace {
    int id = -1;
    int n = 0;
    bool tail_known = false;
    bool ours = false;      // on our team
    bool may_die = false;   // may die (and vanish) before the enemy moves

    Position parts[MAX_TRACE];
    bool contains(Position p, int from = 0) const {
        for (int i = from; i < n; ++i)
            if (parts[i] == p) return true;
        return false;
    }
};

inline Trace trace_from(Controller const& ct, Position head, int id) {
    Trace t;
    t.id = id;
    t.parts[t.n++] = head;
    while (t.n < MAX_TRACE) {
        Position const cur = t.parts[t.n - 1];
        bool found = false, all_seen = true;
        for (Direction d : Direction::get_direction_list()) {
            Position const p = cur.add_dir(d);
            Tile const* tile = ct.get_tile(p);
            if (!tile) { all_seen = false; continue; }
            DragonPart const* part = tile->get_dragon();
            if (!part || part->get_id() != id || part->is_head()) continue;
            if (!(p.add_dir(part->get_dir()) == cur)) continue;
            t.parts[t.n++] = p;
            found = true;
            break;
        }
        if (!found) {
            t.tail_known = all_seen;
            break;
        }
    }
    return t;
}

namespace detail {

// Every visible dragon's trace, looked up by id.
struct Dragons {
    std::vector<Trace> traces;
    Trace const* find(int id) const {
        for (auto const& t : traces)
            if (t.id == id) return &t;
        return nullptr;
    }
};

// A dragon may die before the enemy moves if a head of the other team is one
// step from its head (a head-to-head kills both) or it has no free step.
template <class World>
Dragons scan(Controller const& ct, World const& world) {
    Dragons ds;
    for (Tile const& tile : ct.get_tiles()) {
        DragonPart const* part = tile.get_dragon();
        if (!part || !part->is_head()) continue;
        ds.traces.push_back(trace_from(ct, tile.get_position(), part->get_id()));
        ds.traces.back().ours = part->get_team() == ct.get_team();
    }
    for (auto& t : ds.traces) {
        Position const h = t.parts[0];
        bool free_step = false;
        for (Direction d : Direction::get_direction_list()) {
            Position x;
            Step const s = world.step(h, d, x);
            if (s == Step::WALL) continue;
            if (s == Step::UNKNOWN) { free_step = true; continue; }
            Tile const* xt = ct.get_tile(x);
            if (!xt || !xt->get_dragon()) free_step = true;
            for (auto const& o : ds.traces) {
                if (o.ours == t.ours) continue;
                Position y;
                if (x == o.parts[0]) t.may_die = true;
                for (Direction od : Direction::get_direction_list())
                    if (world.step(o.parts[0], od, y) == Step::LAND && y == h) t.may_die = true;
            }
        }
        if (!free_step) t.may_die = true;
    }
    return ds;
}

// Does dragon d act after us and before the enemy e's next move?
inline bool in_window(int d, int me, int e) {
    if (me < e) return d > me && d < e;
    return d > me || d < e;
}

// What the enemy's head meets on tile x at its next move.
enum class Cell { FREE, BLOCK, OUR_HEAD };

template <class Body>
Cell cell_at(Controller const& ct, Dragons const& ds, Body const& post, int post_n, int me, int e, Position x) {
    for (int i = 0; i < post_n; ++i)
        if (post[i] == x) return i == 0 ? Cell::OUR_HEAD : Cell::BLOCK;
    Tile const* tile = ct.get_tile(x);
    if (!tile) return Cell::FREE;  // out of sight: assume open
    DragonPart const* part = tile->get_dragon();
    if (!part) return Cell::FREE;
    int const d = part->get_id();
    if (d == me) return Cell::FREE;  // a tile our tail leaves this move
    if (d == e) return Cell::BLOCK;
    Trace const* t = ds.find(d);
    if (t && t->may_die) return Cell::FREE;
    if (!in_window(d, me, e)) return Cell::BLOCK;
    // Acting in the window: only segments well clear of its tail are sure.
    if (!t) return Cell::FREE;
    int const keep = std::max(1, t->n - WINDOW_TAIL);
    for (int i = 0; i < keep; ++i)
        if (t->parts[i] == x) return Cell::BLOCK;
    return Cell::FREE;
}

}  // namespace detail

// How an enemy head fares against one of our candidate moves.
struct Verdict {
    bool boxed = false;       // every step it can take kills it
    bool ours = false;        // our body closes at least one of those steps
    bool can_ram = false;     // one of its steps is onto our new head
};

template <class World, class Body>
Verdict judge(Controller const& ct, World const& world, detail::Dragons const& ds, Body const& post, int post_n,
              int me, Trace const& enemy) {
    Verdict v;
    v.boxed = true;
    Position const head = enemy.parts[0];
    for (Direction d : Direction::get_direction_list()) {
        Position x;
        Step const s = world.step(head, d, x);
        if (s == Step::WALL) continue;
        if (s == Step::UNKNOWN) { v.boxed = false; return v; }
        detail::Cell const c = detail::cell_at(ct, ds, post, post_n, me, enemy.id, x);
        if (c == detail::Cell::FREE) { v.boxed = false; return v; }
        if (c == detail::Cell::OUR_HEAD) v.can_ram = true;
        for (int i = 0; i < post_n; ++i)
            if (post[i] == x) v.ours = true;
    }
    return v;
}

// Room for our head after the move: a step it can take next turn (not back
// into its neck, not onto any part that stays) into at least `need` tiles.
template <class World, class Body>
bool has_room(Controller const& ct, World const& world, Body const& post, int post_n, Direction facing, int need) {
    auto blocked = [&](Position p) {
        for (int i = 0; i < post_n; ++i)
            if (post[i] == p) return true;
        Tile const* t = ct.get_tile(p);
        return t && t->get_dragon() && t->get_dragon()->get_id() != ct.get_id();
    };
    for (Direction d : Direction::get_direction_list()) {
        if (d == facing.get_opposite()) continue;
        Position first;
        Step const s = world.step(post[0], d, first);
        if (s == Step::WALL) continue;
        if (s == Step::UNKNOWN) return true;
        if (blocked(first)) continue;
        // Bounded flood fill over free tiles; unseen tiles count as open.
        Position seen[16];
        int n = 0;
        seen[n++] = first;
        for (int q = 0; q < n && n < need; ++q) {
            if (!ct.get_tile(seen[q])) return true;
            for (Direction dd : Direction::get_direction_list()) {
                Position nx;
                Step const ss = world.step(seen[q], dd, nx);
                if (ss == Step::WALL) continue;
                if (ss == Step::UNKNOWN) return true;
                if (nx == post[0] || blocked(nx)) continue;
                if (std::find(seen, seen + n, nx) != seen + n) continue;
                seen[n++] = nx;
                if (n >= need) break;
            }
        }
        if (n >= need) return true;
    }
    return false;
}

// The best squeeze this turn, if any. body: our segments head first (as far
// as traced, n_body of them), length: our length.
template <class World>
Plan plan(Controller const& ct, World const& world, Position const* body, int n_body, Config const& cfg) {
    Plan best;
    int const me = ct.get_id();
    int const length = ct.get_length();
    Direction const facing = ct.get_dir();

    detail::Dragons const ds = detail::scan(ct, world);
    std::vector<Trace const*> targets;
    for (auto const& t : ds.traces) {
        Tile const* tile = ct.get_tile(t.parts[0]);
        if (tile && tile->get_dragon()->get_team() != ct.get_team()) targets.push_back(&t);
    }
    if (targets.empty()) return best;

    auto occupied = [&](Position p) {
        Tile const* t = ct.get_tile(p);
        return !t || t->get_dragon();
    };

    // Candidate moves: one step, or a 2-step sprint.
    struct Cand {
        std::vector<Direction> moves;
        Position path[2];
        int steps;
    };
    std::vector<Cand> cands;
    for (Direction d1 : Direction::get_direction_list()) {
        if (d1 == facing.get_opposite()) continue;
        Position s1;
        if (world.step(body[0], d1, s1) != Step::LAND || occupied(s1)) continue;
        cands.push_back({{d1}, {s1, s1}, 1});
        if (!cfg.allow_sprint || length < 3) continue;
        for (Direction d2 : Direction::get_direction_list()) {
            if (d2 == d1.get_opposite()) continue;
            Position s2;
            if (world.step(s1, d2, s2) != Step::LAND || occupied(s2) || s2 == body[0]) continue;
            cands.push_back({{d1, d2}, {s1, s2}, 2});
        }
    }
    if (cands.empty()) return best;

    // Our body after each candidate move, and each target's verdict under it.
    int const n_cand = static_cast<int>(cands.size());
    std::vector<std::vector<Position>> posts(n_cand);
    for (int c = 0; c < n_cand; ++c) {
        int const new_len = length - (cands[c].steps - 1);
        auto& post = posts[c];
        for (int k = cands[c].steps - 1; k >= 0; --k) post.push_back(cands[c].path[k]);
        for (int i = 0; i < n_body && static_cast<int>(post.size()) < new_len; ++i) post.push_back(body[i]);
    }

    // Every enemy head acts once before our next turn: any head one step
    // from our new head may ram it, target or not.
    auto rammers = [&](Position h, int skip_id) {
        int n = 0;
        for (Trace const* e : targets) {
            if (e->id == skip_id) continue;
            for (Direction d : Direction::get_direction_list()) {
                Position x;
                if (world.step(e->parts[0], d, x) == Step::LAND && x == h) { ++n; break; }
            }
        }
        return n;
    };

    // Never box in one of our own heads (one that some other move leaves free).
    std::vector<char> boxes_ally(n_cand, 0);
    for (auto const& a : ds.traces) {
        if (!a.ours || a.id == me) continue;
        std::vector<char> boxed(n_cand, 0);
        int n_boxed = 0;
        for (int c = 0; c < n_cand; ++c) {
            boxed[c] = judge(ct, world, ds, posts[c], static_cast<int>(posts[c].size()), me, a).boxed;
            n_boxed += boxed[c];
        }
        if (n_boxed == n_cand) continue;
        for (int c = 0; c < n_cand; ++c) boxes_ally[c] |= boxed[c];
    }

    for (Trace const* e : targets) {
        std::vector<Verdict> vs(n_cand);
        int boxed_count = 0;
        for (int c = 0; c < n_cand; ++c) {
            vs[c] = judge(ct, world, ds, posts[c], static_cast<int>(posts[c].size()), me, *e);
            boxed_count += vs[c].boxed;
        }
        // Boxed whatever we do: no need to spend this turn on it.
        if (boxed_count == 0 || boxed_count == n_cand) continue;

        int const e_len = e->n;  // lower bound unless tail_known
        bool const kill = e->tail_known && e_len <= 3;
        // A kill takes the whole dragon; a longer one must split (losing
        // length off its longest) or die, and may not know to split.
        double const gain = kill ? e_len : 2.0 + 0.25 * e_len;

        for (int c = 0; c < n_cand; ++c) {
            Verdict const& v = vs[c];
            if (!v.boxed || !v.ours || boxes_ally[c]) continue;
            // Pay a segment only for a sure kill: a sprint to box a dragon
            // that can split out lost big_empty 2-6 on length.
            if (cands[c].steps > 1 && !kill) continue;
            int const new_len = length - (cands[c].steps - 1);
            double cost = cands[c].steps - 1;
            bool const expendable = cfg.may_trade && new_len <= cfg.trade_max_len;
            // It may take our head with it instead: fine only for a drone
            // worth less than the target.
            if (v.can_ram) {
                if (!expendable || new_len >= e_len) continue;
                cost += new_len;
            }
            // Rammed by another head, our body vanishes and frees the exits.
            if (rammers(posts[c][0], e->id) > 0) continue;
            auto const& post = posts[c];
            Direction const last = cands[c].moves.back();
            bool const room = has_room(ct, world, post, static_cast<int>(post.size()), last, std::min(new_len + 1, 12));
            if (!room) {
                // Stuck after it: only a drone trading itself for a kill.
                if (!expendable || !kill || new_len >= e_len) continue;
                cost += new_len;
            }
            double const value = gain - cost;
            if (value <= 0) continue;
            bool const better = value > best.value ||
                                (value == best.value && cands[c].steps < static_cast<int>(best.moves.size()));
            if (!better) continue;
            best.moves = cands[c].moves;
            best.value = value;
            best.target_id = e->id;
            best.target = e->parts[0];
            best.kill = kill;
            best.trade_risk = v.can_ram;
        }
    }
    return best;
}

}  // namespace squeeze
