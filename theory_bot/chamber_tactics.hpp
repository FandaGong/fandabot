#pragma once
// Chamber tactics: small pockets (at most CHAMBER_MAX tiles) whose only way
// out is one bottleneck tile. A long dragon that walks in plugs the
// bottleneck with its own body, so it cannot come back out whole.
//
//   * Airlock: the pocket has a cycle. Keep walking it until exactly one tile
//     is free, then split so the head part fits the pocket (and loops, chasing
//     its tail) while the tail part leaves through the bottleneck. Never wait
//     for 0 free tiles: then the head has nowhere to step.
//   * Harpoon: the pocket is a one-wide dead end. Eat the pearls ahead, then
//     leave a 2-long head in the tube and send the rest back out as the child
//     (the child is the old tail reversed, so it retraces the way in).
//
// Map knowledge comes from a World with:
//   bool wall(Position, Direction)   kelp on that edge (seen now or remembered)
//   bool portal(Position, Direction) portal on that edge
//   bool known(Position)             the tile's edges are known
//   bool pearl(Position)             a pearl lies there
//   bool portal_exit(Position, Direction, Position&)
//                                    where a step through a portal lands
//                                    (false: the exit is not known)
//
// Portals link the tiles on either side: on an identified map a pocket may
// run through one (Portals: every room and half its tunnels do), and the
// fills and walks below follow it. An unknown exit still counts as open.

#include "helper.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace chamber {

using unswbc::Controller;
using unswbc::Direction;
using unswbc::DragonPart;
using unswbc::Position;
using unswbc::Tile;

constexpr int CHAMBER_MAX = 16;
constexpr int OPEN = CHAMBER_MAX + 1;

// A step from p in direction d: -1 kelp, 0 a portal whose exit is not
// known, 1 onto `out`.
template <class World>
int step(World const& world, Position p, Direction d, Position& out) {
    if (world.wall(p, d)) return -1;
    if (world.portal(p, d)) return world.portal_exit(p, d, out) ? 1 : 0;
    out = p.add_dir(d);
    return 1;
}

struct Chamber {
    int n = 0;
    Position tiles[CHAMBER_MAX];
    uint8_t degree[CHAMBER_MAX] = {};  // links to other chamber tiles
    int edges = 0;
    int pearls = 0;
    bool visible = true;  // every tile is in this turn's vision
    bool through_portal = false;  // some link inside it is a portal

    int find(Position p) const {
        for (int i = 0; i < n; ++i)
            if (tiles[i] == p) return i;
        return -1;
    }
    bool contains(Position p) const { return find(p) >= 0; }
    // A connected graph with as many edges as nodes has a cycle.
    bool looped() const { return edges >= n; }
    // A one-wide tube starting at tiles[0] and ending in a dead end.
    bool linear() const {
        if (edges != n - 1 || degree[0] > 1) return false;
        for (int i = 0; i < n; ++i)
            if (degree[i] > 2) return false;
        return true;
    }
};

inline bool is_free(Controller const& ct, Position p) {
    Tile const* t = ct.get_tile(p);
    return t && !t->get_dragon();
}

// Flood-fills from start with bottleneck treated as a wall. Returns the number
// of walkable tiles if they form a chamber (<= CHAMBER_MAX), else OPEN as soon
// as the fill outgrows it, reaches a portal or reaches a tile of unknown
// layout. Dragons are ignored (they move); pearl_count is set for a chamber.
template <class World>
int analyze_chamber(Controller const& ct, World const& world, Position start, Position bottleneck, int& pearl_count,
                    Chamber* out = nullptr) {
    Chamber local;
    Chamber& c = out ? *out : local;
    c = Chamber{};
    pearl_count = 0;
    c.tiles[c.n++] = start;
    int link_ends = 0;
    for (int q = 0; q < c.n; ++q) {
        Position const p = c.tiles[q];
        if (world.pearl(p)) c.pearls++;
        if (!ct.get_tile(p)) c.visible = false;
        for (Direction d : Direction::get_direction_list()) {
            Position np;
            int const st = step(world, p, d, np);
            if (st < 0) continue;
            if (st == 0) return OPEN;
            if (world.portal(p, d)) c.through_portal = true;
            if (np == bottleneck) continue;
            if (!world.known(np)) return OPEN;
            c.degree[q]++;
            link_ends++;
            if (c.contains(np)) continue;
            if (c.n == CHAMBER_MAX) return OPEN;
            c.tiles[c.n++] = np;
        }
    }
    c.edges = link_ends / 2;
    pearl_count = c.pearls;
    return c.n;
}

