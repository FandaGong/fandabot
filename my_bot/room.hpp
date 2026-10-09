#pragma once
// Rooms: a pocket of at most chamber::CHAMBER_MAX tiles with a loop, reached
// through one door tile. A dragon may enter one on purpose and farm it, but
// only while it can PROVE it still gets out: every turn inside, the move (or
// split) it takes must leave a way for its head to reach the door again.
//
// The proof is an exact search over the dragon's own future moves inside the
// room (rooms are tiny, so it is cheap), with the engine's rules: a head may
// not step onto any segment, its own tail included (the tail leaves only after
// the check). Growth is pessimistic: stepping onto a tile that holds a pearl,
// has one due by then, or is a spawner whose countdown we cannot see, is
// assumed to grow the dragon (its tail stays). Other dragons must not be in
// the room (the caller checks). A dragon passing over the door frees it once
// its tail has gone by, so the door opens after that many steps.
//
// A split is the escape of last resort: the parent (head part) stays this
// turn and the child (the tail part, reversed) moves later in the round. A
// split is taken only if the parent can still get out with the child's body
// in the way and the child can get out with the parent's body in the way.

#include "chamber_tactics.hpp"
#include "cpu_guard.hpp"
#include "squeeze.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <unordered_set>
#include <vector>

namespace room {

using unswbc::Controller;
using unswbc::Direction;
using unswbc::DragonPart;
using unswbc::Position;
using unswbc::Tile;

constexpr int MAX_N = chamber::CHAMBER_MAX + 1;  // room tiles plus the door
constexpr int OUTSIDE = -1;
constexpr int SEARCH_BUDGET = 20000;             // nodes per proof
// All proofs of one turn together: the nested ones (a split, then the part
// that stays, then its split) each had their own budget and multiplied to the
// judge's CPU limit (two 5-long dragons died of it on Trauma on the ladder).
constexpr long TURN_BUDGET = 60000;   // about 30M of the 100M (a full single proof costs ~14M)
inline long g_turn_nodes = 0;
// Nodes cost more the longer the body (each copies and scans it): 60000 of
// them ran to 67M for a 25 long dragon. The budget also ends on the turn's
// clock (cpu_guard.hpp): at g_room_stop every search still running finds
// nothing, as when the nodes run out.
inline double g_room_stop = cpu::ROOM_STOP;
inline bool spent() {
    if (++g_turn_nodes > TURN_BUDGET) return true;
    if ((g_turn_nodes & 63) == 0 && cpu::ms() > g_room_stop) g_turn_nodes = TURN_BUDGET + 1;
    return g_turn_nodes > TURN_BUDGET;
}
// Profile::room_split_first (see plan): off, a move that counts on a later
// split, the part that stays maybe lost, is taken before any split now.
inline bool g_split_first = true;
inline bool g_progress = true;     // with a pearl in the room, steps that close on it come first
constexpr int DOOR_MARGIN = 6;                   // extra rounds the door may be blocked by a passer-by

struct Model {
    int n = 0;                 // room tiles; index n is the door
    Position pos[MAX_N];
    int nb[MAX_N][4];          // neighbour index per direction, -1 for kelp
    bool pearl[MAX_N] = {};    // lying there now
    int due[MAX_N];            // rounds until a pearl appears (-1 none/unknown)
    bool spawner[MAX_N] = {};
    uint32_t blocked = 0;      // room tiles holding other dragons (as walls)
    uint32_t danger = 0;       // blocked, plus tiles their heads could step to next
    int door_release = 0;      // steps until the door is free of other dragons

