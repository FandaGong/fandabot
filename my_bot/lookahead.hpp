#pragma once
// Look-ahead, in three parts:
//
//   1. Memory: what this dragon has seen, kept across the fog of war. Other
//      dragons' parts and heads with the round they were last seen (a part
//      seen lately may still be there; an old sighting fades), pearls, and
//      when pearls are due (the countdowns). Kelp and portals are remembered
//      by the World (g_macro and the identified map).
//   2. Forward simulation: every line of our next few moves (2-3, deeper
//      only while the turn's time allows), with the engine's rules for us: a
//      head may not step onto any segment (our own tail included: it leaves
//      only after the check), a pearl grows us and keeps the tail still.
//      A dead end kills a dragon under 4 long; a longer one splits out.
//   3. Gut check: each imagined future is scored as
//        length (what we grew to) + territory (tiles we reach before any
//        enemy head) - danger (enemy heads in reach, being boxed in).
//      A first step is worth its best line.
//
// Times are the bot's own clock: on the judge it is virtual (1 ms per million
// CPU points, and a turn spending 100M points dies).

#include "chamber_tactics.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <vector>

namespace look {

using unswbc::Controller;
using unswbc::Direction;
using unswbc::DragonPart;
using unswbc::Position;
using Clock = std::chrono::steady_clock;

// ---------------------------------------------------------------------------
// 1. Memory
// ---------------------------------------------------------------------------
struct Memory {
    enum Kind : uint8_t { NONE, ALLY, ALLY_HEAD, ENEMY, ENEMY_HEAD };
    int w = 0, h = 0;
    std::vector<uint8_t> kind;       // other dragons' parts, as last seen
    std::vector<int16_t> seen;       // round the tile was last seen (-1 never)
    std::vector<int16_t> pearl_due;  // round a pearl is due (-1 unknown), from the countdowns
    std::vector<uint8_t> pearl;      // a pearl lay there when last seen

    void init(int w_, int h_) {
        w = w_;
        h = h_;
        std::size_t const n = static_cast<std::size_t>(w) * h;
        kind.assign(n, NONE);
        seen.assign(n, -1);
        pearl_due.assign(n, -1);
        pearl.assign(n, 0);
    }
    int idx(Position p) const { return p.y * w + p.x; }