// Shortest walk inside the chamber from `from` onto the bottleneck, in steps,
// and the pearls lying on it (not counting `from`). -1 if there is none.
template <class World>
int exit_distance(Chamber const& c, World const& world, Position from, Position bottleneck, int& pearls_on_path) {
    pearls_on_path = 0;
    int const s = c.find(from);
    if (s < 0) return -1;
    int dist[CHAMBER_MAX], prev[CHAMBER_MAX], queue[CHAMBER_MAX];
    std::fill(dist, dist + c.n, -1);
    dist[s] = 0;
    prev[s] = -1;
    int qh = 0, qt = 0, goal = -1;
    queue[qt++] = s;
    while (qh < qt && goal < 0) {
        int const u = queue[qh++];
        for (Direction d : Direction::get_direction_list()) {
            Position np;
            if (step(world, c.tiles[u], d, np) != 1) continue;
            if (np == bottleneck) { goal = u; break; }
            int const v = c.find(np);
            if (v < 0 || dist[v] >= 0) continue;
            dist[v] = dist[u] + 1;
            prev[v] = u;
            queue[qt++] = v;
        }
    }
    if (goal < 0) return -1;
    for (int v = goal; v != s; v = prev[v])
        if (world.pearl(c.tiles[v])) pearls_on_path++;
    return dist[goal] + 1;
}

// The dragon's segments head first, as far as they can be followed (vision,
// portals). A body segment faces the segment in front of it: across a portal
// that is the tile its facing step lands on.
template <class World>
int trace_body(Controller const& ct, World const& world, Position* out, int max_n) {
    int const id = ct.get_id();
    int n = 0;
    out[n++] = ct.get_position();
    while (n < max_n) {
        Position const cur = out[n - 1];
        bool found = false;
        for (Direction d : Direction::get_direction_list()) {
            Position const p = cur.add_dir(d);
            Tile const* t = ct.get_tile(p);
            DragonPart const* part = t ? t->get_dragon() : nullptr;
            if (!part || part->get_id() != id || part->is_head()) continue;
            if (!(p.add_dir(part->get_dir()) == cur) || world.portal(p, part->get_dir())) continue;
            out[n++] = p;
            found = true;
            break;
        }
        // The segment behind a portal: any of ours in sight whose facing
        // step goes through a portal onto `cur`.
        for (std::size_t k = 0; !found && k < ct.get_tiles().size(); ++k) {
            Tile const& t = ct.get_tiles()[k];
            DragonPart const* part = t.get_dragon();
            if (!part || part->get_id() != id || part->is_head()) continue;
            Position const p = t.get_position();
            Position land;
            if (!world.portal(p, part->get_dir()) || !world.portal_exit(p, part->get_dir(), land) || !(land == cur)) continue;
            if (std::find(out, out + n, p) != out + n) continue;
            out[n++] = p;
            found = true;
        }
        if (!found) break;
    }
    return n;
}

struct Decision {
    enum Kind { NONE, MOVE, SPLIT } kind = NONE;
    Direction dir = Direction::NORTH;
    int child = 0;
};

// Free chamber tiles reachable from `from` over free tiles, `from` excluded.
template <class World>
int free_room(Controller const& ct, World const& world, Chamber const& c, Position from) {
    int const s = c.find(from);
    if (s < 0) return 0;
    bool seen[CHAMBER_MAX] = {};
    int queue[CHAMBER_MAX], qh = 0, qt = 0;
    seen[s] = true;
    queue[qt++] = s;
    while (qh < qt) {
        Position const p = c.tiles[queue[qh++]];
        for (Direction d : Direction::get_direction_list()) {
            Position np;
            if (step(world, p, d, np) != 1) continue;
            int const v = c.find(np);
            if (v < 0 || seen[v] || !is_free(ct, c.tiles[v])) continue;
            seen[v] = true;
            queue[qt++] = v;
        }
    }
    return qt - 1;
}