    // Steps from room tile i out onto the door (ignoring bodies), or 99.
    int to_door(int i) const {
        int dist[MAX_N], q[MAX_N], h = 0, t = 0;
        std::fill(dist, dist + MAX_N, 99);
        dist[i] = 0;
        q[t++] = i;
        while (h < t) {
            int const u = q[h++];
            if (u == n) return dist[u];
            for (int k = 0; k < 4; ++k) {
                int const v = nb[u][k];
                if (v < 0 || dist[v] != 99) continue;
                dist[v] = dist[u] + 1;
                q[t++] = v;
            }
        }
        return 99;
    }
    int find(Position p) const {
        for (int i = 0; i <= n; ++i)
            if (pos[i] == p) return i;
        return OUTSIDE;
    }
    bool door_free() const { return door_release == 0; }
};

// The room holding `inner` behind `door`, or false if there is none (not a
// looped pocket, not all in sight, or a portal inside).
// need_visible: every room tile in sight (a proof needs it; recognising the
// room's shape does not). A room running through a portal is never all in
// sight (vision stops at portals): on an identified map its layout is known,
// and its unseen tiles are taken as spawners (they may grow us) with no
// dragon in them.
template <class World>
bool build(Controller const& ct, World const& world, Position inner, Position door, Model& m, bool need_visible = true) {
    chamber::Chamber c;
    int pearls = 0;
    if (chamber::analyze_chamber(ct, world, inner, door, pearls, &c) > chamber::CHAMBER_MAX) return false;
    if (!c.looped() || (need_visible && !c.visible && !c.through_portal)) return false;
    // A real door opens onto the rest of the map: some neighbour of it
    // outside the room leads to more than CHAMBER_MAX tiles. (A tile inside a
    // bigger room also cuts a smaller looped region off; it is not a way out.)
    bool opens = false;
    for (Direction d : Direction::get_direction_list()) {
        Position out;
        int const st = chamber::step(world, door, d, out);
        if (st < 0) continue;
        if (st == 0) { opens = true; break; }
        if (c.contains(out)) continue;
        int p2 = 0;
        if (chamber::analyze_chamber(ct, world, out, door, p2) > chamber::CHAMBER_MAX) { opens = true; break; }
    }
    if (!opens) return false;
    m = Model{};
    m.n = c.n;
    for (int i = 0; i < c.n; ++i) m.pos[i] = c.tiles[i];
    m.pos[m.n] = door;
    for (int i = 0; i <= m.n; ++i) {
        Tile const* t = ct.get_tile(m.pos[i]);
        m.due[i] = -1;
        if (!t) {
            m.pearl[i] = world.pearl(m.pos[i]);
            m.spawner[i] = c.through_portal || world.spawner(m.pos[i]);
        }
        if (t) {
            m.pearl[i] = t->has_pearl();
            // A spawner under a body shows no countdown: remember it from earlier.
            m.spawner[i] = t->has_pearl() || t->get_pearl_time() >= 0 || world.spawner(m.pos[i]);
            if (!t->has_pearl() && t->get_pearl_time() >= 0) m.due[i] = t->get_pearl_time();
            DragonPart const* part = t->get_dragon();
            if (part && part->get_id() != ct.get_id()) {
                if (i < m.n) {
                    m.blocked |= 1u << i;
                } else {
                    // The door: free once the segments from here back to its tail have passed.
                    m.door_release = 8;
                    for (Tile const& ht : ct.get_tiles()) {
                        DragonPart const* hp = ht.get_dragon();
                        if (!hp || !hp->is_head() || hp->get_id() != part->get_id()) continue;
                        squeeze::Trace const tr = squeeze::trace_from(ct, ht.get_position(), hp->get_id());
                        for (int k = 0; k < tr.n; ++k)
                            if (tr.parts[k] == m.pos[i] && tr.tail_known) m.door_release = tr.n - k;
                    }
                }
            }
        }
        auto const dirs = Direction::get_direction_list();  // N, E, S, W
        for (int k = 0; k < 4; ++k) {
            m.nb[i][k] = -1;
            if (i == m.n) continue;  // from the door we are out
            Position np;
            if (chamber::step(world, m.pos[i], dirs[k], np) != 1) continue;
            m.nb[i][k] = m.find(np);
        }
    }
    // Other dragons move too: keep off their bodies and every tile their heads
    // could step to next (pessimistic, so a proof around them still holds).
    m.danger = m.blocked;
    for (int i = 0; i < m.n; ++i) {
        Tile const* t = ct.get_tile(m.pos[i]);
        DragonPart const* part = t ? t->get_dragon() : nullptr;
        if (!part || part->get_id() == ct.get_id() || !part->is_head()) continue;
        for (int k = 0; k < 4; ++k)
            if (m.nb[i][k] >= 0 && m.nb[i][k] < m.n) m.danger |= 1u << m.nb[i][k];
        // Right of way at the door goes to the newer dragon (higher id): a
        // split child always outranks the farmer that made it. We wait for a
        // newer dragon to walk out (it holds the door for its length); an
        // older one waits for us.
        if (part->get_id() < ct.get_id()) continue;
        squeeze::Trace const tr = squeeze::trace_from(ct, m.pos[i], part->get_id());
        int const other_len = tr.tail_known ? tr.n : 16;
        m.door_release = std::max(m.door_release, m.to_door(i) + other_len);
    }
    return true;
}

namespace detail {

struct State {
    std::array<int8_t, 40> body{};  // head first; OUTSIDE for segments out of the room
    int len = 0;                    // segments in `body`
    bool clipped = false;           // the dragon is longer than `body` holds (the rest lie outside: a room has fewer tiles)
    int grow = 0;
    int step = 0;
    uint32_t occ(int n) const {
        uint32_t o = 0;
        for (int i = 0; i < len; ++i)
            if (body[i] >= 0 && body[i] <= n) o |= 1u << body[i];
        return o;
    }
};

inline bool grows(Model const& m, int j, int step) {
    if (j >= m.n) return false;
    if (m.pearl[j]) return true;
    if (m.due[j] >= 0) return m.due[j] <= step + 1;
    return m.spawner[j];  // a spawner whose countdown we cannot see
}

struct Search {
    Model const& m;
    uint32_t extra_block;  // e.g. the other half of a split
    int nodes = 0;
    std::unordered_set<uint64_t> seen;
    // Tiles another dragon is walking off (a split child): tile j is free
    // from our move number rel[j] on (0: no such block).
    int8_t const* rel = nullptr;
    bool held(int j, int step) const { return rel && step + 1 < rel[j]; }

