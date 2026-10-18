#include "helper.hpp"
#include "params.hpp"
#include "map_strategy.hpp"
#include "map_profiles.hpp"
#include "chamber_tactics.hpp"
#include "squeeze.hpp"
#include "cpu_guard.hpp"
#include "room.hpp"
#include "lookahead.hpp"
#include "pursuit.hpp"
#include "macro_scaling.hpp"
#include "macro_commander.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

// Map detection + per-map strategy (see map_strategy.hpp / map_profiles.hpp).
// Kept outside the sandbox block so sandbox rewrites don't drop it.
static mapstrat::Strategist g_strat;
// Macro Commander genome (defaults in macro_commander.hpp, set by tools/optimize_macro.py).
MacroGenome g_macro_genome;

namespace {

using namespace unswbc;

constexpr int MAX_TILES = 64 * 64;
constexpr int INF_DIST = 9999;
constexpr uint64_t SONAR_MAGIC = 0xABCDull;

// Sonar Protocol Actions
constexpr int MSG_PEARL_CLAIM     = 1;
constexpr int MSG_ENEMY_ALERT     = 2;
constexpr int MSG_PEARL_BROADCAST = 3;
constexpr int MSG_PORTAL_LOCK     = 4;
constexpr int MSG_KING_BEACON     = 5;
constexpr int MSG_CHAMPION        = 6;  // endgame champion beacon (hop count in bits 10-13)
constexpr int MSG_BARREN          = 7;  // the 7x7 window around (tx, ty) holds no spawner
constexpr int MSG_FOUNTAIN        = 8;  // (tx, ty) refilled len rounds after it was eaten
constexpr int MSG_LONG_ENEMY      = 9;  // an enemy head at (tx, ty), len parts seen; id = rounds since seen
constexpr int MSG_PORTAL_BAD      = 10; // crossing portal (len & 255) onto (tx, ty) is bad (kind: len >> 8); id = rounds left / 8
constexpr int MSG_ENEMY_INTEL    = 11; // enemy (id & 63) head at (tx, ty), len long; bits 10-13 rounds since seen, bit 24 exact
constexpr int MSG_SYMMETRY       = 12; // unseen map: len = the symmetries not ruled out (bit 0 rotation, 1 top-bottom, 2 left-right)
constexpr int MSG_RICH           = 13; // unseen map: len spawner tiles in the 7x7 window round (tx, ty)

// Endgame consolidation (copied from top-ladder opp: from ~r400 its small
// dragons gather at its longest one and die next to it, n 45 -> 4, longest
// 9 -> 57). Only the longest dragon scores, so we feed one champion.
constexpr int LAST_FEED_ROUND   = 493;
constexpr int CHAMP_MAX_HOPS    = 4;

inline int to_idx(int x, int y, int w) { return y * w + x; }
inline int idx_x(int idx, int w) { return idx % w; }
inline int idx_y(int idx, int w) { return idx / w; }

inline int torus_dist(int x1, int y1, int x2, int y2, int w, int h) {
    int dx = std::abs(x1 - x2);
    dx = std::min(dx, w - dx);
    int dy = std::abs(y1 - y2);
    dy = std::min(dy, h - dy);
    return dx + dy;
}

// ---------------------------------------------------------------------------
// High-Speed Static BFS Queue (< 0.05 ms per run)
// ---------------------------------------------------------------------------
struct FastQueue {
    int data[MAX_TILES];
    int dist[MAX_TILES];
    int head = 0, tail = 0;
    inline void clear() { head = tail = 0; }
    inline void push(int val, int d) { data[tail] = val; dist[tail] = d; tail++; }
    inline int pop_val() { return data[head]; }
    inline int pop_dist() { return dist[head++]; }
    inline bool empty() const { return head == tail; }
};
static FastQueue g_queue;

// ---------------------------------------------------------------------------
// Global Macro Intelligence & Map Profiler
// ---------------------------------------------------------------------------
struct MacroProfiler {
    int width = 0, height = 0;
    uint8_t kelp_north[MAX_TILES];
    uint8_t kelp_west[MAX_TILES];
    uint8_t portal_north[MAX_TILES];  // same edge layout as kelp_north/west
    uint8_t portal_west[MAX_TILES];
    uint16_t visit_heatmap[MAX_TILES];
    int16_t last_seen_round[MAX_TILES];
    int16_t pearl_countdown[MAX_TILES];
    uint8_t is_spawner[MAX_TILES];
    uint8_t bad_portals[256];

    // Adaptive Environmental Metrics
    int inspected_edges = 0;
    int kelp_edges_count = 0;
    int portal_edges_count = 0;
    double kelp_density = 0.0;     // 0.0 = open ocean, 0.4+ = dense maze
    double portal_density = 0.0;
    bool is_elongated = false;

    Position last_enemy_sighting = Position(-1, -1);
    int last_enemy_round = -1;
    bool enemy_ever_seen = false;
    bool isolated_map_confirmed = false;

    void init(int w, int h) {
        width = w; height = h;
        std::fill(std::begin(kelp_north), std::end(kelp_north), 0);
        std::fill(std::begin(kelp_west), std::end(kelp_west), 0);
        std::fill(std::begin(portal_north), std::end(portal_north), 0);
        std::fill(std::begin(portal_west), std::end(portal_west), 0);
        std::fill(std::begin(visit_heatmap), std::end(visit_heatmap), 0);
        std::fill(std::begin(last_seen_round), std::end(last_seen_round), -1);
        std::fill(std::begin(pearl_countdown), std::end(pearl_countdown), -1);
        std::fill(std::begin(is_spawner), std::end(is_spawner), 0);
        std::fill(std::begin(bad_portals), std::end(bad_portals), 0);

        inspected_edges = 0;
        kelp_edges_count = 0;
        portal_edges_count = 0;
        kelp_density = 0.0;
        portal_density = 0.0;
        is_elongated = (w >= 1.6 * h || h >= 1.6 * w);

        last_enemy_sighting = Position(-1, -1);
        last_enemy_round = -1;
        enemy_ever_seen = false;
        isolated_map_confirmed = false;
    }

    // Each tile owns its north and west edges (south/east belong to the
    // neighbour). Returns the owning tile; `north` picks the array.
    inline int edge_owner(Position pos, Direction dir, bool& north) const {
        int x = (pos.x % width + width) % width;
        int y = (pos.y % height + height) % height;
        north = (dir.value == Direction::NORTH || dir.value == Direction::SOUTH);
        if (dir.value == Direction::SOUTH) y = (y + 1) % height;
        else if (dir.value == Direction::EAST) x = (x + 1) % width;
        return to_idx(x, y, width);
    }

    inline void mark_kelp(Position pos, Direction dir) {
        bool n; int const i = edge_owner(pos, dir, n);
        (n ? kelp_north : kelp_west)[i] = 1;
    }
    inline bool is_kelp(Position pos, Direction dir) const {
        bool n; int const i = edge_owner(pos, dir, n);
        return (n ? kelp_north : kelp_west)[i] != 0;
    }
    inline void mark_portal(Position pos, Direction dir) {
        bool n; int const i = edge_owner(pos, dir, n);
        (n ? portal_north : portal_west)[i] = 1;
    }
    inline bool is_portal(Position pos, Direction dir) const {
        bool n; int const i = edge_owner(pos, dir, n);
        return (n ? portal_north : portal_west)[i] != 0;
    }

    inline void update_macro_density() {
        if (inspected_edges > 40) {
            kelp_density = static_cast<double>(kelp_edges_count) / inspected_edges;
            portal_density = static_cast<double>(portal_edges_count) / inspected_edges;
        }
    }

    inline void decrement_timers() {
        for (int i = 0; i < width * height; ++i) {
            if (pearl_countdown[i] > 0) pearl_countdown[i]--;
        }
    }
};

static MacroProfiler g_macro;
static HyperParams g_params;

// ---------------------------------------------------------------------------
// True Corridor Pathfinding along Open Graph
// ---------------------------------------------------------------------------
static uint8_t g_bfs_visited[MAX_TILES];
// Timed space (P.timed_space): turns until each body tile in sight is free
// (0: no body; kVacateNever: a head, or a body whose tail we cannot see).
// A body segment j from its tail is gone after j + 1 moves of its dragon;
// our own segment i from the head after len - i of ours. One turn of margin
// for a pearl eaten on the way (the tail then stays).
constexpr int16_t kVacateNever = 30000;
static int16_t g_vacate[MAX_TILES];
static bool g_timed_space = false;

// One step on the move graph: through a portal to its real exit once the map
// is identified (stepping to the tile geometrically beside a portal edge is
// wrong; the head comes out at the partner edge). Without map knowledge a
// portal's exit is unknown, so it is not a step. False for kelp.
bool graph_step(Controller const& ct, Position p, Direction d, Position& out) {
    Tile const* t = ct.get_tile(p);
    if ((t && !t->get_edge(d).is_passable()) || g_macro.is_kelp(p, d)) return false;
    bool const portal = t ? t->get_edge(d).is_portal() : g_macro.is_portal(p, d);
    if (!portal) {
        out = p.add_dir(d);
        return true;
    }
    if (!g_strat.map_known()) return false;
    auto const& km = g_strat.known();
    int const n = km.next[km.idx(p.x, p.y) * 4 + mapstrat::detail::dir_index(d)];
    if (n < 0) return false;
    out = Position(n % km.w, n / km.w);
    return true;
}

// a and b are one step apart on the move graph (portals included).
bool graph_adjacent(Controller const& ct, Position a, Position b) {
    for (Direction d : Direction::get_direction_list()) {
        Position n;
        if (graph_step(ct, a, d, n) && n == b) return true;
    }
    return false;
}

// Guillotine guard: collision is checked on a portal's landing tile, so
// entering a portal whose exit we can see holds a dragon part is certain
// death. False when the exit is unknown or out of sight.
// Portal locks (MSG_PORTAL_LOCK). A sonar passes through portals and stops at
// the first dragon part it meets, so a head on a portal's mouth sends one back
// through it, and it lands on the tile at the other mouth: the only tile a head
// can cross from onto ours. Dragons act in id order and read their messages
// before acting, so the lock is exact: its reader never crosses while we still
// stand there. 93% of our ally head-to-heads in self-play were blind crossings
// onto an allied head at an exit out of sight.
// The sender's body stays on that mouth until its tail has passed, so a lock
// holds for as many rounds as the sender is long (a dragon that stepped aside
// and came back crossed onto the neck instead).
struct PortalLock {
    int portal_id;  // PORTAL_ID_UNKNOWN if the sender could not see its edge
    Position at;    // the sender's head
    int until;      // last round the lock holds
};
constexpr int PORTAL_ID_UNKNOWN = 0x3FF;
static std::vector<PortalLock> g_portal_locks;

bool portal_exit_blocked(Controller const& ct, Position p, Direction d) {
    Position land;
    bool const known = graph_step(ct, p, d, land);
    if (p == ct.get_position()) {
        Tile const* t = ct.get_tile(p);
        int const pid = (t && t->get_edge(d).is_portal()) ? t->get_edge(d).get_portal_id() : -1;
        // With the landing known, only a lock on it (or next to it on the
        // move graph) counts: a pair has a landing per direction (Queen of
        // Spades: a head on the outer mouth locked the inner one's only way
        // out, and the boxed dragon split its child onto the portal).
        for (auto const& l : g_portal_locks) {
            if (known ? (land == l.at || graph_adjacent(ct, land, l.at)) : (pid >= 0 && l.portal_id == pid)) return true;
        }
    }
    if (!known) return false;
    Tile const* t = ct.get_tile(land);
    return t && t->get_dragon();
}

// A visible dragon part that no segment of its dragon faces: that dragon's
// tail, which leaves when it moves. False if a neighbour is out of sight.
bool is_tail_part(Controller const& ct, Position p) {
    Tile const* t = ct.get_tile(p);
    DragonPart const* part = t ? t->get_dragon() : nullptr;
    if (!part || part->is_head()) return false;
    for (Direction d : Direction::get_direction_list()) {
        Position const n = p.add_dir(d);
        Tile const* nt = ct.get_tile(n);
        if (!nt) return false;
        DragonPart const* np = nt->get_dragon();
        if (np && np->get_id() == part->get_id() && !np->is_head() && n.add_dir(np->get_dir()) == p) return false;
    }
    return true;
}

// Our head landing on `land` (and our body on `also`, for a sprint) takes the
// last free exit of an allied head: it dies on its next move unless it can
// split. Boxed-in by their own team was 40% of our deaths in self-play, and a
// third of those were an ally stepping onto the victim's last exit.
bool cuts_off_ally(Controller const& ct, Position land, Position also = Position(-1, -1)) {
    for (Tile const& tile : ct.get_tiles()) {
        DragonPart const* a = tile.get_dragon();
        if (!a || !a->is_head() || a->get_team() != ct.get_team() || a->get_id() == ct.get_id()) continue;
        Position const ap = tile.get_position();
        if (!graph_adjacent(ct, ap, land) && !(also.x >= 0 && graph_adjacent(ct, ap, also))) continue;
        int exits = 0;
        for (Direction d : Direction::get_direction_list()) {
            if (!tile.get_edge(d).is_passable() || g_macro.is_kelp(ap, d)) continue;
            Position x;
            if (!graph_step(ct, ap, d, x)) { ++exits; break; }  // unknown portal exit: may be open
            if (x == land || x == also) continue;
            Tile const* xt = ct.get_tile(x);
            if (!xt || !xt->get_dragon()) { ++exits; break; }
        }
        if (exits == 0) return true;
    }
    return false;
}

// Would our head on `land` shut our queen in? Her free water (no bodies, no
// portals, up to `cap` tiles) with and without that tile: true when the step
// takes it below `need`. 10 of 13 non-ram queen deaths in 52 server games had
// an allied body on the one open side of her corridor.
bool shuts_queen_in(Controller const& ct, Position land, int w, int h, int need, int cap) {
    Tile const* qt = nullptr;
    for (Tile const& tile : ct.get_tiles()) {
        DragonPart const* a = tile.get_dragon();
        if (a && a->is_head() && a->get_team() == ct.get_team() && a->get_id() <= 1 && a->get_id() != ct.get_id()) qt = &tile;
    }
    if (!qt) return false;
    Position const qp = qt->get_position();
    auto flood = [&](bool block) {
        Position seen[24];
        int n = 0, head = 0;
        seen[n++] = qp;
        while (head < n && n < cap + 1) {
            Position const at = seen[head++];
            Tile const* t = ct.get_tile(at);
            if (!t) return cap;  // out of sight: open water for all we know
            for (Direction d : Direction::get_direction_list()) {
                if (!t->get_edge(d).is_passable() || t->get_edge(d).is_portal() || g_macro.is_kelp(at, d)) continue;
                Position q = at.add_dir(d);
                q = Position(((q.x % w) + w) % w, ((q.y % h) + h) % h);
                if (block && q == land) continue;
                Tile const* tq = ct.get_tile(q);
                if (!tq) return cap;
                if (tq->get_dragon()) continue;
                bool dup = false;
                for (int k = 0; k < n && !dup; ++k) dup = seen[k] == q;
                if (dup) continue;
                if (n >= 23) return cap;
                seen[n++] = q;
            }
        }
        return n - 1;
    };
    int const with = flood(true);
    return with < need && flood(false) > with;
}

// Move-graph distance (portals included) from `from` to each tile within
// max_d, not through dragon parts; INF_DIST where not reached.
static int16_t g_graph_dist[MAX_TILES];
void graph_distances(Controller const& ct, Position from, int max_d, int w, int h) {
    std::fill(g_graph_dist, g_graph_dist + w * h, static_cast<int16_t>(INF_DIST));
    g_queue.clear();
    int const s_idx = to_idx(from.x, from.y, w);
    g_graph_dist[s_idx] = 0;
    g_queue.push(s_idx, 0);
    while (!g_queue.empty()) {
        int const curr = g_queue.pop_val();
        int const d = g_queue.pop_dist();
        if (d >= max_d) continue;
        Position const cpos(idx_x(curr, w), idx_y(curr, w));
        for (Direction dir : Direction::get_direction_list()) {
            Position nxt;
            if (!graph_step(ct, cpos, dir, nxt)) continue;
            int const nidx = to_idx(nxt.x, nxt.y, w);
            if (g_graph_dist[nidx] != INF_DIST) continue;
            Tile const* nt = ct.get_tile(nxt);
            if (nt && nt->get_dragon()) continue;
            g_graph_dist[nidx] = static_cast<int16_t>(d + 1);
            g_queue.push(nidx, d + 1);
        }
    }
}

// Step for the pearl/spawner/frontier distance searches: the real move graph,
// unless the profile keeps the old geometric step across portal edges.
bool distance_step(Controller const& ct, Position p, Direction d, Position& out) {
    if (g_strat.profile().portal_distances) return graph_step(ct, p, d, out);
    Tile const* t = ct.get_tile(p);
    if ((t && !t->get_edge(d).is_passable()) || g_macro.is_kelp(p, d)) return false;
    out = p.add_dir(d);
    return true;
}

int find_corridor_dist(Controller const& ct, Position start, const std::vector<Position>& targets, int w, int h) {
    if (targets.empty()) return INF_DIST;

    g_queue.clear();
    std::fill(g_bfs_visited, g_bfs_visited + (w * h), 0);

    int s_idx = to_idx(start.x, start.y, w);
    g_bfs_visited[s_idx] = 1;
    g_queue.push(s_idx, 0);

    while (!g_queue.empty()) {
        int curr = g_queue.pop_val();
        int d = g_queue.pop_dist();

        Position cpos(idx_x(curr, w), idx_y(curr, w));
        for (const auto& tp : targets) {
            if (cpos == tp) return d;
        }

        if (d >= 25) continue;

        for (Direction dir : Direction::get_direction_list()) {
            Position nxt;
            if (!distance_step(ct, cpos, dir, nxt)) continue;
            int nidx = to_idx(nxt.x, nxt.y, w);
            if (g_bfs_visited[nidx]) continue;

            Tile const* nt = ct.get_tile(nxt);
            if (nt && nt->get_dragon()) continue;

            g_bfs_visited[nidx] = 1;
            g_queue.push(nidx, d + 1);
        }
    }

    return INF_DIST;
}

int find_spawner_starvation_dist(Controller const& ct, Position start, int w, int h) {
    g_queue.clear();
    std::fill(g_bfs_visited, g_bfs_visited + (w * h), 0);

    int s_idx = to_idx(start.x, start.y, w);
    g_bfs_visited[s_idx] = 1;
    g_queue.push(s_idx, 0);

    while (!g_queue.empty()) {
        int curr = g_queue.pop_val();
        int d = g_queue.pop_dist();

        if (g_macro.is_spawner[curr] && g_macro.pearl_countdown[curr] >= 0 && g_macro.pearl_countdown[curr] <= 3) {
            return d;
        }
        if (d >= 22) return d;

        Position cpos(idx_x(curr, w), idx_y(curr, w));

        for (Direction dir : Direction::get_direction_list()) {
            Position nxt;
            if (!distance_step(ct, cpos, dir, nxt)) continue;
            int nidx = to_idx(nxt.x, nxt.y, w);
            if (g_bfs_visited[nidx]) continue;

            Tile const* nt = ct.get_tile(nxt);
            if (nt && nt->get_dragon()) continue;

            g_bfs_visited[nidx] = 1;
            g_queue.push(nidx, d + 1);
        }
    }
    return std::max(w, h);
}

// Frontier: corridor distance to the nearest tile this dragon has never seen
// (or not seen for FRONTIER_STALE rounds). The opp maps out the whole board
// (Trophy coverage r200 93% vs our 46%); last_seen_round was never read.
static uint8_t g_never_spawns[MAX_TILES];  // the ladder prior says this tile never spawns (map_priors.hpp)
static constexpr int FRONTIER_DEPTH = 20;
static constexpr int FRONTIER_STALE = 60;
int find_frontier_dist(Controller const& ct, Position start, int round, int w, int h) {
    g_queue.clear();
    std::fill(g_bfs_visited, g_bfs_visited + (w * h), 0);

    int s_idx = to_idx(start.x, start.y, w);
    g_bfs_visited[s_idx] = 1;
    g_queue.push(s_idx, 0);

    while (!g_queue.empty()) {
        int curr = g_queue.pop_val();
        int d = g_queue.pop_dist();

        int const seen = g_macro.last_seen_round[curr];
        if (!g_never_spawns[curr] && (seen < 0 || round - seen >= FRONTIER_STALE)) return d;
        if (d >= FRONTIER_DEPTH) continue;

        Position cpos(idx_x(curr, w), idx_y(curr, w));

        for (Direction dir : Direction::get_direction_list()) {
            Position nxt;
            if (!distance_step(ct, cpos, dir, nxt)) continue;
            int nidx = to_idx(nxt.x, nxt.y, w);
            if (g_bfs_visited[nidx]) continue;

            Tile const* nt = ct.get_tile(nxt);
            if (nt && nt->get_dragon()) continue;

            g_bfs_visited[nidx] = 1;
            g_queue.push(nidx, d + 1);
        }
    }
    return INF_DIST;
}

// Walking distance from start to the nearest tile that may hold pearls: a
// spawner we know of, or a tile nobody on our team has seen (seen tiles
// include those a teammate reported barren, MSG_BARREN). A region we have
// seen and found empty is worth nothing: on Devil the 5x16 starting box has
// no spawner at all, and with nothing in sight the unvisited-tile penalties
// drew dragon after dragon into its far corners.
int find_value_dist(Controller const& ct, Position start, int w, int h) {
    g_queue.clear();
    std::fill(g_bfs_visited, g_bfs_visited + (w * h), 0);
    int const s_idx = to_idx(start.x, start.y, w);
    g_bfs_visited[s_idx] = 1;
    g_queue.push(s_idx, 0);
    while (!g_queue.empty()) {
        int const curr = g_queue.pop_val();
        int const d = g_queue.pop_dist();
        if (g_macro.is_spawner[curr] || g_macro.last_seen_round[curr] < 0) return d;
        if (d >= 30) continue;
        Position const cpos(idx_x(curr, w), idx_y(curr, w));
        for (Direction dir : Direction::get_direction_list()) {
            Position nxt;
            if (!distance_step(ct, cpos, dir, nxt)) continue;
            int const nidx = to_idx(nxt.x, nxt.y, w);
            if (g_bfs_visited[nidx]) continue;
            Tile const* nt = ct.get_tile(nxt);
            if (nt && nt->get_dragon()) continue;
            g_bfs_visited[nidx] = 1;
            g_queue.push(nidx, d + 1);
        }
    }
    return INF_DIST;
}

// ---------------------------------------------------------------------------
// Space Safety & Tail-Reachability Loop Theory
// ---------------------------------------------------------------------------
struct SpaceEvaluation {
    int total_space = 0;
    int pearls_inside = 0;
    bool has_portal = false;
    bool is_cul_de_sac = false;
    int pit_pearls = 0;  // pearls (lying or due in 1-2 rounds) seen along a dead end
    bool can_reach_tail = false;
    bool corridor_has_teammate = false;
    int pit_depth = 0;  // tiles from start to the dead end (cul-de-sac only)
};

// Pearls seen lying somewhere (removed when seen gone).
static std::vector<Position> g_known_active_pearls;

// A step for the dead-end walks below: -1 kelp, 0 a portal whose exit is not
// known (open, as far as we can tell), 1 onto `out` (through a portal to its
// real exit on an identified map).
int pocket_step(Controller const& ct, Position p, Direction d, Position& out);

SpaceEvaluation evaluate_space_safety(Controller const& ct, Position start, Direction move_dir, 
                                     int /*my_len*/, int my_id, Position my_tail, int w, int h, int space_cap = 60) {
    SpaceEvaluation result;

    Position curr = start;
    Direction cur_dir = move_dir;
    int depth = 0;

    Position prev(-1, -1);
    while (depth < 30) {
        Tile const* cur_t = ct.get_tile(curr);
        if (cur_t) {
            // A portal whose exit we cannot place is a way out; one we can
            // (identified map) is just another link of the corridor.
            for (Direction d : Direction::get_direction_list()) {
                if (cur_t->get_edge(d).is_portal()) {
                    int pid = cur_t->get_edge(d).get_portal_id();
                    Position land;
                    if (!g_macro.bad_portals[pid & 0xFF] && pocket_step(ct, curr, d, land) == 0) {
                        result.has_portal = true;
                        break;
                    }
                }
            }

            DragonPart const* dp = cur_t->get_dragon();
            if (dp && dp->is_head() && dp->get_id() != my_id) {
                if (dp->get_team() == ct.get_team()) {
                    result.corridor_has_teammate = true;
                }
                break;
            }
        }
        if (result.has_portal) break;
        // Counted here: a dead end returns before the region fill below.
        // Beyond sight, the pearls we remember lying there count too: a
        // 4-deep tunnel's far pearl is out of sight from its mouth, and the
        // 3 pearls it held read as 2 (below the entry rule).
        if (cur_t ? (cur_t->has_pearl() || (cur_t->get_pearl_time() >= 1 && cur_t->get_pearl_time() <= 2))
                  : std::find(g_known_active_pearls.begin(), g_known_active_pearls.end(), curr) != g_known_active_pearls.end())
            result.pit_pearls++;

        int forward_exits = 0;
        Direction next_dir = cur_dir;
        Position next_pos = curr;

        for (Direction d : Direction::get_direction_list()) {
            // Not back the way we came (the first step came from our head).
            if (depth == 0 && d == cur_dir.get_opposite()) continue;
            Position p;
            int const st = pocket_step(ct, curr, d, p);
            if (st < 0) continue;
            if (st == 0) { result.has_portal = true; forward_exits = 2; break; }
            if (depth > 0 && p == prev) continue;
            Tile const* t = ct.get_tile(p);
            if (!t || !t->get_dragon()) {
                forward_exits++;
                next_dir = d;
                next_pos = p;
            }
        }

        if (forward_exits == 0) {
            result.is_cul_de_sac = true;
            result.pit_depth = depth + 1;
            return result;
        }
        if (forward_exits > 1) break;

        prev = curr;
        curr = next_pos;
        cur_dir = next_dir;
        depth++;
    }

    // Connected Component & Tail Reachability BFS
    g_queue.clear();
    std::fill(g_bfs_visited, g_bfs_visited + (w * h), 0);

    int s_idx = to_idx(start.x, start.y, w);
    g_bfs_visited[s_idx] = 1;
    g_queue.push(s_idx, 1);  // our head stands there after this move

    while (!g_queue.empty() && result.total_space < space_cap) {
        int curr_idx = g_queue.pop_val();
        int const curr_t = g_queue.pop_dist();
        result.total_space++;

        Position cpos(idx_x(curr_idx, w), idx_y(curr_idx, w));
        if (my_tail.x != -1 && cpos == my_tail) {
            result.can_reach_tail = true; // Tail loop verified: safe infinite cycle!
        }

        Tile const* t = ct.get_tile(cpos);
        if (t) {
            if (t->has_pearl()) result.pearls_inside++;
            else if (t->get_pearl_time() >= 1 && t->get_pearl_time() <= 2) result.pearls_inside++;

            for (Direction d : Direction::get_direction_list()) {
                if (t->get_edge(d).is_portal()) {
                    int pid = t->get_edge(d).get_portal_id();
                    if (!g_macro.bad_portals[pid & 0xFF]) result.has_portal = true;
                }
            }
        }

        for (Direction dir : Direction::get_direction_list()) {
            if (g_macro.is_kelp(cpos, dir)) continue;
            if (t && !t->get_edge(dir).is_passable()) continue;
            if (t && t->get_edge(dir).is_portal()) continue;

            Position nxt = cpos.add_dir(dir);
            int nidx = to_idx(nxt.x, nxt.y, w);
            if (g_bfs_visited[nidx]) continue;

            Tile const* nt = ct.get_tile(nxt);
            // Treat non-tail dragon parts as obstacles...
            if (nt && nt->get_dragon() && (my_tail.x == -1 || nxt != my_tail)) {
                // ...unless (timed space) the segment is gone by the time we
                // get there: then it is open water, and if it is ours, a way
                // to follow our own tail round (a safe loop).
                int const v = g_timed_space ? g_vacate[nidx] : kVacateNever;
                if (v >= kVacateNever || curr_t + 1 <= v) continue;
                if (nt->get_dragon()->get_id() == my_id) result.can_reach_tail = true;
            }

            g_bfs_visited[nidx] = 1;
            g_queue.push(nidx, curr_t + 1);
        }
    }

    return result;
}

// Walks a one-wide dead end from its first tile, ignoring dragons, and reports
// the pearls lying in it now and whether any other dragon is already inside.
// A second dragon in the same pit is a conga line: the leader eats the pearls
// and dies at the end, the followers can't turn round (Trauma/Stronghold
// (12,14) deaths). is_pit is false if the tube branches or reaches a portal.
struct PitScan {
    bool is_pit = false;
    bool occupied = false;
    int pearls = 0;
    int soon = 0;  // tiles with no pearl yet whose countdown runs out by the time a head walking in reaches them
    int tiles = 0;  // tiles walked to the end (set with is_pit)
};

PitScan scan_pit(Controller const& ct, Position start, Direction move_dir, int my_id) {
    PitScan r;
    Position curr = start;
    Position prev(-1, -1);
    for (int depth = 0; depth < 40; ++depth) {
        Tile const* t = ct.get_tile(curr);
        if (!t) return r;
        DragonPart const* dp = t->get_dragon();
        if (dp && dp->get_id() != my_id) r.occupied = true;
        if (t->has_pearl()) r.pearls++;
        else if (t->get_pearl_time() >= 1 && t->get_pearl_time() <= depth + 1) r.soon++;
        int exits = 0;
        Position next_pos = curr;
        for (Direction d : Direction::get_direction_list()) {
            if (depth == 0 && d == move_dir.get_opposite()) continue;
            Position p;
            int const st = pocket_step(ct, curr, d, p);
            if (st < 0) continue;
            if (st == 0) return r;  // a portal with an unknown exit: may be open
            if (depth > 0 && p == prev) continue;
            exits++;
            next_pos = p;
        }
        if (exits == 0) { r.is_pit = true; r.tiles = depth + 1; return r; }
        if (exits > 1) return r;
        prev = curr;
        curr = next_pos;
    }
    return r;
}

// A hole: a tile whose only way on is back the way we came (no portal).
// Nothing that steps in comes out: the head can only turn onto its own neck,
// and a split leaves a 2-long head that dies there next turn and drops a
// pearl in the hole for the next one. Islands has 130 of them, 28 spawning a
// pearl: on the server 186 of our dragons a game stepped into one and 185
// died there (409 length a game; the opponents 86).
inline Position wrap_pos(Position p, int w, int h) { return Position(((p.x % w) + w) % w, ((p.y % h) + h) % h); }
bool one_tile_hole(Controller const& ct, Position p, Direction move_dir) {
    Tile const* t = ct.get_tile(p);
    if (!t) return false;
    for (Direction d : Direction::get_direction_list()) {
        if (d == move_dir.get_opposite()) continue;
        if (t->get_edge(d).is_portal()) return false;
        if (t->get_edge(d).is_passable() && !g_macro.is_kelp(p, d)) return false;
    }
    return true;
}

// A portal cell: the landing of a portal step with no way on but the portal
// it came through, and that leads back onto our own neck. Portals has 16,
// each with a pearl: on the server 100 of our dragons a game stepped into
// one and none came out (249 length a game; the top teams lose as many).
bool portal_cell(Position land, int w) {
    if (!g_strat.map_known()) return false;
    auto const& next = g_strat.known().next;
    int const t = to_idx(land.x, land.y, w);
    if (static_cast<std::size_t>(t) * 4 + 3 >= next.size()) return false;
    int ways = 0;
    for (int d = 0; d < 4; ++d) ways += next[static_cast<std::size_t>(t) * 4 + d] >= 0 && next[static_cast<std::size_t>(t) * 4 + d] != t;
    return ways <= 1;
}

// Poor dead ends (P.no_holes): every tile of a one-wide dead end whose tip
// is in sight and that holds at most P.dead_end_max_pearls pearls. A hole
// with one more tile before it is the same trap (a King walked two tiles in
// for the one pearl at the tip), and the harpoon needs 3 pearls to pay for
// the head it leaves behind.
static std::vector<uint8_t> g_poor_end;
static std::vector<uint8_t> g_queen_end;  // the same for the queen, whatever lies in them (max_pearls 99)
void mark_poor_ends(Controller const& ct, int w, int h, int max_pearls, std::vector<uint8_t>& out = g_poor_end) {
    out.assign(static_cast<std::size_t>(w) * h, 0);
    auto ways = [&](Position p, Position out[4]) {  // the tiles one step from p; -1 with a portal or unseen
        Tile const* t = ct.get_tile(p);
        if (!t) return -1;
        int n = 0;
        for (Direction d : Direction::get_direction_list()) {
            if (t->get_edge(d).is_portal()) return -1;
            if (!t->get_edge(d).is_passable() || g_macro.is_kelp(p, d)) continue;
            out[n++] = wrap_pos(p.add_dir(d), w, h);
        }
        return n;
    };
    for (Tile const& tile : ct.get_tiles()) {
        Position nb[4];
        Position const tip = tile.get_position();
        if (ways(tip, nb) != 1) continue;
        Position tube[6];
        int n = 0, pearls = 0;
        Position prev = tip, cur = tip;
        for (;;) {
            Tile const* t = ct.get_tile(cur);
            tube[n++] = cur;
            pearls += t && t->has_pearl();
            Position on[4];
            Position const next = n == 1 ? nb[0] : (ways(cur, on), on[0] == prev ? on[1] : on[0]);
            if (n == 6 || ways(next, on) != 2) break;  // the mouth: a junction, a portal, or out of sight
            prev = cur;
            cur = next;
        }
        if (pearls > max_pearls) continue;
        for (int i = 0; i < n; ++i) out[to_idx(tube[i].x, tube[i].y, w)] = 1;
    }
}
inline bool poor_end(Position p, int w) {
    return !g_poor_end.empty() && g_poor_end[to_idx(p.x, p.y, w)];
}

// A one-wide tube entered by moving d onto `start` that dead-ends, or runs
// out of sight still one wide (a new process has not seen its far end: a
// harpoon's child faces the next tunnel along, whose end is 4+ tiles off).
bool blind_tube(Controller const& ct, Position start, Direction move_dir) {
    Position curr = start, prev(-1, -1);
    for (int depth = 0; depth < 16; ++depth) {
        if (!ct.get_tile(curr)) return depth > 0;
        int exits = 0;
        Position next_pos = curr;
        for (Direction d : Direction::get_direction_list()) {
            if (depth == 0 && d == move_dir.get_opposite()) continue;
            Position p;
            int const st = pocket_step(ct, curr, d, p);
            if (st < 0) continue;
            if (st == 0) return false;
            if (depth > 0 && p == prev) continue;
            exits++;
            next_pos = p;
        }
        if (exits == 0) return true;
        if (exits > 1) return false;
        prev = curr;
        curr = next_pos;
    }
    return false;
}

// Tree pocket: the kelp-only region entered by stepping head -> start, not
// crossing back over the head tile, is bounded, portal-free and has no loop.
// A dragon cannot turn round in a tree, so a short one that goes in dies at a
// leaf unless it grows to 4 and splits out (Trauma: 86/90 deaths were len-2/3
// heads walking into branching kelp pockets the corridor walk calls open).
// Dragons are ignored (they move); pearls lying in the pocket are counted.
struct TreePocket {
    bool is_tree = false;
    int pearls = 0;
};

TreePocket scan_tree_pocket(Controller const& ct, Position head, Position start, int w, int h) {
    TreePocket r;
    int const head_idx = to_idx(head.x, head.y, w);
    g_queue.clear();
    std::fill(g_bfs_visited, g_bfs_visited + (w * h), 0);
    g_bfs_visited[to_idx(start.x, start.y, w)] = 1;
    g_queue.push(to_idx(start.x, start.y, w), 0);
    int nodes = 0, edges2 = 0, head_links = 0;
    while (!g_queue.empty()) {
        int const ci = g_queue.pop_val();
        g_queue.pop_dist();
        if (++nodes > 40) return r;
        Position const cp(idx_x(ci, w), idx_y(ci, w));
        Tile const* t = ct.get_tile(cp);
        if (t && (t->has_pearl() || (t->get_pearl_time() >= 1 && t->get_pearl_time() <= 3))) r.pearls++;
        for (Direction d : Direction::get_direction_list()) {
            if (g_macro.is_kelp(cp, d)) continue;
            if (t && !t->get_edge(d).is_passable()) continue;
            if (t && t->get_edge(d).is_portal()) return r;
            Position const np = cp.add_dir(d);
            int const ni = to_idx(np.x, np.y, w);
            if (ni == head_idx) { head_links++; continue; }
            edges2++;
            if (!g_bfs_visited[ni]) {
                g_bfs_visited[ni] = 1;
                g_queue.push(ni, 0);
            }
        }
    }
    // Each inner edge was seen from both ends; one link back to the head is
    // the way in, a second one closes a loop through the head tile.
    r.is_tree = head_links <= 1 && edges2 / 2 == nodes - 1;
    return r;
}


inline bool g_just_exited_portal_id_set_this_turn(Tile const* head_tile, Direction d) {
    return head_tile && head_tile->get_edge(d).is_portal();
}

// ---------------------------------------------------------------------------
// 64-Bit Sonar Encoding Protocol
// ---------------------------------------------------------------------------
inline uint64_t encode_sonar_64(int type, int id, int tx, int ty, int len) {
    return ((SONAR_MAGIC & 0xFFFFull)               << 48) |
           ((static_cast<uint64_t>(type) & 0xFull)  << 44) |
           ((static_cast<uint64_t>(id)   & 0x3Full) << 38) |
           ((static_cast<uint64_t>(len)  & 0x3FFull)<< 28) |
           ((static_cast<uint64_t>(tx)   & 0x3FFull)<< 14) |
           (static_cast<uint64_t>(ty)    & 0x3FFull);
}

inline bool decode_sonar_64(uint64_t msg, int& out_type, int& out_id, int& out_len, int& out_tx, int& out_ty) {
    if ((msg >> 48) != (SONAR_MAGIC & 0xFFFFull)) return false;
    out_type = (msg >> 44) & 0xF;
    out_id   = (msg >> 38) & 0x3F;
    out_len  = (msg >> 28) & 0x3FF;
    out_tx   = (msg >> 14) & 0x3F;  // bit 20: the champion in a MSG_CHAMPION is our queen
    out_ty   = msg & 0x3FF;
    return true;
}

struct DragonScan {
    Position pos;
    Direction dir;
    int id = 0;
    int length = 0;
    bool is_head = false;
};

struct MoveCandidate {
    Direction dir = Direction::NORTH;
    bool is_hard_invalid = false;
    int why = 0;  // source line of the rule that refused the step (debug tags)
    bool enters_portal = false;
    bool bad_portal = false;  // ...onto a landing a teammate warned about
    int open_exits = 0;
    int flood_space = 0;
    int soft_space = -1;  // space behind a move rejected only by the pocket/space heuristics
    bool hole = false;    // a one-tile hole (one_tile_hole)
    bool soft_dead_end = false;  // ...and whether it walks into a dead end
    int dist_to_pearl = INF_DIST;
    int dist_to_drop = INF_DIST;  // to a fresh death drop (visible_drops)
    int dist_to_portal = INF_DIST;
    int dist_to_spawner = INF_DIST;
    int dist_to_frontier = INF_DIST;
    int dist_to_value = INF_DIST;  // to a known spawner or unseen tile (find_value_dist)
    int dist_to_fountain = INF_DIST;  // to a known fountain (find_fountain_dist)
    bool on_pearl = false;
    bool on_spawning_pearl = false;
    bool smothers = false;  // the step covers a tile whose pearl is due before our tail leaves
    bool pit_harvest = false;
    bool tail_ok = false;  // the tail (or open water) is reachable from the step
    bool cul_de_sac = false;
    bool kelp_tunnel = false;  // a dead end in the map itself (not one closed by bodies)
    double tunnel_pearls = 0;  // pearls to eat in that dead end (seen, or expected on a known map)
    double score = -1e9;
    double score_bonus = 0;  // added to the score engine's total
};

static std::vector<Position> g_trail;
// Our last 64 head positions: where our body lies beyond sight (split gate).
static std::vector<Position> g_body_trail;
// Born mid-game 4+ long: the child of a harpoon, airlock or emergency split,
// its tail wherever the trouble was (set on our first turn).
static bool g_born_big = false;
// Born mid-game at all: a split child (set on our first turn).
static bool g_born_child = false;
static int g_birth_round = -1;  // the round of our first turn

// Fountains: tiles seen refilling within a few rounds of being eaten, by us
// or heard over sonar (MSG_FOUNTAIN). Pearls come back where they came from,
// and fast: a dead end of fountains (Trauma's L refills every round) feeds a
// dragon at a time all game. Each dragon is its own process and a split child
// knows nothing, so what one dragon learns is passed on and relayed.
struct Fountain {
    Position pos;
    int gap = 0;
};
static std::vector<Fountain> g_fountains;
static uint8_t g_pearl_seen[MAX_TILES];  // a pearl lay here when we last looked
static uint8_t g_spawn_events[MAX_TILES];  // pearls this dragon has watched appear on the tile (proven trenches)
// Proven trenches this dragon has stood at: first tile inside, round last in sight.
struct TrenchMemo { Position first; int round; };
static std::vector<TrenchMemo> g_trenches;
// Death drops: pearls can't spawn under a dragon, so a pearl on a tile we saw
// a dragon part on last round was dropped by a death (usually a trade).
static int16_t g_body_seen_round[MAX_TILES];
static int16_t g_drop_round[MAX_TILES];
static int g_round = 0;

// The longest enemy head we know of lately (seen, or heard: MSG_LONG_ENEMY).
struct LongEnemy {
    Position pos{-1, -1};
    int len = 0;
    int round = -100;
};
static LongEnemy g_long_enemy;
void note_long_enemy(Position p, int len, int seen_round) {
    bool const stale = g_round - g_long_enemy.round > 3;
    if (stale || len > g_long_enemy.len || (len == g_long_enemy.len && seen_round > g_long_enemy.round))
        g_long_enemy = {p, len, seen_round};
}

// Enemy heads this dragon has seen, by dragon id, where and when it last saw
// each (the flight search plays them forward from there).
struct EnemyHead {
    int id;
    Position pos;
    int len;     // visible parts when seen (a lower bound)
    int round;
    bool whole;  // all of it was in sight (no part on the rim of our window)
};
static std::vector<EnemyHead> g_enemy_heads;

// Enemy intel shared by the team (MSG_ENEMY_INTEL), one slot per id & 63
// (sonar carries 6 bits of id): where its head was, and how long it is.
struct EnemyIntel {
    int round = -1000;   // when it was seen
    Position pos{-1, -1};
    int len = 0;         // a lower bound unless exact
    bool exact = false;  // all of it was in sight
    bool queen = false;  // their queen (seen as id 0/1; carried on bit 25)
    int len_round = -1000;  // when that length was last seen or reported (not carried over)
};
static std::array<EnemyIntel, 64> g_intel;
// Rounds an older, longer length outlives a partial sighting. It was the whole
// intel memory (25): dragons split at 4 and sprint, so a 7-long seen once and
// then glimpsed at the rim as 2 parts stayed "7" and was struck by a 5-long.
static int g_intel_len_age = 1000;
void intel_note(int id, Position pos, int len, bool exact, int seen, int memory, bool queen = false) {
    EnemyIntel& r = g_intel[static_cast<std::size_t>(id & 63)];
    if (seen >= r.round) r.queen = queen;
    if (seen < r.round) {
        // An older sighting still bounds the length from below.
        if (!r.exact && seen >= r.round - memory && seen >= r.round - g_intel_len_age && len > r.len) r.len = len, r.len_round = seen;
        return;
    }
    // A lower bound keeps what we knew (it only grows by eating); a whole
    // view replaces it (it split, or sprinted).
    int const known = (!exact && r.round >= seen - memory && r.len_round >= seen - g_intel_len_age) ? r.len : 0;
    bool const same_round = seen == r.round;
    int const was = r.len;
    r.len = exact ? (same_round && r.exact ? std::max(r.len, len) : len) : std::max(len, known);
    if (exact || len >= known || r.len != was) r.len_round = seen;
    r.exact = exact || (same_round && r.exact);
    r.pos = pos;
    r.round = seen;
}

// Walking distance to the hunt target over the remembered map (pursuit.hpp),
// kept while the target stays put.
// Pockets of the identified map (pursuit::enclosure): empty until it is known.
static std::vector<int16_t> g_pockets;
static std::vector<int16_t> g_queen_home;  // walking distance from our queen's own spawn (queen only; queen_leash)
static Position g_queen_spawn(-1, -1);
static std::vector<int16_t> g_rich;   // walking distance to rich ground (rich_field), empty if unknown
static bool g_rich_tried = false;
static std::vector<int16_t> g_dead_depth;  // steps into a dead-end branch of the identified map (0: on a loop)
// Dead-end tiles of the identified map from which the whole branch beyond
// spawns under P.dead_end_poor_rate pearls a round (ladder priors): a long
// corridor to a hole is not in sight to its tip from its mouth.
static std::vector<uint8_t> g_poor_branch;
static std::vector<uint8_t> g_exits;  // open sides per tile (not kelp, not portal) on the identified map

static std::vector<int16_t> g_hunt_field;
static Position g_hunt_field_target(-1, -1);
static int g_hunt_field_round = -100;

void note_fountain(Position p, int gap) {
    for (Fountain& f : g_fountains) {
        if (f.pos == p) { f.gap = std::min(f.gap, gap); return; }
    }
    if (g_fountains.size() < 48) g_fountains.push_back({p, gap});
}

// Fountain seeking: walking distance to the nearest known fountain (up to
// FOUNTAIN_DEPTH steps; INF_DIST beyond). At 40 the whole team converged on
// a few fountains across Big Empty's open 64x64 (6-10; 20: 9-7).
static constexpr int FOUNTAIN_DEPTH = 20;
int find_fountain_dist(Controller const& ct, Position start, int w, int h) {
    static uint8_t is_fountain[MAX_TILES];
    std::fill(is_fountain, is_fountain + w * h, 0);
    for (Fountain const& f : g_fountains) is_fountain[to_idx(f.pos.x, f.pos.y, w)] = 1;
    g_queue.clear();
    std::fill(g_bfs_visited, g_bfs_visited + (w * h), 0);
    int const s_idx = to_idx(start.x, start.y, w);
    g_bfs_visited[s_idx] = 1;
    g_queue.push(s_idx, 0);
    while (!g_queue.empty()) {
        int const curr = g_queue.pop_val();
        int const d = g_queue.pop_dist();
        if (is_fountain[curr]) return d;
        if (d >= FOUNTAIN_DEPTH) continue;
        Position const cpos(idx_x(curr, w), idx_y(curr, w));
        for (Direction dir : Direction::get_direction_list()) {
            Position nxt;
            if (!distance_step(ct, cpos, dir, nxt)) continue;
            int const nidx = to_idx(nxt.x, nxt.y, w);
            if (g_bfs_visited[nidx]) continue;
            Tile const* nt = ct.get_tile(nxt);
            if (nt && nt->get_dragon()) continue;
            g_bfs_visited[nidx] = 1;
            g_queue.push(nidx, d + 1);
        }
    }
    return INF_DIST;
}
static int g_just_exited_portal_id = -1;

// Bad portals (MSG_PORTAL_BAD). Vision stops at portals, so what lies beyond
// one is only known by going through. The first dragon across looks: if
// nothing in its window spawns (barren) or an enemy head waits by the
// landing (hostile), it warns the team, and the warning is relayed so the
// rest don't queue up for the same portal. A warning names the landing tile,
// so it is one-way: whoever is on the bad side may still leave.
// A small pocket behind a portal (Queen of Spades: 16 tiles) feeds one
// dragon: a second one crowds it (both our first dragons went into ours,
// split there and died head-to-head by round 14). A teammate seen crossing
// into one marks it occupied for a while.
enum BadPortalKind { BAD_BARREN = 0, BAD_HOSTILE = 1, BAD_OCCUPIED = 2 };
struct BadPortal {
    int portal_id;
    Position land;
    int until;
    int kind;
};
static std::vector<BadPortal> g_bad_portals;
constexpr int BAD_PORTAL_BARREN_ROUNDS = 150;
constexpr int BAD_PORTAL_HOSTILE_ROUNDS = 25;
constexpr int BAD_PORTAL_OCCUPIED_ROUNDS = 40;
// The crossing we are checking: portal id and where we landed (id -1: none).
struct PortalScout {
    int portal_id = -1;
    Position land{-1, -1};
    int round = 0;
};
static PortalScout g_scout;

void note_bad_portal(int pid, Position land, int until, int kind) {
    g_strat.close_landing(land, until);
    for (BadPortal& b : g_bad_portals) {
        if (b.land == land) {
            if (until > b.until) b.kind = kind;
            b.until = std::max(b.until, until);
            return;
        }
    }
    if (g_bad_portals.size() < 16) g_bad_portals.push_back({pid, land, until, kind});
}

// Crossing the portal on side d of p lands somewhere a teammate warned about.
// Hostile warnings don't stop hunters (length <= 3). With the landing
// unknown, the portal id decides, unless we are on the warned side already.
bool portal_warned(Controller const& ct, Position p, Direction d, int my_len, int w, int h) {
    if (g_bad_portals.empty()) return false;
    Tile const* t = ct.get_tile(p);
    int const pid = (t && t->get_edge(d).is_portal()) ? t->get_edge(d).get_portal_id() : -1;
    Position land;
    bool const known = graph_step(ct, p, d, land);
    for (BadPortal const& b : g_bad_portals) {
        if (b.kind == BAD_HOSTILE && my_len <= 3) continue;
        if (known ? g_strat.same_landing(land, b.land) : (pid == b.portal_id && torus_dist(p.x, p.y, b.land.x, b.land.y, w, h) > 4)) return true;
    }
    return false;
}
static Position g_king_pos(-1, -1);

// Best champion heard over sonar (possibly relayed).
struct ChampionInfo {
    Position pos{-1, -1};
    int id = -1;
    int len = 0;
    int hops = 0;
    int round = -100;
    bool queen = false;  // the report is of our queen (dragon 0 or 1)
    bool sos = false;    // ...and she is hunted (bit 24): every short dragon in range comes
    bool hostile = false;  // ...and enemy heads have come near her lately (bit 25): the aggression gauge
    bool fresh(int now) const { return now - round <= 3; }
};
static ChampionInfo g_champ;
// split_champion: the queen's reports live here, the longest non-queen
// dragon (the standby champion) in g_champ, so hearing the queen no longer
// wipes out who the champion is.
static ChampionInfo g_queen_rep;
// Where our queen was last seen or heard of (any age): feeders that cannot
// hear her beacon (it stops at kelp) walk there, then to her spawn.
struct QueenSighting { Position pos{-1, -1}; int round = -1000; };
static QueenSighting g_queen_last;
static int g_enemy_max_len = 0;  // most parts of one enemy dragon seen at once (a lower bound)

// Map knowledge for chamber_tactics.hpp: this turn's vision first, then what
// we remember (kelp, portals, pearls) or know from the identified map.
struct ChamberWorld {
    Controller const& ct;
    bool wall(Position p, Direction d) const {
        Tile const* t = ct.get_tile(p);
        return (t && !t->get_edge(d).is_passable()) || g_macro.is_kelp(p, d);
    }
    bool portal(Position p, Direction d) const {
        if (Tile const* t = ct.get_tile(p)) return t->get_edge(d).is_portal();
        return g_macro.is_portal(p, d) || g_strat.known_portal(p.x, p.y, d);
    }
    // Where a step through the portal on this edge lands: known only once
    // the map is identified.
    bool portal_exit(Position p, Direction d, Position& out) const {
        if (!g_strat.map_known()) return false;
        auto const& km = g_strat.known();
        int const n = km.next[km.idx(p.x, p.y) * 4 + mapstrat::detail::dir_index(d)];
        if (n < 0) return false;
        out = Position(n % km.w, n / km.w);
        return true;
    }
    bool known(Position p) const {
        return ct.get_tile(p) || g_strat.map_known() || g_macro.last_seen_round[to_idx(p.x, p.y, g_macro.width)] >= 0;
    }
    // Seen spawning pearls at some point (a body may hide it now).
    bool spawner(Position p) const { return g_macro.is_spawner[to_idx(p.x, p.y, g_macro.width)] != 0; }
    bool pearl(Position p) const {
        if (Tile const* t = ct.get_tile(p)) return t->has_pearl();
        return std::find(g_known_active_pearls.begin(), g_known_active_pearls.end(), p) != g_known_active_pearls.end();
    }
};

int pocket_step(Controller const& ct, Position p, Direction d, Position& out) {
    // Portals stay open here, known exit or not: following them in these
    // walks made portal corridors dead ends to be refused (Portals, seeds
    // 2-6: 1/5 vs 4/5). The harpoon and room code follow them instead.
    ChamberWorld const w{ct};
    if (w.wall(p, d)) return -1;
    if (w.portal(p, d)) return 0;
    out = p.add_dir(d);
    return 1;
}

// A split child's head is our tail tile and it moves last this round, while
// the parent stands still: it needs a step off our body onto a free tile (or
// one a tail is about to leave). 499 children in 30 self-play games were born
// with none and died on their first move, 437 of them the big L-2 piece.
// growth_pit_pearls >= 0 (growth splits only; the emergency splits keep the
// rules above):
//   * only a dragon with a higher id than ours moves between our split and
//     the child's first move, so a lower id's tail stays put (the harpoon's
//     2-long tip, stuck at the dead end, is the parent: its tail never leaves);
//   * a step into a one-wide dead end holding fewer pearls is no exit either
//     (a child sent down a bare tunnel dies at its end).
bool split_child_has_exit(Controller const& ct, Position const* body, int traced, int len, int growth_pit_pearls = -1) {
    bool const growth = growth_pit_pearls >= 0;
    if (len < 2 || traced < len) return true;  // tail out of sight: can't tell
    Position const tail = body[len - 1];
    Tile const* tt = ct.get_tile(tail);
    for (Direction d : Direction::get_direction_list()) {
        if ((tt && !tt->get_edge(d).is_passable()) || g_macro.is_kelp(tail, d)) continue;
        Position x;
        if (!graph_step(ct, tail, d, x)) return true;  // unknown portal exit
        if (std::find(body, body + len, x) != body + len) continue;
        Tile const* xt = ct.get_tile(x);
        DragonPart const* xp = xt ? xt->get_dragon() : nullptr;
        if (xp && !((!growth || xp->get_id() > ct.get_id()) && is_tail_part(ct, x))) continue;
        if (growth && !(xt && xt->get_edge(d).is_portal())) {
            chamber::Chamber c;
            int pearls = 0;
            if (chamber::analyze_chamber(ct, ChamberWorld{ct}, x, tail, pearls, &c) <= chamber::CHAMBER_MAX &&
                c.linear() && pearls < growth_pit_pearls)
                continue;
        }
        return true;
    }
    return false;
}
// This turn's action and sonars. finish_turn() sends the sonars from where the
// head ends up (the engine casts them after the action), so every path, early
// exits included, announces a portal mouth it stands on.
static std::vector<Direction> g_turn_steps;
static std::array<uint64_t, 4> g_sonar_out{};
static std::array<bool, 4> g_sonar_set{};

inline int dir_slot(Direction d) {
    return d == Direction::NORTH ? 0 : d == Direction::EAST ? 1 : d == Direction::SOUTH ? 2 : 3;
}
static int g_wait_streak = 0;  // turns in a row a long dragon stood still by splitting 2 off its tail (shed_wait_len)
// The queen's veto (P.queen_veto), on every move she makes whatever rule
// chose it: if the tile she would end on is within reach of an enemy head
// in sight this round, she takes instead the single step, or the turn
// standing still (a split of 2, from 4 long), that leaves her furthest
// outside every head's reach. Reach = free steps for its visible length +
// one per segment it can pay down to 2, at most 4. She moves before every
// other dragon but the other queen, so a tile out of reach after her move
// cannot be rammed this round. 185 server games: 79 queens rammed, the
// killer 2 away at her turn in 46%, a step out of reach on offer in 42% and
// standing still safe in another 18%; 47 of the 79 moves were her flight's.
// Returns true if it acted.
// Tiles the queen's head can reach from `start`, arriving there on her move
// number t0, with every body in sight leaving when it will (g_vacate), up to
// cap. Out of sight or through a portal counts as open water (cap).
static int queen_space(Controller const& ct, Position start, int t0, int cap, int w, int h) {
    auto idx = [&](Position q) { return q.y * w + q.x; };
    if (g_vacate[idx(start)] > t0) return 0;
    std::vector<std::pair<Position, int>> queue{{start, t0}};
    std::vector<int> seen{idx(start)};
    for (std::size_t i = 0; i < queue.size(); ++i) {
        if (static_cast<int>(queue.size()) >= cap) return cap;
        Position const at = queue[i].first;
        Tile const* t = ct.get_tile(at);
        for (Direction d : Direction::get_direction_list()) {
            // Out of sight: the kelp we remember, and no bodies (a room
            // that runs on past the edge of sight is not open water).
            if (t ? !t->get_edge(d).is_passable() : g_macro.is_kelp(at, d)) continue;
            if (t && t->get_edge(d).is_portal()) return cap;
            if (g_macro.is_kelp(at, d)) continue;
            Position n = at.add_dir(d);
            n = Position(((n.x % w) + w) % w, ((n.y % h) + h) % h);
            int const ni = idx(n);
            if (ct.get_tile(n) && g_vacate[ni] > queue[i].second + 1) continue;
            if (std::find(seen.begin(), seen.end(), ni) != seen.end()) continue;
            seen.push_back(ni);
            queue.push_back({n, queue[i].second + 1});
        }
    }
    return static_cast<int>(queue.size());
}
static bool queen_veto(Controller& ct, std::vector<Direction> const& ds) {
    auto const& P = g_strat.profile();
    if (ct.get_id() > 1 || !P.queen_veto || !P.queen_rules || ds.empty()) return false;
    int const w = g_macro.width, h = g_macro.height;
    if (w <= 0 || h <= 0) return false;
    struct Head { Position p; int id; int len; };
    std::vector<Head> heads;
    for (Tile const& t : ct.get_tiles()) {
        DragonPart const* p = t.get_dragon();
        if (p && p->is_head() && p->get_team() != ct.get_team()) heads.push_back({t.get_position(), p->get_id(), 0});
    }
    for (Tile const& t : ct.get_tiles()) {
        DragonPart const* p = t.get_dragon();
        if (!p || p->get_team() == ct.get_team()) continue;
        for (Head& e : heads) e.len += e.id == p->get_id();
    }
    auto wrapped = [&](Position q) { return Position(((q.x % w) + w) % w, ((q.y % h) + h) % h); };
    auto margin = [&](Position q) {
        int m = 99;
        for (Head const& e : heads) {
            int const len = std::max(e.len, 2);
            int const reach = std::min(4, (len + 3) / 4 + std::max(0, len - 2));
            m = std::min(m, torus_dist(q.x, q.y, e.p.x, e.p.y, w, h) - reach);
        }
        return m;
    };
    Position const head = ct.get_position();
    Position land = head;
    for (Direction d : ds) {
        Tile const* t = ct.get_tile(land);
        if (!t || t->get_edge(d).is_portal()) return false;  // through a portal: not ours to judge
        land = wrapped(land.add_dir(d));
    }
    // Room: she must not shut herself in. A tile she can walk on from for
    // fewer moves' worth of tiles than her length + 3 (her own body leaving
    // as she goes, everything else as it stands) is a box: against a wall,
    // a teammate or her own coil. (A 22-long queen spiralled into the middle
    // of her own body in open water and shed 2 a turn down to 8.)
    int const need = P.queen_room_veto ? std::min(ct.get_length() + 3, 24) : 0;
    auto rate = [&](int m, int space, int ways) { return (m > 0 ? 100000 : m * 1000) + std::min(space, need) * 10 + ways; };
    int const now_m = margin(land);
    int const now_space = need > 0 ? queen_space(ct, land, static_cast<int>(ds.size()), need, w, h) : 0;
    if (now_m > 0 && now_space >= need) return false;
    Tile const* cur = ct.get_tile(head);
    if (!cur) return false;
    int const now = rate(now_m, now_space, 0);
    int best = now + 5, best_kind = -1;  // kind: 0 a step, 4 stand still
    Direction best_dir = ds[0];
    for (Direction d : Direction::get_direction_list()) {
        if (!cur->get_edge(d).is_passable() || cur->get_edge(d).is_portal()) continue;
        Position const n = wrapped(head.add_dir(d));
        Tile const* nt = ct.get_tile(n);
        if (!nt || nt->get_dragon()) continue;
        int ways = 0;
        for (Direction d2 : Direction::get_direction_list()) {
            if (d2 == d.get_opposite() || !nt->get_edge(d2).is_passable()) continue;
            Tile const* t2 = ct.get_tile(wrapped(n.add_dir(d2)));
            ways += nt->get_edge(d2).is_portal() || (t2 && !t2->get_dragon());
        }
        if (ways == 0) continue;  // a corner with no way on
        int const sc = rate(margin(n), need > 0 ? queen_space(ct, n, 1, need, w, h) : 0, ways);
        if (sc > best) { best = sc; best_kind = 0; best_dir = d; }
    }
    if (now_m <= 0 && ct.get_length() >= 4 && ct.can_split(2)) {
        int const sc = rate(margin(head), need / 2, 0);
        if (sc > best) { best = sc; best_kind = 4; }
    }
    if (best_kind < 0) return false;
    if (best_kind == 4) {
        ct.do_split(2);
        g_turn_steps.clear();
    } else {
        ct.make_move(best_dir);
        g_turn_steps = {best_dir};
    }
    return true;
}
inline void turn_move(Controller& ct, Direction d) {
    if (queen_veto(ct, {d})) return;
    ct.make_move(d);
    g_turn_steps = {d};
    g_wait_streak = 0;
}
inline void turn_moves(Controller& ct, std::vector<Direction> const& ds) {
    if (queen_veto(ct, ds)) return;
    ct.make_moves(ds);
    g_turn_steps = ds;
    g_wait_streak = 0;
}
inline void turn_split(Controller& ct, int child) {
    ct.do_split(child);
    g_turn_steps.clear();  // the head stays where it is
}
// The crown beacon (our queen's or champion's, or the relay of one we
// heard): sent on every beam nothing else claimed this turn. It used to be
// queued only at the end of the general move (9), so a turn that ended
// early (the queen's nest and flight, strikes, splits, rooms, feeding)
// sent nothing: no dragon of ours heard our queen on any map, all game.
static uint64_t g_default_beam = 0;
static std::array<uint64_t, 4> g_default_dir{};  // per direction, ahead of g_default_beam (split_champion relays)
inline void queue_sonar(Direction d, uint64_t msg) {
    g_sonar_out[dir_slot(d)] = msg;
    g_sonar_set[dir_slot(d)] = true;
}

// This turn's role, shown as the replay indicator (tools read it back to see
// what our longest dragons were doing when they died).
static char g_role_tag[64] = "";
static int g_site = 0;  // source line of the call that chose this turn's action
static char g_gate = '-';  // why no growth split this turn ('-': section not reached)
#ifdef MOVE_DEBUG
static char g_dbg[96] = "";  // per step N/E/S/W: X (refused) or score in thousands; planner target; pearl distance
#endif

// Portal probe: vision stops at a portal, a sonar beam does not. A head that
// ends its turn on a tile with a portal edge casts only the beam through it;
// the echo next turn says whether that beam struck a dragon beyond (740 of
// our dragons in 123 ladder games stepped through onto a body).
struct PortalProbe { int round = -9; Position at{-1, -1}; Direction dir = Direction::NORTH; };
static PortalProbe g_probe;
static int g_probe_state = 0;  // this turn, for g_probe.dir from where we stand: 0 unknown, 1 clear, 2 struck a dragon

// A tile with a portal on one of its edges (the mouth of a portal, either side).
static bool portal_tile(Tile const& t) {
    for (Direction d : Direction::get_direction_list())
        if (t.get_edge(d).is_portal()) return true;
    return false;
}

// The queen's last check on a single step: if the tile it lands on is within
// 2 of an enemy head in sight (1: rammed next turn for sure; 2: by any head
// with a step to spare) and another free step is further from every such
// head, take the furthest, and of equals the one with more ways on (not a
// corner). Her flight walked onto (44,46) with a head at (44,45) and into
// the kelp corner at (48,48) with one hunter behind (Australia v dev test 1).
static Direction queen_safe_step(Controller const& ct, Position head, Direction facing, Direction chosen, int w, int h) {
    std::vector<Position> heads;
    for (Tile const& t : ct.get_tiles()) {
        DragonPart const* p = t.get_dragon();
        if (p && p->is_head() && p->get_team() != ct.get_team()) heads.push_back(t.get_position());
    }
    if (heads.empty()) return chosen;
    Tile const* cur = ct.get_tile(head);
    if (!cur) return chosen;
    auto rate = [&](Direction d, int& ways) {
        ways = 0;
        if (d == facing.get_opposite() || !cur->get_edge(d).is_passable() || cur->get_edge(d).is_portal()) return -1;
        Position const n = wrap_pos(head.add_dir(d), w, h);
        Tile const* nt = ct.get_tile(n);
        if (!nt || nt->get_dragon()) return -1;
        int near = 99;
        for (Position const& e : heads) near = std::min(near, torus_dist(n.x, n.y, e.x, e.y, w, h));
        for (Direction d2 : Direction::get_direction_list()) {
            if (d2 == d.get_opposite() || !nt->get_edge(d2).is_passable() || nt->get_edge(d2).is_portal()) continue;
            Tile const* t2 = ct.get_tile(wrap_pos(n.add_dir(d2), w, h));
            ways += t2 && !t2->get_dragon();
        }
        return near;
    };
    int cw = 0;
    int const cn = rate(chosen, cw);
    if (cn < 0 || (cn > 2 && cw >= 1)) return chosen;
    Direction best = chosen;
    int bn = cn, bw = cw;
    for (Direction d : Direction::get_direction_list()) {
        int wy = 0;
        int const nr = rate(d, wy);
        if (nr < 0) continue;
        int const a = std::min(nr, 4) * 10 + std::min(wy, 3), b = std::min(bn, 4) * 10 + std::min(bw, 3);
        if ((wy >= 1 || bw == 0) && a > b) { best = d; bn = nr; bw = wy; }
    }
    return best;
}

void finish_turn(Controller& ct) {
    if (g_role_tag[0]) {
#ifdef MOVE_DEBUG
        char tag[200];
        std::snprintf(tag, sizeof tag, "%s s%d g%c %s", g_role_tag, g_site, g_gate, g_dbg);
        g_dbg[0] = 0;
#else
        char tag[80];
        std::snprintf(tag, sizeof tag, "%s s%d g%c", g_role_tag, g_site, g_gate);
#endif
        g_gate = '-';
        ct.set_indicator_string(tag);
    }
    Position head = ct.get_position();
    bool head_known = true;
    for (Direction d : g_turn_steps) {
        Position n;
        if (!graph_step(ct, head, d, n)) {
            Tile const* t = ct.get_tile(head);
            if ((t && t->get_edge(d).is_portal()) || g_macro.is_portal(head, d)) { head_known = false; break; }
            n = head.add_dir(d);
        }
        head = n;
    }
    for (int k = 0; k < 4; ++k) {
        uint64_t const m = g_default_dir[static_cast<std::size_t>(k)] ? g_default_dir[static_cast<std::size_t>(k)] : g_default_beam;
        if (m && !g_sonar_set[k]) { g_sonar_out[k] = m; g_sonar_set[k] = true; }
    }
    g_default_beam = 0;
    g_default_dir.fill(0);
    // Unseen map: one more turning beam passes on what the team has learned,
    // the symmetry on even rounds and a rich spot on odd ones.
    if (g_strat.learning() && g_strat.profile().learn_rich_min > 0) {
        int const k = (g_round + 1) % 4;
        if (!g_sonar_set[k]) {
            int const sm = g_strat.symmetry_mask();
            if (g_round % 2 == 0 && sm != 0 && sm != 7) {
                queue_sonar(Direction::get_direction_list()[k], encode_sonar_64(MSG_SYMMETRY, ct.get_id(), 0, 0, sm));
            } else if (g_strat.rich_count() > 0) {
                Position rp(-1, -1);
                int rc = 0;
                g_strat.rich_at((g_round / 2 + ct.get_id()) % g_strat.rich_count(), rp, rc);
                queue_sonar(Direction::get_direction_list()[k], encode_sonar_64(MSG_RICH, ct.get_id(), rp.x, rp.y, std::min(rc, 49)));
            }
        }
    }
    // One beam a turn (turning each round) carries a fountain we know, so
    // it spreads through the team (the endgame crown beacon keeps all four).
    bool const warn = !g_bad_portals.empty() && (g_round % 2 == 0 || g_fountains.empty());
    if (warn) {
        BadPortal const& b = g_bad_portals[static_cast<std::size_t>(g_round / 2) % g_bad_portals.size()];
        queue_sonar(Direction::get_direction_list()[(g_round + 2) % 4],
                    encode_sonar_64(MSG_PORTAL_BAD, std::min((b.until - g_round) / 8 + 1, 63), b.land.x, b.land.y,
                                    (b.portal_id & 255) | (b.kind << 8)));
    } else if (!g_fountains.empty() && g_round < g_strat.profile().champ_elect_round) {
        Fountain const& f = g_fountains[static_cast<std::size_t>(g_round / 4) % g_fountains.size()];
        queue_sonar(Direction::get_direction_list()[(g_round + 2) % 4],
                    encode_sonar_64(MSG_FOUNTAIN, ct.get_id(), f.pos.x, f.pos.y, f.gap));
    }
    // Enemy intel on another beam (and relayed): the longest enemy we know
    // of every other round, the rest in turn, so lengths and places spread
    // through the team. It carries the old long-enemy report too.
    int intel_pick = -1;
    if (g_strat.profile().enemy_intel) {
        std::array<int, 64> fresh{};
        int n = 0, longest = -1;
        for (int i = 0; i < 64; ++i) {
            EnemyIntel const& r = g_intel[static_cast<std::size_t>(i)];
            if (r.pos.x < 0 || g_round - r.round > 15) continue;
            fresh[static_cast<std::size_t>(n++)] = i;
            if (longest < 0 || r.len > g_intel[static_cast<std::size_t>(longest)].len) longest = i;
        }
        if (n > 0) intel_pick = g_round % 2 == 0 ? longest : fresh[static_cast<std::size_t>((g_round / 2 + ct.get_id()) % n)];
        for (int k = 0; k < n && g_round % 2 == 0 && g_strat.profile().queen_torpedo; ++k)
            if (g_intel[static_cast<std::size_t>(fresh[static_cast<std::size_t>(k)])].queen) intel_pick = fresh[static_cast<std::size_t>(k)];
    }
    if (intel_pick >= 0) {
        EnemyIntel const& r = g_intel[static_cast<std::size_t>(intel_pick)];
        queue_sonar(Direction::get_direction_list()[(g_round + 3) % 4],
                    encode_sonar_64(MSG_ENEMY_INTEL, intel_pick, r.pos.x, r.pos.y, std::min(r.len, 1023)) |
                        (static_cast<uint64_t>(std::min(g_round - r.round, 15)) << 10) | (static_cast<uint64_t>(r.exact) << 24) |
                        (static_cast<uint64_t>(r.queen) << 25));
    } else if (g_long_enemy.len > 0 && g_round - g_long_enemy.round <= 3) {
        queue_sonar(Direction::get_direction_list()[(g_round + 3) % 4],
                    encode_sonar_64(MSG_LONG_ENEMY, std::min(g_round - g_long_enemy.round, 63), g_long_enemy.pos.x,
                                    g_long_enemy.pos.y, std::min(g_long_enemy.len, 1023)));
    }
    if (head_known && g_strat.profile().portal_locks) {
        Tile const* t = ct.get_tile(head);
        for (Direction d : Direction::get_direction_list()) {
            bool const portal = t ? t->get_edge(d).is_portal() : (g_macro.is_portal(head, d) || g_strat.known_portal(head.x, head.y, d));
            if (!portal) continue;
            int const pid = t ? t->get_edge(d).get_portal_id() : PORTAL_ID_UNKNOWN;
            // The id field carries our length (how long the lock holds).
            queue_sonar(d, encode_sonar_64(MSG_PORTAL_LOCK, std::min(ct.get_length(), 63), head.x, head.y, pid));
        }
    }
    if (head_known && g_strat.profile().portal_probe) {
        Tile const* t = ct.get_tile(head);
        int pick = -1;
        auto const all = Direction::get_direction_list();
        for (int k = 0; k < 4; ++k) {
            Direction const d = all[k];
            bool const portal = t ? t->get_edge(d).is_portal() : (g_macro.is_portal(head, d) || g_strat.known_portal(head.x, head.y, d));
            if (!portal) continue;
            // The edge ahead first (the one we walked up to).
            if (pick < 0 || (!g_turn_steps.empty() && d == g_turn_steps.back())) pick = k;
        }
        if (pick >= 0) {
            for (int k = 0; k < 4; ++k)
                if (k != dir_slot(all[pick])) g_sonar_set[k] = false;
            if (!g_sonar_set[dir_slot(all[pick])]) queue_sonar(all[pick], encode_sonar_64(MSG_PEARL_CLAIM, ct.get_id(), head.x, head.y, 0));
            g_probe = {g_round, head, all[pick]};
        }
    }
    auto const dirs = Direction::get_direction_list();
    // Bits 21-22 of every message: which letter holds the map file's team 0
    // (split children cannot tell from their own id).
    int const side = g_strat.a_is_file0();
    uint64_t const side_bits = side < 0 ? 0 : ((1ull << 21) | (static_cast<uint64_t>(side) << 22));
    for (int k = 0; k < 4; ++k) {
        if (g_sonar_set[k]) ct.send_sonar(dirs[k], g_sonar_out[k] | side_bits);
    }
    g_sonar_set.fill(false);
    g_turn_steps.clear();
    unswbc::end_turn();
}

// Map knowledge for squeeze.hpp: one step on the move graph, portals included.
struct SqueezeWorld {
    Controller const& ct;
    squeeze::Step step(Position p, Direction d, Position& out) const {
        Tile const* t = ct.get_tile(p);
        if ((t && !t->get_edge(d).is_passable()) || g_macro.is_kelp(p, d)) return squeeze::Step::WALL;
        return graph_step(ct, p, d, out) ? squeeze::Step::LAND : squeeze::Step::UNKNOWN;
    }
};
// ---------------------------------------------------------------------------
// Macro scaling (macro_scaling.hpp)
// ---------------------------------------------------------------------------
// Laid over the general profile only: a map with a hand-tuned profile in
// map_profiles.hpp plays that profile untouched once identified. Inputs come
// from the map size and map_db.hpp (never one dragon's vision): the size
// estimate until the map is identified, then the identified map's exact
// kelp density and portals.
static MacroInputs g_macro_in;
static MacroConfig g_macro_config{};
static bool g_macro_ready = false;
static bool g_macro_exact = false;
static mapstrat::Profile g_macro_profile;
static bool g_commander_on = false;  // the Macro Commander steers this turn (see macro_commander.hpp)

void apply_macro(mapstrat::Profile& p, MacroConfig const& c) {
    p.king_space_margin = c.king_tail_buffer;
    p.split_len_small = std::max(p.split_len_small, c.min_split_length);
    p.split_len_mid = std::max(p.split_len_mid, c.min_split_length);
    p.split_len_large = std::max(p.split_len_large, c.min_split_length);
    p.chamber_airlock = c.chamber_airlock_size;
    p.voronoi_weight = c.voronoi_weight;
    p.head_contact_penalty /= std::max(0.05f, c.aggression);
    p.kamikaze = p.kamikaze && c.enable_kamikaze_torpedoes;
    if (!c.enable_portal_tactics) {
        p.portal_locks = false;
        p.guillotine_bonus = 0.0;
    }
}

void macro_turn(int map_w, int map_h) {
    bool const exact = g_strat.map_known();
    if (!g_macro_ready || exact != g_macro_exact) {
        g_macro_in = exact ? known_macro_inputs(*g_strat.known().info) : synced_macro_inputs(map_w, map_h);
        g_macro_config = compute_continuous_macro(map_w, map_h, g_macro_in.kelp_density, g_macro_in.portal_count);
        g_macro_ready = true;
        g_macro_exact = exact;
    }
    bool const tuned = &g_strat.base_profile() != &mapstrat::general_profile();
    g_commander_on = !tuned || kCommanderOnTunedMaps;
    if (tuned && !kCommanderOnTunedMaps) {
        g_strat.set_macro_profile(nullptr, false);  // a hand-tuned profile governs
        return;
    }
    g_macro_profile = g_strat.base_profile();
    if (!tuned) apply_macro(g_macro_profile, g_macro_config);
    // Commander phases drive King & Hive: crown from r_expand, coil from
    // r_endgame when leading by m_safe_stall.
    g_macro_profile.king_from_round = g_macro_genome.r_expand;
    g_macro_profile.ouroboros_from_round = g_macro_genome.r_endgame;
    g_macro_profile.ouroboros_margin = g_macro_genome.m_safe_stall;
    g_strat.set_macro_profile(&g_macro_profile, true);
}

// Graph steps from start to target (an occupied tile such as an enemy head),
// searching at most max_d steps; INF_DIST if not found. Dragon bodies block.
int graph_dist_to(Controller const& ct, Position start, Position target, int max_d, int w, int h) {
    (void)h;
    if (start == target) return 0;
    g_queue.clear();
    std::fill(g_bfs_visited, g_bfs_visited + MAX_TILES, 0);
    g_bfs_visited[to_idx(start.x, start.y, w)] = 1;
    g_queue.push(to_idx(start.x, start.y, w), 0);
    while (!g_queue.empty()) {
        int const curr = g_queue.pop_val();
        int const d = g_queue.pop_dist();
        if (d >= max_d) continue;
        Position const cpos(idx_x(curr, w), idx_y(curr, w));
        for (Direction dir : Direction::get_direction_list()) {
            Position nxt;
            if (!distance_step(ct, cpos, dir, nxt)) continue;
            if (nxt == target) return d + 1;
            int const nidx = to_idx(nxt.x, nxt.y, w);
            if (g_bfs_visited[nidx]) continue;
            Tile const* nt = ct.get_tile(nxt);
            if (nt && nt->get_dragon()) continue;
            g_bfs_visited[nidx] = 1;
            g_queue.push(nidx, d + 1);
        }
    }
    return INF_DIST;
}

// Graph-aware Voronoi territory: tiles within kVoronoiRadius steps of `from`
// that it reaches strictly before any enemy head (enemy distances from
// voronoi_enemy_field()). Kelp blocks; bodies are ignored (they move).
static int16_t g_vor_enemy[MAX_TILES];
static int16_t g_vor_me[MAX_TILES];
static uint32_t g_vor_mark_e[MAX_TILES], g_vor_mark_m[MAX_TILES];
static uint32_t g_vor_epoch_e = 0, g_vor_epoch_m = 0;
static int g_vor_q[MAX_TILES];

void voronoi_enemy_field(Controller const& ct, std::vector<Position> const& enemy_heads, int w) {
    uint32_t const ep = ++g_vor_epoch_e;
    int qh = 0, qt = 0;
    for (Position const& e : enemy_heads) {
        int const i = to_idx(e.x, e.y, w);
        if (g_vor_mark_e[i] == ep) continue;
        g_vor_mark_e[i] = ep;
        g_vor_enemy[i] = 0;
        g_vor_q[qt++] = i;
    }
    while (qh < qt) {
        int const c = g_vor_q[qh++];
        if (g_vor_enemy[c] >= 3 * kVoronoiRadius) continue;
        Position const cp(idx_x(c, w), idx_y(c, w));
        for (Direction dir : Direction::get_direction_list()) {
            Position n;
            if (!distance_step(ct, cp, dir, n)) continue;
            int const ni = to_idx(n.x, n.y, w);
            if (g_vor_mark_e[ni] == ep) continue;
            g_vor_mark_e[ni] = ep;
            g_vor_enemy[ni] = static_cast<int16_t>(g_vor_enemy[c] + 1);
            g_vor_q[qt++] = ni;
        }
    }
}

int voronoi_territory(Controller const& ct, Position from, int w) {
    uint32_t const ep = g_vor_epoch_e;
    uint32_t const mp = ++g_vor_epoch_m;
    int qh = 0, qt = 0, owned = 0;
    int const s = to_idx(from.x, from.y, w);
    g_vor_mark_m[s] = mp;
    g_vor_me[s] = 0;
    g_vor_q[qt++] = s;
    while (qh < qt) {
        int const c = g_vor_q[qh++];
        int const dm = g_vor_me[c];
        if (g_vor_mark_e[c] == ep && g_vor_enemy[c] <= dm) continue;  // theirs or contested: stop here
        ++owned;
        if (dm >= kVoronoiRadius) continue;
        Position const cp(idx_x(c, w), idx_y(c, w));
        for (Direction dir : Direction::get_direction_list()) {
            Position n;
            if (!distance_step(ct, cp, dir, n)) continue;
            int const ni = to_idx(n.x, n.y, w);
            if (g_vor_mark_m[ni] == mp) continue;
            g_vor_mark_m[ni] = mp;
            g_vor_me[ni] = static_cast<int16_t>(dm + 1);
            g_vor_q[qt++] = ni;
        }
    }
    return owned;
}

} // namespace

int main() {
    auto [ct, game] = unswbc::init();
    auto const [map_w, map_h] = game.get_map_size();
    g_macro.init(map_w, map_h);
    look::memory().init(map_w, map_h);

    Position const map_center(map_w / 2, map_h / 2);
    std::vector<Position> claimed_pearl_targets;

    while (unswbc::update(ct, game)) {
        auto const turn_start = look::Clock::now();
        cpu::begin_turn();
        room::g_room_stop = cpu::ROOM_STOP;
        // Milliseconds into this turn on our own clock (on the judge: millions
        // of CPU points; 100 is death).
        auto turn_ms = [&] { return std::chrono::duration<double, std::milli>(look::Clock::now() - turn_start).count(); };
        Position const head_pos = ct.get_position();
        Direction const current_facing = ct.get_dir();
        int const my_id = ct.get_id();
        int const my_len = ct.get_length();
        int const my_units = ct.get_unit_count();
        int const round = game.get_round_num();
        g_round = round;

        g_macro.decrement_timers();
        look::memory().update(ct, round);

        // Map detection: general profile until one known map matches.
        g_strat.begin_turn(ct, game);
        macro_turn(map_w, map_h);
        mapstrat::Profile const& P = g_strat.profile();
        if (g_strat.just_identified()) {
            // Full-map knowledge: kelp beyond the vision window. Spawners are
            // not preloaded: pearl timings vary between map variants.
            for (int y = 0; y < map_h; ++y) {
                for (int x = 0; x < map_w; ++x) {
                    for (Direction d : Direction::get_direction_list()) {
                        if (g_strat.known_kelp(x, y, d)) g_macro.mark_kelp(Position(x, y), d);
                    }
                }
            }
            // Ground the ladder games never saw spawn is barren; its fountains are spawners.
            for (int y = 0; y < map_h; ++y) {
                for (int x = 0; x < map_w; ++x) {
                    float const pr = g_strat.prior_rate(x, y);
                    if (pr < 0) continue;
                    int const ti = to_idx(x, y, map_w);
                    if (pr == 0) {
                        g_never_spawns[ti] = 1;
                        if (g_macro.last_seen_round[ti] < 0) g_macro.last_seen_round[ti] = static_cast<int16_t>(std::max(round - 1, 0));
                        g_strat.note_barren(x, y);
                    } else if (pr * 400.f >= P.prior_hot) {
                        g_macro.is_spawner[ti] = 1;
                    }
                }
            }
            pursuit::enclosure(g_strat.known().next, map_w * map_h, g_pockets);
            if (!g_rich_tried && P.rich_pull > 0) {
                g_rich_tried = true;
                if (!g_strat.rich_field(static_cast<float>(P.rich_frac), g_rich)) g_rich.clear();
            }
            pursuit::dead_end_depth(g_strat.known().next, map_w * map_h, g_dead_depth);
            g_poor_branch.clear();
            if (P.no_holes && P.dead_end_poor_rate > 0 && g_strat.prior_rate(0, 0) >= 0.f) {
                int const n = map_w * map_h;
                std::vector<float> sub(n, 0.f);
                std::vector<int> by_depth;
                for (int t = 0; t < n; ++t)
                    if (g_dead_depth[t] > 0) by_depth.push_back(t);
                std::sort(by_depth.begin(), by_depth.end(), [&](int a, int b) { return g_dead_depth[a] > g_dead_depth[b]; });
                g_poor_branch.assign(n, 0);
                for (int t : by_depth) {
                    sub[t] += std::max(0.f, g_strat.prior_rate(idx_x(t, map_w), idx_y(t, map_w)));
                    g_poor_branch[t] = sub[t] < P.dead_end_poor_rate;
                    // Hand the branch's total to the tile one step nearer the loop.
                    for (int d = 0; d < 4; ++d) {
                        int const u = g_strat.known().next[static_cast<std::size_t>(t) * 4 + d];
                        if (u >= 0 && u != t && g_dead_depth[u] == g_dead_depth[t] - 1 && g_dead_depth[u] > 0) { sub[u] += sub[t]; break; }
                    }
                }
            }
            g_exits.assign(static_cast<std::size_t>(map_w) * map_h, 0);
            for (std::size_t e = 0; e < g_strat.known().edge_type.size(); ++e)
                if (g_strat.known().edge_type[e] == 0) g_exits[e / 4]++;
            ct.set_indicator_string(g_strat.label());
        } else if (g_strat.learning() && P.learn_tables) {
            // Unseen map: the same tables from what has been seen so far
            // (unknown ground counts as open), rebuilt when the layout has
            // changed, every third round at most. They are what keeps the
            // queen out of corridors, pockets and dead ends and makes
            // teammates yield in corridors; built once from an empty map
            // they said nothing.
            static int s_tables_version = -1;
            if (g_strat.layout_version() != s_tables_version && round % 3 == 0) {
                s_tables_version = g_strat.layout_version();
                pursuit::enclosure(g_strat.known().next, map_w * map_h, g_pockets);
                pursuit::dead_end_depth(g_strat.known().next, map_w * map_h, g_dead_depth);
                g_exits.assign(static_cast<std::size_t>(map_w) * map_h, 0);
                for (std::size_t e = 0; e < g_strat.known().edge_type.size(); ++e)
                    if (g_strat.known().edge_type[e] == 0) g_exits[e / 4]++;
            }
        } else if (g_strat.just_lost()) {
            g_pockets.clear();
            g_dead_depth.clear();
            g_poor_branch.clear();
            g_exits.clear();
            // The map turned out not to be the one we loaded: forget its layout.
            std::fill(std::begin(g_macro.kelp_north), std::end(g_macro.kelp_north), 0);
            std::fill(std::begin(g_macro.kelp_west), std::end(g_macro.kelp_west), 0);
            ct.set_indicator_string(g_strat.label());
        }

        int const head_idx = to_idx(head_pos.x, head_pos.y, map_w);
        g_macro.visit_heatmap[head_idx]++;
        g_trail.push_back(head_pos);
        if (g_trail.size() > 24) g_trail.erase(g_trail.begin());
        if (g_body_trail.empty()) {
            std::fill(std::begin(g_body_seen_round), std::end(g_body_seen_round), int16_t(-100));
            std::fill(std::begin(g_drop_round), std::end(g_drop_round), int16_t(-100));
            g_birth_round = round;
            g_born_big = round > 0 && my_len >= 4;
            g_born_child = round > 0;
        }
        g_body_trail.push_back(head_pos);
        if (g_body_trail.size() > 64) g_body_trail.erase(g_body_trail.begin());

        // -------------------------------------------------------------------
        // 1. Process Incoming Sonar Messages & Radar Echoes
        // -------------------------------------------------------------------
        claimed_pearl_targets.clear();
        for (auto const& tile : ct.get_tiles()) {
            DragonPart const* part = tile.get_dragon();
            if (part && part->get_id() < g_strat.num_originals())
                g_strat.learn_from_original(part->get_id(), part->get_team() == unswbc::Team::A);
        }
        std::erase_if(g_portal_locks, [&](PortalLock const& l) { return l.until < round; });
        std::erase_if(g_bad_portals, [&](BadPortal const& b) { return b.until < round; });
        // We crossed a portal last turn: this is its landing.
        if (g_just_exited_portal_id != -1) g_scout = {g_just_exited_portal_id, head_pos, round};

        for (uint64_t msg : ct.get_sonar_messages()) {
            int s_type, s_id, s_len, s_tx, s_ty;
            if (decode_sonar_64(msg, s_type, s_id, s_len, s_tx, s_ty)) {
                if ((msg >> 21) & 1) g_strat.learn_side(((msg >> 22) & 1) != 0);
                if (s_type == MSG_ENEMY_ALERT) {
                    g_macro.enemy_ever_seen = true;
                    g_macro.last_enemy_sighting = Position(s_tx, s_ty);
                    g_macro.last_enemy_round = round;
                    g_macro.isolated_map_confirmed = false;
                } else if (s_type == MSG_PEARL_BROADCAST) {
                    Position p(s_tx, s_ty);
                    bool has = false;
                    for (const auto& kp : g_known_active_pearls) {
                        if (kp == p) { has = true; break; }
                    }
                    if (!has) g_known_active_pearls.push_back(p);
                } else if (s_type == MSG_KING_BEACON) {
                    g_king_pos = Position(s_tx, s_ty);
                } else if (s_type == MSG_CHAMPION) {
                    int const hops = static_cast<int>((msg >> 10) & 0xF);
                    if (s_id != (my_id & 0x3F) || (((msg >> 20) & 1) && my_id > 1)) {
                        // Take the longest champion; for the same one keep the most direct report.
                        bool const s_queen = P.queen_rules && ((msg >> 20) & 1);
                        if (P.split_champion && s_queen) {
                            // The queen's own record: the most direct report of her.
                            if (my_id > 1 && (s_id != g_queen_rep.id || hops <= g_queen_rep.hops || round > g_queen_rep.round))
                                g_queen_rep = {Position(s_tx, s_ty), s_id, s_len, hops, round, true, ((msg >> 24) & 1) != 0, ((msg >> 25) & 1) != 0};
                            if (s_tx < map_w && s_ty < map_h && round - 1 >= g_queen_last.round)
                                g_queen_last = {Position(s_tx, s_ty), round - 1};
                            continue;
                        }
                        bool const have_queen = P.queen_rules && g_champ.queen && round - g_champ.round <= P.champ_memory_rounds;
                        bool const same = (g_champ.fresh(round) || (s_queen && have_queen)) && s_id == g_champ.id;
                        bool const better = s_queen || (!have_queen && (!g_champ.fresh(round) || s_len > g_champ.len ||
                                            (s_len == g_champ.len && s_id < g_champ.id)));
                        if ((same && (hops <= g_champ.hops || round > g_champ.round)) || (!same && better)) {
                            g_champ.pos = Position(s_tx, s_ty);
                            g_champ.id = s_id;
                            g_champ.len = s_len;
                            g_champ.hops = hops;
                            g_champ.round = round;
                            g_champ.queen = s_queen;
                            g_champ.sos = s_queen && ((msg >> 24) & 1);
                        }
                        if (s_queen && s_tx < map_w && s_ty < map_h && round - 1 >= g_queen_last.round) {
                            g_queen_last = {Position(s_tx, s_ty), round - 1};
                        }
                    }
                } else if (s_type == MSG_PORTAL_LOCK) {
                    // Our own announcement come round again is not a lock.
                    if (!(Position(s_tx, s_ty) == head_pos)) g_portal_locks.push_back({s_len, Position(s_tx, s_ty), round + s_id + 1});
                } else if (s_type == MSG_BARREN) {
                    // A teammate saw no spawner in the 7x7 window around
                    // (tx, ty): count it as seen and empty, so we do not go
                    // and look (split children know nothing of the map).
                    for (int dy = -3; dy <= 3; ++dy) {
                        for (int dx = -3; dx <= 3; ++dx) {
                            int const bx = ((s_tx + dx) % map_w + map_w) % map_w, by = ((s_ty + dy) % map_h + map_h) % map_h;
                            int const bi = to_idx(bx, by, map_w);
                            if (g_macro.is_spawner[bi]) continue;
                            if (g_macro.last_seen_round[bi] < 0) g_macro.last_seen_round[bi] = static_cast<int16_t>(round - 1);
                            g_strat.note_barren(bx, by);
                        }
                    }
                } else if (s_type == MSG_PORTAL_BAD) {
                    if (s_tx < map_w && s_ty < map_h)
                        note_bad_portal(s_len & 255, Position(s_tx, s_ty), round - 1 + s_id * 8, s_len >> 8);
                } else if (s_type == MSG_LONG_ENEMY) {
                    if (s_tx < map_w && s_ty < map_h) note_long_enemy(Position(s_tx, s_ty), s_len, round - 1 - s_id);
                } else if (s_type == MSG_ENEMY_INTEL) {
                    if (s_tx < map_w && s_ty < map_h) {
                        int const seen = round - 1 - static_cast<int>((msg >> 10) & 0xF);
                        bool const s_eq = ((msg >> 25) & 1) != 0;
                        intel_note(s_id, Position(s_tx, s_ty), s_len, ((msg >> 24) & 1) != 0, seen, P.intel_memory, s_eq);
                        if (s_len >= P.assassin_min_enemy_len) note_long_enemy(Position(s_tx, s_ty), s_len, seen);
                        // Torpedo: their queen reported anywhere is the hunt target
                        // (counts as 60 long, as when one of us sees her).
                        if (s_eq && P.queen_torpedo) note_long_enemy(Position(s_tx, s_ty), 60, seen);
                    }
                } else if (s_type == MSG_RICH) {
                    if (s_tx < map_w && s_ty < map_h) g_strat.hear_rich(Position(s_tx, s_ty), s_len);
                } else if (s_type == MSG_SYMMETRY) {
                    g_strat.hear_symmetry(s_len & 7);
                } else if (s_type == MSG_FOUNTAIN) {
                    if (s_len >= 1 && s_len <= P.fountain_gap && s_tx < map_w && s_ty < map_h) note_fountain(Position(s_tx, s_ty), s_len);
                } else if (s_type == MSG_PEARL_CLAIM) {
                    if (s_len > my_len || (s_len == my_len && s_id < my_id)) {
                        claimed_pearl_targets.emplace_back(s_tx, s_ty);
                    }
                }
            } else {
                g_macro.enemy_ever_seen = true;
                g_macro.isolated_map_confirmed = false;
            }
        }

        auto const echoes = ct.get_sonar_echoes();
        g_probe_state = 0;
        if (g_probe.round == round - 1 && g_probe.at == head_pos)
            g_probe_state = echoes.ally + echoes.ally_head + echoes.enemy + echoes.enemy_head > 0 ? 2 : 1;
        if (echoes.enemy > 0 || echoes.enemy_head > 0) {
            g_macro.enemy_ever_seen = true;
            g_macro.isolated_map_confirmed = false;
        }

        // Isolated only if *we* went 220 rounds without a sign of the enemy:
        // a split child is a new process that has seen nothing yet. Keyed on
        // the round, every child born after r220 declared the map isolated on
        // its first turn, which turned off the King, the champion beacon and
        // the feed, and from r400 made it die beside the lowest-id "king".
        if (!g_macro.enemy_ever_seen && round >= 220 && round - g_birth_round >= 220) {
            g_macro.isolated_map_confirmed = true;
        }

        // -------------------------------------------------------------------
        // 2. Vision Scan & Real-Time Macro Map Profiling
        // -------------------------------------------------------------------
        std::vector<Position> visible_pearls;
        std::vector<Position> visible_drops;  // fresh death drops in sight
        std::vector<Position> upcoming_spawns;
        std::vector<Position> visible_portals;

        bool window_barren = true;  // no pearl and no spawner anywhere in sight
        for (Tile const& tile : ct.get_tiles()) {
            Position pos = tile.get_position();
            int p_idx = to_idx(pos.x, pos.y, map_w);
            if (!tile.has_pearl()) g_drop_round[p_idx] = -100;
            else if (!(g_macro.last_seen_round[p_idx] == round - 1 && g_pearl_seen[p_idx]) && g_body_seen_round[p_idx] == round - 1)
                g_drop_round[p_idx] = static_cast<int16_t>(round);
            if (tile.has_pearl() && g_drop_round[p_idx] >= round - P.drop_max_age) visible_drops.push_back(pos);
            if (tile.get_dragon()) g_body_seen_round[p_idx] = static_cast<int16_t>(round);
            // Eaten since last round and already counting down: the countdown
            // is the gap the tile drew.
            if (g_macro.last_seen_round[p_idx] == round - 1 && g_pearl_seen[p_idx] && !tile.has_pearl() &&
                tile.get_pearl_time() >= 0 && tile.get_pearl_time() + 1 <= P.fountain_gap)
                note_fountain(pos, tile.get_pearl_time() + 1);
            // A pearl where we saw none the round before: the tile spawned (a
            // death drop lies under a body we saw there, so it is not counted).
            if (tile.has_pearl() && !g_pearl_seen[p_idx] && g_macro.last_seen_round[p_idx] == round - 1 &&
                g_body_seen_round[p_idx] != round - 1 && g_spawn_events[p_idx] < 250)
                ++g_spawn_events[p_idx];
            g_pearl_seen[p_idx] = tile.has_pearl() ? 1 : 0;
            g_macro.last_seen_round[p_idx] = round;
            if (tile.has_pearl() || tile.get_pearl_time() >= 0 || g_macro.is_spawner[p_idx]) window_barren = false;

            int p_time = tile.get_pearl_time();
            g_macro.pearl_countdown[p_idx] = p_time;
            if (p_time >= 0) g_macro.is_spawner[p_idx] = 1;

            if (tile.has_pearl()) {
                bool claimed = false;
                for (Position const& cp : claimed_pearl_targets) {
                    if (cp == pos) { claimed = true; break; }
                }
                if (!claimed) visible_pearls.push_back(pos);

                bool has = false;
                for (const auto& kp : g_known_active_pearls) {
                    if (kp == pos) { has = true; break; }
                }
                if (!has) g_known_active_pearls.push_back(pos);
            } else {
                for (size_t k = 0; k < g_known_active_pearls.size(); ++k) {
                    if (g_known_active_pearls[k] == pos) {
                        g_known_active_pearls.erase(g_known_active_pearls.begin() + k);
                        break;
                    }
                }
                // A pearl that will lie there by the time we walk over is a
                // target like any other (nothing used the countdowns before).
                if (P.soon_pearls && p_time >= 1 && p_time <= P.soon_max && !tile.get_dragon() &&
                    p_time <= torus_dist(head_pos.x, head_pos.y, pos.x, pos.y, map_w, map_h) + P.soon_wait) {
                    upcoming_spawns.push_back(pos);
                }
            }

            for (Direction d : Direction::get_direction_list()) {
                Edge const& edge = tile.get_edge(d);
                g_macro.inspected_edges++;
                if (!edge.is_passable()) {
                    g_macro.mark_kelp(pos, d);
                    g_macro.kelp_edges_count++;
                }
                if (edge.is_portal()) {
                    g_macro.portal_edges_count++;
                    g_macro.mark_portal(pos, d);
                    if (!g_macro.bad_portals[edge.get_portal_id() & 0xFF]) {
                        visible_portals.push_back(pos);
                    }
                }
            }
        }

        g_macro.update_macro_density();

        // Integrate global pearls into search space
        for (const auto& kp : g_known_active_pearls) {
            bool in_vis = false;
            for (const auto& vp : visible_pearls) {
                if (vp == kp) { in_vis = true; break; }
            }
            bool is_claimed = false;
            for (const auto& cp : claimed_pearl_targets) {
                if (cp == kp) { is_claimed = true; break; }
            }
            if (!in_vis && !is_claimed) visible_pearls.push_back(kp);
        }
        for (Position const& sp : upcoming_spawns) {
            bool is_claimed = false;
            for (const auto& cp : claimed_pearl_targets) {
                if (cp == sp) { is_claimed = true; break; }
            }
            if (!is_claimed) visible_pearls.push_back(sp);
        }
        // Trench return: with nothing else to go for, walk back to a proven
        // trench we have not looked into for trench_return_after rounds (in
        // sight its real pearls and countdowns are the targets, not this).
        for (TrenchMemo& tm : g_trenches) {
            int dx = std::abs(tm.first.x - head_pos.x), dy = std::abs(tm.first.y - head_pos.y);
            dx = std::min(dx, map_w - dx);
            dy = std::min(dy, map_h - dy);
            if (std::max(dx, dy) <= 3) tm.round = round;
            else if (P.trench_return_after > 0 && (P.trench_return_always || visible_pearls.empty()) && round - tm.round >= P.trench_return_after)
                visible_pearls.push_back(tm.first);
        }

        std::vector<DragonScan> enemies;
        std::vector<DragonScan> allies;
        std::vector<Position> my_body_segments;
        Position my_tail_pos(-1, -1);
        int lowest_friendly_id = my_id;

        for (Tile const& tile : ct.get_tiles()) {
            DragonPart const* part = tile.get_dragon();
            if (!part) continue;

            DragonScan ds{part->get_position(), part->get_dir(), part->get_id(), 0, part->is_head()};
            if (part->get_team() != ct.get_team()) {
                enemies.push_back(ds);
                g_macro.enemy_ever_seen = true;
                g_macro.last_enemy_sighting = part->get_position();
                g_macro.last_enemy_round = round;
                g_macro.isolated_map_confirmed = false;
            } else {
                if (part->is_head() && part->get_id() < lowest_friendly_id) {
                    lowest_friendly_id = part->get_id();
                }
                if (part->get_id() == my_id) {
                    if (!part->is_head()) my_body_segments.push_back(part->get_position());
                } else {
                    allies.push_back(ds);
                    // A teammate's body running into a portal: it went through.
                    Position land;
                    if (P.portal_warnings && !part->is_head() && tile.get_edge(part->get_dir()).is_portal() &&
                        graph_step(ct, tile.get_position(), part->get_dir(), land) && g_strat.portal_pocket(land.x, land.y))
                        note_bad_portal(tile.get_edge(part->get_dir()).get_portal_id(), land,
                                        round + BAD_PORTAL_OCCUPIED_ROUNDS, BAD_OCCUPIED);
                }
            }
        }

        // The tail is the end of the body walked from the head (tile order is
        // row-major, not body order); unknown when the walk leaves our vision.
        std::vector<Position> my_body(std::max(my_len, 1));
        int const traced = chamber::trace_body(ct, ChamberWorld{ct}, my_body.data(), my_len);

        g_intel_len_age = P.intel_len_age;
        // Timed space: when each body tile in sight will be free (g_vacate).
        g_timed_space = P.timed_space == 1;
        if (P.timed_space > 0) {
            int const n_tiles = map_w * map_h;
            std::fill(g_vacate, g_vacate + n_tiles, int16_t{0});
            // Other dragons: walk each body from its tail (a segment no other
            // segment of its dragon points into) towards the head. A tail on
            // the rim of our window may go on out of sight: then unknown.
            std::vector<std::pair<int, DragonPart const*>> parts;  // (tile, part)
            for (Tile const& tile : ct.get_tiles()) {
                DragonPart const* part = tile.get_dragon();
                if (!part) continue;
                Position const pp = tile.get_position();
                int const pi = to_idx(pp.x, pp.y, map_w);
                g_vacate[pi] = kVacateNever;
                if (part->get_id() != my_id && !part->is_head()) parts.push_back({pi, part});
            }
            auto part_at = [&](Position q) -> DragonPart const* {
                Tile const* tq = ct.get_tile(q);
                return tq ? tq->get_dragon() : nullptr;
            };
            for (auto const& [pi, part] : parts) {
                Position const pp(idx_x(pi, map_w), idx_y(pi, map_w));
                // Is anything of the same dragon pointing into this segment?
                bool fed = false;
                for (Direction d : Direction::get_direction_list()) {
                    Position const q = pp.add_dir(d);
                    DragonPart const* o = part_at(q);
                    if (o && o->get_id() == part->get_id() && !o->is_head() && q.add_dir(o->get_dir()) == pp) fed = true;
                }
                if (fed) continue;
                int dx = std::abs(pp.x - head_pos.x), dy = std::abs(pp.y - head_pos.y);
                dx = std::min(dx, map_w - dx);
                dy = std::min(dy, map_h - dy);
                if (std::max(dx, dy) >= 3) continue;  // on the rim: the body may go on beyond sight
                // A true tail: walk to the head, j moves until each segment is gone.
                Position q = pp;
                for (int j = 0; j < 64; ++j) {
                    DragonPart const* o = part_at(q);
                    if (!o || o->get_id() != part->get_id() || o->is_head()) break;
                    g_vacate[to_idx(q.x, q.y, map_w)] = static_cast<int16_t>(j + 2);
                    Tile const* tq = ct.get_tile(q);
                    if (tq && tq->get_edge(o->get_dir()).is_portal()) break;
                    q = q.add_dir(o->get_dir());
                    q = Position(((q.x % map_w) + map_w) % map_w, ((q.y % map_h) + map_h) % map_h);
                }
            }
            // Our own body: segment i from the head is free after len - i of
            // our moves (stepping onto the tile our tail leaves this turn is death).
            for (int i = 1; i < traced; ++i)
                g_vacate[to_idx(my_body[i].x, my_body[i].y, map_w)] = static_cast<int16_t>(my_len - i + 1);
        }
        // len/origin/own_shift: the walker's length, the tile its head leaves, and how
        // many moves sooner our own segments are gone for it (a split child: the
        // parent is that much shorter).
        // split_at > 0: the walker is the head part of a split keeping that many
        // segments; the rest is the child's, walking off from our old tail (its
        // tail, the segment behind ours, goes first).
        // The walker grows on every pearl it steps on (P.walk_growth), lying
        // there or due by then (countdowns are in sight): its tail stays one
        // move longer for each, and the blanket one-move margin on our own
        // body goes. Before, a 2-3 long dragon was walked round a 2x2 nook
        // holding two pearls as if it stayed 2 long, and filled it. A dead end with the head beside its own segment j,
        // 3 <= j <= length - 2, is a way on: the shed there keeps j segments
        // and the child's first step frees that tile (P.shed_rescue).
        bool walk_cut = false;  // a walk below ran out of CPU and answered "unknown"
        auto walk_depth = [&](Position first, Direction first_dir, int cap, int len = -1, Position origin_pos = Position(-1, -1), int own_shift = 0, int split_at = 0) -> int {
            if (len < 0) len = my_len, origin_pos = head_pos;
            if (cpu::ms() > cpu::WALK_STOP) return walk_cut = true, cap;  // out of CPU for it: unknown (cpu_guard.hpp)
            Position path[16];
            int nodes = 0;
            int best_d = 0;
            bool const whole = len == my_len && origin_pos == head_pos;  // ourselves, unsplit
            auto wrap = [&](Position q) { return Position(((q.x % map_w) + map_w) % map_w, ((q.y % map_h) + map_h) % map_h); };
            auto rec = [&](auto&& self, Position at, Direction facing, int t, int grown) -> bool {  // true: got out or reached cap
                path[t] = at;
                if (t > best_d) best_d = t;
                if (t >= cap) return true;
                int dx = std::abs(at.x - head_pos.x), dy = std::abs(at.y - head_pos.y);
                dx = std::min(dx, map_w - dx);
                dy = std::min(dy, map_h - dy);
                if (std::max(dx, dy) > 3) return best_d = cap, true;  // out of sight: unknown water
                Tile const* tt = ct.get_tile(at);
                if (!tt) return best_d = cap, true;
                if (++nodes > 3000) return best_d = cap, true;
                if ((nodes & 63) == 0 && cpu::ms() > cpu::WALK_STOP) return walk_cut = true, best_d = cap, true;
                if (P.walk_growth && (tt->has_pearl() || (tt->get_pearl_time() >= 1 && tt->get_pearl_time() <= t))) {
                    bool eaten = false;
                    for (int j = 1; j < t && !eaten; ++j) eaten = path[j] == at;
                    if (!eaten) ++grown;
                }
                int const cur = len + grown;
                int const slack = P.walk_growth ? 0 : 1;  // the old margin for a pearl on the way
                int beside = 0;  // our own segment beside the head (index from the head), nearest first
                bool stepped = false;
                for (Direction d : Direction::get_direction_list()) {
                    if (d == facing.get_opposite()) continue;
                    if (g_macro.is_kelp(at, d) || !tt->get_edge(d).is_passable()) continue;
                    if (tt->get_edge(d).is_portal()) {
                        if (g_macro.bad_portals[tt->get_edge(d).get_portal_id() & 0xFF]) continue;
                        return best_d = cap, true;
                    }
                    Position const n = wrap(at.add_dir(d));
                    int const nt = t + 1;  // our move number on arrival
                    bool const origin = n == origin_pos;  // free once our whole body has passed
                    bool own = origin && nt <= cur + slack;
                    int seg = own ? t : 0;
                    for (int j = std::max(1, nt - cur - slack); j <= t && !own; ++j)
                        if (path[j] == n) own = true, seg = t - j;
                    if (own) {
                        if (seg >= 3 && seg <= cur - 2 && (beside == 0 || seg < beside)) beside = seg;
                        continue;
                    }
                    Tile const* ntile = ct.get_tile(n);
                    if (!origin && ntile && ntile->get_dragon()) {
                        int v = g_vacate[to_idx(n.x, n.y, map_w)];
                        if (v < kVacateNever && ntile->get_dragon()->get_id() == my_id) {
                            int const i = my_len + 1 - v;  // the segment's index in our body now
                            if (split_at > 0) {
                                v = i < split_at ? split_at - i + slack + grown : i - split_at + 1;
                            } else {
                                v -= own_shift;
                                if (whole) {
                                    v += grown + slack - 1;
                                    if (nt <= v && t + i >= 3 && t + i <= cur - 2 && (beside == 0 || t + i < beside)) beside = t + i;
                                }
                            }
                        }
                        if (v >= kVacateNever || nt <= v) continue;
                    }
                    stepped = true;
                    if (self(self, n, d, nt, grown)) return true;
                }
                if (beside > 0 && !stepped && P.walk_growth && P.shed_rescue && split_at == 0 && cur >= 5 && ct.can_split(2)) return best_d = cap, true;
                return false;
            };
            rec(rec, first, first_dir, 1, 0);
            return best_d;
        };
        // Dead ends not worth their price, for every move rule below. Not for
        // a dragon already inside one (it finishes or sheds its way out).
        g_poor_end.clear();
        if (P.no_holes && round < 498 && P.dead_end_max_pearls >= 0) {
            mark_poor_ends(ct, map_w, map_h, P.dead_end_max_pearls);
            if (poor_end(head_pos, map_w)) g_poor_end.clear();
        }
        // A hole is refused from a junction only: with the head in a one-wide
        // tube already, the tile ahead is the tube's tip, and eating it
        // before the shed is the harvest (refusing every tip went 1-11 on
        // Autarky and 2-10 on Stripes, whose pearls are in trenches).
        int head_ways = 0;
        if (Tile const* ht = ct.get_tile(head_pos))
            for (Direction hd : Direction::get_direction_list())
                head_ways += ht->get_edge(hd).is_portal() || (ht->get_edge(hd).is_passable() && !g_macro.is_kelp(head_pos, hd));
        // The queen, by sight (no map knowledge needed): every one-wide dead
        // end whose tip she can see, and from a junction any one-wide tube
        // that ends or runs on out of sight. On the edge maps 24 of 39 queens
        // that died with no enemy near died at the tip of such a tube, most
        // after sprinting or nest-stepping down it for the pearls in it.
        g_queen_end.clear();
        if (my_id <= 1 && round < 498) {
            mark_poor_ends(ct, map_w, map_h, 99, g_queen_end);
            if (g_queen_end[to_idx(head_pos.x, head_pos.y, map_w)]) g_queen_end.clear();
        }
        auto const queen_tube = [&](Position q, Direction d) {
            if (my_id > 1 || round >= 498) return false;
            if (!g_queen_end.empty() && g_queen_end[to_idx(q.x, q.y, map_w)]) return true;
            return one_tile_hole(ct, q, d);
        };
        // ...and a one-wide tube that runs on out of sight: it may end too.
        // A lesser evil than a certain dead end or a tile with no way on
        // (refused outright, it sent her onto a tile with an allied head on
        // its only other side).
        auto const queen_blind = [&](Position p, Direction d) {
            Position const q = wrap_pos(p, map_w, map_h);
            return my_id <= 1 && round < 498 && head_ways >= 3 && !queen_tube(q, d) && blind_tube(ct, q, d);
        };
        auto const no_go = [&](Position p, Direction d) {
            Position const q = wrap_pos(p, map_w, map_h);
            if (head_ways >= 3 && queen_tube(q, d)) return true;
            // A gap in the wall under min_gap tiles deep (a 1x1 or 1x2 nook):
            // nobody goes in unless it is the only way on. A dragon cannot
            // turn in it, and 2 tiles hold too few pearls to be 4 long at
            // the end and split a child back out.
            if (P.min_gap > 0 && round < 498 && head_ways >= 2) {
                PitScan const ps = scan_pit(ct, q, d, my_id);
                if (ps.is_pit && ps.tiles < P.min_gap) return true;
            }
            // The queen on an unseen map, from what is in sight: no
            // step into a dead end of any depth, nor into a pocket of up to
            // queen_pocket_max tiles whose only door is the tile she stands
            // on, while she has another way on. On unseen maps her dead-end
            // tables are empty and she walked into nooks after a pearl
            // (generated maps: alive at the end in 23 of 164 games).
            if (P.queen_sight_dead_end && g_strat.learning() && my_id <= 1 && P.queen_rules && round < 498 && head_ways >= 2) {
                PitScan const ps = scan_pit(ct, q, d, my_id);
                if (ps.is_pit) return true;
                int pocket_pearls = 0;
                if (chamber::analyze_chamber(ct, ChamberWorld{ct}, q, head_pos, pocket_pearls) <= P.queen_pocket_max) return true;
            }
            if (!P.no_holes || round >= 498) return false;
            if (poor_end(q, map_w) || (head_ways >= 3 && one_tile_hole(ct, q, d))) return true;
            // Deeper into a branch of the map that hardly spawns, unless pearls lie there now.
            if (g_poor_branch.empty() || g_dead_depth.empty()) return false;
            int const qi = to_idx(q.x, q.y, map_w);
            if (!g_poor_branch[qi] || g_dead_depth[qi] <= g_dead_depth[to_idx(head_pos.x, head_pos.y, map_w)]) return false;
            int lying = 0;
            for (Tile const& tile : ct.get_tiles()) {
                Position const tp = tile.get_position();
                int const ti = to_idx(tp.x, tp.y, map_w);
                lying += tile.has_pearl() && g_poor_branch[ti] && g_dead_depth[ti] >= g_dead_depth[qi];
            }
            return lying <= std::max(P.dead_end_max_pearls, 1);
        };
        // The queen never goes deeper into a dead-end branch of the known map:
        // she cannot turn in it, and shedding 2 a turn to stand still lasts
        // only until she is 3 long (weakhold: a crowned 13-long queen walked
        // into one at round 475 and was dead by 480, 7 of 8 local games).
        auto const queen_dead_end = [&](Position p) {
            if (my_id > 1 || round >= 498) return false;
            Position const q = wrap_pos(p, map_w, map_h);
            if (!g_queen_end.empty() && g_queen_end[to_idx(q.x, q.y, map_w)]) return true;
            if (g_dead_depth.empty()) return false;
            int const dn = g_dead_depth[to_idx(q.x, q.y, map_w)];
            return dn > 0 && dn > g_dead_depth[to_idx(head_pos.x, head_pos.y, map_w)];
        };
        // For room proofs the whole body must be placed: segments out of
        // sight (behind a portal: vision stops there) come from our own trail
        // when it agrees with what we traced (the body is the last my_len
        // head positions; a sprint skips some, and then it will not agree).
        std::vector<Position> room_body = my_body;
        int room_traced = traced;
        if (traced < my_len && static_cast<int>(g_body_trail.size()) >= my_len) {
            bool agrees = true;
            for (int k = 0; k < traced && agrees; ++k) agrees = g_body_trail[g_body_trail.size() - 1 - k] == my_body[k];
            if (agrees) {
                for (int k = traced; k < my_len; ++k) room_body[k] = g_body_trail[g_body_trail.size() - 1 - k];
                room_traced = my_len;
            }
        }
        if (traced == my_len && my_len > 1) my_tail_pos = my_body[traced - 1];
        Position const coil_target = my_body[traced - 1];  // tail, or the farthest segment we can follow

        // -------------------------------------------------------------------
        // Sealed cell: kelp on every side and no portal (the Schooltime queens
        // start 4 long in a 2x2 box). Nothing gets in, so the queen only has
        // to keep moving: onto the free tile, and with none left it splits off
        // its rear. The child dies on the kelp at once (a step onto the
        // queen's head would kill both) and leaves a pearl. Ours stepped onto
        // its own tail on round 0: 4 Schooltime losses in 4 on the ladder.
        // -------------------------------------------------------------------
        {
            ChamberWorld const cw{ct};
            std::vector<Position> cell{head_pos};
            bool sealed = true;
            for (size_t i = 0; i < cell.size() && sealed; ++i) {
                if (!ct.get_tile(cell[i])) { sealed = false; break; }
                for (Direction d : Direction::get_direction_list()) {
                    if (cw.wall(cell[i], d)) continue;
                    if (cw.portal(cell[i], d)) { sealed = false; break; }
                    Position const n = cell[i].add_dir(d);
                    if (std::find(cell.begin(), cell.end(), n) == cell.end()) cell.push_back(n);
                    if (cell.size() > 9) { sealed = false; break; }
                }
            }
            if (sealed) {
                auto part_at = [&](Position p) -> DragonPart const* {
                    Tile const* t = ct.get_tile(p);
                    return t ? t->get_dragon() : nullptr;
                };
                Tile const* ht = ct.get_tile(head_pos);
                if (my_id > 1) {
                    bool queen_inside = false;
                    for (Position const& c : cell)
                        if (DragonPart const* p = part_at(c))
                            if (p->get_team() == ct.get_team() && p->get_id() <= 1) queen_inside = true;
                    if (queen_inside && ht) {
                        for (Direction d : Direction::get_direction_list())
                            if (!ht->get_edge(d).is_passable()) {
                                g_site = 5110;
                                turn_move(ct, d);
                                break;
                            }
                        finish_turn(ct);
                        continue;
                    }
                } else {
                    // Eat while a free tile is left afterwards; else the bare one.
                    bool found = false;
                    int best_rank = -1;
                    Direction pick = current_facing;
                    for (Direction d : Direction::get_direction_list()) {
                        if (cw.wall(head_pos, d)) continue;
                        Position const n = head_pos.add_dir(d);
                        if (part_at(n)) continue;
                        Tile const* nt = ct.get_tile(n);
                        bool const pearl = nt && nt->has_pearl();
                        int const rank = (pearl == (my_len + 2 <= static_cast<int>(cell.size()))) ? 1 : 0;
                        if (rank > best_rank) { best_rank = rank; pick = d; found = true; }
                    }
                    if (found) {
                        g_site = 5111;
                        turn_move(ct, pick);
                        finish_turn(ct);
                        continue;
                    }
                    if (ct.can_split(2)) {
                        g_site = 5112;
                        turn_split(ct, 2);
                        finish_turn(ct);
                        continue;
                    }
                }
            }
        }

        std::vector<std::pair<int, int>> seen_len;  // (enemy id, parts in sight): what we know for certain
        {
            std::vector<std::pair<int, int>> parts;  // (enemy id, visible parts)
            for (auto const& e : enemies) {
                auto it = std::find_if(parts.begin(), parts.end(), [&](auto const& p) { return p.first == e.id; });
                if (it == parts.end()) parts.push_back({e.id, 1});
                else it->second++;
            }
            for (auto const& p : parts) g_enemy_max_len = std::max(g_enemy_max_len, p.second);
            seen_len = parts;
            // Each enemy's length as far as we can see it (a lower bound);
            // it was never filled in, so every test of it read 0.
            for (auto& e : enemies)
                for (auto const& p : parts)
                    if (p.first == e.id) e.length = p.second;
        }
        for (auto const& e : enemies)
            if (e.is_head && e.length >= P.assassin_min_enemy_len) note_long_enemy(e.pos, e.length, round);
        // Enemy heads remembered, enemy_memory rounds each.
        std::erase_if(g_enemy_heads, [&](EnemyHead const& m) {
            return round - m.round > P.enemy_memory;
        });
        for (auto const& e : enemies) {
            if (!e.is_head) continue;
            auto it = std::find_if(g_enemy_heads.begin(), g_enemy_heads.end(), [&](EnemyHead const& m) { return m.id == e.id; });
            bool whole = true;
            for (auto const& o : enemies) {
                if (o.id != e.id) continue;
                int dx = std::abs(o.pos.x - head_pos.x), dy = std::abs(o.pos.y - head_pos.y);
                dx = std::min(dx, map_w - dx);
                dy = std::min(dy, map_h - dy);
                if (std::max(dx, dy) >= 3) whole = false;
            }
            if (it == g_enemy_heads.end()) g_enemy_heads.push_back({e.id, e.pos, e.length, round, whole});
            else *it = {e.id, e.pos, whole ? e.length : std::max(e.length, round - it->round <= 3 ? it->len : 0), round, whole};
            if (P.enemy_intel) intel_note(e.id, e.pos, e.length, whole, round, P.intel_memory, P.queen_rules && e.id <= 1);
        }
        // What the team knows of each enemy's length (only ever more than
        // the parts we see ourselves): every rule below reads e.length.
        if (P.enemy_intel) {
            for (auto& e : enemies) {
                // An enemy wholly inside our window is as long as it looks: the
                // shared record may be older (it has split or sprinted since) or
                // another dragon's (the slot is its id mod 64). 2-long enemies
                // were struck as long ones (33 long-on-short strikes in 88 games).
                if (P.intel_trust_sight) {
                    bool whole = true;
                    for (auto const& o : enemies) {
                        if (o.id != e.id) continue;
                        int dx = std::abs(o.pos.x - head_pos.x), dy = std::abs(o.pos.y - head_pos.y);
                        dx = std::min(dx, map_w - dx);
                        dy = std::min(dy, map_h - dy);
                        if (std::max(dx, dy) >= 3) whole = false;
                    }
                    if (whole) continue;
                }
                EnemyIntel const& r = g_intel[static_cast<std::size_t>(e.id & 63)];
                // ...and a record is this dragon's only if it could have come from
                // there since (one slot serves every id with the same last 6 bits).
                bool const same = !P.intel_trust_sight || r.pos.x < 0 ||
                    torus_dist(r.pos.x, r.pos.y, e.pos.x, e.pos.y, map_w, map_h) <= 2 * (round - r.round) + (e.is_head ? 2 : 5);
                if (r.round >= round - (P.intel_trust_sight ? std::min(P.intel_memory, 8) : P.intel_memory) && same)
                    e.length = std::max(e.length, r.len);
            }
            for (EnemyHead& m : g_enemy_heads) {
                EnemyIntel const& r = g_intel[static_cast<std::size_t>(m.id & 63)];
                if (r.round >= round - P.intel_memory && r.len > m.len) m.len = r.len, m.whole = m.whole || r.exact;
            }
        }
        // Reach rule: a visible enemy head can stand on q on its next turn
        // (its free steps, then a paid burst down to length 2). In 123 ladder
        // games 196 of our 8+ dragons died to a head stepping onto theirs,
        // 178 with the killer in view one or two tiles off when we moved
        // (a 2-long beside us, a 3-long two away), 47 right after a sprint
        // of ours ended there. Walls are ignored (it errs on the safe side).
        // Our queen allows hunters more reach (queen_reach_bonus, queen_max_burst).
        int const queen_bonus = (P.queen_rules && my_id <= 1) ? P.queen_reach_bonus : 0;
        auto enemy_reaches = [&](Position q, int extra = 0) {
            for (auto const& e : enemies) {
                if (!e.is_head) continue;
                int len = e.length;
                for (EnemyHead const& m : g_enemy_heads)
                    if (m.id == e.id) len = std::max(len, m.whole ? m.len : std::max(m.len, 4));
                // One more than the count: a pearl on its way lengthens it,
                // and a part of it may be out of sight.
                int const reach = std::min((len + 3) / 4 + std::max(0, len - 2) + extra + queen_bonus,
                                           queen_bonus > 0 ? P.reach_cap + P.queen_max_burst - 3 : P.reach_cap);
                if (torus_dist(q.x, q.y, e.pos.x, e.pos.y, map_w, map_h) <= reach) return true;
            }
            return false;
        };
        // The crowned queen (2b) keeps out of reach at any length.
        int const crown_round = P.queen_crown_round < 0 ? P.champ_elect_round : P.queen_crown_round;
        // Outnumbered (P.reach_outnumbered_len, 0: off): a shorter dragon keeps
        // out of reach too while the enemy heads within 4 of it outnumber our
        // heads within 3, itself included. SSS started 7.4 head-to-heads a
        // game before r150 to our 3.6, with 1.8 of their heads within 3 of
        // the crash to our 0.5, and ate 17 of the drops to our 6.
        bool outnumbered = false;
        if (P.reach_outnumbered_len > 0 && my_len >= P.reach_outnumbered_len && my_len < P.reach_min_len && my_id > 1) {
            int theirs = 0, ours = 1;
            for (auto const& e : enemies)
                if (e.is_head && torus_dist(head_pos.x, head_pos.y, e.pos.x, e.pos.y, map_w, map_h) <= 4) ++theirs;
            for (auto const& a : allies)
                if (a.is_head && torus_dist(head_pos.x, head_pos.y, a.pos.x, a.pos.y, map_w, map_h) <= 3) ++ours;
            outnumbered = theirs > ours;
        }
        bool const reach_rule = P.reach_min_len > 0 &&
            (my_len >= P.reach_min_len || outnumbered ||
             (P.queen_rules && my_id <= 1 && crown_round > 0 && round >= crown_round && my_len >= P.queen_crown_min_len));
        // The reported long enemy is gone from where it was: stop walking there.
        if (P.hunt_paths && g_long_enemy.round < round && ct.get_tile(g_long_enemy.pos) &&
            torus_dist(head_pos.x, head_pos.y, g_long_enemy.pos.x, g_long_enemy.pos.y, map_w, map_h) <= 2) {
            bool there = false;
            for (auto const& e : enemies)
                if (e.is_head && torus_dist(e.pos.x, e.pos.y, g_long_enemy.pos.x, g_long_enemy.pos.y, map_w, map_h) <= 3) there = true;
            if (!there) g_long_enemy = LongEnemy{};
        }

        // Just through a portal: is the far side worth coming to? Barren is
        // judged on the first look (the window is centred on the landing);
        // hostile for two turns (a long head, or two, by the landing).
        if (g_scout.portal_id >= 0 && P.portal_warnings) {
            int const age = round - g_scout.round;
            int heads = 0, long_heads = 0;
            for (auto const& e : enemies) {
                if (!e.is_head || torus_dist(e.pos.x, e.pos.y, g_scout.land.x, g_scout.land.y, map_w, map_h) > 3) continue;
                ++heads;
                if (e.length >= 4) ++long_heads;
            }
            if (age == 0 && window_barren) {
                note_bad_portal(g_scout.portal_id, g_scout.land, round + BAD_PORTAL_BARREN_ROUNDS, BAD_BARREN);
                g_scout.portal_id = -1;
            } else if (long_heads > 0 || heads >= 2) {
                note_bad_portal(g_scout.portal_id, g_scout.land, round + BAD_PORTAL_HOSTILE_ROUNDS, BAD_HOSTILE);
                g_scout.portal_id = -1;
            } else if (age >= 2) {
                g_scout.portal_id = -1;
            }
        }

        // -------------------------------------------------------------------
        // 2b. Endgame Champion Election & Feeding
        // -------------------------------------------------------------------
        // Each dragon believes it is the champion until it hears of a longer
        // one. From P.feed_round the others walk to the champion and die beside
        // its head so it eats their ceil(L/2) pearls.
        // King & Hive: from P.king_from_round the crown goes to the longest
        // dragon the beacon knows of, unless a visibly longer ally is in view.
        // Workers see the King's head and keep clear of it (6).
        Position king_near(-1, -1);
        Direction king_near_dir = Direction::NORTH;
        int king_near_len = 0, king_near_id = -1;
        for (auto const& a : allies) {
            if (!a.is_head) continue;
            int parts = 0;
            for (auto const& b : allies) parts += (b.id == a.id);
            if (parts > king_near_len || (parts == king_near_len && a.id < king_near_id)) {
                king_near_len = parts;
                king_near_id = a.id;
                king_near = a.pos;
                king_near_dir = a.dir;
            }
        }
        bool const champ_known = g_champ.fresh(round);
        // For the endgame a champion heard of in the last 60 rounds still
        // counts: it only grows. Trusting reports for 3 rounds (relayed at
        // most 4 hops) left most dragons believing they were the champion
        // themselves, and almost none fed (0-1 feed deaths a game).
        bool const champ_heard = g_champ.id >= 0 && round - g_champ.round <= P.champ_memory_rounds;
        // Slay Queen update: dragon 0 (team A) / 1 (team B) is the queen; at
        // round 500 the longer living queen wins. Ours is the champion from
        // queen_grow_round (it stops splitting, the rest yield and feed it),
        // never trades and never sheds its head; while it is heard of no
        // other dragon crowns itself.
        // (The server deals dragon 0 to either team, so the id alone says
        // who is a queen: ours if it is us, theirs if it is an enemy.)
        // Crowned (queen_crown_round): from there the queen leaves the nest
        // and is the champion like any long dragon of ours (it eats with its
        // free steps, runs from heads, the feeders come to it). The longer
        // living queen wins before anything else is counted: in 8 of 17
        // ladder losses we had the longer dragon or the bigger team and a
        // capped 2-10 long queen (or none) against a queen of 18-58 that
        // was their champion.
        // Unseen map, tiny team (P.learn_queen_works): the queen is half the
        // team and works like the rest. She knows the team's size on round
        // 0; the others still treat her as the queen.
        // ...until the team has grown to learn_queen_until dragons (0: all
        // game): by then she is no longer half of it and goes back to being
        // the queen (working all game she survived 27 of 68 games, 36 as queen).
        static bool s_queen_works = false;
        if (my_id <= 1 && round <= 1 && g_strat.learning() && P.learn_queen_works > 0 && ct.get_unit_count() <= P.learn_queen_works) s_queen_works = true;
        if (s_queen_works && P.learn_queen_until > 0 && ct.get_unit_count() >= P.learn_queen_until) s_queen_works = false;
        // Nearly alone (P.queen_alone_units): with this many dragons or fewer
        // left the queen is the team, on any map at any time. Hiding then is
        // conceding: v Sponge on Prisoners Dilemma she was our last dragon from
        // round 20 and lapped a corner 3 long until round 150, pearls three
        // steps away, while they went from 4 dragons to 28. She eats, splits
        // and trades like a worker until the team is queen_alone_until strong.
        static bool s_queen_alone = false;
        if (my_id <= 1 && P.queen_alone_units > 0 && round >= 2) {
            if (ct.get_unit_count() <= P.queen_alone_units) s_queen_alone = true;
            else if (ct.get_unit_count() >= P.queen_alone_until) s_queen_alone = false;
        }
        bool const queen_dragon = P.queen_rules && my_id <= 1 && !s_queen_works && !s_queen_alone;
        // The queen's own body, whatever the map's queen rules (off on Queen
        // of Spades, Trophy and Stripes, where she plays as a worker): no
        // harpoon, pit or tunnel that leaves the head behind. On Stripes she
        // harpooned herself dead by round 30-74 in 5 of 15 server games.
        bool const queen_body = my_id <= 1;
        // A long dragon late in the game harvests no dead end (P.long_keep_round /
        // long_keep_len): the tunnel plans hold the head at the tip by splitting
        // 2 off the tail every turn. Portals v calc: our 49-long champion went
        // into one at round 486 and was 23 long at round 499, and lost on length.
        bool const late_long = P.long_keep_round > 0 && round >= P.long_keep_round && my_len >= P.long_keep_len;
        // Aggression gauge (P.gauge_radius, 0: off). The queen notes every
        // round an enemy head is within gauge_radius of her, seen or
        // reported; for gauge_memory rounds after it her beacon carries
        // "hostile" (bit 25) to the whole team. From gauge_from on:
        //   hostile: nobody walks off to die for a champion (the drones stay
        //            drones) and the queen keeps what she eats, in her nest,
        //            without dividing;
        //   quiet:   the usual crown and feeding, one dragon as long as it gets.
        // The opponent's own behaviour sets it, map by map and game by game.
        static int s_hostile_round = -100000;
        if (queen_dragon && P.gauge_radius > 0) {
            for (auto const& e : enemies)
                if (e.is_head && torus_dist(e.pos.x, e.pos.y, head_pos.x, head_pos.y, map_w, map_h) <= P.gauge_radius) s_hostile_round = round;
            for (EnemyIntel const& r : g_intel)
                if (r.pos.x >= 0 && round - r.round <= 2 &&
                    torus_dist(r.pos.x, r.pos.y, head_pos.x, head_pos.y, map_w, map_h) <= P.gauge_radius) s_hostile_round = round;
        }
        bool const queen_hostile = queen_dragon && P.gauge_radius > 0 && round - s_hostile_round <= P.gauge_memory;
        int const queen_crown_from = crown_round;
        // (A queen shorter than queen_crown_min_len stays in the nest and is
        // fed there: a 2-long one that took the crown on weakhold was walked
        // into a dead end by the fallback step within 14 rounds.)
        bool const queen_quiet_grow = queen_hostile && round >= P.gauge_from;  // hostile: she grows in the nest, uncrowned
        bool const queen_crowned = queen_dragon && queen_crown_from > 0 && round >= queen_crown_from &&
                                   my_len >= P.queen_crown_min_len && !queen_quiet_grow;
        bool const am_queen = queen_dragon && !queen_crowned;
        bool const queen_heard = P.queen_rules && (P.split_champion ? (g_queen_rep.id >= 0 && round - g_queen_rep.round <= P.champ_memory_rounds)
                                                                    : (champ_heard && g_champ.queen));
        // The record of our queen (split_champion: her own; else the shared one).
        ChampionInfo const& qrep = P.split_champion ? g_queen_rep : g_champ;
        bool const may_trade_q = g_strat.may_trade(ct) && !queen_dragon;
        // Grow phase (P.grow_round, 0: off): from there to feed_round a long
        // dragon is the champion already and stops splitting, and one dragon
        // in grow_feed_one_in feeds it while the rest farm on. The whole
        // team feeding from an early round (elect 280 / feed 300) took the
        // champion from 9 to 35 in 20 rounds and left nobody to farm: 69-99.
        bool const grow_phase = P.grow_round > 0 && round >= P.grow_round && round < P.feed_round;
        int const elect_round = P.grow_round > 0 ? std::min(P.grow_round, P.champ_elect_round) : P.champ_elect_round;
        bool const am_champion = queen_dragon ||
            (round >= elect_round && (P.split_champion || !queen_heard) && (!grow_phase || my_len >= P.grow_min_len) &&
             // With the queen heard a standby champion must be worth keeping:
             // on Trauma most of the team crowned itself (3-6 long, deaf to
             // one another behind kelp) and nobody fed her.
             (!queen_heard || my_len >= P.standby_min_len) &&
             (!champ_heard || my_len > g_champ.len || (my_len == g_champ.len && (my_id & 0x3F) <= g_champ.id)));
        // Dying for the champion needs a fresh report: its beacon stops when
        // it dies, and feeders kept dying by whoever stood near its last spot.
        // The queen is fed from queen_feed_from (in her nest, before any
        // crown): the top teams' queens grow from r350 (27 by r400, 50-70 at
        // the end) while ours, fed from the crown at 430, reached 14-23.
        int const queen_feed_start = P.queen_feed_from > 0 ? P.queen_feed_from : queen_crown_from;
        // Our queen in sight: remember where.
        for (auto const& a : allies)
            if (a.is_head && a.id <= 1) g_queen_last = {a.pos, round};
        // Seeking the queen: from queen_feed_from a dragon that has not heard
        // her beacon walks to where she was last seen or heard of, then to her
        // spawn (the nest keeps near it), and feeds her once she is in sight.
        // On Maze no dragon of ours heard her before r420: the beacon stops at
        // kelp, and the team's champion record held a King instead.
        Position queen_seek_goal(-1, -1);
        // (From queen_feed_from every deaf dragon walked off to die: 44-58 v
        // v135, team total 50 v 288 on Australia; from the map's feed_round
        // 46-56, Portals (260) 0-6.)
        if (P.queen_rules && P.queen_seek_from > 0 && round >= P.queen_seek_from && round <= LAST_FEED_ROUND &&
            !queen_dragon && !queen_heard && !am_champion && !g_macro.isolated_map_confirmed) {
            bool queen_seen = false;
            for (auto const& a : allies) queen_seen |= a.is_head && a.id <= 1;
            if (!queen_seen && g_queen_last.round >= 0 &&
                torus_dist(head_pos.x, head_pos.y, g_queen_last.pos.x, g_queen_last.pos.y, map_w, map_h) <= 2)
                g_queen_last.round = -1000;  // not there any more
            int qx = -1, qy = -1;
            if (g_queen_last.round >= 0) queen_seek_goal = g_queen_last.pos;
            else if (g_strat.queen_home(qx, qy)) queen_seek_goal = Position(qx, qy);
            if (queen_seek_goal.x != -1 &&
                torus_dist(head_pos.x, head_pos.y, queen_seek_goal.x, queen_seek_goal.y, map_w, map_h) > 499 - round - 4)
                queen_seek_goal = Position(-1, -1);
        }
        bool const queen_seek = queen_seek_goal.x != -1;
        // Whom we feed: the queen while she is alive (split_champion: heard of
        // within queen_alive_age), else the standby champion. Only when the
        // queen is gone does the champion take her place.
        bool const feed_queen = queen_heard && (!P.split_champion || round - g_queen_rep.round <= P.queen_alive_age);
        bool const grow_feeder = grow_phase && !queen_dragon && P.grow_feed_one_in > 0 && (my_id % P.grow_feed_one_in) == 0 &&
                                 g_champ.id >= 0 && !g_champ.queen && g_champ.len >= P.grow_min_len;
        ChampionInfo const& ftarget = grow_feeder ? g_champ : feed_queen ? qrep : g_champ;
        Position const feed_goal = queen_seek ? queen_seek_goal : ftarget.pos;
        // Quiet feeding (P.feed_quiet_radius, 0: off): nobody walks off to die
        // for the champion while an enemy head has been seen, by us or by
        // the team's reports, within that many steps of us or of the
        // champion in the last feed_quiet_age rounds. Against a passive
        // opponent the whole team still feeds; against one that hunts, the
        // drones near it stay drones. In 377 server games that reached the
        // end our units fell from 28-42 at r440 to 14-18 at r470 whoever we
        // played, and where they started 9+ head-to-heads a game after r400
        // the feeders and the queen were what they hit.
        bool hostile_near = false;
        if (P.feed_quiet_radius > 0 && round >= P.feed_round - 5) {
            auto near_us = [&](Position q) {
                return torus_dist(q.x, q.y, head_pos.x, head_pos.y, map_w, map_h) <= P.feed_quiet_radius ||
                       (ftarget.pos.x >= 0 && torus_dist(q.x, q.y, ftarget.pos.x, ftarget.pos.y, map_w, map_h) <= P.feed_quiet_radius);
            };
            for (auto const& e : enemies) hostile_near |= e.is_head && near_us(e.pos);
            for (EnemyIntel const& r : g_intel)
                hostile_near |= r.pos.x >= 0 && round - r.round <= P.feed_quiet_age && near_us(r.pos);
        }
        bool const gauge_hostile = P.gauge_radius > 0 && round >= P.gauge_from &&
            (queen_dragon ? queen_hostile : (queen_heard && qrep.hostile));
        bool const feeding = !hostile_near && !gauge_hostile && (queen_seek || ((grow_feeder || round >= (feed_queen && P.queen_feed_from > 0 ? std::min(P.feed_round, P.queen_feed_from) : P.feed_round)) &&
            round <= LAST_FEED_ROUND && !am_champion && !g_macro.isolated_map_confirmed &&
            round - ftarget.round <= P.feed_report_age &&
            ((feed_queen && !grow_feeder && queen_feed_start > 0 && round >= queen_feed_start) ||
             ((!feed_queen || grow_feeder) && (grow_feeder || round >= P.feed_round) && g_champ.len >= my_len + 2 && g_champ.len >= 6)) &&
            torus_dist(head_pos.x, head_pos.y, ftarget.pos.x, ftarget.pos.y, map_w, map_h) + ftarget.hops <= 499 - round - 4));
        // Not before the profile is settled: the general one would stand in for a map that turns the King off.
        bool const king_active = P.king && round >= P.king_from_round && g_strat.settled() && !g_macro.isolated_map_confirmed &&
                                 (P.king_units_short < 0 || round >= 380 || ct.get_unit_count() >= P.max_units - P.king_units_short);
        bool const longer_ally_seen = king_near_len > my_len || (king_near_len == my_len && king_near_id < my_id);
        bool const am_king = king_active && my_len >= P.king_min_len && !longer_ally_seen &&
            (!champ_known || my_len > g_champ.len || (my_len == g_champ.len && (my_id & 0x3F) <= g_champ.id));
        // From the champion election workers also yield to the longest ally
        // in sight where the King is off (Schooltime, Big Empty): our long
        // dragons were boxed in by our own swarm.
        bool const yield_active = king_active || (P.yield_to_champion && round >= elect_round && !g_macro.isolated_map_confirmed);
        // split_champion relays: the queen's report on N/S, the champion's on
        // E/W (each standing in for the other when it has nothing).
        auto split_relays = [&](std::array<uint64_t, 4>& out) {
            uint64_t rq = 0, rc = 0;
            if (queen_heard && qrep.fresh(round) && qrep.hops < P.queen_max_hops)
                rq = encode_sonar_64(MSG_CHAMPION, qrep.id, qrep.pos.x, qrep.pos.y, qrep.len) | (static_cast<uint64_t>(qrep.hops + 1) << 10) |
                     (1ull << 20) | (static_cast<uint64_t>(qrep.sos) << 24) | (static_cast<uint64_t>(qrep.hostile) << 25);
            if (g_champ.id >= 0 && g_champ.fresh(round) && !g_champ.queen && g_champ.hops < CHAMP_MAX_HOPS)
                rc = encode_sonar_64(MSG_CHAMPION, g_champ.id, g_champ.pos.x, g_champ.pos.y, g_champ.len) | (static_cast<uint64_t>(g_champ.hops + 1) << 10);
            uint64_t const ns = rq ? rq : rc, ew = rc ? rc : rq;
            out = {ns, ew, ns, ew};  // N, E, S, W
        };
        // The crown beacon for every turn, however it ends (see g_default_beam).
        g_default_beam = 0;
        g_default_dir.fill(0);
        if (P.beacon_every_turn > 0 && (P.beacon_every_turn == 2 || queen_dragon) && !g_macro.isolated_map_confirmed) {
            bool const qft = P.queen_rules && P.queen_seek_from > 0 && P.queen_feed_from > 0 && round >= P.queen_feed_from;
            bool const cb = round >= elect_round || (king_active && round % 2 == 0) ||
                            (P.queen_rules && (queen_dragon || (queen_heard && (round % 2 == 0 || qft))));
            int const max_hops = g_champ.queen ? P.queen_max_hops : CHAMP_MAX_HOPS;
            if (cb && P.split_champion && !am_champion && !queen_dragon && !am_king)
                split_relays(g_default_dir);
            else if (cb && (am_champion || (am_king && !(queen_heard && qft)) || queen_dragon))
                g_default_beam = encode_sonar_64(MSG_CHAMPION, my_id, head_pos.x, head_pos.y, my_len) | (static_cast<uint64_t>(queen_dragon) << 20) |
                                 (static_cast<uint64_t>(queen_dragon && queen_hostile) << 25);
            else if (cb && g_champ.fresh(round) && g_champ.hops < max_hops)
                g_default_beam = encode_sonar_64(MSG_CHAMPION, g_champ.id, g_champ.pos.x, g_champ.pos.y, g_champ.len) |
                                 (static_cast<uint64_t>(g_champ.hops + 1) << 10) | (static_cast<uint64_t>(g_champ.queen) << 20);
        }
        if (am_king || !yield_active || king_near_len < P.king_min_len || king_near_len <= my_len) king_near = Position(-1, -1);
        // Our queen in sight: everyone keeps clear of it, all game (7b).
        Position our_queen_seen(-1, -1);
        if (P.queen_rules && !queen_dragon) {
            for (auto const& a : allies)
                if (a.is_head && a.id <= 1) {
                    our_queen_seen = a.pos;
                    if (P.queen_yield) { king_near = a.pos; king_near_dir = a.dir; }
                }
        }
        // Clear the way (P.queen_clear): our queen in sight is boxed in (fewer than
        // queen_clear_space free tiles reach her head) and my body is what boxes her
        // (without it she has queen_clear_free or runs out of sight): I die on my own
        // neck. Bodies go at once, so she has the room (and my drops) on her next turn;
        // a second teammate that could free her sees me gone and lives. Head-on only
        // (my head within 4 of hers): with my tail at her side I free a tile a turn.
        if (P.queen_clear && our_queen_seen.x != -1 && round >= 1 && traced >= 2 &&
            torus_dist(head_pos.x, head_pos.y, our_queen_seen.x, our_queen_seen.y, map_w, map_h) <= 4) {
            auto flood = [&](bool without_me) -> int {
                std::vector<Position> q{our_queen_seen};
                std::vector<int> seen_t{to_idx(our_queen_seen.x, our_queen_seen.y, map_w)};
                int free_n = 0;
                for (std::size_t i = 0; i < q.size(); ++i) {
                    Tile const* t = ct.get_tile(q[i]);
                    if (!t) return 999;  // runs out of sight: open
                    for (Direction d : Direction::get_direction_list()) {
                        if (!t->get_edge(d).is_passable() || t->get_edge(d).is_portal() || g_macro.is_kelp(q[i], d)) continue;
                        Position const n = wrap_pos(q[i].add_dir(d), map_w, map_h);
                        int const ni = to_idx(n.x, n.y, map_w);
                        if (std::find(seen_t.begin(), seen_t.end(), ni) != seen_t.end()) continue;
                        Tile const* nt = ct.get_tile(n);
                        if (!nt) return 999;
                        if (DragonPart const* dp = nt->get_dragon(); dp && !(without_me && dp->get_id() == my_id)) continue;
                        seen_t.push_back(ni);
                        q.push_back(n);
                        if (++free_n >= 40) return free_n;
                    }
                }
                return free_n;
            };
            int const with_me = flood(false);
            if (with_me < P.queen_clear_space && flood(true) >= P.queen_clear_free) {
                bool cleared = false;
                Position const neck = my_body[1];
                for (Direction d : Direction::get_direction_list()) {
                    if (wrap_pos(head_pos.add_dir(d), map_w, map_h) == neck) {
                        g_site = 7700;
                        ct.make_move(d);
                        g_turn_steps = {d};
                        finish_turn(ct);
                        cleared = true;
                        break;
                    }
                }
                if (cleared) continue;
            }
        }
        // Ouroboros: late on and clearly ahead, the King stops hunting and
        // coils on its own tail to run the clock.
        bool const ouroboros = am_king && round >= P.ouroboros_from_round && g_enemy_max_len > 0 &&
            my_len >= g_enemy_max_len + P.ouroboros_margin && my_len >= P.ouroboros_min_len;

        // Macro Commander (macro_commander.hpp): phase, stigmergic role, posture.
        bool const commander = g_commander_on;
        Position enemy_king(-1, -1);
        int enemy_king_parts = 0, enemy_king_id = -1;
        for (auto const& e : enemies) {
            if (!e.is_head) continue;
            int parts = 0;
            for (auto const& b : enemies) parts += (b.id == e.id);
            if (parts > enemy_king_parts || (parts == enemy_king_parts && e.id < enemy_king_id)) {
                enemy_king_parts = parts;
                enemy_king_id = e.id;
                enemy_king = e.pos;
            }
        }
        if (enemy_king_parts < 4) enemy_king = Position(-1, -1);  // no long enemy in view
        int ally_best_len = king_near_len, ally_best_id = king_near_len > 0 ? king_near_id : 1 << 30;
        if (champ_known && (g_champ.len > ally_best_len || (g_champ.len == ally_best_len && g_champ.id < (ally_best_id & 0x3F)))) {
            ally_best_len = g_champ.len;
            ally_best_id = g_champ.id;
        }
        bool const cmd_king = macro_is_king(my_len, ally_best_len == king_near_len ? my_id : (my_id & 0x3F), ally_best_len, ally_best_id);
        int const d_enemy_king = commander && enemy_king.x != -1
            ? graph_dist_to(ct, head_pos, enemy_king, g_macro_genome.d_intercept, map_w, map_h) : INF_DIST;
        MacroPosture const mp = macro_posture(round, macro_role(cmd_king, my_len, d_enemy_king),
                                              cmd_king ? my_len : ally_best_len, g_enemy_max_len);
        bool const striking = commander && mp.strike && mp.role == DragonRole::INTERCEPTOR && enemy_king.x != -1;
        if (commander) {
            std::vector<Position> enemy_heads;
            for (auto const& e : enemies) if (e.is_head) enemy_heads.push_back(e.pos);
            voronoi_enemy_field(ct, enemy_heads, map_w);
        }

        Position champ_head(-1, -1);
        if (feeding) {
            // The champion's head: by its id (the beacon carries it) when in
            // sight, wherever it has moved since the report...
            // (The beacon carries id & 63, so several dragons share it: the
            // one that also looks long.)
            int best_parts = 2;
            for (auto const& a : allies) {
                if (!a.is_head || (a.id & 0x3F) != ftarget.id || feed_queen || queen_seek) continue;
                int parts = 0;
                for (auto const& b : allies) parts += (b.id == a.id);
                if (parts > best_parts) { best_parts = parts; champ_head = a.pos; }
            }
            // Our queen is known by her full id at any length (ids 64, 65, 128...
            // alias hers in the beacon's 6 bits). The "looks long" test above
            // never passed for a 2-3 long queen, so her feeders
            // died beside other dragons 9-20+ tiles from her (v133 v the top
            // teams: 3 of ~100 late feed deaths within 3 of her; she stayed
            // 2 long while theirs grew to 30-96).
            if (feed_queen || queen_seek)
                for (auto const& a : allies)
                    if (a.is_head && a.id <= 1) champ_head = a.pos;
        }
        if (feeding && champ_head.x == -1 && !feed_queen && !queen_seek) {
            // ...else the visible allied head nearest its last report (not
            // for the queen: feeders died beside whatever longer dragon stood
            // near her stale report, 104 of 153 late feed deaths 9+ from her;
            // with her out of sight they walk on to the report, 6b).
            int best_d = g_champ.hops + 4;
            for (auto const& a : allies) {
                if (!a.is_head) continue;
                int const d = torus_dist(a.pos.x, a.pos.y, g_champ.pos.x, g_champ.pos.y, map_w, map_h);
                if (d > best_d) continue;
                int parts = 0;
                for (auto const& b : allies) parts += (b.id == a.id);
                if (parts <= my_len) continue;
                best_d = d;
                champ_head = a.pos;
            }
        }
        // ...else the longer ally in sight (merge crowns).
        // 2c. Local merge: the opp collapses ~20 small dragons into one late
        // champion (Portals: longest 4 at r400 -> 21 at r496). When the beacon
        // feed is off (no champion >= 6 heard of), a dragon still gives itself
        // to the longest allied head it can see if that head is longer than it,
        // so mass snowballs into local champions. Portals only: on big maps
        // (Schooltime) it pulled mass away from the beacon champion.
        Position merge_head(-1, -1);
        if (g_strat.on_map("portals") && !feeding && !am_champion && (!champ_known || g_champ.len < 6) && round >= P.feed_round && round <= LAST_FEED_ROUND && !g_macro.isolated_map_confirmed) {
            int best_parts = my_len;
            for (auto const& a : allies) {
                if (!a.is_head) continue;
                int parts = 0;
                for (auto const& b : allies) parts += (b.id == a.id);
                if (parts > best_parts) {
                    best_parts = parts;
                    merge_head = a.pos;
                }
            }
        }

        std::snprintf(g_role_tag, sizeof g_role_tag, "role:%s L%d cl%d ch%d",
                      am_champion ? "champ" : am_king ? "king" : feeding ? "feed" : merge_head.x != -1 ? "merge" : "work",
                      my_len, champ_heard ? g_champ.len : 0, champ_heard ? round - g_champ.round : -1);

        // 2c'. Rescue duty: a child on its first turn whose tail lies beside
        // an allied head with no free tile (the parent that just shed us to
        // get out) steps off at once, onto a tile without a pearl if there
        // is one: a split or a meal here keeps our tail where it is and the
        // parent dies on its next move.
        if (P.shed_rescue && g_born_child && g_body_trail.size() <= 1 && traced >= my_len && my_len >= 2) {
            Position const tail = my_body[my_len - 1];
            bool duty = false;
            for (auto const& a : allies) {
                if (!a.is_head || torus_dist(a.pos.x, a.pos.y, tail.x, tail.y, map_w, map_h) != 1) continue;
                Tile const* at = ct.get_tile(a.pos);
                if (!at) continue;
                bool beside = false, has_free = false;
                for (Direction d : Direction::get_direction_list()) {
                    if (!at->get_edge(d).is_passable() || g_macro.is_kelp(a.pos, d)) continue;
                    if (at->get_edge(d).is_portal()) { has_free = true; continue; }
                    Position const n = wrap_pos(a.pos.add_dir(d), map_w, map_h);
                    Tile const* nt = ct.get_tile(n);
                    if (n == tail) beside = true;
                    else if (!nt || !nt->get_dragon()) has_free = true;
                }
                duty |= beside && !has_free;
            }
            Tile const* ht = ct.get_tile(head_pos);
            int best_d = -1, best_score = -1;
            for (int i = 0; duty && ht && i < 4; ++i) {
                Direction const d = Direction::get_direction_list()[i];
                if (d == current_facing.get_opposite()) continue;
                if (!ht->get_edge(d).is_passable() || ht->get_edge(d).is_portal() || g_macro.is_kelp(head_pos, d)) continue;
                Position const n = wrap_pos(head_pos.add_dir(d), map_w, map_h);
                Tile const* nt = ct.get_tile(n);
                if (!nt || nt->get_dragon() || one_tile_hole(ct, n, d)) continue;
                int onward = 0;
                for (Direction d2 : Direction::get_direction_list()) {
                    if (d2 == d.get_opposite() || !nt->get_edge(d2).is_passable() || g_macro.is_kelp(n, d2)) continue;
                    Tile const* t2 = ct.get_tile(wrap_pos(n.add_dir(d2), map_w, map_h));
                    onward += nt->get_edge(d2).is_portal() || !t2 || !t2->get_dragon();
                }
                int const score = (nt->has_pearl() ? 0 : 100) + onward;
                if (score > best_score) best_score = score, best_d = i;
            }
            if (best_d >= 0) {
                g_site = 2953;
                turn_move(ct, Direction::get_direction_list()[best_d]);
                g_just_exited_portal_id = -1;
                finish_turn(ct);
                continue;
            }
        }

        // 2d. Queen kill (P.queen_kill), before anything else decides the turn: their queen's head within what this turn
        // can reach, the free steps and then a segment a step down to 2 long
        // (a pearl on the way pays one): go, whatever we are and whatever it
        // costs, bar our own queen. With their queen dead ours wins round 500
        // by being alive. The trade strike (5t) does this only for workers,
        // where the map trades, within trade_strike_max_steps and when the
        // value sums come out ahead.
        if (P.queen_kill && P.queen_rules && !queen_dragon && my_len >= 2) {
            int const free_now = (my_len + 3) / 4;
            struct QNode { Position p; int prev; Direction d; int k; int pearls; };
            std::vector<QNode> nodes{{head_pos, -1, current_facing, 0, 0}};
            int hit = -1, hit_dir = -1;
            for (std::size_t qi = 0; qi < nodes.size() && hit < 0 && nodes.size() < 400; ++qi) {
                QNode const cur = nodes[qi];
                for (Direction d : Direction::get_direction_list()) {
                    if (d == cur.d.get_opposite()) continue;
                    Position nx;
                    if (!graph_step(ct, cur.p, d, nx)) continue;
                    Tile const* t = ct.get_tile(nx);
                    if (!t || nx == head_pos) continue;
                    int const k = cur.k + 1;
                    // What the sprint costs must leave 2 segments at the moment of the hit.
                    if (std::max(0, k - free_now - cur.pearls) > my_len - 2) continue;
                    if (DragonPart const* occ = t->get_dragon()) {
                        if (occ->get_team() != ct.get_team() && occ->is_head() && occ->get_id() <= 1) {
                            hit = static_cast<int>(qi);
                            hit_dir = dir_slot(d);
                            break;
                        }
                        continue;
                    }
                    bool seen_before = false;
                    for (QNode const& o : nodes) if (o.p == nx) { seen_before = true; break; }
                    if (!seen_before) nodes.push_back({nx, static_cast<int>(qi), d, k, cur.pearls + (t->has_pearl() ? 1 : 0)});
                }
            }
            if (hit >= 0) {
                std::vector<Direction> path{Direction::get_direction_list()[hit_dir]};
                for (int n = hit; nodes[n].prev >= 0; n = nodes[n].prev) path.push_back(nodes[n].d);
                std::reverse(path.begin(), path.end());
                if (path.size() == 1) (g_site = 5310, turn_move)(ct, path[0]);
                else (g_site = 5311, turn_moves)(ct, path);
                g_just_exited_portal_id = -1;
                finish_turn(ct);
                continue;
            }
        }

        // Nearly out of CPU for this turn (cpu_guard.hpp): one safe step now,
        // whatever was still to be decided. A free tile no enemy head stands
        // beside, the one with most ways on; a portal only if nothing else.
        auto cpu_bail = [&]() -> bool {
            if (cpu::ms() <= cpu::BAIL) return false;
            Tile const* ht = ct.get_tile(head_pos);
            int best = -1, best_score = -1000000;
            for (int i = 0; ht && i < 4; ++i) {
                Direction const d = Direction::get_direction_list()[static_cast<std::size_t>(i)];
                if (d == current_facing.get_opposite() || !ht->get_edge(d).is_passable() || g_macro.is_kelp(head_pos, d)) continue;
                int score = 0;
                if (ht->get_edge(d).is_portal()) score = -500;
                else {
                    Position const n = head_pos.add_dir(d);
                    Tile const* nt = ct.get_tile(n);
                    if (!nt || nt->get_dragon()) continue;
                    score = nt->has_pearl() ? 1 : 0;
                    for (Direction d2 : Direction::get_direction_list()) {
                        if (d2 == d.get_opposite() || !nt->get_edge(d2).is_passable() || g_macro.is_kelp(n, d2)) continue;
                        Tile const* t2 = ct.get_tile(n.add_dir(d2));
                        if (nt->get_edge(d2).is_portal() || (t2 && !t2->get_dragon())) score += 10;
                    }
                    for (auto const& e : enemies)
                        if (e.is_head && torus_dist(e.pos.x, e.pos.y, n.x, n.y, map_w, map_h) <= 1) score -= 100;
                }
                if (score > best_score) { best_score = score; best = i; }
            }
            if (best < 0) return false;  // no free step: the rules below may still shed
            g_site = 9900;
            turn_move(ct, Direction::get_direction_list()[static_cast<std::size_t>(best)]);
            g_just_exited_portal_id = -1;
            finish_turn(ct);
            return true;
        };
        // -------------------------------------------------------------------
        // 3. Decentralized Voronoi Pearl Partitioning
        // -------------------------------------------------------------------
        std::vector<Position> my_voronoi_pearls;
        for (const auto& p : visible_pearls) {
            int my_d = torus_dist(head_pos.x, head_pos.y, p.x, p.y, map_w, map_h);
            bool ally_is_closer = false;

            for (const auto& ally : allies) {
                if (ally.is_head) {
                    int a_d = torus_dist(ally.pos.x, ally.pos.y, p.x, p.y, map_w, map_h);
                    if (a_d < my_d || (a_d == my_d && ally.id < my_id)) {
                        ally_is_closer = true;
                        break;
                    }
                }
            }
            // Consolidation: leave pearls the King is (nearly) as close to for the King.
            if (!ally_is_closer && commander && mp.phase == GamePhase::CONSOLIDATION && !cmd_king && king_near.x != -1 &&
                torus_dist(king_near.x, king_near.y, p.x, p.y, map_w, map_h) <= my_d + 2) {
                ally_is_closer = true;
            }
            if (!ally_is_closer) {
                my_voronoi_pearls.push_back(p);
            }
        }

        // Revisit (P.revisit_after): with no pearl of its own in sight a
        // dragon heads for the nearest spawn tiles it remembers and has not
        // looked at for that many rounds (they have likely refilled),
        // instead of trailing after pearls a teammate is nearer to. The team
        // walked on from its start and left the pearls behind it to raiders
        // (Autarky v aAah); nobody went back because nothing said to.
        std::vector<Position> revisit_targets;
        if (P.revisit_after > 0 && my_voronoi_pearls.empty() && !feeding && !queen_dragon && !am_king) {
            std::vector<std::pair<int, int>> cand;  // (distance, tile)
            int const n_tiles_rv = map_w * map_h;
            for (int t = 0; t < n_tiles_rv; ++t) {
                if (!g_macro.is_spawner[t]) continue;
                int const seen_at = g_macro.last_seen_round[t];
                if (seen_at < 0 || round - seen_at < P.revisit_after) continue;
                Position const rp(t % map_w, t / map_w);
                if (ct.get_tile(rp)) continue;  // in sight: we know what is there
                int const d = torus_dist(head_pos.x, head_pos.y, rp.x, rp.y, map_w, map_h);
                if (d <= 24) cand.push_back({d, t});
            }
            std::sort(cand.begin(), cand.end());
            for (std::size_t k = 0; k < cand.size() && k < 16; ++k) revisit_targets.push_back(Position(cand[k].second % map_w, cand[k].second / map_w));
        }
        bool const revisiting = !revisit_targets.empty();

        // Without a crown beacon, the turn's default beam carries what the
        // general move (9) would have said: our share of the pearls, or the
        // last enemy we know of (turns ending early used to say nothing).
        // Unseen map: what we know of its symmetry, whenever the beam is free, so
        // split children (born knowing nothing) and the rest agree on where
        // the enemy's side is.
        // Unseen map: rich ground in sight is noted (and passed on in finish_turn).
        if (g_strat.learning() && P.learn_rich_min > 0) {
            int spawners_seen = 0;
            for (Tile const& t : ct.get_tiles()) spawners_seen += t.has_pearl() || t.get_pearl_time() >= 0;
            if (spawners_seen >= P.learn_rich_min) g_strat.hear_rich(head_pos, spawners_seen);
        }
        if (g_default_beam == 0 && g_strat.symmetry_mask() != 0 && g_strat.symmetry_mask() != 7)
            g_default_beam = encode_sonar_64(MSG_SYMMETRY, my_id, 0, 0, g_strat.symmetry_mask());
        if (P.default_info_beam && g_default_beam == 0) {
            if (!my_voronoi_pearls.empty())
                g_default_beam = encode_sonar_64(MSG_PEARL_BROADCAST, my_id, my_voronoi_pearls[0].x, my_voronoi_pearls[0].y, my_len);
            else if (g_macro.last_enemy_sighting.x != -1 && round - g_macro.last_enemy_round <= 5)
                g_default_beam = encode_sonar_64(MSG_ENEMY_ALERT, my_id, g_macro.last_enemy_sighting.x, g_macro.last_enemy_sighting.y, my_len);
        }

        // -------------------------------------------------------------------
        // 3b. Squeeze (squeeze.hpp): close an enemy head's last exit with our
        // body (kelp-hugging heads, pocket mouths). Ahead of the routine
        // split: the chance lasts one turn, the split can wait.
        // -------------------------------------------------------------------
        if (P.squeeze && !feeding && merge_head.x == -1 && !enemies.empty()) {
            squeeze::Config cfg;
            cfg.may_trade = may_trade_q && !am_king;
            cfg.trade_max_len = P.squeeze_trade_max_len;
            // A sprint costs a segment, and the game is scored on the longest
            // dragon: the champion and the King squeeze only with free steps
            // (big_empty: a len-23 champion sprinted to kill a len-2 at r472
            // and lost 0-8 on length).
            cfg.allow_sprint = !am_king && !am_champion;
            squeeze::Plan const sq = squeeze::plan(ct, SqueezeWorld{ct}, my_body.data(), traced, cfg);
            if (!sq.moves.empty()) {
#ifdef SQUEEZE_DEBUG
                std::cerr << "SQUEEZE r" << round << " id" << my_id << " len" << my_len << " -> e" << sq.target_id
                          << "@" << sq.target.x << "," << sq.target.y << " steps" << sq.moves.size()
                          << (sq.kill ? " kill" : " split") << (sq.trade_risk ? " ram" : "") << " v" << sq.value << "\n";
#endif
                if (sq.moves.size() == 1) (g_site = 1759, turn_move)(ct, sq.moves[0]);
                else (g_site = 1760, turn_moves)(ct, sq.moves);
                g_just_exited_portal_id = -1;
                finish_turn(ct);
                continue;
            }
        }

        if (cpu_bail()) continue;
        // -------------------------------------------------------------------
        // 4. Macro-Adaptive Tiered Population Splitting
        // -------------------------------------------------------------------
        int required_split_len = P.split_len_small;
        if (my_units >= 24) required_split_len = P.split_len_large;
        else if (my_units >= 10) required_split_len = P.split_len_mid;
        if (my_units >= 10 && map_w * map_h < P.division_max_area && g_macro_in.kelp_density < P.division_max_kelp)
            required_split_len = std::max(P.split_len_small, required_split_len - 1);
        if (commander && mp.phase == GamePhase::EXPANSION && mp.role == DragonRole::HARVESTER)
            required_split_len = std::min(required_split_len, 4);

        bool const is_isolated_king = (g_macro.isolated_map_confirmed && round >= 380 && my_id == lowest_friendly_id);

        bool const allow_split = (!is_isolated_king && !(am_champion && (round >= P.feed_round || queen_dragon || grow_phase)) && !am_king && !feeding && my_units < P.max_units && round <= P.split_until_round);


        // A child born on a portal mouth has not announced it yet (portal
        // locks): an ally crossing before its first move lands on its head.
        bool tail_on_portal = false;
        if (my_tail_pos.x != -1) {
            Tile const* tt = ct.get_tile(my_tail_pos);
            for (Direction d : Direction::get_direction_list()) tail_on_portal |= tt && tt->get_edge(d).is_portal();
        }
        // Not inside a small pocket: the child is born beside us and the two
        // box each other in (room tests: a child born in a 3x3 room died at
        // once). Split once outside.
        // The child is born at our tail: that must be out of the pocket too.
        // The tail may be out of sight, so no segment we can follow may be in
        // one (a long farmer leaving a 4x4 room split three children into it).
        // Beyond sight our own trail says where the body lies (a 20-long
        // farmer 4 tiles out of its room split 3 children into it).
        // A dragon born long waits until its own trail covers its whole body
        // (it has walked, and seen, every tile its child could be born on). A
        // harpoon child (the body reversing out of a tunnel) has no trail and
        // its tail deep in a tube whose far end it never saw: it shed 2-long
        // tails into the dead end, one after another, and each died there.
        // Everyone else splits as soon as before (gating them all cost ~10%
        // of the dragons at r50).
        bool const body_known = !g_born_big || static_cast<int>(g_body_trail.size()) >= my_len;
        // A pocket another of our heads shares is full already (pocket_crowd).
        bool pocket_shared = false;
        if (P.pocket_crowd < 1.0 && g_strat.portal_pocket(head_pos.x, head_pos.y))
            for (auto const& a : allies)
                if (a.is_head && g_strat.same_landing(head_pos, a.pos)) pocket_shared = true;
        // Crowd gate: no growth split where our own dragons already fill the
        // water in sight (edge mazes: ~900 splits a game, the 2-long pieces
        // boxed and dead within turns, half of each lost every time).
        bool crowded = false;
        if (P.split_max_density < 1.0) {
            int water = 0, ours = 0;
            for (Tile const& tile : ct.get_tiles()) {
                ++water;
                DragonPart const* part = tile.get_dragon();
                if (part && part->get_team() == ct.get_team()) ++ours;
            }
            crowded = water > 0 && ours >= P.split_max_density * water;
        }
        // Growers: from grow_from_round one dragon in grow_one_in keeps what
        // it eats (the top three's longest is 10-13 at r300 and 18-27 at
        // r400; with every worker splitting at 4 ours was 6-7 and 8-9, and
        // with both queens dead the longest dragon decides).
        bool const grower = P.grow_from_round > 0 && round >= P.grow_from_round && P.grow_one_in > 0 && my_id % P.grow_one_in == 0 && !am_queen;
        bool const may_grow_split = allow_split && my_len >= required_split_len && ct.can_split(2) && !tail_on_portal &&
                                    cpu::ms() < cpu::SPLIT_STOP &&  // late in a costly turn: next turn will do
                                    !((P.pocket_airlock & 32) && g_strat.portal_pocket(head_pos.x, head_pos.y)) &&  // (bit 32: no growth split inside a portal pocket)
                                    body_known && !pocket_shared && !crowded && !grower && !(am_queen && P.queen_forage) &&
                                    !(queen_dragon && P.min_shed);  // the queen never splits to grow the team: only to live
        // The pocket test floods a region for every segment: it was 85% of a
        // turn's CPU outside the look-ahead, so only a split about to happen
        // pays for it.
        // Long dragons: only the kPocketSegs segments nearest the tail (the
        // child is born there). Every segment cost a long dragon 70-100M
        // instructions a turn on the server (limit 100M; 5 of 165 scrims).
        constexpr int kPocketSegs = 12;
        bool pocketed = false;
        int const seen = std::max(traced, 1);
        for (int k = std::max(0, seen - kPocketSegs); may_grow_split && k < seen && !pocketed; ++k)
            pocketed = chamber::in_pocket(ct, ChamberWorld{ct}, my_body[k]);
        int const trail_n = std::min<int>(my_len, static_cast<int>(g_body_trail.size()));
        for (int k = std::max(traced, trail_n - kPocketSegs); may_grow_split && k < trail_n && !pocketed; ++k)
            pocketed = chamber::in_pocket(ct, ChamberWorld{ct}, g_body_trail[g_body_trail.size() - 1 - k]);
        bool const child_exit = may_grow_split && !pocketed && split_child_has_exit(ct, my_body.data(), traced, my_len, P.tunnel_min_pearls);
        // Split gate for the replay tag: the first rule that held it back.
        g_gate = my_len < 4 ? 's'
               : am_king || am_champion || feeding ? 'K'
               : my_units >= P.max_units ? 'U'
               : round > P.split_until_round || is_isolated_king ? 'R'
               : my_len < required_split_len ? 'L'
               : !ct.can_split(2) ? 'c'
               : tail_on_portal ? 'T'
               : !body_known ? 'B'
               : !may_grow_split ? 'Q'
               : pocketed ? 'P'
               : !child_exit ? 'X' : 'S';
        // Halving (cheji bt, 2122): a long dragon splits in half, and the
        // child (acting later this round) can split again, so the pieces
        // double each turn; peeling 2 at a time is linear (Slithery: its 25
        // was ~20 dragons by r3, ours still peeling 23, 21, 19...).
        int const child_len = (P.halve_split_min_len > 0 && my_len >= P.halve_split_min_len && round < P.halve_split_until) ? my_len / 2 : 2;
        // The child needs a walk on too (P.split_child_walk moves, 0: off):
        // born at our tail facing away, 7% of our accidental deaths were
        // growth-split children with no way out from their first turn.
        bool child_walk_ok = true;
        if (child_exit && P.split_child_walk > 0 && P.timed_space > 0 && traced >= my_len && my_len >= 4) {
            Position const tail = my_body[my_len - 1];
            Tile const* tt = ct.get_tile(tail);
            int deepest = 0;
            for (Direction d : Direction::get_direction_list()) {
                if (!tt || !tt->get_edge(d).is_passable() || g_macro.is_kelp(tail, d)) continue;
                if (tt->get_edge(d).is_portal()) { deepest = P.split_child_walk; break; }
                Position n = tail.add_dir(d);
                n = Position(((n.x % map_w) + map_w) % map_w, ((n.y % map_h) + map_h) % map_h);
                bool mine = false;
                for (int k = 0; k < my_len && !mine; ++k) mine = my_body[k] == n;
                Tile const* nt = ct.get_tile(n);
                if (mine || (nt && nt->get_dragon())) continue;
                deepest = std::max(deepest, walk_depth(n, d, P.split_child_walk, child_len, tail, child_len));
            }
            child_walk_ok = deepest >= P.split_child_walk;
            if (!child_walk_ok) g_gate = 'W';
        }
        // The part that stays needs a walk on as well (P.split_parent_walk
        // moves, 0: off): a 4 long with its head in a 2x2 nook split 2 + 2,
        // and the head part had one way to go, onto the nook's pearls, until
        // it filled the nook (Tower Defense centre: 15 a game, each two
        // rounds after the split). Unsplit it eats them and sheds its way
        // out behind the child (shed_rescue).
        bool parent_walk_ok = true;
        if (child_exit && child_walk_ok && P.split_parent_walk > 0 && P.timed_space > 0 && traced >= my_len) {
            int const keep = my_len - child_len;
            int const cap = std::min(P.split_parent_walk, 14);
            Tile const* ht = ct.get_tile(head_pos);
            int deepest = 0;
            for (Direction d : Direction::get_direction_list()) {
                if (deepest >= cap) break;
                if (d == current_facing.get_opposite()) continue;
                if (!ht || !ht->get_edge(d).is_passable() || g_macro.is_kelp(head_pos, d)) continue;
                if (ht->get_edge(d).is_portal()) { deepest = cap; break; }
                Position n = head_pos.add_dir(d);
                n = Position(((n.x % map_w) + map_w) % map_w, ((n.y % map_h) + map_h) % map_h);
                Tile const* nt = ct.get_tile(n);
                if (nt && nt->get_dragon()) continue;
                deepest = std::max(deepest, walk_depth(n, d, cap, keep, head_pos, 0, keep));
            }
            parent_walk_ok = deepest >= cap;
            if (!parent_walk_ok) g_gate = 'H';
        }
        // Joint room (P.split_joint): parent and child each had a walk on of
        // their own, and then shared one dead end. A region counts as closed
        // when it holds fewer than 2 x length + 6 free tiles, no portal and
        // nothing out of sight. If the parent's way on and the child's are
        // both closed and share a tile, no split this turn: one U-turn fits,
        // two block each other (Queen of Spades v horse: a 4-long split in
        // the portal pocket facing its 5-tile end; both halves dead in 3
        // rounds, the pearls behind them).
        auto closed_region = [&](Position from, int cap, std::vector<Position>& out) {
            out.clear();
            auto spread = [&](Position at) {  // true: open (a portal, or the edge of sight)
                Tile const* t = ct.get_tile(at);
                if (!t) return true;
                for (Direction d : Direction::get_direction_list()) {
                    if (!t->get_edge(d).is_passable() || g_macro.is_kelp(at, d)) continue;
                    if (t->get_edge(d).is_portal()) return true;
                    Position const n = wrap_pos(at.add_dir(d), map_w, map_h);
                    Tile const* nt = ct.get_tile(n);
                    if (!nt) return true;
                    if (nt->get_dragon() || std::find(out.begin(), out.end(), n) != out.end()) continue;
                    out.push_back(n);
                }
                return false;
            };
            if (spread(from)) return false;
            for (std::size_t qi = 0; qi < out.size(); ++qi) {
                if (static_cast<int>(out.size()) >= cap) return false;
                if (spread(out[qi])) return false;
            }
            return static_cast<int>(out.size()) < cap;
        };
        bool joint_ok = true;
        if (P.split_joint && child_exit && child_walk_ok && parent_walk_ok && traced >= my_len && my_len >= 4) {
            std::vector<Position> rp, rc;
            int const cap = 2 * my_len + 6;
            if (closed_region(head_pos, cap, rp) && closed_region(my_body[my_len - 1], cap, rc)) {
                for (Position const& q : rp)
                    if (std::find(rc.begin(), rc.end(), q) != rc.end()) { joint_ok = false; break; }
                if (!joint_ok) g_gate = 'J';
            }
        }
        if (joint_ok && child_exit && child_walk_ok && parent_walk_ok && !walk_cut && ct.can_split(child_len)) {
            g_site = 1831;
            turn_split(ct, child_len);
            uint64_t p_msg = encode_sonar_64(MSG_PEARL_CLAIM, my_id, head_pos.x, head_pos.y, my_len - child_len);
            queue_sonar(Direction::NORTH, p_msg);
            queue_sonar(Direction::EAST,  p_msg);
            queue_sonar(Direction::SOUTH, p_msg);
            queue_sonar(Direction::WEST,  p_msg);
            finish_turn(ct);
            continue;
        }

        // Isolated Map Feeder Drone Cannibalism
        if (g_macro.isolated_map_confirmed && round >= 400 && !is_isolated_king && my_units >= 3 && g_king_pos.x != -1) {
            bool king_in_sight = false;
            for (const auto& a : allies) {
                if (a.id == lowest_friendly_id && a.is_head) {
                    king_in_sight = true;
                    break;
                }
            }
            if (king_in_sight) {
                int dist_to_king = find_corridor_dist(ct, head_pos, {g_king_pos}, map_w, map_h);
                if (dist_to_king <= 2) {
                    g_site = 1853;
                    turn_move(ct, current_facing.get_opposite());
                    finish_turn(ct);
                    continue;
                }
            }
        }

        // Commander strike: we do not lead the tiebreak late on, so an
        // interceptor two straight steps from the enemy King sprints into its
        // head (both die; the sprint costs one segment).
        bool struck = false;
        if (striking && my_len >= 3) {
            for (Direction d : Direction::get_direction_list()) {
                Position mid, land;
                if (!graph_step(ct, head_pos, d, mid) || !graph_step(ct, mid, d, land)) continue;
                if (!(land == enemy_king)) continue;
                Tile const* mt = ct.get_tile(mid);
                if (!mt || mt->get_dragon() || mt->get_edge(d).is_portal()) continue;
                Tile const* ht = ct.get_tile(head_pos);
                if (ht && ht->get_edge(d).is_portal()) continue;
                g_site = 1873;
                turn_moves(ct, {d, d});
                finish_turn(ct);
                struck = true;
                break;
            }
        }
        if (struck) continue;

        // Endgame feeding: beside the champion's head, die (turn into our own
        // neck) so our pearls drop where it eats them next. Not when an enemy
        // head is at least as close to the drop.
        if (feeding && champ_head.x != -1) {
            int const d_champ = torus_dist(head_pos.x, head_pos.y, champ_head.x, champ_head.y, map_w, map_h);
            bool contested = false;
            for (auto const& e : enemies) {
                if (e.is_head && torus_dist(head_pos.x, head_pos.y, e.pos.x, e.pos.y, map_w, map_h) <= d_champ) contested = true;
            }
            // Within 3: the King moves too, so a feeder that waited for 2
            // chased it all endgame (0 feed deaths on Stronghold/Schooltime);
            // the drops lie 3 off at most, and pearls pull it.
            if (d_champ <= P.feed_die_dist && !contested) {
                g_site = 1894;
                turn_move(ct, current_facing.get_opposite());
                finish_turn(ct);
                continue;
            }
        }
        if (merge_head.x != -1) {
            int const d_merge = torus_dist(head_pos.x, head_pos.y, merge_head.x, merge_head.y, map_w, map_h);
            bool contested = false;
            for (auto const& e : enemies) {
                if (e.is_head && torus_dist(head_pos.x, head_pos.y, e.pos.x, e.pos.y, map_w, map_h) <= d_merge + 1) contested = true;
            }
            if (d_merge <= 2 && !contested) {
                g_site = 1906;
                turn_move(ct, current_facing.get_opposite());
                finish_turn(ct);
                continue;
            }
        }

        Tile const* cur_head_tile = ct.get_tile(head_pos);


        // An enemy head worth a short dragon's head-to-head trade (both die,
        // each dropping ceil(L/2) pearls where it stood):
        //   * a real up-trade: it is at least 2 longer than us, or
        //   * one of our other heads is nearer the drops than every other
        //     enemy head, and close (within 3): it eats both and splits again
        //     (2 v 1: trade one, the other picks up the 2 pearls and divides).
        // Outnumbering them around it is not enough: with our teammates still
        // far off, their nearest head ate the drops (a losing trade).
        bool const assassin = round >= P.assassin_from_round && my_units >= P.assassin_min_units &&
                              my_len <= P.assassin_max_len && !am_king && !am_champion && !feeding && may_trade_q;
        auto hunt_target = [&](DragonScan const& e) {
            // trade_strict: only their queen, a head massively longer than us,
            // or drops a teammate reaches first (no "2 longer", no local edge).
            if (P.trade_strict) {
                if (P.queen_rules && e.id <= 1) return true;
                if (e.length >= my_len + P.trade_strict_gain) return true;
            // A short dragon on a longer one (the top three start twice our
            // head-to-heads, 2.9 long on our 3.3-3.9).
            if (P.trade_short_len > 0 && my_len <= P.trade_short_len && e.length > my_len) return true;
                int ally_reach = 99, enemy_reach = 99;
                for (auto const& a : allies)
                    if (a.is_head) ally_reach = std::min(ally_reach, torus_dist(a.pos.x, a.pos.y, e.pos.x, e.pos.y, map_w, map_h));
                for (auto const& o : enemies)
                    if (o.is_head && o.id != e.id) enemy_reach = std::min(enemy_reach, torus_dist(o.pos.x, o.pos.y, e.pos.x, e.pos.y, map_w, map_h));
                return ally_reach <= P.trade_pickup_reach && ally_reach < enemy_reach;
            }
            if (e.length >= my_len + P.trade_up_gain) return true;
            // Queen's guard: an enemy head near our queen is always worth a head.
            if (our_queen_seen.x != -1 && P.queen_guard_reach > 0 &&
                torus_dist(e.pos.x, e.pos.y, our_queen_seen.x, our_queen_seen.y, map_w, map_h) <= P.queen_guard_reach) return true;
            int ally_reach = 99, enemy_reach = 99;
            for (auto const& a : allies) {
                if (!a.is_head) continue;
                ally_reach = std::min(ally_reach, torus_dist(a.pos.x, a.pos.y, e.pos.x, e.pos.y, map_w, map_h));
            }
            for (auto const& o : enemies) {
                if (!o.is_head || o.id == e.id) continue;
                enemy_reach = std::min(enemy_reach, torus_dist(o.pos.x, o.pos.y, e.pos.x, e.pos.y, map_w, map_h));
            }
            if (ally_reach <= P.trade_pickup_reach && ally_reach < enemy_reach) return true;
            // Local superiority (cheji bt trades hardest when it has more
            // dragons): more of our heads than theirs near it, by a margin.
            if (P.trade_local_edge > 0 && my_units >= P.trade_edge_min_units) {
                int ours = 1, theirs = 0;
                for (auto const& a : allies)
                    if (a.is_head && torus_dist(a.pos.x, a.pos.y, e.pos.x, e.pos.y, map_w, map_h) <= 4) ++ours;
                for (auto const& o : enemies)
                    if (o.is_head && o.id != e.id && torus_dist(o.pos.x, o.pos.y, e.pos.x, e.pos.y, map_w, map_h) <= 4) ++theirs;
                if (ours >= theirs + 1 + P.trade_local_edge) return true;
            }
            return false;
        };

        // Our queen hunted: enemy heads near her (seen, or reported by the team).
        bool queen_hunted = false;
        if (queen_dragon && P.queen_sos_reach > 0) {
            int near = 0;
            for (auto const& e : enemies)
                if (e.is_head && torus_dist(e.pos.x, e.pos.y, head_pos.x, head_pos.y, map_w, map_h) <= P.queen_sos_reach) ++near;
            for (EnemyIntel const& r : g_intel)
                if (r.pos.x >= 0 && round - r.round <= 2 && !ct.get_tile(r.pos) &&
                    torus_dist(r.pos.x, r.pos.y, head_pos.x, head_pos.y, map_w, map_h) <= P.queen_sos_reach) ++near;
            queen_hunted = near >= 1;
        }
        bool const sos_heard = !queen_dragon && queen_heard && qrep.sos && round - qrep.round <= 3;
        // Our queen's head, seen or heard of lately (guards and their strikes).
        Position queen_at = our_queen_seen;
        // (Her beacon is relayed every other round and stops at the first body:
        // a report 3 rounds old was all most of the team ever had.)
        if (queen_at.x == -1 && queen_heard && round - qrep.round <= P.queen_guard_heard_age && qrep.hops <= 3) queen_at = qrep.pos;

        if (cpu_bail()) continue;
        // -------------------------------------------------------------------
        // 5t. Trade strike: land on an enemy head this turn (both die, each
        // drops ceil(L / 2) pearls) with the free steps and then a segment a
        // step, a pearl on the way paying one, whenever it is worth more
        // than what we lose. Their lengths come from the whole team (intel),
        // so a long dragon of ours trades into a longer one, their queen, or
        // late on their longest; short ones trade up as before. Never the
        // queen, the King or the champion.
        // -------------------------------------------------------------------
        if (P.trade_strike && may_trade_q && !am_king && !am_champion && my_len >= 2 && (!enemies.empty() || P.intel_blitz)) {
            int const free_now = (my_len + 3) / 4;
            int const max_k = std::min(P.trade_strike_max_steps, free_now + my_len - 2 + 4);
            // Their longest known lately (intel), for the endgame term.
            int their_best = 0;
            for (EnemyIntel const& r : g_intel)
                if (r.round >= round - 40) their_best = std::max(their_best, r.len);
            for (auto const& e : enemies) if (e.is_head) their_best = std::max(their_best, e.length);
            int const our_best = std::max(my_len, champ_heard ? g_champ.len : 0);
            // Shortest paths over free tiles we can see (portals followed).
            struct Node { Position p; int prev; Direction d; int k; int pearls; };
            std::vector<Node> nodes{{head_pos, -1, current_facing, 0, 0}};
            double best_v = P.trade_min_gain;
            int best_node = -1, best_target_dir = -1;
            for (std::size_t qi = 0; qi < nodes.size(); ++qi) {
                Node const cur = nodes[qi];
                if (cur.k >= max_k) continue;
                for (Direction d : Direction::get_direction_list()) {
                    if (d == cur.d.get_opposite()) continue;
                    Position nx;
                    if (!graph_step(ct, cur.p, d, nx)) continue;
                    Tile const* t = ct.get_tile(nx);
                    if (!t || nx == head_pos) continue;
                    int const k = cur.k + 1;
                    if (DragonPart const* occ = t->get_dragon()) {
                        if (occ->get_team() == ct.get_team() || !occ->is_head()) continue;
                        // Paid steps: past the free ones, each pearl eaten pays one.
                        int const paid = std::max(0, k - free_now - cur.pearls);
                        if (paid > my_len - 2) continue;
                        int le = 0;
                        for (auto const& e : enemies) if (e.id == occ->get_id()) le = std::max(le, e.length);
                        // A strike on an over-estimate is a pure loss, and the strike picks
                        // exactly those (a 5-long sprinted into a 2-long it took for 6: the
                        // shared record's slot is the id mod 64). Count what we see; a
                        // record adds to it only when two rounds old at most and from
                        // where this head could have been.
                        if (P.strike_sure_len) {
                            int seen = 0;
                            for (auto const& p : seen_len) if (p.first == occ->get_id()) seen = p.second;
                            EnemyIntel const& r = g_intel[static_cast<std::size_t>(occ->get_id() & 63)];
                            bool const fresh = r.pos.x >= 0 && round - r.round <= 2 && round - r.len_round <= 2 &&
                                torus_dist(r.pos.x, r.pos.y, nx.x, nx.y, map_w, map_h) <= 2 * (round - r.round) + 1;
                            le = fresh ? std::max(seen, std::min(le, r.len)) : seen;
                        }
                        int const lm = my_len + cur.pearls - paid;  // ours when the heads meet
                        // The segments paid for the sprint are lost as well (they were
                        // counted as a saving: a 9-long sprinted 7 steps into a 2-long).
                        double v = le - lm - (P.strike_count_paid ? paid : 0);
                        // The drops go to whichever side has the next head nearer.
                        int ally_d = 99, enemy_d = 99;
                        for (auto const& a : allies)
                            if (a.is_head) ally_d = std::min(ally_d, torus_dist(a.pos.x, a.pos.y, nx.x, nx.y, map_w, map_h));
                        for (auto const& o : enemies)
                            if (o.is_head && o.id != occ->get_id()) enemy_d = std::min(enemy_d, torus_dist(o.pos.x, o.pos.y, nx.x, nx.y, map_w, map_h));
                        // trade_drop_guard: heads the team reported just out of our
                        // sight count too, and drops we are not first to are a full
                        // loss (sprint strikes kept only 65% of their drops, enemy-
                        // started trades 43%).
                        if (P.trade_drop_guard)
                            for (int s = 0; s < 64; ++s) {
                                EnemyIntel const& r = g_intel[static_cast<std::size_t>(s)];
                                if (r.pos.x < 0 || round - r.round > 2 || ct.get_tile(r.pos) || s == (occ->get_id() & 63)) continue;
                                enemy_d = std::min(enemy_d, torus_dist(r.pos.x, r.pos.y, nx.x, nx.y, map_w, map_h) - (round - r.round));
                            }
                        double const drops = (le + 1) / 2 + (lm + 1) / 2;
                        if (ally_d < enemy_d) v += 0.5 * drops;
                        else if (P.trade_drop_guard) v -= drops;
                        else if (enemy_d < ally_d) v -= 0.5 * drops;
                        if (P.queen_rules && occ->get_id() <= 1) v += P.trade_queen_value;
                        // Late on their longest decides the tiebreak, unless ours is well ahead.
                        if (round >= P.trade_endgame_round && le >= 6 && le >= their_best - 2 && le + 4 >= our_best) v += le;
                        if (queen_at.x != -1 && torus_dist(nx.x, nx.y, queen_at.x, queen_at.y, map_w, map_h) <= P.queen_guard_reach &&
                            (P.trade_guard_max_len <= 0 || my_len <= P.trade_guard_max_len))
                            v += P.trade_guard_value;
                        // A feeder was going to die beside the champion anyway: but there its
                        // length feeds the champion, here it is thrown at a 2-long (36 of 43
                        // long-on-short rams in 52 server games were this strike, most by feeders).
                        if (feeding && P.strike_feeder_free) v += lm;
                        v -= 0.05 * k;
                        // Supported: more of our heads than of theirs within 3 of the
                        // crash. Whoever starts a head-to-head there eats three drops in
                        // four (server and local alike), so an even trade pays too; the
                        // top teams start 9.5 a game before r150 to our 6.6.
                        if (P.trade_supported_gain < P.trade_min_gain && v > P.trade_supported_gain && v <= P.trade_min_gain) {
                            int ours = 0, theirs = 0;
                            for (auto const& a : allies)
                                ours += a.is_head && torus_dist(a.pos.x, a.pos.y, nx.x, nx.y, map_w, map_h) <= 3;
                            for (auto const& o : enemies)
                                theirs += o.is_head && o.id != occ->get_id() && torus_dist(o.pos.x, o.pos.y, nx.x, nx.y, map_w, map_h) <= 3;
                            if (ours > theirs) v += P.trade_min_gain - P.trade_supported_gain;
                        }
#ifdef MOVE_DEBUG
                        if (v > best_v) std::snprintf(g_dbg, sizeof g_dbg, "TS le%d lm%d paid%d k%d ad%d ed%d v%.1f id%d", le, lm, paid, k, ally_d, enemy_d, v, occ->get_id());
#endif
                        if (v > best_v) {
                            best_v = v;
                            best_node = static_cast<int>(qi);
                            best_target_dir = dir_slot(d);
                        }
                        continue;
                    }
                    bool seen_before = false;
                    for (Node const& o : nodes) if (o.p == nx) { seen_before = true; break; }
                    if (seen_before) continue;
                    nodes.push_back({nx, static_cast<int>(qi), d, k, cur.pearls + (t->has_pearl() ? 1 : 0)});
                }
            }
            // Blitz: a head a teammate (or we) saw last round just beyond our
            // sight, one step past a tile our search reached. It may have
            // moved: the trade counts half.
            if (P.intel_blitz) {
                for (int s = 0; s < 64; ++s) {
                    EnemyIntel const& r = g_intel[static_cast<std::size_t>(s)];
                    if (r.pos.x < 0 || round - r.round > 1 || ct.get_tile(r.pos) || r.len < 2) continue;
                    for (std::size_t qi = 0; qi < nodes.size(); ++qi) {
                        Node const& cur = nodes[qi];
                        if (cur.k + 1 > max_k) continue;
                        for (Direction d : Direction::get_direction_list()) {
                            if (d == cur.d.get_opposite()) continue;
                            Position nx;
                            if (!graph_step(ct, cur.p, d, nx) || !(nx == r.pos)) continue;
                            int const k = cur.k + 1;
                            int const paid = std::max(0, k - free_now - cur.pearls);
                            if (paid > my_len - 2) continue;
                            int const lm = my_len + cur.pearls - paid;
                            double v = r.len - lm;
                            if (r.queen && P.queen_rules) v += P.trade_queen_value;
                            if (round >= P.trade_endgame_round && r.len >= 6 && r.len >= their_best - 2 && r.len + 4 >= our_best) v += r.len;
                            v = 0.5 * v - 0.05 * k;
                            if (v > best_v) {
                                best_v = v;
                                best_node = static_cast<int>(qi);
                                best_target_dir = dir_slot(d);
                            }
                        }
                    }
                }
            }
            if (best_node >= 0) {
                std::vector<Direction> path{Direction::get_direction_list()[best_target_dir]};
                for (int n = best_node; nodes[n].prev >= 0; n = nodes[n].prev) path.push_back(nodes[n].d);
                std::reverse(path.begin(), path.end());
                if (path.size() == 1) (g_site = 5300, turn_move)(ct, path[0]);
                else (g_site = 5301, turn_moves)(ct, path);
                g_just_exited_portal_id = -1;
                finish_turn(ct);
                continue;
            }
        }

        if (cpu_bail()) continue;
        // -------------------------------------------------------------------
        // 5a. Crown strike: the game is decided on each team's longest
        // dragon, so late on any of ours that is not our longest trades its
        // head for the enemy's longest (the longest they have shown) once
        // that one is within crown_strike_margin of ours: step or sprint
        // (up to 3) onto its head, else walk to it (3a''). Server, Trauma vs
        // Kerwin: our 11 sat 3 tiles from their 8 (our longest 13) and let
        // it feed to 16; we lost on length 14-16. Strikes were for <= 5.
        // -------------------------------------------------------------------
        Position crown_target(-1, -1);
        bool crown_target_seen = false;
        // With real paths to walk (hunt_paths) a report stays worth following longer.
        int const hunt_age = P.hunt_paths ? P.hunt_memory : P.assassin_sighting_age;
        // The enemy queen: any of ours but our own queen trades into it on
        // sight (a dead queen counts as length 0).
        bool crown_is_queen = false;
        if (P.queen_rules && P.queen_strike && !queen_dragon && !am_king && my_units >= 2) {
            for (auto const& e : enemies) {
                if (e.is_head && e.id <= 1) {
                    // Not into a bunch of her teammates.
                    int crowd = 0;
                    for (auto const& o : enemies)
                        crowd += o.is_head && o.id != e.id && torus_dist(o.pos.x, o.pos.y, e.pos.x, e.pos.y, map_w, map_h) <= 3;
                    if (P.queen_crowd > 0 && crowd >= P.queen_crowd) continue;
                    crown_target = e.pos;
                    crown_target_seen = true;
                    crown_is_queen = true;
                    note_long_enemy(e.pos, 60, round);
                }
            }
            // Out of sight: where the team last saw her.
            if (!crown_target_seen && P.queen_follow_age > 0 && !feeding && !am_champion && my_len <= P.queen_follow_len) {
                for (EnemyIntel const& r : g_intel) {
                    if (!r.queen || round - r.round > P.queen_follow_age || r.pos.x < 0) continue;
                    if (torus_dist(head_pos.x, head_pos.y, r.pos.x, r.pos.y, map_w, map_h) > P.queen_follow_reach) continue;
                    if (ct.get_tile(r.pos)) continue;  // in sight and she is not there
                    crown_target = r.pos;
                    crown_is_queen = true;
                }
            }
        }
        if (!crown_target_seen && !crown_is_queen && P.crown_strike_round > 0 && round >= P.crown_strike_round && !am_king && !am_champion && !feeding &&
            may_trade_q && ((champ_heard && g_champ.len > my_len) || king_near_len > my_len)) {
            int const our_best = std::max({my_len, champ_heard ? g_champ.len : 0, king_near_len});
            auto worth = [&](int len) {
                return len >= P.crown_strike_min_len && len >= g_enemy_max_len - 2 && len + P.crown_strike_margin >= our_best;
            };
            int best_len = 0;
            for (auto const& e : enemies) {
                if (e.is_head && worth(e.length) && e.length > best_len) {
                    best_len = e.length;
                    crown_target = e.pos;
                    crown_target_seen = true;
                }
            }
            if (!crown_target_seen && worth(g_long_enemy.len) && round - g_long_enemy.round <= hunt_age)
                crown_target = g_long_enemy.pos;
        }
        if (crown_target_seen) {
            // Paths of up to 3 steps over free tiles (portals followed) ending on its head.
            // Reach: ceil(L / 4) free steps, then a segment a step down to 2.
            int const max_steps = std::min(4, (my_len + 3) / 4 + std::max(0, my_len - 2));
            std::vector<Direction> path, best_path;
            std::vector<Position> visited{head_pos};
            auto search = [&](auto&& self, Position at, Direction facing, int depth) -> void {
                if (!best_path.empty() && best_path.size() <= path.size()) return;
                for (Direction d : Direction::get_direction_list()) {
                    if (d == facing.get_opposite()) continue;
                    Position nx;
                    if (!graph_step(ct, at, d, nx)) continue;
                    if (std::find(visited.begin(), visited.end(), nx) != visited.end()) continue;
                    Tile const* t = ct.get_tile(nx);
                    if (!t) continue;
                    path.push_back(d);
                    if (nx == crown_target) {
                        if (best_path.empty() || path.size() < best_path.size()) best_path = path;
                    } else if (!t->get_dragon() && depth + 1 < max_steps) {
                        visited.push_back(nx);
                        self(self, nx, d, depth + 1);
                        visited.pop_back();
                    }
                    path.pop_back();
                }
            };
            search(search, head_pos, current_facing, 0);
            if (!best_path.empty()) {
                if (best_path.size() == 1) (g_site = 5001, turn_move)(ct, best_path[0]);
                else (g_site = 5002, turn_moves)(ct, best_path);
                finish_turn(ct);
                continue;
            }
        }

        if (cpu_bail()) continue;
        // -------------------------------------------------------------------
        // 5b. Up-Trade Strike (copied from top-ladder opp: it trades any head
        // that is longer than the attacker, sprinting 2 steps when it has the
        // segment to pay). Enemy lengths are counted from visible parts, so
        // they are lower bounds and the trade is never worse than even. Only
        // expendable dragons strike: a long one is likely our champion.
        // -------------------------------------------------------------------
        if (may_trade_q && my_len >= 2 && my_len <= 5 && !enemies.empty() && !(P.trade_drop_guard && P.trade_strike)) {
            std::vector<std::pair<int, int>> elen;  // (id, visible parts)
            for (auto const& e : enemies) {
                bool found = false;
                for (auto& p : elen) if (p.first == e.id) { p.second++; found = true; break; }
                if (!found) elen.push_back({e.id, 1});
            }
            // Only real up-trades on a dragon that matters for the longest
            // margin: small-for-small trades just burn our growth (Autarky).
            auto vis_len = [&](int id) {
                for (auto const& p : elen) if (p.first == id) return p.second >= 5 ? p.second : 0;
                return 0;
            };
            // Steps follow portals (graph_step): a head just past a portal
            // exit is one step away however far it looks (teleport ambush).
            std::vector<Direction> strike;
            int strike_gain = 1;
            for (Direction d1 : Direction::get_direction_list()) {
                if (d1 == current_facing.get_opposite()) continue;
                Position step1;
                if (!graph_step(ct, head_pos, d1, step1)) continue;
                Tile const* t1 = ct.get_tile(step1);
                if (!t1) continue;
                if (DragonPart const* occ = t1->get_dragon()) {
                    if (occ->get_team() != ct.get_team() && occ->is_head()) {
                        int gain = vis_len(occ->get_id()) - my_len;
                        if (gain > strike_gain) { strike_gain = gain; strike = {d1}; }
                    }
                    continue;
                }
                if (my_len < 3) continue;  // the extra step costs a segment
                for (Direction d2 : Direction::get_direction_list()) {
                    if (d2 == d1.get_opposite()) continue;
                    Position step2;
                    if (!graph_step(ct, step1, d2, step2)) continue;
                    Tile const* t2 = ct.get_tile(step2);
                    DragonPart const* occ = t2 ? t2->get_dragon() : nullptr;
                    if (!occ || occ->get_team() == ct.get_team() || !occ->is_head()) continue;
                    int gain = vis_len(occ->get_id()) - my_len;
                    if (gain > strike_gain) { strike_gain = gain; strike = {d1, d2}; }
                }
            }
            if (!strike.empty()) {
                if (strike.size() == 1) (g_site = 2030, turn_move)(ct, strike[0]);
                else (g_site = 2031, turn_moves)(ct, strike);
                finish_turn(ct);
                continue;
            }
        }

        if (cpu_bail()) continue;
        // -------------------------------------------------------------------
        // 5q. The queen. Long before round 500 it stays nimble: past
        // queen_len_cap it drops its tail as a worker (a 20-60 long queen
        // boxed itself in and shed down to nothing). With an enemy head
        // within queen_escape_reach it runs: the free steps (ceil(L / 4))
        // that end furthest from every enemy head in sight.
        // -------------------------------------------------------------------
        // Enemy heads teammates reported lately that we cannot see ourselves.
        std::vector<EnemyHead> intel_threats;
        if (P.enemy_intel && queen_dragon) {
            for (int i = 0; i < 64; ++i) {
                EnemyIntel const& r = g_intel[static_cast<std::size_t>(i)];
                if (r.pos.x < 0 || round - r.round > P.queen_intel_age || r.len < 2 || ct.get_tile(r.pos)) continue;
                intel_threats.push_back({i, r.pos, r.len, r.round, r.exact});
            }
        }
        // Leash: the queen keeps within queen_leash steps of where she started
        // (test4's and Computers' queens average 6-7 from spawn and live; ours
        // averaged 10.5, used twice the ground and died 17-34 away).
        if (queen_dragon && P.queen_leash > 0) {
            if (g_queen_spawn.x == -1) g_queen_spawn = head_pos;
            if (g_queen_home.empty() || round % 50 == 0)
                pursuit::hunt_field(ChamberWorld{ct}, map_w, map_h, g_queen_spawn, 60, g_queen_home);
        }
        static bool s_prisoner_queen = false;  // a queen that starts long (PD, Autarky, Slithery: in a dead end)
        if (am_queen && round == 0 && my_len > P.queen_nest_max_start) s_prisoner_queen = true;
        // Once the opening has shed her down to nest size she is a queen like
        // any other (Slithery: 26 long at the start, 7-10 long as a worker,
        // boxed in our crowd and dead at r177-418 in 6 of 10 ladder losses).
        if (s_prisoner_queen && round >= 1 && P.prisoner_release_len > 0 && my_len <= P.prisoner_release_len) s_prisoner_queen = false;
        int const queen_cap_until = P.queen_cap_until < 0 ? P.feed_round : P.queen_cap_until;
        int const queen_cap = (queen_quiet_grow || round >= P.queen_final_round || (crown_round > 0 && round >= crown_round) || (P.queen_feed_from > 0 && round >= P.queen_feed_from)) ? 0 : round < queen_cap_until ? std::max(P.queen_len_cap, P.queen_snowball_len) : P.queen_late_cap;
        // Meals (P.queen_meal): through the capped part of the game the queen
        // neither avoids pearls nor forages. She eats the ones that are
        // hers for certain: within queen_meal_reach steps, no enemy head in
        // sight, none reported within queen_meal_clear of her in the last 10
        // rounds. She keeps what she eats (no shed at the cap).
        bool queen_sure_meal = true;
        for (auto const& e : enemies) queen_sure_meal &= !e.is_head;
        for (EnemyIntel const& r : g_intel)
            if (r.pos.x >= 0 && round - r.round <= 10 && torus_dist(head_pos.x, head_pos.y, r.pos.x, r.pos.y, map_w, map_h) <= P.queen_meal_clear) queen_sure_meal = false;
        bool const queen_meals = P.queen_meal && queen_cap > 0;
        // Snowball: early on the queen eats her way to queen_snowball_len (three
        // free steps a turn from 9), pulled harder by the pearls she sees.
        double const queen_hunger_mult = (P.queen_snowball_len > 0 && my_len < P.queen_snowball_len && round < queen_cap_until) ? P.queen_snowball_pull : 1.0;
        // A pocket of the known map (one door) too small for the queen's body.
        auto const queen_pocket_trap = [&](Position land) {
            return !g_pockets.empty() && g_pockets[to_idx(land.x, land.y, map_w)] < my_len + 3;
        };
        // Flight (pursuit.hpp): with a hunter in reach the queen plays its
        // next turns forward against every enemy head it knows of and takes
        // the steps of the line that keeps it clear longest. The nest below
        // reads the same search for each single step (queen_look_weight).
        bool queen_fled = false;
        bool const queen_searching = am_queen && P.queen_search && !s_prisoner_queen && room_traced == my_len;
        pursuit::Result nest_look;
        bool nest_look_ok = false;
        if (queen_searching) {
            std::vector<pursuit::Threat> threats;
            for (EnemyHead const& m : g_enemy_heads)
                if (round - m.round <= P.queen_search_memory)
                    threats.push_back({m.pos, m.whole ? m.len : std::max(m.len, 4), round - m.round});
            if (g_macro.last_enemy_sighting.x != -1 && round - g_macro.last_enemy_round <= P.queen_search_memory &&
                !ct.get_tile(g_macro.last_enemy_sighting))
                threats.push_back({g_macro.last_enemy_sighting, 4, std::min(round - g_macro.last_enemy_round + 1, 3)});
            // Heads the team reported, with their real lengths (out of our sight).
            for (EnemyHead const& h : intel_threats) threats.push_back({h.pos, h.len, round - h.round});
            std::vector<Position> blocked, ally_heads, pearls_seen;
            for (auto const& tile : ct.get_tiles()) {
                DragonPart const* part = tile.get_dragon();
                if (part && part->get_id() != my_id) {
                    blocked.push_back(tile.get_position());
                    if (part->is_head() && part->get_team() == ct.get_team()) ally_heads.push_back(tile.get_position());
                } else if (!part && (poor_end(tile.get_position(), map_w) || queen_dead_end(tile.get_position()))) {
                    blocked.push_back(tile.get_position());  // a dead end is no way out
                } else if (!part && P.queen_portal_tile > 0 && !(tile.get_position() == head_pos) && portal_tile(tile)) {
                    blocked.push_back(tile.get_position());  // nor a portal mouth
                }
                if (tile.has_pearl() && !poor_end(tile.get_position(), map_w)) pearls_seen.push_back(tile.get_position());
            }
            pursuit::Config cfg;
            cfg.room_vs_len = P.flee_room_len;
            cfg.turns = P.queen_search_turns;
            cfg.min_enemy_len = 2;
            // A hunter after a queen spends its whole body, and a pearl on its
            // way pays a step more (v the top three 15 of 28 heads that killed
            // ours came 3-8 steps; the model allowed 3 paid).
            cfg.burst_bonus = P.queen_reach_bonus;
            cfg.max_burst = P.queen_max_burst;
            cfg.free_steps = std::min(3, (my_len + 3) / 4);
            cfg.w_pearl = queen_meals ? 0.0 : (queen_cap <= 0 || my_len < queen_cap + P.queen_cap_slack - 1) ? 400.0 : -200.0;
            if (!g_pockets.empty() && P.queen_trap_weight > 0) {
                cfg.pockets = &g_pockets;
                cfg.trap_size = P.queen_trap_size;
                cfg.w_trap = P.queen_trap_weight;
            }
            if (!g_exits.empty() && P.queen_corridor_penalty > 0) {
                cfg.exits = &g_exits;
                cfg.w_narrow = P.queen_corridor_penalty;
            }
            if (P.queen_leash > 0 && !g_queen_home.empty()) {
                cfg.home = &g_queen_home;
                cfg.leash = P.queen_leash;
                cfg.w_leash = P.queen_leash_flight;
            }
            // Hunted, she runs to her team (alone she was caught by 3-8 heads).
            cfg.w_friend = P.queen_friend_weight;
            if (!threats.empty()) {
                pursuit::Result const fr = pursuit::flee(ChamberWorld{ct}, map_w, map_h, room_body, blocked, ally_heads,
                                                         pearls_seen, threats, cfg);
                if (fr.margin <= P.queen_search_margin && !fr.path.empty()) {
                    g_site = 5104;
                    if (fr.path.size() == 1) turn_move(ct, P.queen_last_check ? queen_safe_step(ct, head_pos, current_facing, fr.path[0], map_w, map_h) : fr.path[0]);
                    else turn_moves(ct, fr.path);
                    g_just_exited_portal_id = -1;
                    finish_turn(ct);
                    queen_fled = true;
                }
            }
            if (!queen_fled && P.queen_look_weight > 0) {
                cfg.first_single = true;
                cfg.paid_steps = 0;
                nest_look = pursuit::flee(ChamberWorld{ct}, map_w, map_h, room_body, blocked, ally_heads, pearls_seen, threats, cfg);
                nest_look_ok = true;
            }
        }
        if (queen_fled) continue;
        // Opening: a 4-long queen gives its rear half to the workforce at once
        // (the top teams' queens split on round 0; ours ate nothing for 50 rounds).
        if (am_queen && !s_prisoner_queen && P.queen_open_split && round <= 1 && my_len == 4 && ct.can_split(2) &&
            split_child_has_exit(ct, my_body.data(), traced, my_len)) {
            g_site = 5100;
            turn_split(ct, 2);
            finish_turn(ct);
            continue;
        }
        if (am_queen && !s_prisoner_queen && !queen_meals && queen_cap > 0 && my_len >= queen_cap + P.queen_cap_slack && my_units < P.max_units &&
            ct.can_split(my_len - queen_cap) && split_child_has_exit(ct, my_body.data(), traced, my_len)) {
            bool near = false;
            for (auto const& e : enemies)
                if (e.is_head && torus_dist(head_pos.x, head_pos.y, e.pos.x, e.pos.y, map_w, map_h) <= 2) near = true;
            if (!near) {
                g_site = 5101;
                turn_split(ct, my_len - queen_cap);
                finish_turn(ct);
                continue;
            }
        }
        if (am_queen && P.queen_escape_reach > 0 && !enemies.empty() && !(P.queen_search && !s_prisoner_queen)) {
            auto enemy_dist = [&](Position q) {
                int best = 99;
                for (auto const& e : enemies)
                    if (e.is_head) best = std::min(best, torus_dist(q.x, q.y, e.pos.x, e.pos.y, map_w, map_h));
                return best;
            };
            int const here = enemy_dist(head_pos);
            if (here <= P.queen_escape_reach) {
                int const reach = std::min(4, (my_len + 3) / 4);
                std::vector<Direction> path, best_path;
                std::vector<Position> tiles;
                int best_val = -1;
                auto on_body = [&](Position q) {
                    for (Position const& bp : my_body_segments) if (bp == q) return true;
                    return false;
                };
                auto search = [&](auto&& self, Position at, Direction facing) -> void {
                    int const k = static_cast<int>(path.size());
                    if (k >= 1) {
                        int const d = enemy_dist(at);
                        int const val = d * 10 + k;
                        if (d > here && val > best_val) {
                            SpaceEvaluation const sp = evaluate_space_safety(ct, at, facing, my_len, my_id, my_tail_pos, map_w, map_h);
                            if (!sp.is_cul_de_sac && !sp.corridor_has_teammate && (sp.can_reach_tail || sp.total_space >= my_len + 6)) {
                                best_val = val;
                                best_path = path;
                            }
                        }
                    }
                    if (k >= reach) return;
                    Tile const* t = ct.get_tile(at);
                    for (Direction d : Direction::get_direction_list()) {
                        if (d == facing.get_opposite()) continue;
                        if (!t || !t->get_edge(d).is_passable() || t->get_edge(d).is_portal() || g_macro.is_kelp(at, d)) continue;
                        Position const nx = at.add_dir(d);
                        Tile const* nt = ct.get_tile(nx);
                        if (!nt || nt->get_dragon() || on_body(nx) || nx == head_pos) continue;
                        if (std::find(tiles.begin(), tiles.end(), nx) != tiles.end()) continue;
                        path.push_back(d);
                        tiles.push_back(nx);
                        self(self, nx, d);
                        path.pop_back();
                        tiles.pop_back();
                    }
                };
                search(search, head_pos, current_facing);
                if (!best_path.empty()) {
                    g_site = 5102;
                    if (best_path.size() == 1) turn_move(ct, best_path[0]);
                    else turn_moves(ct, best_path);
                    g_just_exited_portal_id = -1;
                    finish_turn(ct);
                    continue;
                }
            }
        }

        // Nest: the queen takes the single step that keeps the most open
        // water around it, clear of enemy heads and of our own bodies, and
        // eats what lies on the way (below its cap). No portals, no splits,
        // no dead ends: a living 3-long queen beats every dead one.
        if (am_queen && P.queen_nest && !P.queen_forage && !s_prisoner_queen) {
            std::vector<Position> pearls_seen;
            for (auto const& tile : ct.get_tiles())
                if (tile.has_pearl()) pearls_seen.push_back(tile.get_position());
            bool const hungry = queen_meals ? queen_sure_meal : (queen_cap <= 0 || my_len < queen_cap + P.queen_cap_slack - 1);
            int const meal_reach = queen_meals ? P.queen_meal_reach : 4;
            auto const dir_list = Direction::get_direction_list();
            // Hold (P.queen_hold): with no enemy head in sight and no pearl
            // within queen_hold_meal steps, she laps a 2 x k block of open
            // tiles (2k >= her length + 2, so a pearl spawning on it cannot
            // close the loop) instead of wandering: the block with the fewest
            // open sides that still has two ways off, off every portal
            // mouth. Wandering took her into one-wide corridors, where a
            // teammate or an enemy head coming the other way shut her in
            // (Portals: dead in 8 of 8 local games, 2-3 long, r90-190).
            if (P.queen_hold && cur_head_tile && my_len <= 6 && traced == my_len) {
                bool calm = true;
                for (auto const& e : enemies) calm &= !e.is_head;
                if (hungry)
                    for (Position const& pp : pearls_seen) calm &= torus_dist(head_pos.x, head_pos.y, pp.x, pp.y, map_w, map_h) > P.queen_hold_meal;
                static Position s_hold(-1, -1);
                static bool s_hold_wide = true;
                if (calm) {
                    int const k = std::max(2, (my_len + 3) / 2);
                    auto usable = [&](Position q) {
                        Tile const* t = ct.get_tile(q);
                        if (!t || portal_tile(*t)) return false;
                        DragonPart const* part = t->get_dragon();
                        return !part || part->get_id() == my_id;
                    };
                    auto joined = [&](Position a, Position b) {
                        Tile const* t = ct.get_tile(a);
                        if (!t) return false;
                        for (Direction d : dir_list)
                            if (wrap_pos(a.add_dir(d), map_w, map_h) == b) return t->get_edge(d).is_passable() && !g_macro.is_kelp(a, d);
                        return false;
                    };
                    auto block = [&](Position o, bool wide, std::vector<Position>& out) {
                        out.clear();
                        for (int i = 0; i < k; ++i) out.push_back(wrap_pos(wide ? Position(o.x + i, o.y) : Position(o.x, o.y + i), map_w, map_h));
                        for (int i = k - 1; i >= 0; --i) out.push_back(wrap_pos(wide ? Position(o.x + i, o.y + 1) : Position(o.x + 1, o.y + i), map_w, map_h));
                    };
                    std::vector<Position> ring, best_ring;
                    int best_rank = -100000;
                    for (int wide = 0; wide < 2; ++wide) {
                        for (int oy = head_pos.y - 3; oy <= head_pos.y + 3; ++oy) {
                            for (int ox = head_pos.x - 3; ox <= head_pos.x + 3; ++ox) {
                                block(Position(ox, oy), wide != 0, ring);
                                // Only a block she already stands on: walking to
                                // one picked afresh each turn took her into a
                                // kelp corner on round 5 (Around UNSW, 4 of 4).
                                if (std::find(ring.begin(), ring.end(), head_pos) == ring.end()) continue;
                                bool ok = true;
                                int n = static_cast<int>(ring.size()), near = 99, ways_off = 0;
                                for (int i = 0; i < n && ok; ++i) {
                                    ok = usable(ring[i]) && joined(ring[i], ring[(i + 1) % n]);
                                    near = std::min(near, torus_dist(head_pos.x, head_pos.y, ring[i].x, ring[i].y, map_w, map_h));
                                }
                                if (!ok) continue;
                                for (int i = 0; i < n; ++i) {
                                    Tile const* t = ct.get_tile(ring[i]);
                                    for (Direction d : dir_list) {
                                        Position const q = wrap_pos(ring[i].add_dir(d), map_w, map_h);
                                        if (std::find(ring.begin(), ring.end(), q) != ring.end()) continue;
                                        ways_off += t->get_edge(d).is_passable() && !t->get_edge(d).is_portal() && !g_macro.is_kelp(ring[i], d);
                                    }
                                }
                                if (ways_off < 2) continue;
                                bool const same = s_hold == wrap_pos(Position(ox, oy), map_w, map_h) && s_hold_wide == (wide != 0);
                                // (P.queen_spin: the same tiles every turn, and of the blocks
                                // she stands on the most open one, not the most tucked away.)
                                int const rank = P.queen_spin ? 10 * ways_off + (same ? 1000 : 0) : -10 * ways_off - 4 * near + (same ? 30 : 0);
                                if (rank > best_rank) { best_rank = rank; best_ring = ring; s_hold = wrap_pos(Position(ox, oy), map_w, map_h); s_hold_wide = wide != 0; }
                            }
                        }
                    }
                    if (!best_ring.empty()) {
                        int const n = static_cast<int>(best_ring.size());
                        auto on_body = [&](Position q) { return std::find(my_body.begin(), my_body.begin() + my_len, q) != my_body.begin() + my_len; };
                        Position want(-1, -1);
                        auto at = std::find(best_ring.begin(), best_ring.end(), head_pos);
                        if (at != best_ring.end()) {
                            int const j = static_cast<int>(at - best_ring.begin());
                            for (int step : {1, n - 1}) {
                                Position const q = best_ring[(j + step) % n];
                                Position const q2 = best_ring[(j + 2 * step) % n];
                                Tile const* t2 = ct.get_tile(q2);
                                bool clear = !on_body(q) && t2 && !(t2->get_dragon() && t2->get_dragon()->get_id() != my_id);
                                for (auto const& al : allies)
                                    clear &= !(al.is_head && std::max(std::abs(al.pos.x - q.x), std::abs(al.pos.y - q.y)) <= 1);
                                if (clear) { want = q; break; }
                            }
                        }
                        if (want.x != -1) {
                            for (Direction d : dir_list) {
                                if (!(wrap_pos(head_pos.add_dir(d), map_w, map_h) == want) || d == current_facing.get_opposite() ||
                                    !cur_head_tile->get_edge(d).is_passable() || cur_head_tile->get_edge(d).is_portal()) continue;
                                g_site = 5105;
                                turn_move(ct, d);
                                g_just_exited_portal_id = -1;
                                finish_turn(ct);
                                queen_fled = true;
                                break;
                            }
                        }
                    }
                }
            }
            if (queen_fled) continue;
            double best_score = -1e18;
            int best_i = -1;
            for (int i = 0; i < 4; ++i) {
                Direction const d = dir_list[i];
                if (d == current_facing.get_opposite()) continue;
                if (!cur_head_tile || !cur_head_tile->get_edge(d).is_passable() || cur_head_tile->get_edge(d).is_portal() || g_macro.is_kelp(head_pos, d)) continue;
                Position const nx = head_pos.add_dir(d);
                // A hole or a dead end: the queen cannot shed her way out. Ranked
                // below every other step but above none at all.
                bool const dead_end_step = no_go(nx, d) || queen_dead_end(nx);
                bool const blind_step = !dead_end_step && queen_blind(nx, d);
                Tile const* nt = ct.get_tile(nx);
                if (!nt || nt->get_dragon()) continue;
                int lib = 0, open = 0;
                for (Direction d1 : Direction::get_direction_list()) {
                    if (d1 == d.get_opposite() || !nt->get_edge(d1).is_passable() || nt->get_edge(d1).is_portal()) continue;
                    Position const p1 = nx.add_dir(d1);
                    Tile const* t1 = ct.get_tile(p1);
                    if (!t1 || t1->get_dragon()) continue;
                    ++lib;
                    for (Direction d2 : Direction::get_direction_list()) {
                        if (d2 == d1.get_opposite() || !t1->get_edge(d2).is_passable() || t1->get_edge(d2).is_portal()) continue;
                        Tile const* t2 = ct.get_tile(p1.add_dir(d2));
                        if (t2 && !t2->get_dragon()) ++open;
                    }
                }
                // Room behind the step: free tiles reachable in sight (water
                // beyond our sight counts as a way out). Too little for our
                // body is a trap we seal ourselves into.
                int room = 0;
                {
                    std::vector<Position> seen_q{nx};
                    for (std::size_t qi = 0; qi < seen_q.size() && room < 30; ++qi) {
                        Tile const* tq = ct.get_tile(seen_q[qi]);
                        if (!tq) { room += 4; continue; }
                        ++room;
                        for (Direction dq : Direction::get_direction_list()) {
                            if (!tq->get_edge(dq).is_passable() || tq->get_edge(dq).is_portal()) continue;
                            Position const pq = seen_q[qi].add_dir(dq);
                            if (pq == head_pos) continue;
                            Tile const* tn = ct.get_tile(pq);
                            if (tn && tn->get_dragon()) continue;
                            if (std::find(seen_q.begin(), seen_q.end(), pq) == seen_q.end()) seen_q.push_back(pq);
                        }
                    }
                }
                // A dead end or too little room is taken only when nothing
                // else is left (it still beats the head-shedding fallbacks).
                double sc = 3000.0 * lib + 800.0 * open + 400.0 * std::min(room, 30);
                // No crevices (P.queen_no_crevice): she cannot split her way out,
                // so a tile with kelp on two sides or more, or one way on, is
                // never worth a pearl; the open step wins.
                int nx_sides = 0;
                for (Direction ds : Direction::get_direction_list())
                    nx_sides += nt->get_edge(ds).is_passable() && !nt->get_edge(ds).is_portal() && !g_macro.is_kelp(nx, ds);
                bool const crevice = P.queen_no_crevice && (nx_sides <= 2 || lib <= 1);
                if (crevice) sc -= 150000.0;
                if (lib == 0) sc -= 400000.0;
                if (room < my_len + 3) sc -= 200000.0;
                if (dead_end_step) sc -= 600000.0;
                if (blind_step) sc -= 60000.0;
                for (auto const& e : enemies) {
                    if (!e.is_head) continue;
                    int const ed = torus_dist(nx.x, nx.y, e.pos.x, e.pos.y, map_w, map_h);
                    if (ed <= 1) sc -= 1e6;
                    else if (ed <= 7) sc -= 40000.0 * (8 - ed);
                }
                // Enemies the team reported lately (a long head strikes from
                // beyond our 3 tiles of sight): keep queen_alert_reach away.
                if (g_macro.last_enemy_sighting.x != -1 && round - g_macro.last_enemy_round <= P.queen_alert_age) {
                    int const sd = torus_dist(nx.x, nx.y, g_macro.last_enemy_sighting.x, g_macro.last_enemy_sighting.y, map_w, map_h);
                    if (sd < P.queen_alert_reach) sc -= 6000.0 * (P.queen_alert_reach - sd);
                }
                // Every head the team reported, by how far it can come (its
                // free steps and a burst, plus a step a round since).
                for (EnemyHead const& h : intel_threats) {
                    int const reach = std::min((h.len + 3) / 4 + std::max(0, h.len - 2), 8) + (round - h.round);
                    int const hd = torus_dist(nx.x, nx.y, h.pos.x, h.pos.y, map_w, map_h);
                    if (hd <= reach + 2) sc -= P.queen_intel_weight * (reach + 3 - hd);
                }
                for (auto const& a : allies)
                    if (torus_dist(nx.x, nx.y, a.pos.x, a.pos.y, map_w, map_h) <= 1) sc -= 2500.0;
                // Full: a pearl only makes her longer than she wants to be, and
                // the shed that follows is where she dies (queen_full_pearl_penalty).
                if (!hungry && !queen_meals && nt->has_pearl()) sc -= P.queen_full_pearl_penalty;
                if (hungry) {
                    if (nt->has_pearl() && !crevice) sc += 9000.0 * queen_hunger_mult;
                    int pd = 99;
                    for (Position const& pp : pearls_seen) pd = std::min(pd, torus_dist(nx.x, nx.y, pp.x, pp.y, map_w, map_h));
                    if (pd <= meal_reach) sc += 900.0 * (meal_reach + 1 - pd) * queen_hunger_mult;
                }
                int const ad = g_strat.away_dist_at(nx);
                if (ad >= 0) sc += P.queen_home_pull * std::min(ad, P.queen_home_cap);
                if (P.queen_leash > 0 && !g_queen_home.empty()) {
                    int const hd = g_queen_home[static_cast<std::size_t>(to_idx(nx.x, nx.y, map_w))];
                    if (hd > P.queen_leash) sc -= P.queen_leash_weight * (std::min(hd, 60) - P.queen_leash);
                }
                if (d == current_facing) sc += 200.0;
                if (P.queen_portal_tile > 0 && portal_tile(*nt)) sc -= P.queen_portal_tile;
                // A pocket of the map (one door: sealed by whoever stands in it).
                if (!g_pockets.empty() && P.queen_trap_weight > 0)
                    sc -= P.queen_trap_weight * std::max(0, P.queen_trap_size - g_pockets[to_idx(nx.x, nx.y, map_w)]);
                // A one-wide corridor: our body shuts the way back, anyone coming the other way kills us.
                if (!g_exits.empty() && g_exits[to_idx(nx.x, nx.y, map_w)] <= 2) sc -= P.queen_corridor_penalty;
                // Three turns on from this step (boxed in, or a hunter there first).
                if (nest_look_ok) {
                    double top = -1e18;
                    for (double v : nest_look.first_value) top = std::max(top, v);
                    double const v = nest_look.first_value[i];
                    sc += P.queen_look_weight * ((v < -1e17 ? -2.0e6 : v) - top);
                }
                // A walk on from this step (P.queen_walk moves, kelp and bodies as
                // they will be): a step that runs out sooner than another loses.
                if (P.queen_walk > 0 && P.timed_space > 0)
                    sc -= P.queen_walk_weight * (std::min(P.queen_walk, 14) - walk_depth(wrap_pos(nx, map_w, map_h), d, std::min(P.queen_walk, 14)));
                if (sc > best_score) { best_score = sc; best_i = i; }
            }
            // Nothing but a portal: cross one whose landing we know to be free
            // (it beats shedding our head off).
            if (best_i < 0 && P.queen_nest_portals && cur_head_tile) {
                for (int i = 0; i < 4 && best_i < 0; ++i) {
                    Direction const d = dir_list[i];
                    Position land;
                    if (d == current_facing.get_opposite() || !cur_head_tile->get_edge(d).is_passable() ||
                        !cur_head_tile->get_edge(d).is_portal() || !graph_step(ct, head_pos, d, land)) continue;
                    if (portal_exit_blocked(ct, head_pos, d) || portal_warned(ct, head_pos, d, my_len, map_w, map_h)) continue;
                    if (queen_pocket_trap(land)) continue;
                    best_i = i;
                }
            }
            if (best_i >= 0) {
                g_site = 5103;
                turn_move(ct, P.queen_last_check ? queen_safe_step(ct, head_pos, current_facing, dir_list[best_i], map_w, map_h) : dir_list[best_i]);
                g_just_exited_portal_id = -1;
                finish_turn(ct);
                continue;
            }
        }

        if (cpu_bail()) continue;
        // -------------------------------------------------------------------
        // 5r. A long dragon runs from short heads. The top teams end our
        // champions head-to-head with 2-5 long dragons (32 of our 12+ long
        // dragons in 30 games, a 47 and a 50 among them): with an enemy head
        // able to stand on ours within long_flee_margin turns it plays its
        // next turns forward (pursuit.hpp) and takes its free steps away.
        // -------------------------------------------------------------------
        // Shorter ones too once a head already reaches them (reach rule): one
        // step never gets clear (v122: 80 of 203 rams came after the fallback
        // step with every move in reach), the free steps and a paid one do.
        bool const in_reach_now = reach_rule && P.reach_flee && enemy_reaches(head_pos);
        if (P.long_flee_min_len > 0 && !am_queen && (my_len >= P.long_flee_min_len || in_reach_now) && !feeding) {
            std::vector<pursuit::Threat> threats;
            for (EnemyHead const& m : g_enemy_heads)
                if (round - m.round <= P.long_flee_memory)
                    threats.push_back({m.pos, m.whole ? m.len : std::max(m.len, 4), round - m.round});
            for (EnemyHead const& h : intel_threats)
                if (round - h.round <= P.long_flee_memory) threats.push_back({h.pos, h.len, round - h.round});
            if (!threats.empty()) {
                std::vector<Position> blocked, ally_heads, pearls_seen;
                for (auto const& tile : ct.get_tiles()) {
                    DragonPart const* part = tile.get_dragon();
                    if (part && part->get_id() != my_id) {
                        blocked.push_back(tile.get_position());
                        if (part->is_head() && part->get_team() == ct.get_team()) ally_heads.push_back(tile.get_position());
                    } else if (part && !part->is_head() && room_traced < my_len) {
                        // Our own body beyond the part we could trace stays where it is seen.
                        blocked.push_back(tile.get_position());
                    } else if (!part && poor_end(tile.get_position(), map_w)) {
                        blocked.push_back(tile.get_position());
                    }
                    if (tile.has_pearl() && !poor_end(tile.get_position(), map_w)) pearls_seen.push_back(tile.get_position());
                }
                pursuit::Config cfg;
            cfg.room_vs_len = P.flee_room_len;
                cfg.turns = P.long_flee_turns;
                cfg.min_enemy_len = 2;
                if (queen_dragon) {  // the crowned queen, likewise
                    cfg.burst_bonus = P.queen_reach_bonus;
                    cfg.max_burst = P.queen_max_burst;
                }
                cfg.free_steps = std::min(3, (my_len + 3) / 4);
                if (in_reach_now) cfg.paid_steps = std::clamp(my_len - 4, 0, P.reach_flee_paid);
                cfg.tail_fixed = room_traced < my_len;
                // Clear by two turns is clear enough: past that it eats.
                cfg.margin_cap = 2;
                cfg.w_pearl = P.long_flee_pearl;
                std::vector<Position> body_known(room_body.begin(), room_body.begin() + std::max(1, std::min(room_traced, my_len)));
                if (!g_pockets.empty()) {
                    cfg.pockets = &g_pockets;
                    cfg.trap_size = my_len + 8;
                    cfg.w_trap = P.queen_trap_weight;
                }
                pursuit::Result const fr = pursuit::flee(ChamberWorld{ct}, map_w, map_h, body_known, blocked, ally_heads,
                                                         pearls_seen, threats, cfg);
                if (fr.margin <= P.long_flee_margin && !fr.path.empty()) {
                    g_site = 5200;
                    if (fr.path.size() == 1) turn_move(ct, fr.path[0]);
                    else turn_moves(ct, fr.path);
                    g_just_exited_portal_id = -1;
                    finish_turn(ct);
                    continue;
                }
            }
        }

        if (cpu_bail()) continue;
        // -------------------------------------------------------------------
        // 5c. Denial Sprint: a sprint of k steps costs k - 1 segments, but
        // every pearl on its path is eaten on the way, so a path holding
        // k - 1 pearls is free and one holding more pays. Taken when an
        // enemy head is racing us for one of those pearls (it could reach it
        // as soon as our walk would): we eat it now, it gets nothing. Up to
        // P.denial_sprint_max steps (the old snatch was 2 steps onto a
        // pearl). Never lands next to an enemy head or into a pocket.
        // -------------------------------------------------------------------
        // Since the Slay Queen update the first ceil(L / 4) steps are free.
        int const free_steps = (my_len + 3) / 4;
        // free_sprint_champion: the champion alone where free_sprint is off (Portals).
        bool const free_eat_on = P.free_sprint || (P.free_sprint_champion && am_champion);
        bool const free_multi = free_eat_on && free_steps >= 2;
        if (my_len >= 3 && !feeding && (free_multi || !enemies.empty())) {
            std::vector<Position> racers;  // enemy heads right next to us, not far ones
            for (auto const& e : enemies)
                if (e.is_head && torus_dist(head_pos.x, head_pos.y, e.pos.x, e.pos.y, map_w, map_h) <= 3) racers.push_back(e.pos);
            // Free steps, then a segment a step while 2 remain.
            // Capped: a 55-long champion has 14 free steps, and every path of
            // 14 steps in sight cost it the turn's 100M instructions (two
            // champions died of it against Stockfish).
            int const max_steps = std::min({std::max(P.denial_sprint_max, free_steps), free_steps + my_len - 2, P.sprint_search_depth});
            int sprint_nodes = 0;
            auto paid = [&](int k) { return std::max(0, k - free_steps); };
            std::vector<Direction> best_path, path;
            std::vector<Position> tiles;
            int best_val = 0;
            auto on_body = [&](Position q) {
                for (Position const& bp : my_body_segments) if (bp == q) return true;
                return false;
            };
            // Depth-first over paths of 2..max_steps steps, no portals, no revisits.
            auto search = [&](auto&& self, Position at, Direction facing, int pearls, bool contested) -> void {
                int const k = static_cast<int>(path.size());
                // Worth it only if it pays: a 2-step sprint may break even
                // (it takes a pearl the enemy would get), a longer one must
                // grow us (90 of 97 sprints in 4 games were this, most for
                // nothing but a nearby head).
                bool const free_eat = free_eat_on && paid(k) == 0 && pearls >= 1;
                if (k >= 2 && ((contested && pearls >= paid(k) + (k >= 3 && paid(k) > 0 ? 1 : 0)) || free_eat)) {
                    Position const land = at;
                    bool bad = reach_rule && enemy_reaches(land, 1);  // a sprint is optional: one tile more
                    for (auto const& e : enemies)
                        if (e.is_head && torus_dist(land.x, land.y, e.pos.x, e.pos.y, map_w, map_h) <= 1) bad = true;
                    // The queen lands 3 clear of every enemy head.
                    if (queen_dragon)
                        for (auto const& e : enemies)
                            if (e.is_head && torus_dist(land.x, land.y, e.pos.x, e.pos.y, map_w, map_h) <= 2) bad = true;
                    int const val = 10 * (pearls - paid(k)) + pearls * 3 - k;
                    if (!bad && val > best_val) {
                        SpaceEvaluation const sp = evaluate_space_safety(ct, land, facing, my_len, my_id, my_tail_pos, map_w, map_h);
                        bool const safe = !sp.is_cul_de_sac && !sp.corridor_has_teammate && !cuts_off_ally(ct, land, tiles[k - 2]) &&
                                          (sp.has_portal || sp.can_reach_tail || sp.total_space >= my_len + 6);
                        if (safe) {
                            best_val = val;
                            best_path = path;
                        }
                    }
                }
                if (k >= max_steps || ++sprint_nodes > P.sprint_search_nodes) return;
                Tile const* t = ct.get_tile(at);
                for (Direction d : Direction::get_direction_list()) {
                    if (d == facing.get_opposite()) continue;
                    if (!t || !t->get_edge(d).is_passable() || t->get_edge(d).is_portal() || g_macro.is_kelp(at, d)) continue;
                    Position const nx = at.add_dir(d);
                    Tile const* nt = ct.get_tile(nx);
                    if (!nt || nt->get_dragon() || on_body(nx) || nx == head_pos) continue;
                    if (std::find(tiles.begin(), tiles.end(), nx) != tiles.end()) continue;
                    if (queen_tube(nx, d) || queen_dead_end(nx) || (my_id <= 1 && blind_tube(ct, nx, d))) continue;  // the queen sprints down no dead end
                    bool c = contested;
                    int pe = pearls;
                    if (nt->has_pearl()) {
                        pe++;
                        // Contested: an enemy head would walk onto it before
                        // our walk would (we arrive on step k + 1).
                        for (Position const& r : racers)
                            if (torus_dist(nx.x, nx.y, r.x, r.y, map_w, map_h) < k + 1) c = true;
                    }
                    path.push_back(d);
                    tiles.push_back(nx);
                    self(self, nx, d, pe, c);
                    path.pop_back();
                    tiles.pop_back();
                }
            };
            if ((!racers.empty() || free_multi) && max_steps >= 2)
                search(search, head_pos, current_facing, 0, false);
            if (!best_path.empty()) {
                g_site = 2108;
                turn_moves(ct, best_path);
                finish_turn(ct);
                continue;
            }
        }

        if (cpu_bail()) continue;
        // -------------------------------------------------------------------
        // 5d. Chamber Tactics (see chamber_tactics.hpp): inside a small pocket
        // our own body plugs, loop it and split with one tile to spare
        // (airlock), or eat down a dead-end tube and split the body back out
        // (harpoon), before the space heuristics below panic-split len-2.
        // -------------------------------------------------------------------
        ChamberWorld const chamber_world{ct};
        // Wedged: a long dragon whose head has only a dead end ahead (a
        // starter lying from one dead end to the other, Prisoners Dilemma)
        // sheds 2 off its tail wherever a child born there can walk away, and
        // if the tail is in a dead end too, splits at a segment that has a
        // way out on both halves. The harpoon split it 2 + 11 at the head
        // every third round instead: the 2 died at the wall, 40 pearls eaten
        // by r60 and the team's length never moved.
        if ((P.wedge_split || (P.wedge_mid && my_len >= 6 && round <= P.wedge_mid_until && !am_champion)) && !queen_dragon && !am_king && !feeding && my_len >= 2 && traced >= 2 &&
            my_units < game.get_unit_limit() - 1) {
            auto way_out = [&](Position from, Position door) {
                for (Direction d : Direction::get_direction_list()) {
                    Position x;
                    if (chamber::step(chamber_world, from, d, x) != 1) continue;
                    if (std::find(my_body.begin(), my_body.begin() + my_len, x) != my_body.begin() + my_len) continue;
                    Tile const* xt = ct.get_tile(x);
                    if (!xt || xt->get_dragon()) continue;
                    int pearls = 0;
                    if (chamber::analyze_chamber(ct, chamber_world, x, door, pearls) > chamber::CHAMBER_MAX) return true;
                }
                return false;
            };
            if (!way_out(head_pos, head_pos)) {
                // Inside a dead end with a pearl on the next tile: eat it,
                // whatever the general rules make of that tile. The last tile
                // of a bent tunnel looks like a one-tile hole from the
                // corner, so they refused it, every step was refused, and the
                // boxed-in shed split 2 off a 4-long dragon one pearl early;
                // the head then ate it and died 3 long (Maze v horse: 91
                // such deaths in one game, the same L-shaped tunnel each time).
                bool ate_on = false;
                for (Direction d : Direction::get_direction_list()) {
                    if (!P.wedge_split) break;  // wedge_mid alone: only the mid-body split below
                    Position nx;
                    if (d == current_facing.get_opposite() || !cur_head_tile || !cur_head_tile->get_edge(d).is_passable() ||
                        cur_head_tile->get_edge(d).is_portal() || !graph_step(ct, head_pos, d, nx)) continue;
                    Tile const* nt = ct.get_tile(nx);
                    if (!nt || nt->get_dragon() || !nt->has_pearl()) continue;
                    // A tunnel only (one wide to its tip, all in sight, nobody in it): rooms have their own proofs.
                    PitScan const ahead = scan_pit(ct, nx, d, my_id);
                    if (!ahead.is_pit || ahead.occupied) continue;
                    bool hot = false;  // not onto a tile an enemy head can take first
                    for (auto const& e : enemies)
                        hot |= e.is_head && torus_dist(e.pos.x, e.pos.y, nx.x, nx.y, map_w, map_h) <= 1;
                    if (hot) continue;
                    g_site = 2161;
                    turn_move(ct, d);
                    g_just_exited_portal_id = -1;
                    finish_turn(ct);
                    ate_on = true;
                    break;
                }
                if (ate_on) continue;
                int child = 0;
                if (!P.wedge_split && way_out(my_body[my_len - 1], my_body[my_len - 1])) {
                    // wedge_mid alone: a tail with a way out is the old tunnel rule's business.
                } else if (my_len >= 4 && traced == my_len && way_out(my_body[my_len - 1], my_body[my_len - 1])) {
                    // As late as it can be: every pearl ahead eaten first, and
                    // all but the 2 at the head walk away. Shedding 2 as soon
                    // as we were 4 long left the head to eat the last pearl
                    // and die 3 long (weakhold's edge tunnels v TTT: 59 of
                    // ours died 3 long there, theirs split 3-4 long children
                    // out at the end and lost 2). Now, if the head has no
                    // step left, or the next step is no pearl and takes the
                    // tail off its way out.
                    bool step_left = false, step_eats = false;
                    for (Direction d : Direction::get_direction_list()) {
                        Position nx;
                        if (d == current_facing.get_opposite() || !cur_head_tile || !cur_head_tile->get_edge(d).is_passable() ||
                            !graph_step(ct, head_pos, d, nx)) continue;
                        Tile const* nt = ct.get_tile(nx);
                        if (!nt || nt->get_dragon()) continue;
                        step_left = true;
                        step_eats |= nt->has_pearl();
                    }
                    bool const tail_stays = step_eats || way_out(my_body[my_len - 2], my_body[my_len - 2]);
                    if (!step_left || !tail_stays) child = my_len - 2;
                } else if (my_len >= 6) {
                    int best_off = 99;
                    for (int k = 3; k <= my_len - 3; ++k) {
                        if (my_len - k >= traced) continue;  // out of sight
                        if (!way_out(my_body[my_len - k - 1], my_body[my_len - k - 1]) || !way_out(my_body[my_len - k], my_body[my_len - k])) continue;
                        int const off = std::abs(2 * k - my_len);
                        if (off < best_off) { best_off = off; child = k; }
                    }
                }
                if (child >= 2 && my_len - child >= 2 && ct.can_split(child)) {
                    g_site = 2160;
                    turn_split(ct, child);
                    finish_turn(ct);
                    continue;
                }
            }
        }
        // Rooms (room.hpp): inside a one-door looped pocket, take only moves
        // (or a split) that keep a proven way back out.
        bool const nest_queen = am_queen && P.queen_nest && !P.queen_forage && !s_prisoner_queen;
        if (!feeding && P.rooms && !nest_queen) {
            chamber::g_tip_keep2 = P.tip_keep2;
            room::g_split_first = P.room_split_first;
            room::g_progress = P.room_progress;
            room::Decision const rd = room::plan(ct, chamber_world, room_body.data(), room_traced, my_len);
            if (rd.kind == room::Decision::SPLIT) {
                g_site = 2126;
                turn_split(ct, rd.child);
                finish_turn(ct);
                continue;
            }
            if (rd.kind == room::Decision::MOVE && !no_go(head_pos.add_dir(rd.dir), rd.dir)) {
                g_site = 2131;
                turn_move(ct, rd.dir);
                g_just_exited_portal_id = -1;
                finish_turn(ct);
                continue;
            }
        }
        // No tunnel plan for a queen, in the nest or out of it: the harpoon
        // leaves the head behind, and the head is the queen (Slithery: our
        // 26-long starter queen harpooned a dead end at round 79 in two
        // ladder games and died there 2 long).
        if (!feeding && !queen_body && !late_long) {
            chamber::Decision const cd = chamber::plan(ct, chamber_world, P.chamber_airlock, P.tunnel_min_pearls,
                                                       room_body.data(), room_traced);
            if (cd.kind == chamber::Decision::SPLIT) {
                g_site = 2141;
                turn_split(ct, cd.child);
                finish_turn(ct);
                continue;
            }
            if (cd.kind == chamber::Decision::MOVE && !no_go(head_pos.add_dir(cd.dir), cd.dir)) {
                g_site = 2146;
                turn_move(ct, cd.dir);
                g_just_exited_portal_id = -1;
                finish_turn(ct);
                continue;
            }
        }

        // Guards: the queen_guards short dragons nearest our queen (as far as
        // each can see the others) keep queen_guard_dist from her, and go to
        // meet the enemy head nearest her; 5t trades into it once in reach.
        bool am_guard = false;
        Position guard_goal(-1, -1);
        Position phalanx_spot(-1, -1);  // two tiles ahead of the queen's head (queen_guard_phalanx)
        if (P.queen_guard_phalanx)
            for (auto const& a : allies)
                if (a.is_head && a.id <= 1) {
                    Position f = a.pos.add_dir(a.dir).add_dir(a.dir);
                    phalanx_spot = Position(((f.x % map_w) + map_w) % map_w, ((f.y % map_h) + map_h) % map_h);
                }
        bool const sos_mode = sos_heard && P.queen_sos_guards > 0;
        if (P.queen_guards > 0 && P.queen_rules && !queen_dragon && !am_king && !am_champion && !feeding && my_units >= P.queen_guard_min_units &&
            queen_at.x != -1 && my_len <= (sos_mode ? P.queen_sos_max_len : P.queen_guard_max_len)) {
            int const dq = torus_dist(head_pos.x, head_pos.y, queen_at.x, queen_at.y, map_w, map_h);
            if (dq <= (sos_mode ? P.queen_sos_range : P.queen_guard_range)) {
                int nearer = 0;
                for (auto const& a : allies) {
                    if (!a.is_head || a.id <= 1) continue;
                    int const da = torus_dist(a.pos.x, a.pos.y, queen_at.x, queen_at.y, map_w, map_h);
                    if (da < dq || (da == dq && a.id < my_id)) ++nearer;
                }
                am_guard = nearer < (sos_mode ? P.queen_sos_guards : P.queen_guards);
            }
            if (am_guard) {
                int best = (sos_mode ? P.queen_sos_range : P.queen_guard_range) + 1;
                for (auto const& e : enemies) {
                    if (!e.is_head) continue;
                    int const d = torus_dist(e.pos.x, e.pos.y, queen_at.x, queen_at.y, map_w, map_h);
                    if (d < best) best = d, guard_goal = e.pos;
                }
                for (EnemyIntel const& r : g_intel) {
                    if (r.pos.x < 0 || round - r.round > 3 || ct.get_tile(r.pos)) continue;
                    int const d = torus_dist(r.pos.x, r.pos.y, queen_at.x, queen_at.y, map_w, map_h);
                    if (d < best) best = d, guard_goal = r.pos;
                }
            }
        }
        if (am_guard)
            std::snprintf(g_role_tag, sizeof g_role_tag, "role:guard L%d cl%d ch%d", my_len, champ_heard ? g_champ.len : 0,
                          champ_heard ? round - g_champ.round : -1);

        if (cpu_bail()) continue;
        // -------------------------------------------------------------------
        // 6. Adaptive Direction Scoring & Micro-Navigation
        // -------------------------------------------------------------------
        // Hunting walks the real way to its target (pursuit.hpp): through
        // portals and round kelp, over the whole map as remembered.
        bool const assassin_walk = g_long_enemy.pos.x != -1 && round - g_long_enemy.round <= hunt_age &&
            assassin && g_long_enemy.len >= my_len + P.trade_up_gain;
        Position const hunt_goal = crown_target.x != -1 ? crown_target : (assassin_walk ? g_long_enemy.pos : Position(-1, -1));
        if (P.hunt_paths && hunt_goal.x != -1 && (!(hunt_goal == g_hunt_field_target) || round - g_hunt_field_round >= 8)) {
            pursuit::hunt_field(ChamberWorld{ct}, map_w, map_h, hunt_goal, 80, g_hunt_field);
            g_hunt_field_target = hunt_goal;
            g_hunt_field_round = round;
        }
        auto hunt_dist = [&](Position from, Position target) {
            if (P.hunt_paths && target == g_hunt_field_target && !g_hunt_field.empty()) {
                int const d = g_hunt_field[to_idx(from.x, from.y, map_w)];
                if (d < pursuit::detail::FAR) return d;
            }
            return torus_dist(from.x, from.y, target.x, target.y, map_w, map_h);
        };

        std::array<MoveCandidate, 4> moves;
        auto const dir_list = Direction::get_direction_list();
        Position chosen_pearl_target(-1, -1);

        int non_portal_exits_now = 0;
        for (Direction d : dir_list) {
            if (d == current_facing.get_opposite()) continue;
            if (cur_head_tile && !cur_head_tile->get_edge(d).is_passable()) continue;
            if (cur_head_tile && cur_head_tile->get_edge(d).is_portal()) continue;
            if (g_macro.is_kelp(head_pos, d)) continue;

            Position p = head_pos.add_dir(d);
            Tile const* t = ct.get_tile(p);
            if (!t || !t->get_dragon()) non_portal_exits_now++;
        }

        // Wingman (2d): allied heads squared up to an enemy head (a trade
        // coming). A short dragon stops spreading from them and closes on the
        // drops (see Profile::wingman).
        bool const wingman = P.wingman && my_len < P.wingman_max_len && !am_king && !am_champion && !feeding &&
                             !(P.survive_units > 0 && my_units <= P.survive_units && round >= P.survive_from_round);
        std::vector<std::pair<Position, Position>> engaged;  // (ally head, enemy head)
        if (wingman) {
            for (auto const& a : allies) {
                if (!a.is_head) continue;
                for (auto const& e : enemies)
                    if (e.is_head && torus_dist(a.pos.x, a.pos.y, e.pos.x, e.pos.y, map_w, map_h) <= P.wingman_engage) {
                        engaged.push_back({a.pos, e.pos});
                        break;
                    }
            }
        }
        auto is_engaged = [&](Position const& p) {
            for (auto const& g : engaged) if (g.first == p) return true;
            return false;
        };

        // Early fan-out vector (see 6c): sum of (me - ally head), weighted by closeness.
        int disperse_x = 0, disperse_y = 0;
        // Trauma only (316559: coverage r300 30% vs 54%, n 10 vs 30): the
        // general version was 24W vs 26W over 40 seeds (Slithery 0/4 vs 3/4).
        if (P.fan_out && (g_strat.on_map("trauma") ? round <= 150 : round < P.feed_round) && !feeding && !am_king) {
            for (auto const& a : allies) {
                if (!a.is_head || is_engaged(a.pos)) continue;
                int dx = head_pos.x - a.pos.x, dy = head_pos.y - a.pos.y;
                if (dx > map_w / 2) dx -= map_w; else if (dx < -map_w / 2) dx += map_w;
                if (dy > map_h / 2) dy -= map_h; else if (dy < -map_h / 2) dy += map_h;
                int const d = std::abs(dx) + std::abs(dy);
                if (d == 0 || d > P.fan_out_radius) continue;
                int const sgx = (dx > 0) - (dx < 0), sgy = (dy > 0) - (dy < 0);
                disperse_x += sgx * (7 - d);
                disperse_y += sgy * (7 - d);
            }
        }

        // Airlocks (P.pocket_airlock). A pocket sealed by kelp and reached only
        // through a portal has a tooth at each mouth: a tile with the portal
        // on one side and one way on by foot. Whoever lands on a tooth has
        // that one tile to step to, and whoever walks onto one has only the
        // portal. On Queen of Spades (two 16-tile pockets, the richest water
        // on the map) 32 of our 38 own-move deaths a game were in or at the
        // pockets, 20 of them heads on the 8 portal tiles: arrivals whose one
        // tile was taken by whoever farmed inside, and farmers that walked
        // onto a tooth for its pearl and found a teammate's head on their
        // landing. On the ladder we lost 23 a game on those tiles, opponents 4.
        //   inside a pocket: never into a one-tile nook; onto a tooth, or the
        //     tile before one, only when nothing else is left (then out);
        //   outside: the same for the tooth a pocket's way out lands on and
        //     the tile before it. The way in is the pair's other mouth.
        // 0: no airlock tile, 1: the tile before a tooth, 2: a tooth, 3: a nook in a pocket.
        auto foot_ways = [&](Position p, int& portals, int& walks, Direction& portal_dir) -> bool {
            portals = walks = 0;
            Tile const* t = ct.get_tile(p);
            if (!t) return false;
            for (Direction d : dir_list) {
                if (!t->get_edge(d).is_passable() || g_macro.is_kelp(p, d)) continue;
                if (t->get_edge(d).is_portal()) { ++portals; portal_dir = d; }
                else ++walks;
            }
            return true;
        };
        auto pocket_tooth = [&](Position p, bool inside) -> bool {  // a tooth of a pocket (inside), or the one its way out lands on
            int np = 0, nw = 0;
            Direction pd = Direction::NORTH;
            if (!foot_ways(p, np, nw, pd) || np < 1 || nw != 1) return false;
            if (inside) return g_strat.portal_pocket(p.x, p.y);
            Position land;
            return graph_step(ct, p, pd, land) && g_strat.portal_pocket(land.x, land.y);
        };
        bool const in_portal_pocket = g_strat.portal_pocket(head_pos.x, head_pos.y);
        bool const on_tooth = pocket_tooth(head_pos, in_portal_pocket);
        auto airlock_tile = [&](Position n) -> int {
            if (!g_strat.map_known()) return 0;  // pockets are read off the map
            if (!in_portal_pocket && !(P.pocket_airlock & 8)) return 0;
            if (pocket_tooth(n, in_portal_pocket)) return (!in_portal_pocket || (P.pocket_airlock & 2)) ? 2 : 0;
            int np = 0, nw = 0;
            Direction pd = Direction::NORTH;
            if (!foot_ways(n, np, nw, pd)) return 0;
            if (in_portal_pocket && np == 0 && nw == 1) return (P.pocket_airlock & 1) ? 3 : 0;
            if (on_tooth) return 0;  // just through: the tile before the tooth is ours to take
            if (in_portal_pocket && !(P.pocket_airlock & 4)) return 0;
            Tile const* t = ct.get_tile(n);
            for (Direction d : dir_list) {
                if (!t->get_edge(d).is_passable() || t->get_edge(d).is_portal() || g_macro.is_kelp(n, d)) continue;
                if (pocket_tooth(n.add_dir(d), in_portal_pocket)) return 1;
            }
            return 0;
        };
        // A room (one door, a loop, all in sight) the room planner proves a way back out of after
        // the step (room::entry_pearls >= 0): such a step is no dead end for the tunnel rules.
        auto room_proven = [&](Position n) -> bool {
            if (!P.rooms || am_king || turn_ms() > P.cpu_soft_ms) return false;
            Position const q = wrap_pos(n, map_w, map_h);
            if (!room::is_entry(ct, chamber_world, head_pos, q)) return false;
            return room::entry_pearls(ct, chamber_world, room_body.data(), room_traced, my_len, q, P.room_harvest_min_pearls) >= 0;
        };
        int safe_forward_move_count = 0;

        // Nothing of ours in sight: walk to the nearest fountain we know of.
        // Not the King (it grazes open water) nor a feeder (it has a goal).
        bool const seek_fountain = P.fountain_pull > 0 && !g_fountains.empty() && my_voronoi_pearls.empty() &&
                                   !feeding && !am_king;
        // Scarce maps (P.fountain_scarce_mult): the pull to a known refill
        // spot grows up to that many times where the ground we have seen
        // holds almost no other spawner. Seen tiles count twice (the map's
        // other half is their mirror image) and the full factor needs most
        // of the map seen: until then exploring comes first. With a strong
        // pull everywhere the dragons stopped exploring (ladder maps 63-73).
        double fountain_scale = 1.0;
        if (seek_fountain && P.fountain_scarce_mult > 1.0) {
            int seen = 0, spawners = 0;
            int const total = map_w * map_h;
            for (int t = 0; t < total; ++t) {
                if (g_macro.last_seen_round[t] < 0) continue;
                ++seen;
                spawners += g_macro.is_spawner[t] != 0;
            }
            for (Fountain const& f : g_fountains) spawners -= g_macro.is_spawner[to_idx(f.pos.x, f.pos.y, map_w)] != 0;
            double const explored = std::clamp((2.0 * seen / total - P.fountain_scarce_explored) / std::max(1e-6, 1.0 - P.fountain_scarce_explored), 0.0, 1.0);
            double const density = seen > 0 ? std::max(0, spawners) / static_cast<double>(seen) : 1.0;
            double const barren = std::clamp(1.0 - density / P.fountain_scarce_density, 0.0, 1.0);
            fountain_scale = 1.0 + (P.fountain_scarce_mult - 1.0) * explored * barren;
        }

        // Frontier scouting (Trophy only: there our coverage stalls ~46% while
        // the opp maps 93%; general version was neutral elsewhere, c50).
        // Scouting pauses while an enemy head is in view (don't walk the
        // frontier into a trade).
        // Everywhere (P.frontier_everywhere): Trolley Problem v aAah, our four starters sat by
        // their spawn for 75 rounds (4 pearls to 41) with nothing in sight to pull them out.
        bool const frontier_scout = g_strat.on_map("trophy") || P.frontier_everywhere;
        bool enemy_head_seen = false;
        for (auto const& e : enemies) enemy_head_seen |= e.is_head;
        // Dead zone: nothing that may hold pearls within value_zone steps
        // (a region seen and found empty). Only there does the value pull
        // steer: everywhere, it overrode the planner and halved the pearls
        // eaten in the first 100 rounds on Devil.
        int const head_value_d = find_value_dist(ct, head_pos, map_w, map_h);
        bool const in_dead_zone = P.value_pull > 0 && my_voronoi_pearls.empty() && !feeding &&
                                  head_value_d >= P.value_zone;
        // Contested ground: with an enemy head within 4 every pearl here is
        // one it may take, so pearls pull harder (it loses what we eat).
        double pearl_mult = 1.0;
        for (auto const& e : enemies)
            if (e.is_head && torus_dist(head_pos.x, head_pos.y, e.pos.x, e.pos.y, map_w, map_h) <= 4) pearl_mult = P.contested_pearl_boost;

        // Ouroboros coil: distance to our tail on the move graph, so the coil
        // may run through a portal pair (a portal loop of C tiles holds a body
        // of up to C - 1: the tail must clear before the head arrives).
        if (ouroboros) graph_distances(ct, coil_target, 40, map_w, map_h);

        // The King's flood must see past its own length + margin to call water open.
        int const space_cap = am_king ? std::max(60, my_len + P.king_space_margin + 1) : 60;

        for (size_t i = 0; i < 4; ++i) {
            Direction dir = dir_list[i];
            moves[i].dir = dir;

            if (dir == current_facing.get_opposite()) {
                moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                continue;
            }
            if (cur_head_tile && !cur_head_tile->get_edge(dir).is_passable()) {
                moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                continue;
            }
            if (g_macro.is_kelp(head_pos, dir)) {
                moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                continue;
            }
            // Never onto a tile beside our queen's head: two of ours there
            // and a wall box it in, and its last step is into the kelp (the
            // 7b penalty is soft and feeders skip it: Portals, ladder).
            // Her spin is a wall (P.queen_wall): a small queen laps a 2 x 2 or
            // 2 x 3 block, so every tile touching her head, corners included,
            // is hers. Nobody steps there while another step exists.
            if (P.queen_wall && our_queen_seen.x != -1 && my_id > 1 && !(cur_head_tile && cur_head_tile->get_edge(dir).is_portal())) {
                Position const wq = head_pos.add_dir(dir);
                int wdx = std::abs(wq.x - our_queen_seen.x), wdy = std::abs(wq.y - our_queen_seen.y);
                wdx = std::min(wdx, map_w - wdx);
                wdy = std::min(wdy, map_h - wdy);
                if (std::max(wdx, wdy) <= 1) {
                    moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                    moves[i].hole = true;
                    continue;
                }
            }
            if (P.queen_berth && our_queen_seen.x != -1 && !(cur_head_tile && cur_head_tile->get_edge(dir).is_portal()) &&
                torus_dist(head_pos.add_dir(dir).x, head_pos.add_dir(dir).y, our_queen_seen.x, our_queen_seen.y, map_w, map_h) <= P.queen_berth_dist) {
                moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                continue;
            }

            if (reach_rule && !feeding && !(cur_head_tile && cur_head_tile->get_edge(dir).is_portal()) &&
                enemy_reaches(head_pos.add_dir(dir))) {
                moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                continue;
            }

            // Portal Right-of-Way
            if (cur_head_tile && cur_head_tile->get_edge(dir).is_portal()) {
                int pid = cur_head_tile->get_edge(dir).get_portal_id();
                if (g_macro.bad_portals[pid & 0xFF]) {
                    moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                    continue;
                }

                bool ally_has_right_of_way = false;
                for (const auto& a : allies) {
                    if (a.is_head && a.id < my_id && torus_dist(head_pos.x, head_pos.y, a.pos.x, a.pos.y, map_w, map_h) <= 2) {
                        ally_has_right_of_way = true;
                        break;
                    }
                }
                if (ally_has_right_of_way && non_portal_exits_now > 0) {
                    moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                    continue;
                }

                if (portal_exit_blocked(ct, head_pos, dir)) {
                    moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                    continue;
                }
                // Through only on a clear echo from the beam we cast here
                // last turn (the fallback still takes it with nothing else).
                // (With no other way on there is nothing to wait for: a 4+
                // long dragon on a pocket's tooth shed here to stand still
                // for the echo, 23 times a game on Queen of Spades, and the
                // head piece went on alone or not at all. An echo that
                // struck something still holds it. Never the queen.)
                bool const committed = (P.pocket_airlock & 16) && non_portal_exits_now == 0 && !queen_dragon &&
                                       !(g_probe_state == 2 && g_probe.dir == dir);
                if (P.portal_probe && !committed && !(g_probe_state == 1 && g_probe.dir == dir)) {
                    moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                    continue;
                }
                moves[i].enters_portal = true;
                moves[i].bad_portal = portal_warned(ct, head_pos, dir, my_len, map_w, map_h);
            }

            // Where the head really ends up (a portal's exit on a known map).
            Position nxt = head_pos.add_dir(dir);
            bool const portal_landing_known = moves[i].enters_portal && graph_step(ct, head_pos, dir, nxt);
            // The queen never crosses into a pocket too small for her (the
            // nest refuses it; this code took it when the nest found no step:
            // Portals queens landed in 1-tile cells and 2x2 rooms and died).
            if (queen_dragon && portal_landing_known && queen_pocket_trap(nxt)) {
                moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                continue;
            }
            // No portal that lands beside our queen: she cannot see us
            // coming through it, and a 2-3 long queen shut in by a teammate
            // has nothing to shed (Portals: boxed by our own heads in 6 of 8
            // local games, each 2-3 long with no move left).
            if (P.ally_portal_ban && !queen_dragon && !feeding && portal_landing_known && queen_at.x != -1 &&
                torus_dist(nxt.x, nxt.y, queen_at.x, queen_at.y, map_w, map_h) <= P.queen_yield_reach) {
                moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                continue;
            }
            if (P.no_holes && round < 498 && portal_landing_known && portal_cell(nxt, map_w)) {
                moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                moves[i].hole = true;
                continue;
            }

            if (!moves[i].enters_portal) {
                bool hits_self = false;
                for (Position const& bp : my_body_segments) {
                    if (nxt == bp) { hits_self = true; break; }
                }
                if (hits_self) {
                    moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                    continue;
                }

                Tile const* nxt_tile = ct.get_tile(nxt);
                DragonPart const* occupant = nxt_tile ? nxt_tile->get_dragon() : nullptr;

                if (occupant) {
                    if (occupant->get_team() == ct.get_team() || !occupant->is_head()) {
                        moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                        continue;
                    } else {
                        bool const strike_king = striking && occupant->get_id() == enemy_king_id;
                        // Only a trade that pays (hunt_target): otherwise the
                        // drops go to their nearest head.
                        bool worth = strike_king;
                        for (auto const& e : enemies)
                            if (e.is_head && e.id == occupant->get_id()) worth = worth || hunt_target(e);
                        if (may_trade_q && (my_len <= 3 || strike_king || assassin) && worth &&
                            (occupant->get_id() >= 4 || round <= 430 || strike_king)) {
                            moves[i].score = 120000.0;
                            safe_forward_move_count++;
                            continue;
                        } else {
                            moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                            continue;
                        }
                    }
                }

                if (P.pocket_airlock && !feeding) {
                    int const airlock = airlock_tile(nxt);
                    if (airlock == 3) {
                        moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                        moves[i].hole = true;
                        continue;
                    }
                    if (airlock > 0) moves[i].score_bonus -= airlock == 2 ? 400000.0 : 200000.0;
                }
                if (no_go(nxt, dir)) {
                    moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                    moves[i].hole = true;
                    continue;
                }
                // Not into a one-wide corridor with a teammate's head coming the
                // other way (P.corridor_head_on): walking it from the step, the
                // first thing met before any junction is that head. Neither
                // can turn or pass; whoever moves second has no step and dies
                // (about 18 a game: 2-3 long, an allied head ahead, kelp on
                // both sides). Both hold back, so neither goes in.
                if (P.corridor_head_on && !feeding && !moves[i].enters_portal && nxt_tile && !nxt_tile->get_dragon()) {
                    Position at = nxt, from = head_pos;
                    bool head_on = false;
                    for (int step_i = 0; step_i < 6; ++step_i) {
                        Tile const* t = ct.get_tile(at);
                        if (!t) break;
                        if (DragonPart const* part = t->get_dragon()) {
                            head_on = part->get_id() != my_id && part->get_team() == ct.get_team() && part->is_head();
                            break;
                        }
                        int ways = 0;
                        Position onward = at;
                        bool portal = false;
                        for (Direction d2 : Direction::get_direction_list()) {
                            if (!t->get_edge(d2).is_passable() || g_macro.is_kelp(at, d2)) continue;
                            if (t->get_edge(d2).is_portal()) { portal = true; continue; }
                            Position const n2 = wrap_pos(at.add_dir(d2), map_w, map_h);
                            if (n2 == from) continue;
                            ++ways;
                            onward = n2;
                        }
                        if (portal || ways != 1) break;  // a junction, a dead end or a portal mouth: not a plain corridor
                        from = at;
                        at = onward;
                    }
                    if (head_on) {
                        moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                        continue;
                    }
                }
                // Not into a closed region a teammate's head is already in or
                // beside (P.no_follow_dead_end): two of ours in one dead end
                // block each other's way back. Closed: under no_follow_cap
                // free tiles, no portal, all in sight.
                // (Only a child in its first no_follow_age turns, when set: the
                // teammate in there is the parent it was just split from. For
                // every dragon the rule kept workers out of pockets that hold
                // the pearls: Queen of Spades 3-9, units at r100 9.8 v 13.7.)
                if (P.no_follow_dead_end && (P.no_follow_age <= 0 || (g_born_child && static_cast<int>(g_body_trail.size()) <= P.no_follow_age)) &&
                    !feeding && !moves[i].enters_portal && nxt_tile && !nxt_tile->get_dragon()) {
                    std::vector<Position> region{nxt};
                    bool open = false;
                    for (std::size_t qi = 0; qi < region.size() && !open; ++qi) {
                        if (static_cast<int>(region.size()) >= P.no_follow_cap) { open = true; break; }
                        Tile const* t = ct.get_tile(region[qi]);
                        if (!t) { open = true; break; }
                        for (Direction d2 : Direction::get_direction_list()) {
                            if (!t->get_edge(d2).is_passable() || g_macro.is_kelp(region[qi], d2)) continue;
                            if (t->get_edge(d2).is_portal()) { open = true; break; }
                            Position const n2 = wrap_pos(region[qi].add_dir(d2), map_w, map_h);
                            if (n2 == head_pos) continue;
                            Tile const* t2 = ct.get_tile(n2);
                            if (!t2) { open = true; break; }
                            if (t2->get_dragon() || std::find(region.begin(), region.end(), n2) != region.end()) continue;
                            region.push_back(n2);
                        }
                    }
                    if (!open && static_cast<int>(region.size()) < P.no_follow_cap) {
                        bool crowded = false;
                        for (auto const& al : allies) {
                            if (!al.is_head) continue;
                            for (Position const& q : region)
                                if (torus_dist(al.pos.x, al.pos.y, q.x, q.y, map_w, map_h) <= 1) { crowded = true; break; }
                            if (crowded) break;
                        }
                        if (crowded) {
                            moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                            continue;
                        }
                    }
                }
                if (queen_blind(nxt, dir)) {
                    moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                    continue;
                }
                SpaceEvaluation safety = evaluate_space_safety(ct, nxt, dir, my_len, my_id, my_tail_pos, map_w, map_h, space_cap);
                if (safety.corridor_has_teammate) {
                    moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                    continue;
                }
                // A dead-end branch of the map itself, deeper than where we
                // stand: it forks and runs on beyond our sight, but it only
                // ends (2-3 long dragons walked into Schooltime's and died at
                // the far end, ~100 a game).
                // (Always for a queen: it cannot split its way back out of a dead end.)
                if ((P.map_dead_ends || queen_body) && !g_dead_depth.empty() && !safety.is_cul_de_sac) {
                    int const dn = g_dead_depth[to_idx(nxt.x, nxt.y, map_w)];
                    if (dn > 0 && dn > g_dead_depth[head_idx]) {
                        safety.is_cul_de_sac = true;
                        safety.pit_depth = std::max(safety.pit_depth, 1);
                    }
                }
                moves[i].soft_space = safety.total_space;
                moves[i].soft_dead_end = safety.is_cul_de_sac;

                // Long Dragons NEVER enter cul-de-sacs (unless the map profile
                // harvests pits: eat the dead end, then split out of it)
                // Endgame horizon: the score is the longest dragon at the last
                // round, so a pit or pocket is only a trap if we reach its end
                // before the game does. Late on, long dragons found every move
                // "unsafe" and evasion-split 2 segments off the head (server
                // peak->final: Trophy 16->14, Portals 13->10, Trauma 13->11).
                int const rounds_left = 499 - round;
                bool const outlives_game = rounds_left <= 25 &&
                    (safety.is_cul_de_sac ? safety.pit_depth >= rounds_left + 2 : safety.total_space >= rounds_left + 2);
                bool pit_harvest = false;
                // Rotation: a split child stays out of dead ends until it has
                // walked a few turns past its own length. A harpoon's child
                // is born on the tunnel mouth facing out, and where two
                // tunnels face each other that is straight into the other
                // one: it harpooned there, its child came back, and the pair
                // hogged both tunnels (and the path past them) all game.
                // Leaving lets others take a turn and the child split out.
                bool const fresh_child = g_born_child &&
                    static_cast<int>(g_body_trail.size()) < std::max(my_len, 4) + P.tunnel_cooldown;
                // Proven trench: a dead end this dragon has watched spawn
                // trench_good_events pearls, or (what a new-born child can see at
                // once) with trench_good_spawners tiles counting down or stocked,
                // keeps paying: go in every time, fresh child or not. On Autarky
                // half the map's pearls spawn in four such trenches; the top teams
                // entered 90 times a game to our 29.
                bool proven_trench = false;
                if (safety.is_cul_de_sac && (P.trench_good_events > 0 || P.trench_good_spawners > 0)) {
                    int events = 0, spawners = 0, seen_n = 0;
                    Position stack[16];
                    Position seen_t[16];
                    int sp = 0;
                    stack[sp++] = nxt;
                    seen_t[seen_n++] = nxt;
                    while (sp > 0) {
                        Position const at = stack[--sp];
                        Tile const* tt = ct.get_tile(at);
                        if (!tt) continue;
                        int const ai = to_idx(at.x, at.y, map_w);
                        events += g_spawn_events[ai];
                        if (tt->has_pearl() || tt->get_pearl_time() >= 0) ++spawners;
                        for (Direction d2 : Direction::get_direction_list()) {
                            if (!tt->get_edge(d2).is_passable() || tt->get_edge(d2).is_portal() || g_macro.is_kelp(at, d2)) continue;
                            Position q = at.add_dir(d2);
                            q = Position(((q.x % map_w) + map_w) % map_w, ((q.y % map_h) + map_h) % map_h);
                            if (q == head_pos) continue;
                            bool dup = false;
                            for (int k = 0; k < seen_n && !dup; ++k) dup = seen_t[k] == q;
                            if (dup || seen_n >= 16) continue;
                            seen_t[seen_n++] = q;
                            stack[sp++] = q;
                        }
                    }
                    proven_trench = seen_n < 16 && ((P.trench_good_events > 0 && events >= P.trench_good_events) ||
                                                    (P.trench_good_spawners > 0 && spawners >= P.trench_good_spawners));
                    if (proven_trench) {
                        bool known = false;
                        for (TrenchMemo const& tm : g_trenches) known |= tm.first == nxt;
                        if (!known && g_trenches.size() < 8) g_trenches.push_back({nxt, round});
                    }
                }
                if (fresh_child && !proven_trench && !room_proven(nxt) && non_portal_exits_now > 1 && (safety.is_cul_de_sac || blind_tube(ct, nxt, dir))) {
                    moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                    continue;
                }
                if (safety.is_cul_de_sac && P.pit_harvest_min_pearls > 0 && my_len >= 3 &&
                    ct.get_unit_count() < game.get_unit_limit()) {
                    // Already inside a corridor: finish the job.
                    double const need = non_portal_exits_now <= 1 ? 1.0 : P.pit_harvest_min_pearls;
                    pit_harvest = g_strat.pit_pearls(head_pos, dir) >= need;
                    // Deciding to enter (not already inside): only an empty pit,
                    // and only if the pearls lying in it now bring us to 4 so we
                    // can split out at the end instead of dying there.
                    if (pit_harvest && non_portal_exits_now > 1) {
                        PitScan const pit = scan_pit(ct, nxt, dir, my_id);
                        if (pit.is_pit && (pit.occupied || my_len + pit.pearls < 4)) pit_harvest = false;
                    }
                }
                // Harpoon: a long dragon may walk into a one-wide dead end
                // rich enough to pay for leaving a 2-long head behind (5d).
                if (am_king || queen_body || late_long) pit_harvest = false;
                if (safety.is_cul_de_sac && !pit_harvest && !am_king && !queen_body && !late_long &&
                    chamber::harpoon_entry_ok(ct, chamber_world, head_pos, nxt, P.harpoon_min_pearls)) {
                    pit_harvest = true;
                }
                // Tunnels (one-wide dead ends): in L long with P pearls to eat,
                // the harpoon (5d) leaves a 2-long head at the end and the body
                // reverses out L + P - 2 long (eating the respawns behind it on
                // the way). Worth it from P >= 3 (2 breaks even), possible only
                // if L + P >= 4. Portals: two 9-deep tunnels respawning 4 pearls
                // a round had ~5% eaten; only len 2-3 reached them and the old
                // probe read 0 pearls (the count ran after the dead-end return).
                if (safety.is_cul_de_sac) {
                    double const expected = g_strat.pit_pearls(head_pos, dir);
                    moves[i].cul_de_sac = true;
                    moves[i].kelp_tunnel = expected >= 0;  // pit_pearls is -1 unless the map walls it in
                    moves[i].tunnel_pearls = std::max<double>(safety.pit_pearls, expected) +
                                             g_strat.pit_return_pearls(head_pos, dir, my_len);
                }
                // (Not a room the room planner has proven a way back out of: a 2x2 with a pearl
                // or two and one door is a loop a short dragon laps and leaves. This tunnel rule
                // refused those steps as one-wide dead ends without 4 pearls: 641 refused pearl
                // steps in four games, the most of any rule after turning back.)
                if (safety.is_cul_de_sac && !pit_harvest && !outlives_game && !room_proven(nxt)) {
                    double const tp = moves[i].tunnel_pearls;
                    bool const inside = non_portal_exits_now <= 1;  // the tube goes on: finish it
                    // A short dragon has less to lose: it goes in for tunnel_min_pearls_short.
                    int const need_tp = my_len <= 3 ? std::min(P.tunnel_min_pearls, P.tunnel_min_pearls_short) : P.tunnel_min_pearls;
                    bool enter = !am_king && !late_long && (!queen_body || inside) && my_len + tp >= 4 && (inside || tp >= need_tp) &&
                                 ct.get_unit_count() < game.get_unit_limit() - 1;
                    if (enter && !inside) {
                        // With the whole dead end in sight, what lies there
                        // (or will by the time we reach it) decides, not the
                        // map's expectation: we must be 4 long at its end to
                        // split a child out. Out of sight, the expectation
                        // stands (a first visit cannot know).
                        PitScan const ps = scan_pit(ct, nxt, dir, my_id);
                        if (ps.occupied || (P.pit_entry_seen && ps.is_pit && my_len + ps.pearls + ps.soon < 4)) enter = false;
                    }
                    if (!enter) {
                        moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                        continue;
                    }
                    pit_harvest = true;
                    if (!inside) moves[i].score_bonus += (tp - 2.0) * P.tunnel_value;
                }

                // Rooms (one door, a loop, all in sight): room::entry_pearls
                // proves a way back out after the step, so the space and tail
                // rules below would only refuse a safe meal.
                // Never stand in the door of a room another dragon is in: it
                // may need that door (room tests: a passing ally shut a farmer in).
                if (room::occupied_door(ct, chamber_world, nxt)) {
                    moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                    continue;
                }

                // Every dragon, any length: no proof, no entry (short ones used
                // to walk in on the old space rules and die in crowded rooms).
                bool room_ok = false;
                if (P.rooms && !safety.is_cul_de_sac && room::is_entry(ct, chamber_world, head_pos, nxt)) {
                    // Each proof may search 20k states: late in a costly turn
                    // the entry counts as unproven (we stay out) rather than
                    // risk the turn's CPU limit.
                    int const room_pearls = (am_king || turn_ms() > P.cpu_soft_ms)
                                                ? -1
                                                : room::entry_pearls(ct, chamber_world, room_body.data(), room_traced, my_len, nxt, P.room_harvest_min_pearls);
                    if (room_pearls < 0) {
                        moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                        continue;
                    }
                    moves[i].score_bonus += room_pearls * P.room_value;
                    room_ok = true;
                }

                // Short dragons never walk into a loop-free pocket they cannot
                // eat their way to a split in (dead at the first leaf).
                // tree_pocket_len: the same for longer dragons, and a cave is
                // either worth it or left alone: it must hold tree_pocket_pearls
                // (the head left behind costs two segments), else no entry at
                // all. (Edge maps: ~270 deaths a game came after "every move
                // refused", mostly 3-4 long dragons deep in kelp dead ends.)
                if (my_len <= std::max(3, P.tree_pocket_len) && !safety.is_cul_de_sac && !safety.has_portal && !safety.can_reach_tail &&
                    !am_king && !room_ok) {
                    TreePocket const pocket = scan_tree_pocket(ct, head_pos, nxt, map_w, map_h);
                    bool const worth = P.tree_pocket_pearls <= 0 || pocket.pearls >= (my_len <= 3 ? std::min(P.tree_pocket_pearls, 2) : P.tree_pocket_pearls);
                    if (pocket.is_tree && (my_len + pocket.pearls < 4 || !worth || ct.get_unit_count() >= game.get_unit_limit() - 1)) {
                        moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                        continue;
                    }
                }

                // The King grazes open water only: no pit, pocket or region
                // smaller than its length + margin (portals lead out).
                if (am_king && !safety.has_portal && !outlives_game &&
                    (safety.is_cul_de_sac || safety.total_space < my_len + P.king_space_margin)) {
                    moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                    continue;
                }
                // Tail connectivity: a dragon that can still reach its own tail
                // can loop forever. Long ones (the King always) never step where
                // the tail is cut off, unless the region is open water anyway.
                bool const tail_ok = safety.can_reach_tail || safety.has_portal || safety.total_space >= space_cap;
                if ((am_king || my_len >= P.tail_rule_min_len) && my_tail_pos.x != -1 && !tail_ok && !pit_harvest && !outlives_game && !room_ok) {
                    moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                    continue;
                }
                moves[i].tail_ok = tail_ok;

                // Adaptive Volume & Tail-Reachability Loop Theory
                int final_projected_len = my_len + safety.pearls_inside;
                // A portal is no way out for a long dragon: it can't see the far
                // side (its own trailing body, a lock or a crowd). Our longest
                // dragons died in Portals' 2x2 portal cells and portal-backed
                // corners (8 of 24 non-head-to-head deaths in 48 games).
                bool const portal_escape = safety.has_portal && my_len < P.portal_blind_len;
                if (!portal_escape && !safety.can_reach_tail && safety.total_space < 50 && !safety.is_cul_de_sac && !outlives_game && !room_ok) {
                    int safe_margin = (my_len >= 5) ? (4 + static_cast<int>(g_macro_in.kelp_density * 10)) : 1;
                    if (safety.total_space <= final_projected_len + safe_margin) {
                        moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                        continue;
                    }
                }

                moves[i].flood_space = safety.total_space;
                moves[i].pit_harvest = pit_harvest;

                int open_exits = 0;
                for (Direction d_exit : {dir, dir.get_left(), dir.get_right()}) {
                    if (!g_macro.is_kelp(nxt, d_exit)) {
                        if (nxt_tile && !nxt_tile->get_edge(d_exit).is_passable()) continue;
                        if (my_len >= P.portal_blind_len && nxt_tile && nxt_tile->get_edge(d_exit).is_portal()) continue;
                        Position p_exit = nxt.add_dir(d_exit);
                        Tile const* t_exit = ct.get_tile(p_exit);
                        if (!t_exit || !t_exit->get_dragon()) open_exits++;
                    }
                }
                moves[i].open_exits = open_exits;

                const auto& target_pearls = revisiting ? revisit_targets : my_voronoi_pearls.empty() ? visible_pearls : my_voronoi_pearls;

                if (nxt_tile && nxt_tile->has_pearl()) {
                    moves[i].on_pearl = true;
                    moves[i].dist_to_pearl = 0;
                    chosen_pearl_target = nxt;
                } else if (P.smother_penalty <= 0 && nxt_tile && nxt_tile->get_pearl_time() == 1) {
                    moves[i].on_spawning_pearl = true;
                    moves[i].dist_to_pearl = 1;
                } else if (!target_pearls.empty()) {
                    moves[i].dist_to_pearl = find_corridor_dist(ct, nxt, target_pearls, map_w, map_h);
                }
                // A spawn fails under a body: stepping onto a tile due within
                // our length loses that pearl and resets its timer (the old
                // bonus for a countdown of 1 did exactly that: 46 pearls in
                // one 167-round Devil game). Wait beside it instead.
                if (P.smother_penalty > 0 && nxt_tile && !nxt_tile->has_pearl() && nxt_tile->get_pearl_time() >= 1 &&
                    nxt_tile->get_pearl_time() <= std::min(my_len, P.smother_max))
                    moves[i].smothers = true;
                if (!visible_drops.empty() && P.drop_pull > 0 && g_macro.kelp_density < P.drop_max_kelp)
                    moves[i].dist_to_drop = find_corridor_dist(ct, nxt, visible_drops, map_w, map_h);

                if (!visible_portals.empty()) {
                    moves[i].dist_to_portal = find_corridor_dist(ct, nxt, visible_portals, map_w, map_h);
                }

                moves[i].dist_to_spawner = find_spawner_starvation_dist(ct, nxt, map_w, map_h);
                if (frontier_scout && my_voronoi_pearls.empty() && !feeding && !enemy_head_seen) {
                    moves[i].dist_to_frontier = find_frontier_dist(ct, nxt, round, map_w, map_h);
                }
                if (in_dead_zone || disperse_x != 0 || disperse_y != 0) {
                    moves[i].dist_to_value = find_value_dist(ct, nxt, map_w, map_h);
                }
                if (seek_fountain) moves[i].dist_to_fountain = find_fountain_dist(ct, nxt, map_w, map_h);
                safe_forward_move_count++;
            } else {
                moves[i].flood_space = 45;
                moves[i].open_exits = 2;
                // Pearls count from the far side of the portal.
                if (portal_landing_known) {
                    const auto& target_pearls = revisiting ? revisit_targets : my_voronoi_pearls.empty() ? visible_pearls : my_voronoi_pearls;
                    Tile const* lt = ct.get_tile(nxt);
                    if (lt && lt->has_pearl()) {
                        moves[i].on_pearl = true;
                        moves[i].dist_to_pearl = 0;
                    } else if (!target_pearls.empty()) {
                        moves[i].dist_to_pearl = find_corridor_dist(ct, nxt, target_pearls, map_w, map_h);
                    }
                }
                safe_forward_move_count++;
            }

            // ---------------------------------------------------------------
            // Adaptive Macro-Scaled Scoring Engine
            // ---------------------------------------------------------------
            double score = 0.0;
            // The crowned queen keeps her leash (P.queen_crown_leash steps from
            // her spawn, 0: off): crowned at 430, ours walked 40 steps into
            // their half on Slithery Fight and their 35-long dragon met her
            // head on round 499, their own queen long dead.
            if (queen_crowned && P.queen_crown_leash > 0 && !g_queen_home.empty() && !moves[i].enters_portal) {
                Position const q = wrap_pos(head_pos.add_dir(dir), map_w, map_h);
                int const hd = g_queen_home[static_cast<std::size_t>(to_idx(q.x, q.y, map_w))];
                if (hd > P.queen_crown_leash) score -= P.queen_leash_weight * (std::min<int>(hd, 60) - P.queen_crown_leash);
            }

            // 1. Space Valuation dynamically scales with Length and Maze Density
            double dynamic_space_w = g_params.weight_space * (1.0 + 2.5 * g_macro_in.kelp_density) * (std::max(1.0, my_len / 4.0));
            score += moves[i].flood_space * dynamic_space_w;

            if (moves[i].open_exits <= 1 && !moves[i].enters_portal && !moves[i].pit_harvest) {
                // Short dragons paid 143 for a tile with one way on (5+ pay
                // 12000): on the edge maps most "every move refused" turns
                // were a 2-4 long dragon already in such a corridor with the
                // way on shut by kelp or a body.
                score += (my_len >= 5) ? -12000.0 : (P.short_one_exit_penalty > 0 ? -P.short_one_exit_penalty : g_params.weight_open_exit_1);
            }

            // 2. High-Priority Voronoi Pearl Appetite
            // A feeder near the champion leaves the pearls lying there to it:
            // whatever a feeder eats is halved again when it dies (against the
            // top three our final longest had eaten 3-10 of our drops, the
            // rest went through feeders that died in turn).
            bool leave_drops = false;
            if (P.feed_leave_radius > 0 && feeding) {
                Position const cp = champ_head.x != -1 ? champ_head : feed_goal;
                leave_drops = cp.x != -1 && torus_dist(nxt.x, nxt.y, cp.x, cp.y, map_w, map_h) <= P.feed_leave_radius;
            }
            if (leave_drops) {
                if (moves[i].on_pearl) score -= P.feed_leave_penalty;
            } else if (moves[i].on_pearl) {
                score += 35000.0 * pearl_mult;
            } else if (moves[i].on_spawning_pearl) {
                score += 15000.0 * pearl_mult;
            } else if (moves[i].dist_to_pearl < INF_DIST) {
                score += (25.0 - std::min(moves[i].dist_to_pearl, 25)) * 420.0 * P.pearl_pull * P.voronoi_weight * pearl_mult * (revisiting ? P.revisit_weight : 1.0);
            }

            if (moves[i].smothers) score -= P.smother_penalty;

            // 2b. Drop rush: trade drops go to whoever gets there first.
            if (moves[i].dist_to_drop <= P.drop_reach) {
                score += (P.drop_reach + 1.0 - moves[i].dist_to_drop) * P.drop_pull;
                if (moves[i].dist_to_drop == 0) score += P.drop_bonus;
            }

            // 2d. Wingman: 2 tiles off the enemy head an ally has squared up to.
            if (!engaged.empty()) {
                int best = INF_DIST;
                for (auto const& g : engaged) {
                    int const de = torus_dist(nxt.x, nxt.y, g.second.x, g.second.y, map_w, map_h);
                    if (de >= 2) best = std::min(best, de);
                }
                if (best <= P.wingman_reach) score += (P.wingman_reach + 2.0 - best) * P.wingman_pull;
            }

            // 3a. Macro Commander utility (macro_commander.hpp)
            if (commander) {
                if (mp.role == DragonRole::KING) {
                    for (auto const& e : enemies) {
                        if (e.is_head && torus_dist(nxt.x, nxt.y, e.pos.x, e.pos.y, map_w, map_h) <= 2)
                            score -= g_macro_genome.w_king_avoidance;
                    }
                } else if (mp.role == DragonRole::INTERCEPTOR && enemy_king.x != -1) {
                    int const d = torus_dist(nxt.x, nxt.y, enemy_king.x, enemy_king.y, map_w, map_h);
                    score += g_macro_genome.w_interceptor_pull * kInterceptorPullUnit * (mp.strike ? 3.0 : 1.0) /
                             std::max(1, d);
                } else if (mp.role == DragonRole::HARVESTER) {
                    if (g_macro.pearl_countdown[to_idx(nxt.x, nxt.y, map_w)] == 1)
                        score += g_macro_genome.w_pearl_predict * kPearlPredictUnit;
                    if (mp.stall && king_near.x != -1) {  // screen the coiling King
                        int const d = torus_dist(nxt.x, nxt.y, king_near.x, king_near.y, map_w, map_h);
                        score -= std::abs(d - kScreenRing) * kScreenPull;
                    }
                }
                score += g_macro_genome.w_voronoi * voronoi_territory(ct, nxt, map_w);
            }

            // 3. Hunting: a short dragon closes on an enemy head to trade
            // heads with it (the ram itself is the adjacent-head move above).
            if (may_trade_q && my_len <= 3 && !feeding) {
                for (const auto& e : enemies) {
                    if (e.is_head && hunt_target(e)) {
                        int dist_to_target = torus_dist(nxt.x, nxt.y, e.pos.x, e.pos.y, map_w, map_h);
                        score += (10.0 - std::min(dist_to_target, 10)) * 3500.0 * P.hunt_pull;
                    }
                }
            }

            // 3a''. Crown strike: close on the enemy's longest (5a).
            if (crown_target.x != -1) {
                int const d = hunt_dist(nxt, crown_target);
                score += (80.0 - std::min(d, 80)) * (crown_is_queen ? std::max(P.queen_hunt_pull, P.crown_strike_pull) : P.crown_strike_pull);
            }
            // 3a'. Assassin: walk to the long enemy head the team last reported.
            if (assassin_walk && !(crown_target == g_long_enemy.pos)) {
                int const d = hunt_dist(nxt, g_long_enemy.pos);
                score += (80.0 - std::min(d, 80)) * P.assassin_pull;
            }

            // 3b. Big-dragon head guard (Autarky): the opp's 2-3 long heads ram
            // our long dragons (lost len 18/12/11 head-to-head in 309259, and
            // the game on longest dragon). A long head keeps out of reach of
            // every visible enemy head: a step (d<=1) or a 2-step sprint (d==2).
            // Everywhere, the champion or King (its length is the tiebreak) keeps
            // the same distance: a local game lost its 15-long champion to a
            // 3-long enemy head on r400 and fed a dead champion's beacon after.
            // Server losses: 98 of our longest dragons (8+, r300+) died
            // head-to-head; 59 of the enemy heads sprinted in (2-4 steps), so
            // a head's reach is its visible length, up to crown_guard_reach.
            if (g_strat.on_map("autarky") && my_len >= 8) {
                for (const auto& e : enemies) {
                    if (!e.is_head) continue;
                    int const d = torus_dist(nxt.x, nxt.y, e.pos.x, e.pos.y, map_w, map_h);
                    if (d <= 1) score -= 80000.0;
                    else if (d == 2) score -= 30000.0;
                }
            }
            if (Tile const* qt = ct.get_tile(nxt); queen_dragon && P.queen_portal_tile > 0 && qt && !moves[i].enters_portal && portal_tile(*qt)) score -= P.queen_portal_tile;
            // The queen keeps far from the enemy's spawns.
            if (am_queen && P.queen_home_pull > 0) {
                int const ad = g_strat.away_dist_at(nxt);
                if (ad >= 0) score += P.queen_home_pull * std::min(ad, P.queen_home_cap);
            }
            // Keep away: in local games our longest dragons died head-to-head
            // mostly on moves where every step was already in reach (the head
            // had let an enemy within 2-3). A long dragon keeps its distance
            // from 4 tiles out, whatever its role (10 of 28 were workers).
            bool const surviving = P.survive_flee && P.survive_units > 0 && my_units <= P.survive_units && round >= P.survive_from_round;
            if (P.flee_min_len > 0 && (my_len >= P.flee_min_len || surviving || queen_dragon) && !feeding) {
                for (const auto& e : enemies) {
                    if (!e.is_head || e.pos == crown_target) continue;
                    int const d = torus_dist(nxt.x, nxt.y, e.pos.x, e.pos.y, map_w, map_h);
                    if (d < 5) score -= P.flee_weight * (queen_dragon ? P.queen_flee_mult : 1.0) * (5 - d) * (5 - d);
                }
            }
            // Refuse losing trades: a short dragon keeps out of reach of an
            // enemy head whose trade would feed their drops (hunt_target
            // false): cheji bt starts ~80% of trades, mostly with its own
            // head nearest the drops.
            if (P.refuse_trade_weight > 0 && round >= P.refuse_trade_from && my_len < P.flee_min_len && !feeding && !am_king && !am_champion) {
                for (const auto& e : enemies) {
                    if (!e.is_head || e.pos == crown_target || hunt_target(e)) continue;
                    int const d = torus_dist(nxt.x, nxt.y, e.pos.x, e.pos.y, map_w, map_h);
                    if (d <= P.refuse_trade_reach) score -= P.refuse_trade_weight * (P.refuse_trade_reach + 1 - d) * (P.refuse_trade_reach + 1 - d);
                }
            }

            // Corridor right of way: into a one-wide corridor of the known map
            // only if no older head of ours is within two tiles of the step
            // (two of ours meeting in one shut each other in: 4 of 40 queen
            // deaths v the top three, and many workers').
            // Excursion to the rich ground the real way round (rich_field).
            if (P.rich_pull > 0 && !g_rich.empty() && round <= P.rich_until && !feeding && !queen_dragon && !am_king &&
                g_rich[static_cast<std::size_t>(head_idx)] > 0) {
                int const dn = g_rich[static_cast<std::size_t>(to_idx(nxt.x, nxt.y, map_w))];
                if (dn < 30000) score -= P.rich_pull * dn;
            }
            if (am_guard) {
                int const dq = torus_dist(nxt.x, nxt.y, queen_at.x, queen_at.y, map_w, map_h);
                if (guard_goal.x != -1) score -= P.queen_guard_weight * torus_dist(nxt.x, nxt.y, guard_goal.x, guard_goal.y, map_w, map_h);
                else if (phalanx_spot.x != -1) score -= P.queen_guard_weight * torus_dist(nxt.x, nxt.y, phalanx_spot.x, phalanx_spot.y, map_w, map_h);
                else if (P.queen_guard_hover) score -= P.queen_guard_weight * std::abs(dq - P.queen_guard_dist);
                // Never crowd her (boxed queens die); the phalanx stands 2 off, ahead.
                if (dq <= (phalanx_spot.x != -1 && guard_goal.x == -1 ? 1 : 2) && (guard_goal.x != -1 || P.queen_guard_hover || phalanx_spot.x != -1))
                    score -= 4.0 * P.queen_guard_weight;
            }
            if (P.corridor_yield_penalty > 0 && !moves[i].enters_portal && !g_exits.empty() && g_exits[to_idx(nxt.x, nxt.y, map_w)] <= 2) {
                for (auto const& a : allies)
                    if (a.is_head && (a.id < my_id || a.id <= 1) && torus_dist(nxt.x, nxt.y, a.pos.x, a.pos.y, map_w, map_h) <= 2) {
                        score -= P.corridor_yield_penalty;
                        break;
                    }
            }

            // 4. Fearless Adaptive Portal Exploration
            if (moves[i].enters_portal) {
                if (non_portal_exits_now == 0) {
                    score += 50000.0;
                } else if (moves[i].bad_portal) {
                    score -= 40000.0;
                } else if (my_voronoi_pearls.empty()) {
                    // Macro incentive: Portal is our fastest transport to untouched pearl grounds!
                    score += (28000.0 + (g_macro_in.kelp_density * 8000.0)) * P.portal_pull;
                } else {
                    score += 15000.0 * P.portal_pull;
                }
            } else if (moves[i].dist_to_portal < INF_DIST && my_voronoi_pearls.empty()) {
                score += (20.0 - std::min(moves[i].dist_to_portal, 20)) * 300.0 * P.portal_pull;
            }

            if (g_just_exited_portal_id != -1 && !moves[i].enters_portal) {
                score += 60000.0; // Clear landing pad immediately!
            }

            // 5. Macro Corridor Conquest Vectors
            int lane = my_id % 8;
            Direction lane_primary = (lane == 0 || lane == 1 || lane == 7) ? Direction::EAST :
                                     (lane == 3 || lane == 4 || lane == 5) ? Direction::WEST :
                                     (lane == 2) ? Direction::NORTH : Direction::SOUTH;
            if (dir == lane_primary) score += 220.0 * P.lane;
            if (dir == current_facing) score += 150.0;

            // 6. Elongated Map Opening Highway Rush
            if (round <= 75) {
                int dist_to_center = torus_dist(nxt.x, nxt.y, map_center.x, map_center.y, map_w, map_h);
                if (g_macro.is_elongated) {
                    score += (64.0 - std::min(dist_to_center, 64)) * 500.0 * P.center_rush;
                } else if (map_w <= 32 || map_h <= 32) {
                    score += (32.0 - std::min(dist_to_center, 32)) * 250.0 * P.center_rush;
                }
            }

            score += (25.0 - std::min(moves[i].dist_to_spawner, 25)) * 180.0 * P.spawner_pull;

            // 6a. Frontier scouting: with no pearl of our own in sight, head for
            // the nearest ground we have not seen (opp enters new tiles 40% early vs 30%).
            // No pearl of ours in sight: walk towards ground that may hold
            // some, out of regions seen empty.
            if (in_dead_zone && moves[i].dist_to_value < INF_DIST) {
                score += (31.0 - std::min(moves[i].dist_to_value, 31)) * P.value_pull;
            }
            if (moves[i].dist_to_frontier < INF_DIST) {
                score += (FRONTIER_DEPTH + 1.0 - moves[i].dist_to_frontier) * 400.0;
            }
            if (moves[i].dist_to_fountain < INF_DIST) {
                score += (FOUNTAIN_DEPTH + 1.0 - moves[i].dist_to_fountain) * P.fountain_pull * fountain_scale;
            }

            int nidx = to_idx(nxt.x, nxt.y, map_w);
            if (!g_macro.is_spawner[nidx] && g_macro.pearl_countdown[nidx] == -1) {
                score -= 2500.0 * P.barren_repel; // Repel from barren wastelands
            }

            // 6b. Endgame feeding: walk to the champion.
            if (feeding) {
                // Strong enough to beat the pearl pull and the crowding
                // penalties near the King (at 1500 feeders stalled 3-5 off).
                Position const goal = champ_head.x != -1 ? champ_head : feed_goal;
                int const d_goal = torus_dist(nxt.x, nxt.y, goal.x, goal.y, map_w, map_h);
                score += (40.0 - std::min(d_goal, 40)) * P.feed_pull;
            } else if (merge_head.x != -1) {
                int const d_goal = torus_dist(nxt.x, nxt.y, merge_head.x, merge_head.y, map_w, map_h);
                score += (40.0 - std::min(d_goal, 40)) * 1500.0;
            }

            // 6c. Early fan-out: the opp's heads are 6.1 apart at r50 vs our
            // 4.0 (they split and scatter; ours trail each other). Early on a
            // head steers along the vector pointing away from its nearby
            // ally heads, so siblings of a split leave in opposite directions.
            // Not in a dead zone: there, away from our heads is deeper into
            // nothing (Devil's starting box: allies in its middle sent the
            // rest to its top and bottom walls, turn after turn).
            // Nor down a step that takes us further from any ground that may
            // hold pearls: away from allies, yes; into nothing, no.
            if ((disperse_x != 0 || disperse_y != 0) && !in_dead_zone && moves[i].dist_to_value <= head_value_d) {
                int sx = nxt.x - head_pos.x, sy = nxt.y - head_pos.y;
                if (sx > 1) sx = -1; else if (sx < -1) sx = 1;
                if (sy > 1) sy = -1; else if (sy < -1) sy = 1;
                double const norm = std::sqrt(double(disperse_x * disperse_x + disperse_y * disperse_y));
                score += (sx * disperse_x + sy * disperse_y) / norm * P.fan_out_weight;
            }

            // 7. Map-specific planner and head-contact avoidance (0 on the general profile)
            score += g_strat.move_bonus(ct, dir);

            // 7b. Worker repulsion: yield to the King, never box it in. No
            // step within 2 of its head or of the two tiles ahead of it.
            if (king_near.x != -1 && !feeding && merge_head.x == -1) {
                Position ahead = king_near;
                int d = torus_dist(nxt.x, nxt.y, king_near.x, king_near.y, map_w, map_h);
                for (int k = 0; k < 2; ++k) {
                    ahead = ahead.add_dir(king_near_dir);
                    d = std::min(d, torus_dist(nxt.x, nxt.y, ahead.x, ahead.y, map_w, map_h));
                }
                if (d <= 2) score -= P.king_repel;
                // Our queen gets a wider berth (feeders and workers boxed it in).
                else if (our_queen_seen.x != -1 && d <= P.queen_yield_reach) score -= P.king_repel;
                // Nothing of ours stands next to the queen: boxed in, it dies.
                // A slope, not a step: the same penalty on every tile within
                // reach gave a worker beside her no reason to leave (five of
                // our heads stood within 3 of her when she was shut in on
                // Portals). Each step further off is worth a fifth of it.
                if (our_queen_seen.x != -1) {
                    int const dq = torus_dist(nxt.x, nxt.y, our_queen_seen.x, our_queen_seen.y, map_w, map_h);
                    if (dq <= P.queen_yield_reach) score -= P.yield_slope ? P.queen_yield_penalty * (P.queen_yield_reach + 1 - dq) / P.queen_yield_reach : P.queen_yield_penalty;
                }
            }

            // 7c. Portal guillotine: camp the exit of a portal a visibly longer
            // enemy head stands at (and faces into), ready to come through.
            if (!am_king && !moves[i].enters_portal && my_len <= P.guillotine_max_len && may_trade_q) {
                for (auto const& e : enemies) {
                    if (!e.is_head) continue;
                    int parts = 0;
                    for (auto const& b : enemies) parts += (b.id == e.id);
                    if (parts < my_len + P.guillotine_min_gain) continue;
                    Tile const* et = ct.get_tile(e.pos);
                    for (Direction d : Direction::get_direction_list()) {
                        if (!et || !et->get_edge(d).is_portal() || d == e.dir.get_opposite()) continue;
                        Position out;
                        if (graph_step(ct, e.pos, d, out) && out == nxt) score += P.guillotine_bonus;
                    }
                }
            }

            // Anti-Looping Engine
            if (!moves[i].enters_portal) {
                for (size_t h = 0; h < g_trail.size(); ++h) {
                    if (nxt == g_trail[h]) {
                        size_t recency = g_trail.size() - 1 - h;
                        if (recency <= 2) score -= 16000.0;
                        else if (recency <= 4) score -= 8500.0;
                        else score -= 2000.0;
                    }
                }

                score += g_macro.visit_heatmap[nidx] * g_params.weight_barren_penalty * 3.5;

                for (auto const& ally : allies) {
                    if (ally.is_head && !(ally.pos == champ_head) && !is_engaged(ally.pos)) {
                        int dist = torus_dist(nxt.x, nxt.y, ally.pos.x, ally.pos.y, map_w, map_h);
                        if (dist <= 2) score -= 5000.0;
                        else if (dist <= 4) score -= 1800.0;
                    }
                }
            }

            // Ouroboros: no hunting, just stay coiled on our own tail and out
            // of every enemy head's reach (trail revisits are the point here).
            if (ouroboros) {
                // Through a portal the tail is measured on the move graph (that is
                // what makes a portal loop visible); otherwise as before.
                int const coil = moves[i].enters_portal ? g_graph_dist[to_idx(nxt.x, nxt.y, map_w)]
                                                        : torus_dist(nxt.x, nxt.y, coil_target.x, coil_target.y, map_w, map_h);
                // A portal is fine only onto an exit we can see is clear.
                bool const blind_portal = moves[i].enters_portal && (!portal_landing_known || !ct.get_tile(nxt));
                bool const coiled = moves[i].tail_ok || (moves[i].enters_portal && !blind_portal && coil < INF_DIST);
                score = moves[i].flood_space * 10.0 + (coiled ? 40000.0 : 0.0);

            // Drops are the champion's (P.feed_keep_off): a feeder steps on no pearl within
            // feed_keep_off of the champion's head. Feeders died within 3 of it, and the next
            // feeder on its way in ate those drops, grew, and died in turn: each round trip
            // halved the pearls, and the champion got little of what the team gave up.
            if (P.feed_keep_off > 0 && feeding && champ_head.x != -1) {
                Tile const* pt = ct.get_tile(nxt);
                if (pt && pt->has_pearl() && torus_dist(nxt.x, nxt.y, champ_head.x, champ_head.y, map_w, map_h) <= P.feed_keep_off)
                    score -= 60000.0;
            }
                score -= 2500.0 * std::min(coil, 40);
                if (moves[i].on_pearl) score += 5000.0;
                if (blind_portal) score -= 50000.0;
                for (auto const& e : enemies) {
                    if (!e.is_head) continue;
                    int const d = graph_adjacent(ct, nxt, e.pos) ? 1 : torus_dist(nxt.x, nxt.y, e.pos.x, e.pos.y, map_w, map_h);
                    if (d <= 1) score -= 80000.0;
                    else if (d == 2) score -= 30000.0;
                }
            }

            score += moves[i].score_bonus;

            // Teamwork: leave an allied head a way out (a feeder closing in on
            // the King is meant to crowd it: it dies there next turn).
            if (P.queen_room_need > 0 && !queen_dragon && shuts_queen_in(ct, nxt, map_w, map_h, P.queen_room_need, 12))
                moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
            if (P.ally_cut_penalty > 0 && !(feeding && champ_head.x != -1) && cuts_off_ally(ct, nxt)) {
                score -= P.ally_cut_penalty;
                // Refused outright: with our other steps refused by the
                // softer rules this one won at -60000 and the ally died for
                // sure (the fallback below then takes any other free tile).
                if (P.ally_cut_hard) moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
            }

            moves[i].score = score;
        }

        if (cpu_bail()) continue;
        // -------------------------------------------------------------------
        // 6d. Look-ahead (lookahead.hpp): play our own moves forward as deep
        // as the turn's spare time allows and add the best line's value
        // (steps survived, pearls eaten, enemy-head risk; a dead end we can
        // split out of is a small loss) to each first step. A deliberate
        // head-to-head trade is left as scored.
        // -------------------------------------------------------------------
        if (P.lookahead && !ouroboros && !feeding) {
            double const spent = std::chrono::duration<double, std::milli>(look::Clock::now() - turn_start).count();
            double const budget = std::min(P.lookahead_ms, P.lookahead_until_ms - spent);
            if (budget >= 1.0) {
                std::array<bool, 4> firsts{};
                for (int i = 0; i < 4; ++i) {
                    if (moves[i].is_hard_invalid) continue;
                    Position land;
                    if (chamber::step(chamber_world, head_pos, moves[i].dir, land) == 1) {
                        Tile const* lt = ct.get_tile(land);
                        DragonPart const* lp = lt ? lt->get_dragon() : nullptr;
                        if (lp && lp->is_head() && lp->get_team() != ct.get_team()) continue;  // a trade
                    }
                    firsts[i] = true;
                }
                look::Config cfg;
                cfg.deadline = look::Clock::now() + std::chrono::microseconds(static_cast<long>(budget * 1000.0));
                cfg.round = round;
                cfg.max_depth = P.lookahead_depth;
                cfg.hunter = may_trade_q && my_len <= 3;
                cfg.w_length = P.la_w_length;
                cfg.w_territory = P.la_w_territory;
                cfg.w_contact = P.la_w_contact;
                cfg.w_near = P.la_w_near;
                cfg.w_boxed = P.la_w_boxed;
                cfg.w_trapped = P.la_w_trapped;
                look::Result const la = look::search(ct, chamber_world, map_w, map_h, room_body.data(), room_traced, my_len,
                                                     visible_pearls, firsts, cfg);
                if (la.depth >= 2) {
                    // A step every line of which dies is marked down hard
                    // (when another step lives).
                    bool some_live = false;
                    for (int i = 0; i < 4; ++i) some_live |= firsts[i] && !la.dies[i];
                    for (int i = 0; i < 4 && some_live; ++i)
                        if (firsts[i] && la.dies[i]) moves[i].score -= P.lookahead_trap_penalty;
                }
            }
        }

        if (cpu_bail()) continue;
        // -------------------------------------------------------------------
        // 7. Tactical Evasion Split (Unavoidable Trap / Incoming Assassin)
        // -------------------------------------------------------------------
        bool assassin_incoming = false;
        if (my_len >= 4 && !enemies.empty()) {
            for (const auto& e : enemies) {
                // Adjacent through a portal counts: it rams us just the same.
                if (e.is_head && (torus_dist(head_pos.x, head_pos.y, e.pos.x, e.pos.y, map_w, map_h) <= 1 ||
                                  graph_adjacent(ct, head_pos, e.pos))) {
                    assassin_incoming = true;
                    break;
                }
            }
        }

        // The King does not shed its body to escape a "no safe move" verdict
        // while a free step exists (the failsafe below takes the step with
        // the most space): it splits only when death is certain.
        // The same for any dragon of P.shed_only_boxed_len or more (0: off):
        // the reach, space and dead-end rules refusing every step are no
        // reason to hand the body to a new child that sheds again.
        bool king_free_step = false;
        if ((am_king || (P.shed_only_boxed_len > 0 && my_len >= P.shed_only_boxed_len && !queen_dragon)) &&
            safe_forward_move_count == 0 && !assassin_incoming) {
            for (Direction d : dir_list) {
                if (d == current_facing.get_opposite()) continue;
                if (cur_head_tile && !cur_head_tile->get_edge(d).is_passable()) continue;
                if (g_macro.is_kelp(head_pos, d)) continue;
                Position const p = head_pos.add_dir(d);
                bool body = false;
                for (auto const& bp : my_body_segments) body |= (p == bp);
                Tile const* t = ct.get_tile(p);
                if (!body && !(t && t->get_dragon())) { king_free_step = true; break; }
            }
        }

        // Head shed (copied from top-ladder opp: 9->2+7, 20->2+18 splits): a
        // long dragon with an enemy head in ramming reach (step or sprint)
        // leaves a 2-long head as the decoy and the body reverses out from
        // its tail, so a ram costs us 2 segments instead of the whole dragon.
        // Autarky only: general version was 17/32 vs 16/32 (Portals, Schooltime -1).
        if (g_strat.on_map("autarky") && (my_len >= 10 || (am_champion && my_len >= 6)) && !feeding && my_tail_pos.x != -1 && ct.can_split(my_len - 2)) {
            bool threat = false, tail_safe = true;
            for (const auto& e : enemies) {
                if (!e.is_head) continue;
                if (torus_dist(head_pos.x, head_pos.y, e.pos.x, e.pos.y, map_w, map_h) <= 2) threat = true;
                if (torus_dist(my_tail_pos.x, my_tail_pos.y, e.pos.x, e.pos.y, map_w, map_h) <= 3) tail_safe = false;
            }
            // Only when no free step takes the head out of every enemy head's reach.
            if (threat && tail_safe) {
                for (Direction d : dir_list) {
                    if (d == current_facing.get_opposite()) continue;
                    if (cur_head_tile && !cur_head_tile->get_edge(d).is_passable()) continue;
                    if (g_macro.is_kelp(head_pos, d)) continue;
                    Position const p = head_pos.add_dir(d);
                    Tile const* t = ct.get_tile(p);
                    if (!t || t->get_dragon()) continue;
                    bool reach = false;
                    for (const auto& e : enemies) {
                        if (e.is_head && (torus_dist(p.x, p.y, e.pos.x, e.pos.y, map_w, map_h) <= 1 || graph_adjacent(ct, p, e.pos))) reach = true;
                    }
                    if (!reach) { threat = false; break; }
                }
            }
            if (threat && tail_safe && !queen_dragon && split_child_has_exit(ct, my_body.data(), traced, my_len)) {
                g_site = 2898;
                turn_split(ct, my_len - 2);
                finish_turn(ct);
                continue;
            }
        }

        // Endgame champion escape: the evasion split costs the longest dragon
        // 2 segments for good (server: Trophy 16@r493 -> 14, Trauma 13 -> 11).
        // In the last rounds the champion instead steps to a safe tile out of
        // every enemy head's reach, and sheds only when no such step exists.
        if (((am_champion && 499 - round <= 25) || am_king) && assassin_incoming && safe_forward_move_count > 0) {
            int esc = -1;
            for (int i = 0; i < 4; ++i) {
                if (moves[i].is_hard_invalid || moves[i].enters_portal) continue;
                Position const p = head_pos.add_dir(moves[i].dir);
                bool reach = false;
                for (const auto& e : enemies) {
                    if (e.is_head && (torus_dist(p.x, p.y, e.pos.x, e.pos.y, map_w, map_h) <= 1 || graph_adjacent(ct, p, e.pos))) reach = true;
                }
                if (reach) continue;
                if (esc < 0 || moves[i].flood_space > moves[esc].flood_space) esc = i;
            }
            if (esc >= 0) {
                g_site = 2921;
                turn_move(ct, moves[esc].dir);
                finish_turn(ct);
                continue;
            }
        }

        // Body keep (copied from top-ladder opp: 4->2+2 is 84% of its splits,
        // it never sheds the head as 5->2+3 / 6->2+4, 34% of ours, mostly with
        // no enemy near). When the pocket/space heuristics reject every move
        // but a step still has room for three bodies, walk it (failsafe
        // below picks the roomiest) and split later if it really closes.
        // Queen of Spades only: general version cost Schooltime, Slithery and
        // Default (c62); QoS 10/12 vs 6/12.
        bool const keep_map = g_strat.on_map("queen_of_spades");
        bool body_keep = false;
        if (keep_map && safe_forward_move_count == 0 && !assassin_incoming) {
            for (int i = 0; i < 4; ++i) {
                if (moves[i].soft_space >= 3 * my_len) body_keep = true;
            }
        }

        // Ejection seat: the King's child takes king_eject_child_frac of it
        // (the head half is the one in danger, so the default keeps length-2).
        // The queen keeps its front half (the child leaves and frees room).
        // In the last rounds every turn it lives counts: two segments a time.
        // Queen split discipline: she keeps 17, 13, 9 or 5 (the lengths where
        // her free steps per turn, ceil(L / 4), step up), never under 5 if she
        // can help it; before, she kept the front half (25 -> 13 -> 7 -> 4).
        auto queen_keep = [&]() {
            if (P.queen_shed_tiers)
                for (int keep : {17, 13, 9, 5})
                    if (my_len - keep >= 2) return keep;
            return my_len - std::max(2, my_len / 2);
        };
        // The queen and the champions give up as little as keeps them alive:
        // 2 off the tail is a turn standing still, and they can do it again
        // next turn (P.min_shed; before, the queen kept 17 / 13 / 9 / 5 or
        // her front half and a King ejected a fixed share).
        // ...and exactly what it takes. Her own coil beside the head: of
        // those segments the one nearest the tail (index k) leaves on the
        // child's first step if the child is everything from k back, and she
        // keeps k. At the tip of a dead end (kelp on every side but the way
        // in) the head is lost whatever she does: everything but 2 walks
        // out, as for any dragon (shedding 2 there left a champion's head to
        // die long: weakhold units at r100 16 -> 8). Shut in by others: 2 off
        // the tail, a turn standing still, and again next turn if need be.
        int own_beside = 0;
        bool kelp_tip = false;
        if (P.min_shed && (queen_dragon || am_king || am_champion) && cur_head_tile) {
            int open_sides = 0;
            for (Direction d : dir_list) {
                if (d == current_facing.get_opposite()) continue;
                if (!cur_head_tile->get_edge(d).is_passable() || g_macro.is_kelp(head_pos, d)) continue;
                ++open_sides;
                if (cur_head_tile->get_edge(d).is_portal() || traced != my_len) continue;
                Position const n = wrap_pos(head_pos.add_dir(d), map_w, map_h);
                for (int k2 = 2; k2 <= my_len - 2; ++k2)
                    if (my_body[k2] == n && k2 > own_beside) own_beside = k2;
            }
            kelp_tip = open_sides == 0;
        }
        // The queen always sheds the least that keeps her alive (P.queen_min_shed): boxed, she
        // halved herself turn after turn (17 -> 9 -> 5 -> 3 on Athena, server, final build)
        // where 2 off the tail stands her still just as well.
        int const shed = (P.min_shed && (queen_dragon || am_king || am_champion)) || (P.queen_min_shed && queen_dragon) ? (kelp_tip ? my_len - 2 : own_beside >= 2 ? my_len - own_beside : 2)
                       : queen_dragon ? (round >= P.queen_stall_round ? 2 : my_len - queen_keep())
                       : am_king ? std::clamp(static_cast<int>(std::lround(my_len * P.king_eject_child_frac)), 2, std::max(2, my_len - 2))
                                 : my_len - 2;
        // A child with no step off our tail dies on its first move and takes
        // the body with it: then the failsafe move below is the better bet.
        bool const child_ok = split_child_has_exit(ct, my_body.data(), traced, my_len);
        // The queen sheds its head only with no free tile to step on (its
        // id stays with the head piece): otherwise the roomiest step below.
        bool queen_has_step = false;
        if (queen_dragon) {
            for (Direction d : dir_list) {
                if (d == current_facing.get_opposite()) continue;
                if ((cur_head_tile && !cur_head_tile->get_edge(d).is_passable()) || g_macro.is_kelp(head_pos, d)) continue;
                if (cur_head_tile && cur_head_tile->get_edge(d).is_portal()) continue;
                Tile const* t = ct.get_tile(head_pos.add_dir(d));
                if (t && !t->get_dragon()) queen_has_step = true;
            }
        }
        // Shut in by our own body: the segment beside the head is b[j]. The
        // parent keeps b[0..j-1], so b[j] is the child's tail and its first
        // step (later this round) frees it; the parent then walks round
        // behind its own tail. Not when the child's first step may eat (its
        // tail stays) or the tile is our tail itself (a 1-long child).
        int rescue_keep = 0;
        // (Never the queen: on Slithery Fight her 25-long starting coil took
        // this shed down to 3 and the child, halving, stood still: dead before
        // round 100 in 16 of 16 server games.)
        if (P.shed_rescue && !queen_body && my_len >= 5 && traced >= my_len && safe_forward_move_count == 0 && child_ok && cur_head_tile) {
            bool shut = true;
            int beside = 0;
            for (Direction d : dir_list) {
                if (!cur_head_tile->get_edge(d).is_passable() || g_macro.is_kelp(head_pos, d)) continue;
                if (cur_head_tile->get_edge(d).is_portal()) { shut = false; break; }
                Position n = head_pos.add_dir(d);
                n = Position(((n.x % map_w) + map_w) % map_w, ((n.y % map_h) + map_h) % map_h);
                Tile const* t = ct.get_tile(n);
                if (!t || !t->get_dragon()) { shut = false; break; }
                for (int k = 2; k <= my_len - 2; ++k)
                    if (my_body[k] == n && (beside == 0 || k < beside)) beside = k;
            }
            bool child_eats = false;
            Position const tail = my_body[my_len - 1];
            Tile const* tt = ct.get_tile(tail);
            for (Direction d : dir_list) {
                if (!tt || !tt->get_edge(d).is_passable() || tt->get_edge(d).is_portal() || g_macro.is_kelp(tail, d)) continue;
                Position n = tail.add_dir(d);
                n = Position(((n.x % map_w) + map_w) % map_w, ((n.y % map_h) + map_h) % map_h);
                Tile const* t = ct.get_tile(n);
                if (t && !t->get_dragon() && t->has_pearl()) child_eats = true;
            }
            if (shut && beside > 0 && !child_eats && ct.can_split(my_len - beside)) rescue_keep = beside;
        }
        // A long dragon keeps its head piece (P.shed_wait_len; the queen has
        // her own tiers). The shed below keeps 2 at the head and hands the
        // rest to a child: a new id, facing the other way, that sheds again
        // the same way (server, big maps: a champion's child born 19 long was
        // 10 five rounds later and 4 after twenty; 8+ long dragons shed 10
        // times a game).
        //  * Wait: every way on is a body and one of them is another dragon's
        //    last segments, gone in a turn or two: split 2 off the tail (a
        //    split is the only way to stand still) and keep the rest.
        //  * No cascade: a child just born of such a shed with a free tile
        //    to step on takes it (the failsafe's roomiest) and does not shed.
        bool shed_hold = false;
        if (P.shed_wait_len > 0 && my_len >= P.shed_wait_len && !queen_dragon && safe_forward_move_count == 0 && cur_head_tile) {
            int free_steps = 0, soon = 0;
            for (Direction d : dir_list) {
                if (d == current_facing.get_opposite()) continue;
                if (!cur_head_tile->get_edge(d).is_passable() || g_macro.is_kelp(head_pos, d)) continue;
                if (cur_head_tile->get_edge(d).is_portal()) { ++free_steps; continue; }
                Position n = head_pos.add_dir(d);
                n = Position(((n.x % map_w) + map_w) % map_w, ((n.y % map_h) + map_h) % map_h);
                Tile const* t = ct.get_tile(n);
                if (!t || !t->get_dragon()) { ++free_steps; continue; }
                if (t->get_dragon()->get_id() != my_id && P.timed_space > 0 && g_vacate[to_idx(n.x, n.y, map_w)] <= 3) ++soon;
            }
            if (free_steps == 0 && soon > 0 && child_ok && g_wait_streak < P.shed_wait_turns && ct.can_split(2) && my_len >= 6) {
                g_site = 2952;
                int const streak = g_wait_streak + 1;
                turn_split(ct, 2);
                g_wait_streak = streak;
                finish_turn(ct);
                continue;
            }
            shed_hold = P.shed_no_cascade && free_steps > 0 && !assassin_incoming && g_born_big &&
                        static_cast<int>(g_body_trail.size()) < my_len;
        }
        // The queen with no tile to step on but a portal: through it, if
        // its far side is known and free, before she sheds anything. (She
        // kept off portal mouths so strictly that on Portals she stood
        // between her own body and a portal and shed herself away.)
        if (P.queen_portal_escape && queen_dragon && !queen_has_step && cur_head_tile) {
            bool crossed = false;
            for (Direction d : dir_list) {
                Position land;
                if (d == current_facing.get_opposite() || !cur_head_tile->get_edge(d).is_passable() || !cur_head_tile->get_edge(d).is_portal() ||
                    !graph_step(ct, head_pos, d, land) || portal_exit_blocked(ct, head_pos, d)) continue;
                if (std::find(my_body.begin(), my_body.begin() + my_len, land) != my_body.begin() + my_len) continue;  // our own coil lies there
                {
                    // ...or did, out of sight: the last my_len tiles our head stood on.
                    int const from = std::max(0, static_cast<int>(g_body_trail.size()) - my_len);
                    if (std::find(g_body_trail.begin() + from, g_body_trail.end(), land) != g_body_trail.end()) continue;
                }
                g_site = 2949;
                turn_move(ct, d);
                finish_turn(ct);
                crossed = true;
                break;
            }
            if (crossed) continue;
        }
        if (rescue_keep > 0) {
            g_site = 2951;
            turn_split(ct, my_len - rescue_keep);
            finish_turn(ct);
            continue;
        }
        if (my_len >= 4 && !shed_hold && !queen_has_step && ct.can_split(shed) && (child_ok || queen_dragon) && !king_free_step && !body_keep && (safe_forward_move_count == 0 || (assassin_incoming && P.evasion_split && !queen_dragon))) {
            g_site = 2950;
            turn_split(ct, shed);
            uint64_t p_msg = encode_sonar_64(MSG_PEARL_CLAIM, my_id, head_pos.x, head_pos.y, 2);
            queue_sonar(Direction::NORTH, p_msg);
            queue_sonar(Direction::EAST,  p_msg);
            queue_sonar(Direction::SOUTH, p_msg);
            queue_sonar(Direction::WEST,  p_msg);
            finish_turn(ct);
            continue;
        }

        // -------------------------------------------------------------------
        // 8. Move Selection & Failsafe Execution
        // -------------------------------------------------------------------
        // Walk lookahead (P.walk_lookahead moves): the longest walk open from
        // each step, counting only what we can know: kelp, every body in
        // sight until its tail has drawn past (g_vacate), our own body
        // following us. Leaving our window or taking a good portal counts as
        // out. Replays rewound from each death (oracle.py): on 7% of them the
        // step taken had no walk on while another step did, and that step
        // had merely scored lower (flood space counts tiles, not a way
        // through them: a 2 long dragon dies in a 4 tile nook that passes).
        int walk[4] = {0, 0, 0, 0};
        if (P.walk_lookahead > 0 && P.timed_space > 0 && !feeding) {
            int const cap = std::min(P.walk_lookahead, 14);
            int deepest = 0;
            for (size_t i = 0; i < 4; ++i) {
                if (moves[i].is_hard_invalid) continue;
                Direction const d = moves[i].dir;
                if (cur_head_tile && cur_head_tile->get_edge(d).is_portal()) walk[i] = cap;
                else {
                    Position const n = head_pos.add_dir(d);
                    walk[i] = walk_depth(Position(((n.x % map_w) + map_w) % map_w, ((n.y % map_h) + map_h) % map_h), d, cap);
                }
                deepest = std::max(deepest, walk[i]);
            }
            // A step with no walk on is refused when another has one; a
            // deliberate dead end (tunnel harvest: we shed our way out) stays.
            for (size_t i = 0; i < 4 && !walk_cut; ++i) {  // (a walk cut short for CPU says nothing about the others)
                if (moves[i].is_hard_invalid || moves[i].cul_de_sac) continue;
                if (walk[i] < cap && deepest >= cap) moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                else if (walk[i] < deepest) moves[i].score -= P.walk_short_penalty * (deepest - walk[i]);
            }
        }

        MoveCandidate* best = nullptr;
        for (size_t i = 0; i < 4; ++i) {
            if (moves[i].is_hard_invalid) continue;
            if (!best || moves[i].score > best->score) best = &moves[i];
        }

        int fallback = 0;  // 1: every move refused (salvation), 2: every move fatal
        if (!best) {
            fallback = 1;
            int max_salvation_space = -1000000;
            for (size_t i = 0; i < 4; ++i) {
                Direction d = dir_list[i];
                if (d == current_facing.get_opposite()) continue;
                if (cur_head_tile && !cur_head_tile->get_edge(d).is_passable()) continue;
                if (g_macro.is_kelp(head_pos, d)) continue;

                if (cur_head_tile && cur_head_tile->get_edge(d).is_portal()) {
                    if (portal_exit_blocked(ct, head_pos, d)) continue;
                    if (P.portal_probe && g_probe_state == 2 && g_probe.dir == d) continue;  // the echo struck a dragon
                    // The queen crosses only on a clear echo: blind, she landed on a
                    // body beyond the portal (Portals v horse, rounds 172 and 242).
                    if (my_id <= 1 && P.portal_probe && !(g_probe_state == 1 && g_probe.dir == d)) continue;
                    Position land;
                    if (queen_dragon && graph_step(ct, head_pos, d, land) && queen_pocket_trap(land)) continue;
                    if (P.no_holes && round < 498 && graph_step(ct, head_pos, d, land) && portal_cell(land, map_w)) continue;
                    best = &moves[i];
                    break;
                }

                Position p = head_pos.add_dir(d);
                bool body_block = false;
                for (const auto& bp : my_body_segments) {
                    if (p == bp) { body_block = true; break; }
                }
                if (body_block) continue;

                Tile const* t = ct.get_tile(p);
                if (t && t->get_dragon()) continue;
                // Every move was refused: take the roomiest, measured before
                // the refusal (flood_space is only filled in for accepted
                // moves, so it read 0 for all of them and the first free
                // direction won, often down a dead end: Kings on Trauma
                // walked into the L and harpooned their length away). A dead
                // end comes last: it can only be left by shedding the head.
                int room = std::max(moves[i].flood_space, moves[i].soft_space);
                // Timed space (timed_space 2): measured again counting the
                // bodies that will have moved off by the time we get there;
                // a step from which we can follow our own tail round beats
                // any other (48 deaths a game came right after this choice).
                if (P.timed_space == 2) {
                    g_timed_space = true;
                    SpaceEvaluation const ts = evaluate_space_safety(ct, p, d, my_len, my_id, my_tail_pos, map_w, map_h);
                    g_timed_space = false;
                    room = std::max(room, ts.total_space) + (ts.can_reach_tail ? 500 : 0);
                }
                // The longest walk on beats room (a refused step was not measured above).
                if (P.walk_lookahead > 0 && P.timed_space > 0) {
                    int const cap = std::min(P.walk_lookahead, 14);
                    room += 2000 * walk_depth(Position(((p.x % map_w) + map_w) % map_w, ((p.y % map_h) + map_h) % map_h), d, cap);
                }
                if (moves[i].soft_dead_end) room -= 1000;
                if (moves[i].hole || no_go(p, d))
                    room -= 500000;  // certain death: only before boxing in an ally
                if (queen_dead_end(p)) room -= 400000;
                if (queen_blind(p, d)) room -= 150000;
                // Any room at all beats boxing in an ally (it dies for sure) or
                // shutting a farmer in its room.
                if (P.ally_cut_penalty > 0 && cuts_off_ally(ct, p)) room -= 100000;
                if (room::occupied_door(ct, chamber_world, p)) room -= 100000;
                if (P.queen_berth && our_queen_seen.x != -1 &&
                    torus_dist(p.x, p.y, our_queen_seen.x, our_queen_seen.y, map_w, map_h) <= P.queen_berth_dist) room -= 200000;
                if (reach_rule && !feeding && enemy_reaches(p)) room -= 50000;
                if (queen_crowned && P.queen_crown_leash > 0 && !g_queen_home.empty()) {
                    Position const q = wrap_pos(p, map_w, map_h);
                    int const hd = g_queen_home[static_cast<std::size_t>(to_idx(q.x, q.y, map_w))];
                    if (hd > P.queen_crown_leash) room -= static_cast<int>(P.queen_leash_weight) * (std::min<int>(hd, 60) - P.queen_crown_leash);
                }
                if (room > max_salvation_space) {
                    max_salvation_space = room;
                    best = &moves[i];
                }
            }
        }

        // Last Resort: fully trapped, every move is fatal. Blindly holding our
        // facing often rammed an allied head and killed two of ours (h2h deaths
        // with no enemy near). Die on an enemy head if one touches us, else on
        // anything that is not a friendly head.
        if (!best) {
            fallback = 2;
            int best_rank = -2;
            for (size_t i = 0; i < 4; ++i) {
                Direction d = dir_list[i];
                if (d == current_facing.get_opposite()) continue;
                int rank = 0;
                Tile const* t = ct.get_tile(head_pos.add_dir(d));
                DragonPart const* occ = t ? t->get_dragon() : nullptr;
                bool blocked = (cur_head_tile && !cur_head_tile->get_edge(d).is_passable()) || g_macro.is_kelp(head_pos, d);
                if (!blocked && occ && occ->is_head()) rank = (occ->get_team() == ct.get_team()) ? -1 : 2;
                else if (!blocked && !occ) rank = 1;
                // Through a portal the tile beside the edge is not where we
                // land: a locked exit holds an allied head (it would die too).
                if (!blocked && cur_head_tile && cur_head_tile->get_edge(d).is_portal()) {
                    rank = portal_exit_blocked(ct, head_pos, d) ? -1 : 1;
                    // ...but only a lock on the landing itself, or a body we
                    // can see there. A lock beside the landing (the other
                    // mouth of the pair is the next tile) or an echo off
                    // something further down the beam is a doubt, and the
                    // other choice here is a wall. On Queen of Spades 22 of
                    // our 40 own-move deaths a game were heads standing on
                    // one of its 8 portal tiles: boxed in a pocket's exit,
                    // they shed, and the head piece then took the wall.
                    if (rank < 0 && P.portal_last_resort) {
                        Position land;
                        if (graph_step(ct, head_pos, d, land)) {
                            Tile const* lt = ct.get_tile(land);
                            DragonPart const* lo = lt ? lt->get_dragon() : nullptr;
                            bool held = lo && lo->is_head() && lo->get_team() == ct.get_team();
                            for (auto const& l : g_portal_locks) held |= l.at == land;
                            rank = held ? -1 : lo ? 0 : 1;
                        }
                    }
                }
                if (rank > best_rank) {
                    best_rank = rank;
                    best = &moves[i];
                }
            }
        }

        Direction final_dir = best ? best->dir : current_facing;
#ifdef MOVE_DEBUG
        {
            int n = 0;
            for (int i = 0; i < 4; ++i) {
                if (moves[i].is_hard_invalid || moves[i].score <= -1e8) n += std::snprintf(g_dbg + n, sizeof g_dbg - n, "X%d ", moves[i].why);
                else n += std::snprintf(g_dbg + n, sizeof g_dbg - n, "%d/p%d ", static_cast<int>(moves[i].score / 1000.0), std::min(moves[i].dist_to_pearl, 99));
            }
            int const tg = g_strat.target();
            std::snprintf(g_dbg + n, sizeof g_dbg - n, "T%d,%d vp%d", tg >= 0 ? tg % map_w : -1, tg >= 0 ? tg / map_w : -1,
                          static_cast<int>(my_voronoi_pearls.size()));
        }
#endif

        if (cur_head_tile && cur_head_tile->get_edge(final_dir).is_portal()) {
            g_just_exited_portal_id = cur_head_tile->get_edge(final_dir).get_portal_id();
        } else {
            g_just_exited_portal_id = -1;
        }

        g_site = fallback == 0 ? 3054 : -fallback;
        // Free travel: the first ceil(L / 4) steps of a turn cost nothing, and
        // the top teams spend them on half their turns (our 9+ long dragons
        // moved 1.15-1.46 steps a turn to their 2.0). After the step chosen
        // above, carry on along the walking path towards our nearest pearl
        // (or the champion we feed) while each step is free, open, clear of
        // enemy heads and leaves room for the whole body.
        std::vector<Direction> travel{final_dir};
        int const travel_free = (my_len + 3) / 4;
        if (P.free_travel && fallback == 0 && travel_free >= 2 && (!am_queen || P.queen_forage) && !g_just_exited_portal_id_set_this_turn(cur_head_tile, final_dir)) {
            Position at = head_pos.add_dir(final_dir);
            Tile const* at_t = ct.get_tile(at);
            std::vector<Position> goals;
            if (feeding && feed_goal.x != -1) goals.push_back(champ_head.x != -1 ? champ_head : feed_goal);
            else {
                auto const& tp = my_voronoi_pearls.empty() ? visible_pearls : my_voronoi_pearls;
                for (Position const& p : tp) if (ct.get_tile(p)) goals.push_back(p);
            }
            // No pearl to walk to: keep straight on (free_travel_explore), the
            // same checks at every step. Exploring costs nothing extra.
            bool const cruise = goals.empty() && P.free_travel_explore && !feeding && !am_queen;  // a foraging queen runs only to pearls
            bool stop = !at_t || at_t->has_pearl() || (goals.empty() && !cruise);
            std::vector<Position> walked{at};
            Direction facing = final_dir;
            for (int s = 1; s < travel_free && !stop; ++s) {
                int const here = cruise ? 1 : find_corridor_dist(ct, at, goals, map_w, map_h);
                int best_d = here;
                Direction best_dir = facing;
                Position best_p(-1, -1);
                for (Direction d : Direction::get_direction_list()) {
                    if (d == facing.get_opposite()) continue;
                    Tile const* ft = ct.get_tile(at);
                    if (!ft || !ft->get_edge(d).is_passable() || ft->get_edge(d).is_portal() || g_macro.is_kelp(at, d)) continue;
                    Position const nx = at.add_dir(d);
                    Tile const* nt = ct.get_tile(nx);
                    if (!nt || nt->get_dragon() || nx == head_pos) continue;
                    if (P.feed_keep_off > 0 && feeding && champ_head.x != -1 && nt->has_pearl() &&
                        torus_dist(nx.x, nx.y, champ_head.x, champ_head.y, map_w, map_h) <= P.feed_keep_off) continue;  // the champion's drops
                    if (std::find(walked.begin(), walked.end(), nx) != walked.end()) continue;
                    bool near_enemy = false;
                    for (auto const& e : enemies)
                        if (e.is_head && torus_dist(nx.x, nx.y, e.pos.x, e.pos.y, map_w, map_h) <= 2) near_enemy = true;
                    if (near_enemy || (reach_rule && enemy_reaches(nx))) continue;
                    if (cruise && d != facing && !nt->has_pearl()) continue;  // straight on only
                    int const dd = (nt->has_pearl() || cruise) ? 0 : find_corridor_dist(ct, nx, goals, map_w, map_h);
                    if (dd >= best_d) continue;
                    SpaceEvaluation const sp = evaluate_space_safety(ct, nx, d, my_len, my_id, my_tail_pos, map_w, map_h);
                    if (sp.is_cul_de_sac || sp.corridor_has_teammate || (!sp.can_reach_tail && sp.total_space < my_len + 4)) continue;
                    best_d = dd; best_dir = d; best_p = nx;
                }
                if (best_p.x == -1) break;
                travel.push_back(best_dir);
                walked.push_back(best_p);
                at = best_p;
                facing = best_dir;
                if (Tile const* bt = ct.get_tile(best_p); bt && bt->has_pearl()) stop = true;  // eat, then stop
            }
        }
        if (travel.size() > 1) {
            g_site = 3055;
            turn_moves(ct, travel);
        } else {
            turn_move(ct, final_dir);
        }

        // -------------------------------------------------------------------
        // 9. 4-Way 64-Bit Sonar Broadcast
        // -------------------------------------------------------------------
        int msg_type = MSG_PEARL_CLAIM;
        int tx = (chosen_pearl_target.x != -1) ? chosen_pearl_target.x : head_pos.x;
        int ty = (chosen_pearl_target.y != -1) ? chosen_pearl_target.y : head_pos.y;

        if (!my_voronoi_pearls.empty()) {
            msg_type = MSG_PEARL_BROADCAST;
            tx = my_voronoi_pearls[0].x;
            ty = my_voronoi_pearls[0].y;
        } else if (is_isolated_king) {
            msg_type = MSG_KING_BEACON;
            tx = head_pos.x;
            ty = head_pos.y;
        } else if (g_macro.last_enemy_sighting.x != -1 && round - g_macro.last_enemy_round <= 5) {
            msg_type = MSG_ENEMY_ALERT;
            tx = g_macro.last_enemy_sighting.x;
            ty = g_macro.last_enemy_sighting.y;
        }

        uint64_t payload = encode_sonar_64(msg_type, my_id, tx, ty, my_len);
        // Endgame: announce ourselves as champion, or relay the champion we heard.
        // Before the endgame the crown beacon takes every other round, so pearl
        // and enemy reports still get through.
        // Once the queen is fed (queen_feed_from) her beacon is relayed every
        // round, and a King that has heard her relays her instead of itself:
        // on Maze no dragon of ours fed her before r420 (the Kings' own
        // beacons held the team's single champion record).
        bool const queen_feed_time = P.queen_rules && P.queen_seek_from > 0 && P.queen_feed_from > 0 && round >= P.queen_feed_from;
        std::array<uint64_t, 4> relay_dir{};  // split_champion relays (N, E, S, W)
        bool const crown_beacon = round >= elect_round || (king_active && round % 2 == 0) ||
                                  (P.queen_rules && (queen_dragon || (queen_heard && (round % 2 == 0 || queen_feed_time))));
        if (crown_beacon && !g_macro.isolated_map_confirmed) {
            if (am_champion || (am_king && !(queen_heard && queen_feed_time)) || queen_dragon) {
                payload = encode_sonar_64(MSG_CHAMPION, my_id, head_pos.x, head_pos.y, my_len) |
                          (static_cast<uint64_t>(queen_dragon) << 20) | (static_cast<uint64_t>(queen_dragon && queen_hunted) << 24) |
                          (static_cast<uint64_t>(queen_dragon && queen_hostile) << 25);
            } else if (P.split_champion) {
                split_relays(relay_dir);
            } else if (champ_known && g_champ.hops < (g_champ.queen ? P.queen_max_hops : CHAMP_MAX_HOPS)) {
                payload = encode_sonar_64(MSG_CHAMPION, g_champ.id, g_champ.pos.x, g_champ.pos.y, g_champ.len) |
                          (static_cast<uint64_t>(g_champ.hops + 1) << 10) | (static_cast<uint64_t>(g_champ.queen) << 20) |
                          (static_cast<uint64_t>(g_champ.queen && g_champ.sos) << 24);
            }
        }

        {
            auto const all_dirs = Direction::get_direction_list();
            for (int k = 0; k < 4; ++k)
                queue_sonar(all_dirs[k], relay_dir[static_cast<std::size_t>(k)] ? relay_dir[static_cast<std::size_t>(k)] : payload);
        }
        // Tell teammates when all we see is barren (one beam, turning each
        // round; the champion beacon keeps all four late on).
        if (window_barren && round < P.champ_elect_round) {
            queue_sonar(Direction::get_direction_list()[round % 4], encode_sonar_64(MSG_BARREN, my_id, head_pos.x, head_pos.y, 0));
        }

        finish_turn(ct);
    }

    return 0;
}