template <class World>
Decision airlock(Controller const& ct, World const& world, Chamber const& c, Position bottleneck, int inside, int len,
                 int spare) {
    Decision r;
    Position const head = c.tiles[0];
    bool const fits = c.n >= len + c.pearls + spare;

    int empty = 0;
    for (int i = 0; i < c.n; ++i) empty += is_free(ct, c.tiles[i]);

    int best_room = -1;
    for (Direction d : Direction::get_direction_list()) {
        Position np;
        if (step(world, head, d, np) != 1) continue;
        if (!c.contains(np) || !is_free(ct, np)) continue;
        int const room = free_room(ct, world, c, np) * 2 + (world.pearl(np) ? 1 : 0);
        if (room > best_room) { best_room = room; r.dir = d; }
    }
    if (best_room < 0) return r;  // no free step: the general evasion split handles it

    // Not trapped when the whole dragon (plus the pearls it eats) fits with
    // `spare` tiles to spare (the airlock size, macro_scaling.hpp): the tail clears the bottleneck before the head needs it.
    // Circle (pearls first) until it has: the general space checks see a
    // small region and a cut-off tail here and shed the head instead.
    if (fits) {
        r.kind = Decision::MOVE;
        return r;
    }

    // Keep circling while the step still leaves the head a free tile beside it.
    if (empty >= 1 + spare && best_room >= 1 + spare) {
        r.kind = Decision::MOVE;
        return r;
    }

    // Airlock: one free tile left (or the next step would strand the head).
    // The parent must fit the path to the exit (pearls it eats there grow it)
    // and stay wholly inside the pocket, with a tile to spare after eating the
    // pocket's pearls, so its tail keeps freeing tiles as it loops.
    int pearls_on_path = 0;
    int const dist_to_exit = exit_distance(c, world, head, bottleneck, pearls_on_path);
    if (dist_to_exit < 0) return r;
    int const max_parent = std::min(dist_to_exit - pearls_on_path + 1, inside - c.pearls);
    int const parent_len = std::clamp(max_parent, 2, len - 2);
    int const child_k = len - parent_len;
    if (!ct.can_split(child_k)) return r;
    r.kind = Decision::SPLIT;
    r.child = child_k;
    return r;
}

// The harpoon's child is born with its head on our tail tile, facing away
// from us: can it step off onto a free tile that is not a one-wide dead end
// holding fewer than min_pit_pearls? body[0..n) are our segments, tail last
// (a segment of ours not in it has moved off and counts as free), unless
// it is among body[0..held): a split child stays where it was.
template <class World>
bool tail_can_leave(Controller const& ct, World const& world, Position const* body, int n, int min_pit_pearls,
                    int held = 0) {
    Position const tail = body[n - 1];
    int const blocked = std::max(n, held);
    for (Direction d : Direction::get_direction_list()) {
        Position x;
        int const st = step(world, tail, d, x);
        if (st < 0) continue;
        if (st == 0) return true;  // an unknown portal exit: may be open
        if (std::find(body, body + blocked, x) != body + blocked) continue;
        Tile const* t = ct.get_tile(x);
        DragonPart const* part = t ? t->get_dragon() : nullptr;
        if (part && part->get_id() != ct.get_id()) continue;
        Chamber pit;
        int pearls = 0;
        if (analyze_chamber(ct, world, x, tail, pearls, &pit) <= CHAMBER_MAX && pit.linear() && pearls < min_pit_pearls)
            continue;
        return true;
    }
    return false;
}

inline bool g_tip_keep2 = true;  // at a tunnel tip never leave a 3-long head (Profile::tip_keep2)