    void update(Controller const& ct, int round) {
        for (auto const& tile : ct.get_tiles()) {
            int const i = idx(tile.get_position());
            seen[i] = static_cast<int16_t>(round);
            pearl[i] = tile.has_pearl();
            int const pt = tile.get_pearl_time();
            pearl_due[i] = (!tile.has_pearl() && pt >= 0) ? static_cast<int16_t>(round + pt) : int16_t(-1);
            DragonPart const* part = tile.get_dragon();
            if (!part || part->get_id() == ct.get_id()) {
                kind[i] = NONE;
            } else {
                bool const ally = part->get_team() == ct.get_team();
                kind[i] = part->is_head() ? (ally ? ALLY_HEAD : ENEMY_HEAD) : (ally ? ALLY : ENEMY);
            }
        }
    }
    int age(int i, int round) const { return seen[i] < 0 ? 999 : round - seen[i]; }
};

inline Memory& memory() {
    static Memory m;
    return m;
}

struct Config {
    Clock::time_point deadline;
    int round = 0;
    int min_depth = 2;        // always searched in full (cheap: 3^2 lines per step)
    int max_depth = 3;        // deeper only while time allows
    bool hunter = false;      // a short dragon that wants head-to-heads: enemy reach is no danger
    int part_memory = 2;      // a part seen this many rounds ago still blocks
    int head_memory = 6;      // an enemy head seen this long ago still threatens (its reach grows)
    // Gut-check weights.
    double w_length = 10.0;   // per segment we end up with
    double w_territory = 1.0; // per tile we reach first
    double w_contact = 60.0;  // an enemy head could reach our head next step
    double w_near = 15.0;     // ...or the step after
    double w_boxed = 40.0;    // boxed in, 4+ long (a split gets out)
    double w_trapped = 500.0; // boxed in, under 4 long
    int territory_radius = 8;
};

struct Result {
    int depth = 0;                  // deepest depth searched in full (0: none)
    std::array<double, 4> value{};  // per first step (N, E, S, W), only where asked
    std::array<bool, 4> dies{};     // every line from that step dies (under 4 long)
    long lines = 0;
};

namespace detail {

constexpr int WALL = -1;
constexpr int UNKNOWN_EXIT = -2;
constexpr int NOT_CACHED = -3;
constexpr int16_t FAR = 999;

template <class World>
struct Search {
    World const& world;
    Controller const& ct;
    Config const& cfg;
    int w, h;
    std::vector<int> nb;        // landing tile per (tile, dir), WALL, UNKNOWN_EXIT or NOT_CACHED
    std::vector<uint8_t> other; // tiles other dragons hold (seen now or lately)
    std::vector<uint8_t> occ;   // our segments per tile
    std::vector<uint8_t> pearl; // tiles with a pearl (now or remembered)
    std::vector<int16_t> pearl_at;  // round offset a pearl appears (spawn due), FAR if none
    std::vector<int16_t> enemy_t;   // steps an enemy head needs (from its last sighting, aged)
    std::vector<uint8_t> ally_next; // tiles an allied head (in sight) may step onto next round
    std::vector<int16_t> dist;      // scratch for the territory BFS
    std::vector<int> queue;
    std::vector<int> seg;           // our segments, ring buffer, head at seg[head_i]
    int head_i = 0, tail_i = 0, len = 0;  // len: segments held in `seg`
    int length = 0;                       // our real length along this line (pearls eaten added)
    bool tail_known = true;
    bool timed_out = false;
    long lines = 0;