    // Most steps this body can keep moving (up to cap), door or not.
    int survive(State const& s, int cap) {
        if (s.step >= cap || ++nodes > SEARCH_BUDGET || spent()) return s.step;
        int const head = s.body[0];
        if (head == m.n) return cap;  // out: it lives
        uint32_t const occupied = s.occ(m.n) | m.danger | extra_block;
        int best = s.step;
        for (int d = 0; d < 4 && best < cap; ++d) {
            int const j = m.nb[head][d];
            if (j < 0 || (occupied >> j & 1u) || held(j, s.step)) continue;
            if (j == m.n && s.step + 1 <= m.door_release) continue;
            State t = s;
            for (int i = std::min(t.len, 39); i > 0; --i) t.body[i] = t.body[i - 1];
            t.body[0] = int8_t(j);
            if (grows(m, j, s.step) && t.len < 39) t.len++;
            t.step++;
            best = std::max(best, survive(t, cap));
        }
        return best;
    }

    // Steps for the head to reach the door, or -1.
    int run(State const& s) {
        if (++nodes > SEARCH_BUDGET || spent()) return -1;
        int const head = s.body[0];
        if (head == m.n) return 0;
        uint64_t const key = (uint64_t(s.occ(m.n)) << 24) | (uint64_t(head & 0xFF) << 16) |
                             (uint64_t(std::min(s.len, 63)) << 8) | uint64_t(std::min(s.step, 255));
        if (!seen.insert(key).second) return -1;
        uint32_t const occupied = s.occ(m.n) | m.danger | extra_block;
        for (int d = 0; d < 4; ++d) {
            int const j = m.nb[head][d];
            if (j < 0 || (occupied >> j & 1u) || held(j, s.step)) continue;
            if (j == m.n && s.step + 1 <= m.door_release) continue;  // someone still on the door
            State t = s;
            // The new head goes in front; the tail leaves unless we grow.
            for (int i = std::min(t.len, 39); i > 0; --i) t.body[i] = t.body[i - 1];
            t.body[0] = int8_t(j);
            bool const g = grows(m, j, s.step);
            if (g && t.len < 39) t.len++;
            t.step++;
            int const r = run(t);
            if (r >= 0) return r + 1;
        }
        return -1;
    }
};

inline State state_of(Model const& m, Position const* body, int traced, int len) {
    State s;
    s.len = std::min(len, 39);
    s.clipped = len > 39;
    for (int i = 0; i < s.len; ++i) s.body[i] = int8_t(i < traced ? m.find(body[i]) : OUTSIDE);
    return s;
}

}  // namespace detail

// Steps for this body to get its head out through the door (-1: no proof).
inline int escape(Model const& m, detail::State const& s, uint32_t extra_block = 0, int8_t const* rel = nullptr) {
    detail::Search search{m, extra_block, 0, {}, rel};
    return search.run(s);
}

// The two parts of a split of `st` (child = its last `child` segments,
// reversed), and when the child's tiles come free for the parent: the child
// moves later in the round of the split and once every round after, before
// the parent's move, so its tail tile is free at the parent's first move, the
// next at its second... (the old proofs held every child tile until the whole
// child was out of the door, so a parent whose head was shut in by its own
// body had none, shed its head 2 long and died next to the child's tail).
// `late`: rounds the child may hold its tail longer (it eats on its way).
struct Parts {
    detail::State p, c;
    int8_t rel[MAX_N] = {};
    int c_dist = 0;       // the child's way to the door
    bool c_inside = false;
};
inline Parts parts_of(Model const& m, detail::State const& st, int child, int late) {
    Parts r;
    int const len = st.len, parent = len - child;
    r.p.len = parent;
    r.p.step = st.step + 1;  // the split is the parent's turn
    for (int i = 0; i < parent; ++i) r.p.body[i] = st.body[i];
    r.c.len = child;
    r.c.step = st.step;
    for (int i = 0; i < child; ++i) r.c.body[i] = st.body[len - 1 - i];
    int const c_head = r.c.body[0];
    r.c_inside = c_head != OUTSIDE;
    r.c_dist = c_head == OUTSIDE || c_head == m.n ? 0 : m.to_door(c_head);
    for (int i = 0; i < child; ++i)
        if (r.c.body[i] >= 0 && r.c.body[i] <= m.n) r.rel[r.c.body[i]] = int8_t(std::min(120, r.p.step + child - i + late));
    return r;
}
// A pearl the child's head (a room tile) can step onto at once: eating it
// keeps its tail where it is one round more.
inline int child_late(Model const& m, detail::State const& st, int child) {
    int const c_head = st.body[st.len - 1];
    if (c_head < 0 || c_head >= m.n) return 0;
    uint32_t const occ = st.occ(m.n) | m.blocked;
    for (int d = 0; d < 4; ++d) {
        int const j = m.nb[c_head][d];
        if (j >= 0 && j < m.n && !(occ >> j & 1u) && detail::grows(m, j, st.step)) return 1;
    }
    return 0;
}

// A split now after which the parent can walk on behind the child (its tiles
// come free one a round) and out, and the child gets out past the parent.
// Tried when no split passes the stricter test above. The smallest parent
// that works: its head is in the tight spot, the child has the way out.
inline int trailing_split(Controller const& ct, Model const& m, detail::State const& now, int len) {
    if (len < 4 || !ct.can_split(2)) return 0;
    if (now.clipped || len > now.len) return 0;  // longer than the model holds: see safe_split
    for (int child = len - 2; child >= 2; --child) {
        if (!ct.can_split(child)) continue;
        int const late = child_late(m, now, child);
        Parts const s = parts_of(m, now, child, late);
        Model mp = m;
        mp.door_release = std::max(m.door_release, s.c_dist + child + 1 + late);
        if (escape(mp, s.p, 0, s.rel) < 0) continue;
        if (!s.c_inside) return child;
        uint32_t p_occ = s.p.occ(m.n);
        if (s.p.body[0] >= 0 && s.p.body[0] < m.n)
            for (int d = 0; d < 4; ++d) {
                int const j = m.nb[s.p.body[0]][d];
                if (j >= 0 && j < m.n && !s.rel[j]) p_occ |= 1u << j;
            }
        if (escape(m, s.c, p_occ) >= 0) return child;
    }
    return 0;
}

// A split (child size) after which both parts provably get out, or 0. The
// parent (head part) stands still this turn; the child (tail part, reversed)
// moves last this round. The largest parent that works is kept: it farms on.
inline int safe_split(Controller const& ct, Model const& m, detail::State const& now, int len) {
    if (len < 4 || !ct.can_split(2)) return 0;
    // A dragon longer than the model holds (39 segments): no proof, and the
    // general logic sheds it out. The loops below ran on its real length,
    // off the end of `body`: from 41 long they read and wrote what lay
    // behind it, and from 45 the parent's copy overwrote its own length and
    // the search ran off the stack. The process died, and the dragon with
    // it (72 crash reports, every one here; on rich generated maps up to 38
    // dragons a game, each 45+ long, ours and the opponent's alike).
    if (now.clipped || len > now.len) return 0;
    for (int child = 2; child <= len - 2; ++child) {
        if (!ct.can_split(child)) continue;
        int const parent = len - child;
        detail::State p, c;
        p.len = parent;
        for (int i = 0; i < parent; ++i) p.body[i] = now.body[i];
        c.len = child;
        for (int i = 0; i < child; ++i) c.body[i] = now.body[len - 1 - i];
        // The child walks out over the door first: the parent's way out must
        // not need the door until the child's tail is through it.
        Model mp = m;
        int const c_head = c.body[0];
        int const c_dist = c_head == OUTSIDE ? 0 : (c_head == m.n ? 0 : m.to_door(c_head));
        mp.door_release = std::max(m.door_release, c_dist + child + 1);
        if (c_head == OUTSIDE) {
            // The child's head is out of the room already: only the parent needs a way out.
            if (escape(mp, p) >= 0) return child;
            continue;
        }
        // The parent moves every round while the child walks out: the child
        // also keeps off every tile the parent's head could step to.
        uint32_t p_occ = p.occ(m.n);
        if (p.body[0] >= 0 && p.body[0] < m.n) {
            for (int d = 0; d < 4; ++d) {
                int const j = m.nb[p.body[0]][d];
                if (j >= 0 && j < m.n) p_occ |= 1u << j;
            }
        }
        if (escape(mp, p, c.occ(m.n)) >= 0 && escape(m, c, p_occ) >= 0) return child;
    }
    return 0;
}

// A way out that may run through a later split: walk on (eating, growing)
// until the head is out, or until we are 4+ long and a split gets both parts
// out. A short dragon entering a pearl-filled 2x2 room can do neither at the
// door: it grows to 4 inside and splits (2 loop on, 2 walk out), so the
// room ends up with more dragons. The old proof looked only at a split right
// now and never let 2-3 long dragons in.
// rel: tiles a split child is walking off, and the move from which each is
// free (see Parts).
// sacrifice: a split whose child walks out is enough, the part that stays
// may be lost later (a harvest, like the harpoon's tip).
inline bool escape_or_split(Controller const& ct, Model const& m, detail::State const& s, int8_t const* rel = nullptr,
                            int depth = 2, int budget = 3000, bool sacrifice = false);

// A split of `st` whose child walks out and whose parent (staying) can in
// turn get out, possibly through a split of its own (depth more levels).
inline bool split_then_out(Controller const& ct, Model const& m, detail::State const& st, int depth, bool sacrifice) {
    // The split happens later, at the simulated length: ct.can_split would
    // judge our length now (2-3 at the door: never).
    int const len = st.len;
    if (len < 4 || ct.get_unit_count() + 2 > ct.unit_limit) return false;
    if (st.clipped) return false;  // its real tail is not in the model: no split can be proven
    for (int child = 2; child <= len - 2; ++child) {
        int const late = child_late(m, st, child);
        Parts const s = parts_of(m, st, child, late);
        Model mp = m;
        mp.door_release = std::max(m.door_release, st.step + s.c_dist + child + 1 + late);
        bool child_out = !s.c_inside;
        if (!child_out) {
            uint32_t p_occ = s.p.occ(m.n);
            if (s.p.body[0] >= 0 && s.p.body[0] < m.n)
                for (int d = 0; d < 4; ++d) {
                    int const j = m.nb[s.p.body[0]][d];
                    if (j >= 0 && j < m.n && !s.rel[j]) p_occ |= 1u << j;
                }
            child_out = escape(m, s.c, p_occ) >= 0;
        }
        // The parent walks on behind the child as its tiles come free.
        if (child_out && (sacrifice || escape_or_split(ct, mp, s.p, s.rel, depth - 1, 1500))) return true;
    }
    return false;
}

// A way out that may run through later splits: walk on (eating, growing)
// until the head is out, or until we are 4+ long and a split sends a child
// out while the part that stays can get out in turn (depth levels of
// splits). A short dragon entering a pearl-filled 2x2 room can do neither at
// the door: it grows to 4 inside and splits (2 loop on, 2 walk out), grows
// again and splits again, so the room ends up with more dragons. The old
// proof looked only at a split right now and never let 2-3 long dragons in.
inline bool escape_or_split(Controller const& ct, Model const& m, detail::State const& s, int8_t const* rel,
                            int depth, int budget, bool sacrifice) {
    std::unordered_set<uint64_t> seen;
    int nodes = 0;
    auto dfs = [&](auto&& self, detail::State const& st) -> bool {
        if (++nodes > budget || spent()) return false;
        int const head = st.body[0];
        if (head == m.n) return true;
        if (depth > 0 && st.len >= 4 && split_then_out(ct, m, st, depth, sacrifice)) return true;
        uint64_t const key = (uint64_t(st.occ(m.n)) << 24) | (uint64_t(head & 0xFF) << 16) |
                             (uint64_t(std::min(st.len, 63)) << 8) | uint64_t(std::min(st.step, 255));
        if (!seen.insert(key).second) return false;
        uint32_t const occupied = st.occ(m.n) | m.danger;
        for (int d = 0; d < 4; ++d) {
            int const j = m.nb[head][d];
            if (j < 0 || (occupied >> j & 1u) || (rel && st.step + 1 < rel[j])) continue;
            if (j == m.n && st.step + 1 <= m.door_release) continue;
            detail::State t = st;
            for (int i = std::min(t.len, 39); i > 0; --i) t.body[i] = t.body[i - 1];
            t.body[0] = int8_t(j);
            if (detail::grows(m, j, st.step) && t.len < 39) t.len++;
            t.step++;
            if (self(self, t)) return true;
        }
        return false;
    };
    return dfs(dfs, s);
}

struct Decision {
    enum Kind { NONE, MOVE, SPLIT } kind = NONE;
    Direction dir = Direction::NORTH;
    int child = 0;
};

// Our head stands in a room: the door is the tile near us whose removal cuts
// our region to a looped pocket of at most CHAMBER_MAX tiles.
// The largest such room wins (doors opening onto the open map only).
template <class World>
bool find_room(Controller const& ct, World const& world, Position head, Model& m) {
    bool found = false;
    Model cand;
    // Door candidates: tiles within 7 steps on the move graph (a 16-tile
    // room's far corner is 6 from its door; through a portal the door may
    // lie anywhere on the map).
    Position q[64];
    int dist[64];
    int qh = 0, qt = 0;
    q[qt] = head;
    dist[qt++] = 0;
    while (qh < qt) {
        Position const p = q[qh];
        int const dp = dist[qh++];
        if (dp > 0 && build(ct, world, head, p, cand) && (!found || cand.n > m.n)) {
            m = cand;
            found = true;
        }
        if (dp == 7) continue;
        for (Direction d : Direction::get_direction_list()) {
            Position np;
            if (chamber::step(world, p, d, np) != 1) continue;
            if (std::find(q, q + qt, np) != q + qt || qt == 64) continue;
            q[qt] = np;
            dist[qt++] = dp + 1;
        }
    }
    return found;
}

// This turn's move or split for a dragon whose head is in a room it can
// prove its way out of. NONE: not in such a room (or no proof at all).
template <class World>
Decision plan(Controller const& ct, World const& world, Position const* body, int traced, int len) {
    g_turn_nodes = 0;
    g_room_stop = std::min(cpu::ms() + cpu::ROOM_SPAN, cpu::ROOM_STOP);
    Decision r;
    Model m;
    if (!find_room(ct, world, body[0], m)) return r;
    // Other dragons inside (a child we just split, walking out) are walls
    // with a margin round their heads (Model::danger).
    detail::State const now = detail::state_of(m, body, traced, len);
    int const head = now.body[0];
    if (head < 0 || head >= m.n) return r;

    bool pearls_left = false;
    for (int i = 0; i < m.n; ++i) pearls_left |= m.pearl[i] || (m.due[i] >= 0 && m.due[i] <= 2);

    // Moves in order of preference:
    //   1. a way out that survives the door being blocked DOOR_MARGIN more
    //      rounds (someone passing by): pearls first, leave when the room is bare;
    //   2. a way out at all: take the quickest (leave before it closes);
    //   3. a split whose two parts both get out (splitting to win back the
    //      margin filled rooms with children that could not get out).
    Model robust = m;
    robust.door_release = m.door_release + DOOR_MARGIN;
    enum Proof { WALK, SPLIT_LATER, SACRIFICE };
    // Steps to the nearest pearl lying in the room (bodies ignored), 99: none.
    int to_pearl[MAX_N];
    {
        int q[MAX_N], qh = 0, qt = 0;
        std::fill(to_pearl, to_pearl + MAX_N, 99);
        for (int i = 0; i < m.n; ++i)
            if (m.pearl[i]) { to_pearl[i] = 0; q[qt++] = i; }
        while (qh < qt) {
            int const u = q[qh++];
            for (int k = 0; k < 4; ++k) {
                int const v = m.nb[u][k];
                if (v < 0 || v >= m.n || to_pearl[v] != 99) continue;
                to_pearl[v] = to_pearl[u] + 1;
                q[qt++] = v;
            }
        }
    }
    // closing: only steps that eat or bring the head nearer a pearl.
    auto pick = [&](Model const& mm, bool leaving, Proof proof, bool closing = false) {
        int best = -1, best_score = -1000000;
        for (int d = 0; d < 4; ++d) {
            int const j = m.nb[head][d];
            if (j < 0 || ((now.occ(m.n) | m.blocked) >> j & 1u)) continue;
            if (j == m.n && !m.door_free()) continue;
            if (j < m.n && (m.danger >> j & 1u)) continue;  // a head beside it may take it first
            if (closing && (j == m.n || to_pearl[j] >= to_pearl[head])) continue;
            detail::State t = now;
            for (int i = std::min(t.len, 39); i > 0; --i) t.body[i] = t.body[i - 1];
            t.body[0] = int8_t(j);
            if (detail::grows(m, j, 0) && t.len < 39) t.len++;
            t.step = 1;
            int out = j == m.n ? 0 : escape(mm, t);
            if (out < 0 && proof != WALK && escape_or_split(ct, mm, t, nullptr, 2, 3000, proof == SACRIFICE)) out = 30;
            if (out < 0) continue;
            int score = (pearls_left && !leaving) ? (m.pearl[j] ? 1000 : 0) - out : -out * 10;
            if (j == m.n && pearls_left && !leaving) score -= 500;  // don't walk out on a meal
            if (score > best_score) { best_score = score; best = d; }
        }
        return best;
    };
    auto move = [&](int best) {
        r.kind = Decision::MOVE;
        r.dir = Direction::get_direction_list()[best];
        return r;
    };
    Proof const first = g_split_first ? WALK : SACRIFICE;
    int best = -1;
    if (g_progress && g_split_first && to_pearl[head] < 99) {
        // A pearl lies in here: go and eat it, on foot if that is proven,
        // else counting on a later split; failing both, leave. The walk
        // proof alone preferred any step that kept the door in reach, so a
        // 2-long dragon circled a 2x2 for 28 rounds beside two pearls whose
        // nook needed a split to get back out of (Tower Defense centre).
        best = pick(robust, false, WALK, true);
        if (best < 0) best = pick(robust, false, SPLIT_LATER, true);
        // Leaving: the quickest way out as things stand comes before the
        // one that allows for the door being held. Asked for every turn,
        // that margin was always still to come, so the way out it proved
        // was one more lap of the room: a 2-long worker lapped a 2x2 for
        // 102 turns beside a pearl it had no proof for (Tower Defense).
        if (best < 0) best = pick(m, true, WALK);
        if (best < 0) best = pick(robust, true, WALK);
    } else if (!pearls_left) {
        // Bare: out, the same way.
        best = pick(m, true, first);
        if (best < 0) best = pick(robust, false, first);
    } else {
        best = pick(robust, false, first);
        if (best < 0) best = pick(m, true, first);
    }
    if (best >= 0) return move(best);

    // 2. No move keeps a way out on foot: a split whose two parts both get
    // out, the parent behind the child if need be. Before any move that
    // counts on a later split: those walked on eating (4, 5, 6, 7 long)
    // until the head was shut in by its own body, then shed it 2 long to die
    // (Tower Defense centre rooms: 20 heads a game, 3 of 8 splits).
    int child = safe_split(ct, m, now, len);
    if (child == 0 && g_split_first) child = trailing_split(ct, m, now, len);
    if (child > 0) {
        r.kind = Decision::SPLIT;
        r.child = child;
        return r;
    }
    // 2b. A move with a way out through a later split: first one that loses
    // nothing, then one where the part that stays may be the price.
    for (Proof proof : {SPLIT_LATER, SACRIFICE}) {
        if (!g_split_first) break;
        best = pick(robust, false, proof);
        if (best < 0) best = pick(m, true, proof);
        if (best >= 0) return move(best);
    }

    // 3. No proof at all (the door is held, or others crowd us): stay alive
    // as long as possible and wait for it to clear. The general logic would
    // shed a child in here with no way out (room tests: 22 of 26 deaths).
    int best_d = -1, best_live = -1;
    for (int d = 0; d < 4; ++d) {
        int const j = m.nb[head][d];
        if (j < 0 || ((now.occ(m.n) | m.blocked) >> j & 1u)) continue;
        if (j == m.n && !m.door_free()) continue;
        detail::State t = now;
        for (int i = std::min(t.len, 39); i > 0; --i) t.body[i] = t.body[i - 1];
        t.body[0] = int8_t(j);
        if (detail::grows(m, j, 0) && t.len < 39) t.len++;
        t.step = 1;
        detail::Search search{m, 0, 0, {}};
        int const live = j == m.n ? 99 : search.survive(t, 24);
        if (live > best_live) { best_live = live; best_d = d; }
    }
    if (best_d >= 0) {
        r.kind = Decision::MOVE;
        r.dir = Direction::get_direction_list()[best_d];
    }
    return r;
}

// A step from `head` onto `entry` walks into a room behind `head` (the door),
// whether or not all of it is in sight (then entry_pearls cannot prove it).
template <class World>
bool is_entry(Controller const& ct, World const& world, Position head, Position entry) {
    Model m;
    return build(ct, world, entry, head, m, false);
}

// `door` is the door of a room with another dragon inside: standing on it
// shuts that dragon in.
template <class World>
bool occupied_door(Controller const& ct, World const& world, Position door) {
    for (Direction d : Direction::get_direction_list()) {
        Position in;
        if (chamber::step(world, door, d, in) != 1) continue;
        Model m;
        if (build(ct, world, in, door, m) && (m.blocked & ((1u << m.n) - 1))) return true;
    }
    return false;
}

// Entering a room from `head` (the door) onto `entry`: the pearls lying in it
// if, after the step, a way back out is proven; -1 otherwise.
template <class World>
int entry_pearls(Controller const& ct, World const& world, Position const* body, int traced, int len, Position entry,
                 int harvest_min_pearls = 3) {
    Model m;
    if (!build(ct, world, entry, body[0], m)) return -1;
    if (m.blocked & ((1u << m.n) - 1)) return -1;
    detail::State s;
    s.len = std::min(len, 39);
    s.clipped = len > 39;
    s.body[0] = int8_t(m.find(entry));
    // Growing on the entry keeps the tail where it was: one more segment
    // (it was left unset, i.e. on room tile 0, the entry itself, so no room
    // with a pearl on its entry tile could ever be proven).
    bool const grew = detail::grows(m, s.body[0], 0) && s.len < 39;
    if (grew) s.len++;
    for (int i = 1; i < s.len; ++i) s.body[i] = int8_t(i - 1 < traced ? m.find(body[i - 1]) : OUTSIDE);
    s.step = 1;
    // Next turn it walks on with a proven way out, or splits so that both
    // parts have one (a farmer stays, the rest walks away): the airlock.
    int pearls = 0;
    for (int i = 0; i < m.n; ++i) pearls += m.pearl[i];
    // A way out, or a split that sends a child out; in a room holding 3+
    // pearls the part that stays may be the price (a 2 long entering a full
    // 2x2 comes out as two 2s and leaves one 2 behind: +1 dragon, +2 length).
    if (escape(m, s) < 0 && safe_split(ct, m, s, len) == 0 &&
        !escape_or_split(ct, m, s, nullptr, 2, 3000, pearls >= harvest_min_pearls))
        return -1;
    return pearls;
}

}  // namespace room