// full/full_n: our whole body when known beyond sight (from our trail), else
// full_n is 0 and body/nb (what we traced) is all we know.
template <class World>
Decision harpoon(Controller const& ct, World const& world, Chamber const& c, Position const* body, int nb, int len,
                 int min_pit_pearls, Position const* full = nullptr, int full_n = 0) {
    if (full && full_n >= len) {
        body = full;
        nb = len;
    }
    Decision r;
    Position const head = c.tiles[0];
    Position const neck = body[1];
    bool blocked = true;
    Position ahead = head;
    for (Direction d : Direction::get_direction_list()) {
        Position np;
        if (step(world, head, d, np) != 1) continue;
        if (np == neck || !c.contains(np)) continue;
        Tile const* t = ct.get_tile(np);
        blocked = t && t->get_dragon();
        r.dir = d;
        ahead = np;
    }
    // Step on towards the pearls; once they are eaten (or the tube is
    // blocked) the head stays behind and the body reverses out.
    // The child is born on our tail, so split while that tail still has a
    // way out: a step that drags it into a dead end would send the child
    // down one too. Slithery's x=8 column (a tube at each end) looped
    // forever: each harpoon's child walked into the far tube, ate its two
    // pearls and harpooned back, a 2-long tip lost every other round.
    bool keep_tail_out = false;
    if (c.pearls > 0 && !blocked && nb == len && len >= 4 && ct.can_split(len - 2) &&
        tail_can_leave(ct, world, body, len, min_pit_pearls)) {
        std::vector<Position> next(static_cast<std::size_t>(len) + 1);
        Position const np = ahead;
        bool const eats = world.pearl(np);
        int const n = eats ? len + 1 : len;  // eating keeps the tail where it is
        next[0] = np;
        for (int i = 1; i < n; ++i) next[i] = body[i - 1];
        keep_tail_out = !tail_can_leave(ct, world, next.data(), n, min_pit_pearls);
    }
    if (c.pearls > 0 && !blocked && !keep_tail_out) {
        r.kind = Decision::MOVE;
        return r;
    }
    // The split. The child is the rear part, its head on our tail facing
    // away from us: where two dead ends face each other along one line
    // (Prisoners Dilemma's x=14 column, Slithery's x=8) a long body reaches
    // from one into the other, the child is born in the far one facing its
    // end, walks in, harpoons back, and the lineage holds both all game (248
    // harpoons in one PD game). So the big split waits until our tail has a
    // way out: until then shed the tail end, 2 at a time (a piece born in
    // the open lives, one born in the far dead end is the price), until the
    // whole body is in sight and its tail stands clear.
    // A long dragon (kLongHarpoon or more) always splits at the head: its
    // tail is never all in sight, and shedding it 2 at a time went on every
    // turn (Portals v calc: a 49-long champion at a tube's tip from round
    // 486 was 23 long at round 499 and lost on length). The head is the
    // price, once; the body leaves whole.
    constexpr int kLongHarpoon = 8;
    int child = len - 2;
    if (nb < len) {
        if (len < kLongHarpoon) child = 2;  // tail out of sight: shed it
    } else if (!tail_can_leave(ct, world, body, len, min_pit_pearls)) {
        child = len >= kLongHarpoon ? len - 2 : 2;
        for (int k = 2; k <= len - 4; ++k) {
            if (tail_can_leave(ct, world, body, len - k, min_pit_pearls, len)) {
                child = k;  // the smallest rear part whose removal clears our tail
                break;
            }
        }
    }
    // Never a head of 3: it cannot split again and dies with a segment more
    // than it need (weakhold's edge tunnels: in 2 long, three pearls, tail
    // out of sight at the tip, so 2 were shed and the head died 3 long).
    // (Only at the tip, with no step left: a 3-long head with pearls still
    // ahead eats on and sheds again; without that Prisoners Dilemma's lane
    // dragon went 0-12.)
    bool tip = true;
    for (Direction d : Direction::get_direction_list()) {
        Position x;
        if (step(world, body[0], d, x) != 1) continue;
        Tile const* t = ct.get_tile(x);
        if (!t || !t->get_dragon()) tip = false;
    }
    if (g_tip_keep2 && tip && len - child == 3) child = len - 2;
    if (len - child < 2 || !ct.can_split(child)) child = len - 2;
    if (!ct.can_split(child)) return r;
    r.kind = Decision::SPLIT;
    r.child = child;
    return r;
}