    Search(World const& wd, Controller const& c, Config const& cf, int w_, int h_)
        : world(wd), ct(c), cfg(cf), w(w_), h(h_) {
        std::size_t const n = static_cast<std::size_t>(w) * h;
        nb.assign(n * 4, NOT_CACHED);
        other.assign(n, 0);
        occ.assign(n, 0);
        pearl.assign(n, 0);
        pearl_at.assign(n, FAR);
        enemy_t.assign(n, FAR);
        ally_next.assign(n, 0);
        dist.assign(n, FAR);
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
    void push_head(int t) { head_i = (head_i - 1 + cap()) % cap(); seg[head_i] = t; occ[t]++; len++; }
    void pop_head() { occ[seg[head_i]]--; head_i = (head_i + 1) % cap(); len--; }
    int pop_tail() { tail_i = (tail_i - 1 + cap()) % cap(); int const t = seg[tail_i]; occ[t]--; len--; return t; }
    void push_tail(int t) { seg[tail_i] = t; tail_i = (tail_i + 1) % cap(); occ[t]++; len++; }

    bool free_tile(int t) const { return !occ[t] && !other[t]; }

    // 3. The gut check of the position after `steps` moves.
    double evaluate(int steps) {
        int const head = seg[head_i];
        double v = cfg.w_length * length;
        // Territory, and room: a BFS from our head against the enemy heads'
        // reach (tiles we get to strictly first), over free tiles.
        int reach = 0, ours = 0;
        queue.clear();
        dist[head] = 0;
        queue.push_back(head);
        for (std::size_t k = 0; k < queue.size(); ++k) {
            int const u = queue[k];
            int const du = dist[u];
            reach++;
            if (du + steps < enemy_t[u]) ours++;
            if (du >= cfg.territory_radius) continue;
            for (int d = 0; d < 4; ++d) {
                int const v2 = step(u, d);
                if (v2 < 0 || dist[v2] != FAR || !free_tile(v2)) continue;
                dist[v2] = static_cast<int16_t>(du + 1);
                queue.push_back(v2);
            }
        }
        for (int u : queue) dist[u] = FAR;
        v += cfg.w_territory * ours;
        // Boxed in: less room than our length (the tail frees some, so this
        // is a warning, not a verdict).
        if (reach < length) v -= length >= 4 ? cfg.w_boxed : cfg.w_trapped * (length - reach) / std::max(length, 1);
        // Danger: an enemy head in reach of ours.
        if (!cfg.hunter) {
            int const et = enemy_t[head] - steps;
            if (et <= 1) v -= cfg.w_contact;
            else if (et <= 2) v -= cfg.w_near;
        }
        return v;
    }

    // 2. Best gut check over every line of `left` more moves; the head is at
    // step t (the first step being 1).
    double line(int t, int left) {
        if (left == 0) {
            lines++;
            return evaluate(t);
        }
        int const head = seg[head_i];
        double best = -1e18;
        bool moved = false;
        for (int d = 0; d < 4; ++d) {
            int const n = step(head, d);
            if (n == WALL) continue;
            if (n == UNKNOWN_EXIT) {  // a portal with an unknown exit: the line ends here, alive
                moved = true;
                best = std::max(best, evaluate(t));
                continue;
            }
            if (!free_tile(n)) continue;
            int const tt = t + 1;
            // From our second step on, a tile beside an allied head may be
            // taken: it moves before we come back to it. Allies boxing each
            // other in was a third of our deaths (4 games), most of it a step
            // whose only way on was a tile a teammate took first.
            if (tt >= 2 && ally_next[n]) continue;
            moved = true;
            double pen = 0;
            if (!cfg.hunter && enemy_t[n] <= tt) pen = cfg.w_contact * (tt == 1 ? 1.0 : 0.5);  // it may be there first
            bool const eats = pearl[n] || pearl_at[n] <= tt;
            bool const was = pearl[n];
            int const was_at = pearl_at[n];
            push_head(n);
            int freed = -1;
            if (eats) {
                pearl[n] = 0;
                pearl_at[n] = FAR;
                length++;
            } else if (tail_known) {
                freed = pop_tail();
            }
            double const v = line(tt, left - 1) - pen;
            if (eats) length--;
            if (freed >= 0) push_tail(freed);
            pearl[n] = was;
            pearl_at[n] = static_cast<int16_t>(was_at);
            pop_head();
            best = std::max(best, v);
        }
        if (!moved) return length >= 4 ? evaluate(t) - cfg.w_boxed : -1e6 - left;  // boxed: split out, or die
        return best;
    }
};

}  // namespace detail

// firsts[d]: whether to rate first step d (N, E, S, W). body/n: our segments
// head first as far as known (n < len: the unseen tail is held still).
// pearls: pearls known to lie somewhere (seen now or remembered).
template <class World>
Result search(Controller const& ct, World const& world, int w, int h, Position const* body, int n, int len,
              std::vector<Position> const& pearls, std::array<bool, 4> const& firsts, Config const& cfg) {
    Result r;
    Memory const& mem = memory();
    detail::Search<World> s(world, ct, cfg, w, h);
    s.tail_known = n >= len;
    std::size_t const tiles = static_cast<std::size_t>(w) * h;
    // Enemy reach: an enemy head last seen `age` rounds ago can be `dist - age`
    // steps from a tile by now. A bucketed BFS from every such sighting, keyed
    // by dist - age (offset by head_memory so keys start at 0).
    int const off = cfg.head_memory;
    std::vector<std::vector<int>> bucket(static_cast<std::size_t>(off + 16));
    std::vector<int16_t> key(tiles, detail::FAR);
    for (std::size_t i = 0; i < tiles; ++i) {
        int const age = mem.age(static_cast<int>(i), cfg.round);
        uint8_t const k = mem.kind[i];
        if (k != Memory::NONE && age <= cfg.part_memory) s.other[i] = 1;
        if (k == Memory::ENEMY_HEAD && age <= cfg.head_memory) {
            key[i] = static_cast<int16_t>(off - age);
            bucket[off - age].push_back(static_cast<int>(i));
        }
        if (mem.pearl[i] && age <= 40) s.pearl[i] = 1;
        if (mem.pearl_due[i] >= 0 && mem.pearl_due[i] - cfg.round <= cfg.max_depth)
            s.pearl_at[i] = static_cast<int16_t>(std::max(1, mem.pearl_due[i] - cfg.round));
    }
    for (std::size_t b = 0; b + 1 < bucket.size(); ++b) {
        for (std::size_t k = 0; k < bucket[b].size(); ++k) {
            int const u = bucket[b][k];
            if (key[u] != static_cast<int>(b)) continue;
            s.enemy_t[u] = static_cast<int16_t>(std::max(0, static_cast<int>(b) - off));
            for (int dir = 0; dir < 4; ++dir) {
                int const v = s.step(u, dir);
                if (v < 0 || key[v] <= static_cast<int>(b) + 1) continue;
                key[v] = static_cast<int16_t>(b + 1);
                bucket[b + 1].push_back(v);
            }
        }
    }
    for (Position const& p : pearls) s.pearl[s.idx(p)] = 1;
    for (auto const& tile : ct.get_tiles()) {
        DragonPart const* part = tile.get_dragon();
        if (!part || !part->is_head() || part->get_id() == ct.get_id() || part->get_team() != ct.get_team()) continue;
        int const a = s.idx(tile.get_position());
        for (int dir = 0; dir < 4; ++dir) {
            int const v = s.step(a, dir);
            if (v >= 0) s.ally_next[v] = 1;
        }
    }
    int const known = std::min(n, len);
    s.seg.assign(static_cast<std::size_t>(known + cfg.max_depth + 4), 0);
    for (int k = 0; k < known; ++k) s.push_tail(s.idx(body[k]));
    s.length = len;
    int const head = s.seg[s.head_i];

    for (int depth = 1; depth <= cfg.max_depth; ++depth) {
        std::array<double, 4> cur{};
        std::array<bool, 4> dies{};
        for (int d = 0; d < 4 && !s.timed_out; ++d) {
            if (!firsts[d]) continue;
            // Checked per first step (a clock read is a host call on the judge):
            // the depths up to min_depth are always finished.
            if (depth > cfg.min_depth && Clock::now() > cfg.deadline) { s.timed_out = true; break; }
            int const nx = s.step(head, d);
            if (nx == detail::UNKNOWN_EXIT) { cur[d] = s.evaluate(1); continue; }
            if (nx < 0 || !s.free_tile(nx)) { cur[d] = -1e6; dies[d] = true; continue; }
            double pen = (!cfg.hunter && s.enemy_t[nx] <= 1) ? cfg.w_contact : 0.0;
            bool const eats = s.pearl[nx] || s.pearl_at[nx] <= 1;
            bool const was = s.pearl[nx];
            int const was_at = s.pearl_at[nx];
            s.push_head(nx);
            int freed = -1;
            if (eats) { s.pearl[nx] = 0; s.pearl_at[nx] = detail::FAR; s.length++; }
            else if (s.tail_known) freed = s.pop_tail();
            double const v = s.line(1, depth - 1) - pen;
            if (eats) s.length--;
            if (freed >= 0) s.push_tail(freed);
            s.pearl[nx] = was;
            s.pearl_at[nx] = static_cast<int16_t>(was_at);
            s.pop_head();
            cur[d] = v;
            dies[d] = v <= -1e5;
        }
        if (s.timed_out && depth > cfg.min_depth) break;
        r.value = cur;
        r.dies = dies;
        r.depth = depth;
        if (s.timed_out) break;
    }
    r.lines = s.lines;
    return r;
}

}  // namespace look