// Chamber tactics for this turn. NONE means leave it to the general logic.
// airlock_size: free tiles a looping dragon keeps ahead of its tail (1 = the
// original behaviour). min_pit_pearls: a dead end the harpoon's child may be
// born facing (see tail_can_leave).
template <class World>
Decision plan(Controller const& ct, World const& world, int airlock_size = 1, int min_pit_pearls = 3,
              Position const* full = nullptr, int full_n = 0) {
    Decision none;
    int const len = ct.get_length();
    if (len < 4) return none;

    Position body[CHAMBER_MAX + 2];
    int const nb = trace_body(ct, world, body, CHAMBER_MAX + 2);

    // A bottleneck is a body segment that cuts the head's region off from the
    // rest of the body. Walking back from the head, the neck gives the tube
    // ahead (harpoon); further back, the first cut whose region has a cycle
    // is the pocket to loop in (in a 2x2 room the segment beside the door
    // cuts off a 3-tile tree, the doorway itself the whole room).
    Chamber c;
    for (int i = 1; i + 1 < nb; ++i) {
        int pearls = 0;
        if (analyze_chamber(ct, world, body[0], body[i], pearls, &c) > CHAMBER_MAX) return none;
        if (c.contains(body[i + 1])) continue;
        if (i == 1 && c.linear()) return harpoon(ct, world, c, body, nb, len, min_pit_pearls, full, full_n);
        if (c.looped()) return c.visible ? airlock(ct, world, c, body[i], i, len, airlock_size) : none;
    }
    return none;
}

// A move from head onto entry walks into a one-wide dead end holding at
// least min_pearls, with no dragon inside. The 2-long head left behind dies in
// the pit, so min_pearls >= 3 brings the child out longer than we went in.
template <class World>
bool harpoon_entry_ok(Controller const& ct, World const& world, Position head, Position entry, int min_pearls) {
    if (ct.get_length() < 4 || ct.get_unit_count() >= ct.unit_limit - 1) return false;
    Chamber c;
    int pearls = 0;
    if (analyze_chamber(ct, world, entry, head, pearls, &c) > CHAMBER_MAX || !c.linear()) return false;
    if (pearls < min_pearls) return false;
    for (int i = 0; i < c.n; ++i) {
        Tile const* t = ct.get_tile(c.tiles[i]);
        if (t && t->get_dragon()) return false;
    }
    return true;
}

// The head stands in a small pocket: some tile near it (the door) cuts it off
// from the rest of the map in a region of at most CHAMBER_MAX tiles.
template <class World>
bool in_pocket(Controller const& ct, World const& world, Position head) {
    // The door is a tile within 7 steps east-west plus north-south (the far
    // corner of a CHAMBER_MAX-tile room is 6 from its door) that stands in a
    // gap: a tile open on all four sides never cuts a pocket off that a
    // tile in the gap beside it does not.
    // Only a tile the flood reaches with no door at all, before it stops,
    // can be one: with any other tile shut the flood runs the same way to
    // the same end. Every tile of that diamond used to be tried, 112 floods
    // for each of up to 24 segments on a split turn: 45-65M of the turn's
    // 100M CPU points for a 14+ long dragon among walls, and with the room
    // planner in the same turn it died of it.
    Chamber reach;
    int pearls = 0;
    if (analyze_chamber(ct, world, head, Position(-1, -1), pearls, &reach) <= CHAMBER_MAX) return true;  // shut in as it is
    int const w = unswbc::game->width, h = unswbc::game->height;
    for (int i = 1; i < reach.n; ++i) {
        Position const door = reach.tiles[i];
        int const dx = std::abs(door.x - head.x), dy = std::abs(door.y - head.y);
        if (std::min(dx, w - dx) + std::min(dy, h - dy) > 7) continue;
        int open_sides = 0;
        for (Direction d : Direction::get_direction_list()) open_sides += !world.wall(door, d);
        if (open_sides == 4) continue;
        if (analyze_chamber(ct, world, head, door, pearls) <= CHAMBER_MAX) return true;
    }
    return false;
}

} // namespace chamber
