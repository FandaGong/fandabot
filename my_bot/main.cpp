#include "helper.hpp"
#include "params.hpp"
#include "map_strategy.hpp"
#include "map_profiles.hpp"
#include "chamber_tactics.hpp"
#include "squeeze.hpp"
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
constexpr int MSG_TRADE_CALL      = 11; // one of ours faces the enemy head at (tx, ty): wingmen close in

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
    g_queue.push(s_idx, 0);

    while (!g_queue.empty() && result.total_space < space_cap) {
        int curr_idx = g_queue.pop_val();
        g_queue.pop_dist();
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
            // Treat non-tail dragon parts as obstacles
            if (nt && nt->get_dragon() && (my_tail.x == -1 || nxt != my_tail)) continue;

            g_bfs_visited[nidx] = 1;
            g_queue.push(nidx, 0);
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
        if (exits == 0) { r.is_pit = true; return r; }
        if (exits > 1) return r;
        prev = curr;
        curr = next_pos;
    }
    return r;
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

// Walking distance to the hunt target over the remembered map (pursuit.hpp),
// kept while the target stays put.
// Pockets of the identified map (pursuit::enclosure): empty until it is known.
static std::vector<int16_t> g_pockets;
// Rally point of the identified map (Profile::rally) and walking distance to it.
static Position g_rally(-1, -1);
static std::vector<int16_t> g_rally_field;
static std::vector<int16_t> g_dead_depth;  // steps into a dead-end branch of the identified map (0: on a loop)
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
// Trade calls heard (MSG_TRADE_CALL): enemy heads an ally has squared up to.
struct TradeCall { Position pos; int round; };
static std::vector<TradeCall> g_trade_calls;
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
    bool fresh(int now) const { return now - round <= 3; }
};
static ChampionInfo g_champ;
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
inline void turn_move(Controller& ct, Direction d) {
    ct.make_move(d);
    g_turn_steps = {d};
}
inline void turn_moves(Controller& ct, std::vector<Direction> const& ds) {
    ct.make_moves(ds);
    g_turn_steps = ds;
}
inline void turn_split(Controller& ct, int child) {
    ct.do_split(child);
    g_turn_steps.clear();  // the head stays where it is
}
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
    // A fresh long enemy head goes out on another beam (and is relayed).
    if (g_long_enemy.len > 0 && g_round - g_long_enemy.round <= 3) {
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
        // Hunger: rounds since this dragon last grew. A hungry one stops
        // waiting on the spawners it knows and goes looking (see restless_after).
        static int s_prev_len = -1, s_last_eat = -1;
        if (s_prev_len < 0 || my_len > s_prev_len) s_last_eat = round;
        s_prev_len = my_len;
        int const hungry_rounds = round - s_last_eat;
        g_strat.set_hunger(hungry_rounds);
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
            pursuit::dead_end_depth(g_strat.known().next, map_w * map_h, g_dead_depth);
            g_exits.assign(static_cast<std::size_t>(map_w) * map_h, 0);
            for (std::size_t e = 0; e < g_strat.known().edge_type.size(); ++e)
                if (g_strat.known().edge_type[e] == 0) g_exits[e / 4]++;
            ct.set_indicator_string(g_strat.label());
        } else if (g_strat.just_lost()) {
            g_pockets.clear();
            g_rally = Position(-1, -1);
            g_dead_depth.clear();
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
        bool side_changed = false;
        for (auto const& tile : ct.get_tiles()) {
            DragonPart const* part = tile.get_dragon();
            if (part && part->get_id() < g_strat.num_originals())
                side_changed |= g_strat.learn_from_original(part->get_id(), part->get_team() == unswbc::Team::A);
        }
        std::erase_if(g_portal_locks, [&](PortalLock const& l) { return l.until < round; });
        std::erase_if(g_bad_portals, [&](BadPortal const& b) { return b.until < round; });
        std::erase_if(g_trade_calls, [&](TradeCall const& c) { return c.round < round - 2; });
        // We crossed a portal last turn: this is its landing.
        if (g_just_exited_portal_id != -1) g_scout = {g_just_exited_portal_id, head_pos, round};

        for (uint64_t msg : ct.get_sonar_messages()) {
            int s_type, s_id, s_len, s_tx, s_ty;
            if (decode_sonar_64(msg, s_type, s_id, s_len, s_tx, s_ty)) {
                if ((msg >> 21) & 1) side_changed |= g_strat.learn_side(((msg >> 22) & 1) != 0);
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
                } else if (s_type == MSG_TRADE_CALL) {
                    if (s_tx < map_w && s_ty < map_h) g_trade_calls.push_back({Position(s_tx, s_ty), round - 1});
                } else if (s_type == MSG_LONG_ENEMY) {
                    if (s_tx < map_w && s_ty < map_h) note_long_enemy(Position(s_tx, s_ty), s_len, round - 1 - s_id);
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

        // Rally point: the open tile deepest in our half (furthest from the
        // enemy's spawns relative to ours, within 15 steps of ours). Every
        // dragon computes the same one from the map alone.
        if (g_strat.map_known() && !g_exits.empty() && (g_rally.x == -1 || side_changed)) {
            g_rally = Position(-1, -1);
            for (int need = 4; need >= 2 && g_rally.x == -1; --need) {
                int best = -100000;
                for (int ti = 0; ti < map_w * map_h; ++ti) {
                    if (g_exits[ti] < need || g_pockets[ti] != pursuit::OPEN_WATER) continue;
                    Position const tp(idx_x(ti, map_w), idx_y(ti, map_w));
                    int const hd = g_strat.home_dist_at(tp), ad = g_strat.away_dist_at(tp);
                    if (hd < 0 || ad < 0 || hd > 15) continue;
                    if (ad - hd > best) { best = ad - hd; g_rally = tp; }
                }
            }
            if (g_rally.x != -1) pursuit::hunt_field(ChamberWorld{ct}, map_w, map_h, g_rally, 250, g_rally_field);
        }
        auto const echoes = ct.get_sonar_echoes();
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
                    p_time <= torus_dist(head_pos.x, head_pos.y, pos.x, pos.y, map_w, map_h) + 1) {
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

        {
            std::vector<std::pair<int, int>> parts;  // (enemy id, visible parts)
            for (auto const& e : enemies) {
                auto it = std::find_if(parts.begin(), parts.end(), [&](auto const& p) { return p.first == e.id; });
                if (it == parts.end()) parts.push_back({e.id, 1});
                else it->second++;
            }
            for (auto const& p : parts) g_enemy_max_len = std::max(g_enemy_max_len, p.second);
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
        }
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
        // Merge crowns: in mazes the beacon stops at kelp and several dragons
        // crown themselves (Slithery r490: 29, 29, 27, 23, 19). One that sees
        // a longer ally (by 2+) feeds it instead.
        bool const bigger_ally_seen = P.merge_visible && round >= P.feed_round && king_near_len >= my_len + 2 && king_near_len >= 6;
        Position const bigger_ally = king_near;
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
        bool const am_queen = P.queen_rules && my_id <= 1;
        bool const queen_heard = P.queen_rules && champ_heard && g_champ.queen;
        bool const may_trade_q = g_strat.may_trade(ct) && !am_queen;
        // Rally (Profile::rally): only a dragon near the rally point may
        // crown itself (one that already is keeps the crown).
        static bool s_was_champion = false;
        int const rally_d = (P.rally && g_rally.x != -1 && !g_rally_field.empty()) ? g_rally_field[head_idx] : -1;
        bool const rally_ok = rally_d < 0 || s_was_champion || rally_d <= P.rally_radius;
        bool const am_champion = am_queen ? round >= (P.queen_grow_round < 0 ? P.champ_elect_round : P.queen_grow_round)
            : (round >= P.champ_elect_round && !bigger_ally_seen && !queen_heard && rally_ok &&
               (!champ_heard || my_len > g_champ.len || (my_len == g_champ.len && (my_id & 0x3F) <= g_champ.id)));
        if (am_champion && !am_queen && my_len >= 6) s_was_champion = true;
        else if (!am_champion) s_was_champion = false;
        // Dying for the champion needs a fresh report: its beacon stops when
        // it dies, and feeders kept dying by whoever stood near its last spot.
        // Endgame assassin: a short dragon with a fresh report of the enemy's
        // long dragon much nearer than our champion walks there to trade
        // heads with it (5a, by the real way: pursuit.hpp) instead of feeding.
        bool const endgame_striker = P.endgame_strike && round >= P.feed_round && !am_champion && !am_queen && may_trade_q &&
            my_len <= P.assassin_max_len && g_long_enemy.pos.x != -1 && g_long_enemy.len >= P.crown_strike_min_len &&
            round - g_long_enemy.round <= (P.hunt_paths ? P.hunt_memory : P.assassin_sighting_age) &&
            torus_dist(head_pos.x, head_pos.y, g_long_enemy.pos.x, g_long_enemy.pos.y, map_w, map_h) * P.endgame_strike_ratio <=
                (champ_heard ? torus_dist(head_pos.x, head_pos.y, g_champ.pos.x, g_champ.pos.y, map_w, map_h) : 99);
        bool const feeding = !endgame_striker && round >= P.feed_round && round <= LAST_FEED_ROUND && !am_champion && !am_queen && !g_macro.isolated_map_confirmed &&
            ((round - g_champ.round <= P.feed_report_age &&
              ((queen_heard && P.queen_feed) || (!queen_heard && g_champ.len >= my_len + 2 && g_champ.len >= 6)) &&
              torus_dist(head_pos.x, head_pos.y, g_champ.pos.x, g_champ.pos.y, map_w, map_h) + g_champ.hops <= 499 - round - 4) ||
             bigger_ally_seen);
        // Not before the profile is settled: the general one would stand in for a map that turns the King off.
        bool const king_active = P.king && round >= P.king_from_round && g_strat.settled() && !g_macro.isolated_map_confirmed;
        bool const longer_ally_seen = king_near_len > my_len || (king_near_len == my_len && king_near_id < my_id);
        bool const am_king = king_active && my_len >= P.king_min_len && !longer_ally_seen &&
            (!champ_known || my_len > g_champ.len || (my_len == g_champ.len && (my_id & 0x3F) <= g_champ.id));
        // From the champion election workers also yield to the longest ally
        // in sight where the King is off (Schooltime, Big Empty): our long
        // dragons were boxed in by our own swarm.
        bool const yield_active = king_active || (P.yield_to_champion && round >= P.champ_elect_round && !g_macro.isolated_map_confirmed);
        if (am_king || !yield_active || king_near_len < P.king_min_len || king_near_len <= my_len) king_near = Position(-1, -1);
        // Our queen in sight: everyone keeps clear of it, all game (7b).
        bool queen_escort = false;
        Position our_queen_seen(-1, -1);
        if (P.queen_rules && !am_queen) {
            for (auto const& a : allies)
                if (a.is_head && a.id <= 1) {
                    our_queen_seen = a.pos;
                    if (P.queen_yield) { king_near = a.pos; king_near_dir = a.dir; }
                }
            if (our_queen_seen.x != -1 && P.queen_escort_weight > 0 && my_len <= P.queen_guard_max_len && my_units >= P.queen_escort_min_units) {
                int const mine = torus_dist(head_pos.x, head_pos.y, our_queen_seen.x, our_queen_seen.y, map_w, map_h);
                int nearer = 0;
                for (auto const& a : allies)
                    if (a.is_head && a.id > 1 && torus_dist(a.pos.x, a.pos.y, our_queen_seen.x, our_queen_seen.y, map_w, map_h) < mine) ++nearer;
                queen_escort = nearer < 2;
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
                if (!a.is_head || (a.id & 0x3F) != g_champ.id) continue;
                int parts = 0;
                for (auto const& b : allies) parts += (b.id == a.id);
                if (parts > best_parts) { best_parts = parts; champ_head = a.pos; }
            }
        }
        if (feeding && champ_head.x == -1) {
            // ...else the visible allied head nearest its last report.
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
        if (feeding && champ_head.x == -1 && bigger_ally_seen) champ_head = bigger_ally;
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
        // Crowding gate: a child born into a pocket already full of our own
        // dragons just boxes itself (and its siblings) in against the kelp.
        // Once expansion is under way, hold the split and keep growing until
        // the parent has moved somewhere with room (opp spreads heads wider).
        // Stronghold only: its kelp pockets are where this pays (c24).
        bool crowded = false;
        if (g_strat.on_map("stronghold") && my_units >= 10) {
            int heads_near = 0, parts_near_tail = 0;
            for (const auto& a : allies) {
                if (a.is_head && torus_dist(head_pos.x, head_pos.y, a.pos.x, a.pos.y, map_w, map_h) <= 3) heads_near++;
                if (my_tail_pos.x != -1 && torus_dist(my_tail_pos.x, my_tail_pos.y, a.pos.x, a.pos.y, map_w, map_h) <= 2) parts_near_tail++;
            }
            crowded = (2 * heads_near + parts_near_tail >= 6);
        }

        bool const allow_split = (!is_isolated_king && !crowded && !(am_champion && (round >= P.feed_round || am_queen)) && !am_king && !feeding && my_units < P.max_units && round <= P.split_until_round);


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
        bool const may_grow_split = allow_split && my_len >= required_split_len && ct.can_split(2) && !tail_on_portal &&
                                    body_known && !(P.pocket_no_split && g_strat.portal_pocket(head_pos.x, head_pos.y)) && !pocket_shared;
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
               : crowded ? 'C'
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
        if (child_exit && ct.can_split(child_len)) {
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

        // -------------------------------------------------------------------
        // 5. Targeted Kamikaze Assassin (Small Drone vs. Enemy >= 4)
        // -------------------------------------------------------------------
        if (may_trade_q && my_len <= 3 && !enemies.empty()) {
            bool sprint_killed = false;

            for (Direction d1 : Direction::get_direction_list()) {
                if (d1 == current_facing.get_opposite()) continue;
                if (cur_head_tile && !cur_head_tile->get_edge(d1).is_passable()) continue;
                if (cur_head_tile && cur_head_tile->get_edge(d1).is_portal()) continue;
                if (g_macro.is_kelp(head_pos, d1)) continue;

                Position step1 = head_pos.add_dir(d1);
                Tile const* t1 = ct.get_tile(step1);
                if (!t1 || t1->get_dragon()) continue;

                for (Direction d2 : Direction::get_direction_list()) {
                    if (d2 == d1.get_opposite()) continue;
                    if (!t1->get_edge(d2).is_passable()) continue;
                    if (t1->get_edge(d2).is_portal()) continue;
                    if (g_macro.is_kelp(step1, d2)) continue;

                    Position step2 = step1.add_dir(d2);

                    for (auto const& e : enemies) {
                        // Supported sprint trade (cheji bt, 2122 elo, beat us 10-0):
                        // 29% of its trades sprinted in, and 71% had one of its
                        // heads within 4 to eat the drops (ours 52%); it ate
                        // 78 trade drops a game to our 30. Only a trade that
                        // pays (hunt_target: an up-trade, or our head nearer the
                        // drops than any of theirs).
                        bool const want = P.kamikaze_sprint ? (e.length >= 4 || e.length > my_len)
                                                            : (P.support_sprint_trade && hunt_target(e));
                        if (e.is_head && want) {
                            if (step2 == e.pos) {
                                g_site = 1966;
                                turn_moves(ct, {d1, d2});
                                finish_turn(ct);
                                sprint_killed = true;
                                break;
                            }
                        }
                    }
                    if (sprint_killed) break;
                }
                if (sprint_killed) break;
            }
            if (sprint_killed) continue;
        }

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
        if (P.queen_rules && P.queen_strike && !am_queen && !am_king && my_units >= 2) {
            for (auto const& e : enemies) {
                if (e.is_head && e.id <= 1) {
                    crown_target = e.pos;
                    crown_target_seen = true;
                    note_long_enemy(e.pos, 60, round);
                }
            }
        }
        // Queen's guard: an enemy head within queen_guard_reach of our queen
        // is struck the same way (the nearest to her first).
        if (!crown_target_seen && P.queen_rules && our_queen_seen.x != -1 && P.queen_guard_reach > 0 && !am_king && my_units >= 3 && my_len <= P.queen_guard_max_len) {
            int best = 99;
            for (auto const& e : enemies) {
                if (!e.is_head) continue;
                int const dq = torus_dist(e.pos.x, e.pos.y, our_queen_seen.x, our_queen_seen.y, map_w, map_h);
                if (dq <= P.queen_guard_reach && dq < best) { best = dq; crown_target = e.pos; crown_target_seen = true; }
            }
        }
        if (!crown_target_seen && P.crown_strike_round > 0 && round >= P.crown_strike_round && !am_king && !am_champion && !feeding &&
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

        // -------------------------------------------------------------------
        // 5b. Up-Trade Strike (copied from top-ladder opp: it trades any head
        // that is longer than the attacker, sprinting 2 steps when it has the
        // segment to pay). Enemy lengths are counted from visible parts, so
        // they are lower bounds and the trade is never worse than even. Only
        // expendable dragons strike: a long one is likely our champion.
        // -------------------------------------------------------------------
        if (may_trade_q && my_len >= 2 && my_len <= 5 && !enemies.empty()) {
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

        // -------------------------------------------------------------------
        // 5q. The queen. Long before round 500 it stays nimble: past
        // queen_len_cap it drops its tail as a worker (a 20-60 long queen
        // boxed itself in and shed down to nothing). With an enemy head
        // within queen_escape_reach it runs: the free steps (ceil(L / 4))
        // that end furthest from every enemy head in sight.
        // -------------------------------------------------------------------
        static bool s_prisoner_queen = false;  // a queen that starts long (PD, Autarky, Slithery: in a dead end)
        if (am_queen && round == 0 && my_len > P.queen_nest_max_start) s_prisoner_queen = true;
        int const queen_cap_until = P.queen_cap_until < 0 ? P.feed_round : P.queen_cap_until;
        int const queen_cap = round >= P.queen_final_round ? 0 : round < queen_cap_until ? P.queen_len_cap : P.queen_late_cap;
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
            std::vector<Position> blocked, ally_heads, pearls_seen;
            for (auto const& tile : ct.get_tiles()) {
                DragonPart const* part = tile.get_dragon();
                if (part && part->get_id() != my_id) {
                    blocked.push_back(tile.get_position());
                    if (part->is_head() && part->get_team() == ct.get_team()) ally_heads.push_back(tile.get_position());
                }
                if (tile.has_pearl()) pearls_seen.push_back(tile.get_position());
            }
            pursuit::Config cfg;
            cfg.turns = P.queen_search_turns;
            cfg.min_enemy_len = 2;
            cfg.free_steps = std::min(3, (my_len + 3) / 4);
            cfg.paid_steps = std::clamp(my_len - 3, 0, P.queen_search_paid);
            cfg.w_pearl = (queen_cap <= 0 || my_len < queen_cap + P.queen_cap_slack - 1) ? 400.0 : -200.0;
            if (!g_pockets.empty() && P.queen_trap_weight > 0) {
                cfg.pockets = &g_pockets;
                cfg.trap_size = P.queen_trap_size;
                cfg.w_trap = P.queen_trap_weight;
            }
            if (!g_exits.empty() && P.queen_corridor_penalty > 0) {
                cfg.exits = &g_exits;
                cfg.w_narrow = P.queen_corridor_penalty;
            }
            if (!threats.empty()) {
                pursuit::Result const fr = pursuit::flee(ChamberWorld{ct}, map_w, map_h, room_body, blocked, ally_heads,
                                                         pearls_seen, threats, cfg);
                if (fr.margin <= P.queen_search_margin && !fr.path.empty()) {
                    g_site = 5104;
                    if (fr.path.size() == 1) turn_move(ct, fr.path[0]);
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
        if (am_queen && !s_prisoner_queen && queen_cap > 0 && my_len >= queen_cap + P.queen_cap_slack && my_units < P.max_units &&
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
        if (am_queen && P.queen_nest && !s_prisoner_queen) {
            std::vector<Position> pearls_seen;
            for (auto const& tile : ct.get_tiles())
                if (tile.has_pearl()) pearls_seen.push_back(tile.get_position());
            bool const hungry = queen_cap <= 0 || my_len < queen_cap + P.queen_cap_slack - 1;
            auto const dir_list = Direction::get_direction_list();
            // Allies with six or more parts in sight.
            auto long_ally = [&](int id) {
                int parts = 0;
                for (auto const& a : allies) parts += a.id == id;
                return parts >= 6;
            };
            double best_score = -1e18;
            int best_i = -1;
            for (int i = 0; i < 4; ++i) {
                Direction const d = dir_list[i];
                if (d == current_facing.get_opposite()) continue;
                if (!cur_head_tile || !cur_head_tile->get_edge(d).is_passable() || cur_head_tile->get_edge(d).is_portal() || g_macro.is_kelp(head_pos, d)) continue;
                Position const nx = head_pos.add_dir(d);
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
                if (lib == 0) sc -= 400000.0;
                if (room < my_len + 3) sc -= 200000.0;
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
                for (auto const& a : allies) {
                    int const adist = torus_dist(nx.x, nx.y, a.pos.x, a.pos.y, map_w, map_h);
                    if (adist <= 1) sc -= 2500.0;
                    // Our own crowd smothers it (dead at round 496 inside the
                    // coils of our 56-long champion, the enemy queen long gone).
                    if (adist <= 3) sc -= P.queen_crowd_weight;
                    // A long body of ours is a moving wall: twice the queen
                    // died in the last 20 rounds shut between the champion
                    // and the kelp with the enemy queen long dead.
                    if (adist <= 3 && long_ally(a.id)) sc -= P.queen_long_ally_weight;
                }
                if (hungry) {
                    if (nt->has_pearl()) sc += 9000.0;
                    int pd = 99;
                    for (Position const& pp : pearls_seen) pd = std::min(pd, torus_dist(nx.x, nx.y, pp.x, pp.y, map_w, map_h));
                    if (pd <= 4) sc += 900.0 * (5 - pd);
                }
                int const ad = g_strat.away_dist_at(nx);
                if (ad >= 0) sc += P.queen_home_pull * std::min(ad, P.queen_home_cap);
                if (d == current_facing) sc += 200.0;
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
                    if (!g_pockets.empty() && g_pockets[to_idx(land.x, land.y, map_w)] < my_len + 3) continue;
                    best_i = i;
                }
            }
            if (best_i >= 0) {
                g_site = 5103;
                turn_move(ct, dir_list[best_i]);
                g_just_exited_portal_id = -1;
                finish_turn(ct);
                continue;
            }
        }

        // -------------------------------------------------------------------
        // 5r. A long dragon runs from short heads. The top teams end our
        // champions head-to-head with 2-5 long dragons (32 of our 12+ long
        // dragons in 30 games, a 47 and a 50 among them): with an enemy head
        // able to stand on ours within long_flee_margin turns it plays its
        // next turns forward (pursuit.hpp) and takes its free steps away.
        // -------------------------------------------------------------------
        if (P.long_flee_min_len > 0 && !am_queen && my_len >= P.long_flee_min_len && !feeding) {
            std::vector<pursuit::Threat> threats;
            for (EnemyHead const& m : g_enemy_heads)
                if (round - m.round <= P.long_flee_memory)
                    threats.push_back({m.pos, m.whole ? m.len : std::max(m.len, 4), round - m.round});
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
                    }
                    if (tile.has_pearl()) pearls_seen.push_back(tile.get_position());
                }
                pursuit::Config cfg;
                cfg.turns = P.long_flee_turns;
                cfg.min_enemy_len = 2;
                cfg.free_steps = std::min(3, (my_len + 3) / 4);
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

        // -------------------------------------------------------------------
        // 5h. Hoover: a long dragon has ceil(L / 4) free steps a turn (a 40
        // moves 10), far more than the sprint search below looks ahead. It
        // walks to the nearest pearl in sight, then the next, while free
        // steps remain, and takes the path if it eats at least hoover_min
        // pearls. Feeders' drops lie in rows beside the champion: this is
        // how it eats them before the enemy does.
        // -------------------------------------------------------------------
        if (P.hoover_min > 0 && (my_len + 3) / 4 >= 3 && !feeding && (P.free_sprint || am_champion)) {
            int const budget = std::min((my_len + 3) / 4, P.hoover_steps);
            std::vector<Direction> path;
            std::vector<Position> used{head_pos};
            Position at = head_pos;
            Direction facing = current_facing;
            int eaten = 0;
            auto blocked_tile = [&](Position q) {
                Tile const* t = ct.get_tile(q);
                if (!t || t->get_dragon()) return true;
                for (Position const& bp : my_body_segments) if (bp == q) return true;
                return std::find(used.begin(), used.end(), q) != used.end();
            };
            while (static_cast<int>(path.size()) < budget) {
                // Breadth-first to the nearest pearl within the steps left.
                int const left = budget - static_cast<int>(path.size());
                struct Node { Position p; int parent; Direction d; int depth; };
                std::vector<Node> nodes{{at, -1, facing, 0}};
                int hit = -1;
                for (std::size_t k = 0; k < nodes.size() && hit < 0; ++k) {
                    Node const cur = nodes[k];
                    if (cur.depth >= left) continue;
                    Tile const* t = ct.get_tile(cur.p);
                    for (Direction d : Direction::get_direction_list()) {
                        if (cur.depth == 0 && d == facing.get_opposite()) continue;
                        if (!t || !t->get_edge(d).is_passable() || t->get_edge(d).is_portal() || g_macro.is_kelp(cur.p, d)) continue;
                        Position const nx = cur.p.add_dir(d);
                        if (blocked_tile(nx)) continue;
                        bool dup = false;
                        for (Node const& o : nodes) if (o.p == nx) { dup = true; break; }
                        if (dup) continue;
                        nodes.push_back({nx, static_cast<int>(k), d, cur.depth + 1});
                        if (ct.get_tile(nx)->has_pearl()) { hit = static_cast<int>(nodes.size()) - 1; break; }
                    }
                }
                if (hit < 0) break;
                std::vector<int> chain;
                for (int k = hit; nodes[k].parent >= 0; k = nodes[k].parent) chain.push_back(k);
                for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
                    path.push_back(nodes[*it].d);
                    used.push_back(nodes[*it].p);
                }
                at = nodes[hit].p;
                facing = nodes[hit].d;
                ++eaten;
            }
            if (eaten >= P.hoover_min && path.size() >= 2) {
                bool bad = false;
                for (auto const& e : enemies)
                    if (e.is_head && torus_dist(at.x, at.y, e.pos.x, e.pos.y, map_w, map_h) <= (am_queen || am_champion ? 2 : 1)) bad = true;
                if (!bad) {
                    SpaceEvaluation const sp = evaluate_space_safety(ct, at, facing, my_len + eaten, my_id, my_tail_pos, map_w, map_h);
                    bad = sp.is_cul_de_sac || sp.corridor_has_teammate || cuts_off_ally(ct, at, used[used.size() - 2]) ||
                          !(sp.has_portal || sp.can_reach_tail || sp.total_space >= my_len + eaten + 6);
                }
                if (!bad) {
                    g_site = 2120;
                    turn_moves(ct, path);
                    g_just_exited_portal_id = -1;
                    finish_turn(ct);
                    continue;
                }
            }
        }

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
        bool const free_multi = (free_eat_on || P.free_speed) && free_steps >= 2;
        if (my_len >= 3 && !feeding && (P.tempo_sprint || P.speed_sprint || free_multi || !enemies.empty())) {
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
                // Tempo: uncontested, a sprint the pearls on its path pay for
                // outright (cheji bt: ~33 such sprints a game, we made none).
                bool const tempo = P.tempo_sprint && pearls >= paid(k) + P.tempo_sprint_margin + (k >= 3 ? 1 : 0);
                bool const free_eat = free_eat_on && paid(k) == 0 && pearls >= 1;
                if (k >= 2 && ((contested && pearls >= paid(k) + (k >= 3 && paid(k) > 0 ? 1 : 0)) || tempo || free_eat)) {
                    Position const land = at;
                    bool bad = false;
                    for (auto const& e : enemies)
                        if (e.is_head && torus_dist(land.x, land.y, e.pos.x, e.pos.y, map_w, map_h) <= 1) bad = true;
                    // The queen lands 3 clear of every enemy head.
                    if (am_queen)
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
                    bool c = contested;
                    int pe = pearls;
                    if (nt->has_pearl()) {
                        pe++;
                        // A fresh death drop is contested by any enemy head
                        // near it (cheji bt sprinted onto 15 trade drops a
                        // game and took 14 within a round; we took 5).
                        if (P.drop_race_sprint && g_drop_round[to_idx(nx.x, nx.y, map_w)] >= round - P.drop_max_age)
                            for (auto const& e : enemies)
                                if (e.is_head && torus_dist(nx.x, nx.y, e.pos.x, e.pos.y, map_w, map_h) <= k + 3) c = true;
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
            bool const drop_race = P.drop_race_sprint && !visible_drops.empty() && !enemies.empty();
            if ((!racers.empty() || P.tempo_sprint || drop_race || (free_eat_on && free_steps >= 2)) && max_steps >= 2)
                search(search, head_pos, current_facing, 0, false);
            // Speed sprint: two steps down the plan (Profile::speed_sprint).
            if (best_path.empty() && (P.speed_sprint || (P.free_speed && free_steps >= 2)) && my_len >= 3) {
                int const g0 = g_strat.goal_dist_at(head_pos);
                if (g0 >= P.speed_sprint_min && g0 < 1000) {
                    Tile const* t0 = ct.get_tile(head_pos);
                    for (Direction d1 : Direction::get_direction_list()) {
                        if (!best_path.empty()) break;
                        if (d1 == current_facing.get_opposite() || !t0 || !t0->get_edge(d1).is_passable() || t0->get_edge(d1).is_portal()) continue;
                        Position const p1 = head_pos.add_dir(d1);
                        Tile const* t1 = ct.get_tile(p1);
                        if (!t1 || t1->get_dragon() || on_body(p1) || g_strat.goal_dist_at(p1) != g0 - 1) continue;
                        for (Direction d2 : Direction::get_direction_list()) {
                            if (d2 == d1.get_opposite() || !t1->get_edge(d2).is_passable() || t1->get_edge(d2).is_portal()) continue;
                            Position const p2 = p1.add_dir(d2);
                            Tile const* t2 = ct.get_tile(p2);
                            if (!t2 || t2->get_dragon() || on_body(p2) || p2 == head_pos || g_strat.goal_dist_at(p2) != g0 - 2) continue;
                            bool bad = false;
                            for (auto const& e : enemies)
                                if (e.is_head && torus_dist(p2.x, p2.y, e.pos.x, e.pos.y, map_w, map_h) <= 1) bad = true;
                            if (bad) continue;
                            SpaceEvaluation const sp = evaluate_space_safety(ct, p2, d2, my_len, my_id, my_tail_pos, map_w, map_h);
                            if (sp.is_cul_de_sac || sp.corridor_has_teammate || !(sp.has_portal || sp.can_reach_tail || sp.total_space >= my_len + 6)) continue;
                            best_path = {d1, d2};
                            break;
                        }
                    }
                }
            }
            if (!best_path.empty()) {
                g_site = 2108;
                turn_moves(ct, best_path);
                finish_turn(ct);
                continue;
            }
        }

        // -------------------------------------------------------------------
        // 5i. Run: with no pearl to eat this turn, a dragon with free steps
        // to spare takes several of them towards the nearest pearl it knows
        // of beyond its reach (else a spawner about to pop, else ground not
        // seen for a while), over the remembered map. A 30-long champion
        // walked one tile a turn with seven free; the top teams' long
        // dragons sweep the board for the pearls lying on it late.
        // -------------------------------------------------------------------
        if (P.run_steps >= 2 && my_len >= P.run_min_len && !am_queen && !feeding && !am_king && (my_len + 3) / 4 >= 2) {
            static std::vector<int16_t> field;
            static std::vector<int> queue;
            int const n_tiles = map_w * map_h;
            field.assign(static_cast<std::size_t>(n_tiles), int16_t(999));
            queue.clear();
            auto seed = [&](int ti) { if (field[ti] != 0) { field[ti] = 0; queue.push_back(ti); } };
            for (Position const& pp : visible_pearls) seed(to_idx(pp.x, pp.y, map_w));
            if (queue.empty())
                for (int ti = 0; ti < n_tiles; ++ti)
                    if (g_macro.is_spawner[ti] && g_macro.pearl_countdown[ti] >= 0 && g_macro.pearl_countdown[ti] <= 3) seed(ti);
            if (queue.empty())
                for (int ti = 0; ti < n_tiles; ++ti)
                    if (!g_never_spawns[ti] && (g_macro.last_seen_round[ti] < 0 || round - g_macro.last_seen_round[ti] >= P.run_stale)) seed(ti);
            ChamberWorld const world{ct};
            for (std::size_t k = 0; k < queue.size(); ++k) {
                int const u = queue[k];
                if (field[u] >= P.run_reach) continue;
                Position const up(idx_x(u, map_w), idx_y(u, map_w));
                for (Direction d : Direction::get_direction_list()) {
                    Position nx;
                    if (chamber::step(world, up, d, nx) != 1) continue;
                    int const v = to_idx(nx.x, nx.y, map_w);
                    if (field[v] != 999) continue;
                    field[v] = static_cast<int16_t>(field[u] + 1);
                    queue.push_back(v);
                }
            }
            int const budget = std::min((my_len + 3) / 4, P.run_steps);
            std::vector<Direction> path;
            std::vector<Position> used{head_pos};
            Position at = head_pos;
            Direction facing = current_facing;
            while (static_cast<int>(path.size()) < budget && field[to_idx(at.x, at.y, map_w)] > 0) {
                Tile const* t = ct.get_tile(at);
                int best_f = field[to_idx(at.x, at.y, map_w)];
                Direction best_d = facing;
                Position best_p(-1, -1);
                for (Direction d : Direction::get_direction_list()) {
                    if (d == facing.get_opposite()) continue;
                    if (!t || !t->get_edge(d).is_passable() || t->get_edge(d).is_portal() || g_macro.is_kelp(at, d)) continue;
                    Position const nx = at.add_dir(d);
                    Tile const* nt = ct.get_tile(nx);
                    if (!nt || nt->get_dragon() || std::find(used.begin(), used.end(), nx) != used.end()) continue;
                    bool body = false;
                    for (Position const& bp : my_body_segments) body |= (bp == nx);
                    if (body) continue;
                    int const f = field[to_idx(nx.x, nx.y, map_w)];
                    if (f < best_f) { best_f = f; best_d = d; best_p = nx; }
                }
                if (best_p.x == -1) break;
                path.push_back(best_d);
                used.push_back(best_p);
                at = best_p;
                facing = best_d;
            }
            // The longest prefix of at least two steps that ends somewhere safe.
            while (path.size() >= 2) {
                Position const land = used[path.size()];
                Direction const dland = path.back();
                bool bad = false;
                for (auto const& e : enemies)
                    if (e.is_head && torus_dist(land.x, land.y, e.pos.x, e.pos.y, map_w, map_h) <= 2) bad = true;
                if (!bad) {
                    SpaceEvaluation const sp = evaluate_space_safety(ct, land, dland, my_len, my_id, my_tail_pos, map_w, map_h);
                    bad = sp.is_cul_de_sac || sp.corridor_has_teammate || cuts_off_ally(ct, land, used[path.size() - 1]) ||
                          !(sp.can_reach_tail || sp.total_space >= my_len + 6);
                }
                if (!bad) break;
                path.pop_back();
            }
            if (path.size() >= 2) {
                g_site = 2125;
                turn_moves(ct, path);
                g_just_exited_portal_id = -1;
                finish_turn(ct);
                continue;
            }
        }

        // -------------------------------------------------------------------
        // 5d. Chamber Tactics (see chamber_tactics.hpp): inside a small pocket
        // our own body plugs, loop it and split with one tile to spare
        // (airlock), or eat down a dead-end tube and split the body back out
        // (harpoon), before the space heuristics below panic-split len-2.
        // -------------------------------------------------------------------
        ChamberWorld const chamber_world{ct};
        // Rooms (room.hpp): inside a one-door looped pocket, take only moves
        // (or a split) that keep a proven way back out.
        bool const nest_queen = am_queen && P.queen_nest && !s_prisoner_queen;
        if (!feeding && P.rooms && !nest_queen) {
            room::Decision const rd = room::plan(ct, chamber_world, room_body.data(), room_traced, my_len);
            if (rd.kind == room::Decision::SPLIT) {
                g_site = 2126;
                turn_split(ct, rd.child);
                finish_turn(ct);
                continue;
            }
            if (rd.kind == room::Decision::MOVE) {
                g_site = 2131;
                turn_move(ct, rd.dir);
                g_just_exited_portal_id = -1;
                finish_turn(ct);
                continue;
            }
        }
        if (!feeding && !nest_queen) {
            chamber::Decision const cd = chamber::plan(ct, chamber_world, P.chamber_airlock, P.tunnel_min_pearls,
                                                       room_body.data(), room_traced);
            if (cd.kind == chamber::Decision::SPLIT) {
                g_site = 2141;
                turn_split(ct, cd.child);
                finish_turn(ct);
                continue;
            }
            if (cd.kind == chamber::Decision::MOVE) {
                g_site = 2146;
                turn_move(ct, cd.dir);
                g_just_exited_portal_id = -1;
                finish_turn(ct);
                continue;
            }
        }

        // -------------------------------------------------------------------
        // 6. Adaptive Direction Scoring & Micro-Navigation
        // -------------------------------------------------------------------
        // Hunting walks the real way to its target (pursuit.hpp): through
        // portals and round kelp, over the whole map as remembered.
        bool const assassin_walk = g_long_enemy.pos.x != -1 && round - g_long_enemy.round <= hunt_age &&
            ((assassin && g_long_enemy.len >= my_len + P.trade_up_gain) ||
             (P.queen_hunt_units > 0 && g_long_enemy.len >= 60 && my_units >= P.queen_hunt_units && my_len <= P.assassin_max_len &&
              !am_queen && !am_king && !am_champion && !feeding && may_trade_q));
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
        if (wingman && P.wingman_calls)
            for (auto const& c : g_trade_calls)
                if (torus_dist(head_pos.x, head_pos.y, c.pos.x, c.pos.y, map_w, map_h) <= P.wingman_call_reach)
                    engaged.push_back({Position(-1, -1), c.pos});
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

        int safe_forward_move_count = 0;

        // Nothing of ours in sight: walk to the nearest fountain we know of.
        // Not the King (it grazes open water) nor a feeder (it has a goal).
        bool const seek_fountain = P.fountain_pull > 0 && !g_fountains.empty() && my_voronoi_pearls.empty() &&
                                   !feeding && !am_king;

        // Frontier scouting (Trophy only: there our coverage stalls ~46% while
        // the opp maps 93%; general version was neutral elsewhere, c50).
        // Scouting pauses while an enemy head is in view (don't walk the
        // frontier into a trade).
        // Crowd quota: with crowd_quota older heads of ours within
        // crowd_radius, this dragon is one too many here. It leaves for
        // ground it has not seen lately (Schooltime v Sponge: 150 of our
        // 271 deaths in rounds 150-300 were 2-long dragons with no legal
        // move, nearly all in the one rich room, 56 units eating 4 pearls
        // a round while the team's total length fell from 228 to 134).
        bool crowded_out = false;
        if (P.crowd_quota > 0 && !am_queen && !am_king && !am_champion && !feeding) {
            int older = 0;
            for (auto const& a : allies)
                if (a.is_head && a.id < my_id && torus_dist(head_pos.x, head_pos.y, a.pos.x, a.pos.y, map_w, map_h) <= P.crowd_radius) ++older;
            crowded_out = older >= P.crowd_quota;
        }
        bool const frontier_scout = P.frontier_scout || g_strat.on_map("trophy") || crowded_out ||
                                    (P.restless_after > 0 && hungry_rounds >= P.restless_after);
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
        // Enemy heads one of our other heads is within 2 of (a trade coming).
        std::vector<Position> standoffs;
        for (auto const& e : enemies) {
            if (!e.is_head) continue;
            for (auto const& a : allies)
                if (a.is_head && torus_dist(a.pos.x, a.pos.y, e.pos.x, e.pos.y, map_w, map_h) <= 2) { standoffs.push_back(e.pos); break; }
        }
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
            if (P.queen_berth && our_queen_seen.x != -1 && !(cur_head_tile && cur_head_tile->get_edge(dir).is_portal()) &&
                torus_dist(head_pos.add_dir(dir).x, head_pos.add_dir(dir).y, our_queen_seen.x, our_queen_seen.y, map_w, map_h) <= 1) {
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
                moves[i].enters_portal = true;
                moves[i].bad_portal = portal_warned(ct, head_pos, dir, my_len, map_w, map_h);
            }

            // Where the head really ends up (a portal's exit on a known map).
            Position nxt = head_pos.add_dir(dir);
            bool const portal_landing_known = moves[i].enters_portal && graph_step(ct, head_pos, dir, nxt);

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

                SpaceEvaluation safety = evaluate_space_safety(ct, nxt, dir, my_len, my_id, my_tail_pos, map_w, map_h, space_cap);
                if (safety.corridor_has_teammate) {
                    moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
                    continue;
                }
                // A dead-end branch of the map itself, deeper than where we
                // stand: it forks and runs on beyond our sight, but it only
                // ends (2-3 long dragons walked into Schooltime's and died at
                // the far end, ~100 a game).
                if (P.map_dead_ends && !g_dead_depth.empty() && !safety.is_cul_de_sac) {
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
                if (fresh_child && non_portal_exits_now > 1 && (safety.is_cul_de_sac || blind_tube(ct, nxt, dir))) {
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
                if (am_king) pit_harvest = false;
                if (safety.is_cul_de_sac && !pit_harvest && !am_king &&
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
                if (safety.is_cul_de_sac && !pit_harvest && !outlives_game) {
                    double const tp = moves[i].tunnel_pearls;
                    bool const inside = non_portal_exits_now <= 1;  // the tube goes on: finish it
                    // A short dragon has less to lose: it goes in for tunnel_min_pearls_short.
                    int const need_tp = my_len <= 3 ? std::min(P.tunnel_min_pearls, P.tunnel_min_pearls_short) : P.tunnel_min_pearls;
                    bool enter = !am_king && my_len + tp >= 4 && (inside || tp >= need_tp) &&
                                 ct.get_unit_count() < game.get_unit_limit() - 1;
                    if (enter && !inside && scan_pit(ct, nxt, dir, my_id).occupied) enter = false;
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
                if (my_len <= 3 && !safety.is_cul_de_sac && !safety.has_portal && !safety.can_reach_tail) {
                    TreePocket const pocket = scan_tree_pocket(ct, head_pos, nxt, map_w, map_h);
                    if (pocket.is_tree && (my_len + pocket.pearls < 4 || ct.get_unit_count() >= game.get_unit_limit() - 1)) {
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

                const auto& target_pearls = my_voronoi_pearls.empty() ? visible_pearls : my_voronoi_pearls;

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
                if (frontier_scout && (my_voronoi_pearls.empty() || crowded_out) && !feeding && !enemy_head_seen) {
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
                    const auto& target_pearls = my_voronoi_pearls.empty() ? visible_pearls : my_voronoi_pearls;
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

            // 1. Space Valuation dynamically scales with Length and Maze Density
            double dynamic_space_w = g_params.weight_space * (1.0 + 2.5 * g_macro_in.kelp_density) * (std::max(1.0, my_len / 4.0));
            score += moves[i].flood_space * dynamic_space_w;

            if (moves[i].open_exits <= 1 && !moves[i].enters_portal && !moves[i].pit_harvest) {
                score += (my_len >= 5) ? -12000.0 : g_params.weight_open_exit_1;
            }

            // 2. High-Priority Voronoi Pearl Appetite
            // A feeder near the champion leaves the pearls lying there to it:
            // whatever a feeder eats is halved again when it dies (against the
            // top three our final longest had eaten 3-10 of our drops, the
            // rest went through feeders that died in turn).
            bool leave_drops = false;
            if (P.feed_leave_radius > 0 && feeding) {
                Position const cp = champ_head.x != -1 ? champ_head : g_champ.pos;
                leave_drops = cp.x != -1 && torus_dist(nxt.x, nxt.y, cp.x, cp.y, map_w, map_h) <= P.feed_leave_radius;
            }
            if (leave_drops) {
                if (moves[i].on_pearl) score -= P.feed_leave_penalty;
            } else if (moves[i].on_pearl) {
                score += 35000.0 * pearl_mult;
            } else if (moves[i].on_spawning_pearl) {
                score += 15000.0 * pearl_mult;
            } else if (moves[i].dist_to_pearl < INF_DIST) {
                score += (25.0 - std::min(moves[i].dist_to_pearl, 25)) * 420.0 * P.pearl_pull * P.voronoi_weight * pearl_mult *
                         (crowded_out ? P.crowd_pearl_mult : 1.0);
            }

            if (moves[i].smothers) score -= P.smother_penalty;

            // 2b. Drop rush: trade drops go to whoever gets there first.
            if (moves[i].dist_to_drop <= P.drop_reach) {
                score += (P.drop_reach + 1.0 - moves[i].dist_to_drop) * P.drop_pull;
                if (moves[i].dist_to_drop == 0) score += P.drop_bonus;
            }
            // 2c. Trade support: stand 2-3 off an enemy head one of ours faces.
            if (P.support_pull > 0 && my_len < P.support_max_len && !am_king && !am_champion && !feeding) {
                int best = INF_DIST;
                for (Position const& sp : standoffs) best = std::min(best, torus_dist(nxt.x, nxt.y, sp.x, sp.y, map_w, map_h));
                if (best >= 2 && best <= P.support_reach) score += (P.support_reach + 1.0 - best) * P.support_pull;
            }

            // 2d. Wingman: 2 tiles off the enemy head an ally has squared up to.
            if (!engaged.empty()) {
                int best = INF_DIST;
                for (auto const& g : engaged) {
                    int const de = torus_dist(nxt.x, nxt.y, g.second.x, g.second.y, map_w, map_h);
                    if (de >= 2) best = std::min(best, de);
                }
                int const reach = P.wingman_calls ? P.wingman_call_reach : P.wingman_reach;
                if (best <= reach) score += (reach + 2.0 - best) * P.wingman_pull;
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
                score += (80.0 - std::min(d, 80)) * P.crown_strike_pull;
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
            bool const guard_crown = P.crown_guard_min_len > 0 && (am_champion || am_king) && my_len >= P.crown_guard_min_len;
            if (g_strat.on_map("autarky") && my_len >= 8 && !guard_crown) {
                for (const auto& e : enemies) {
                    if (!e.is_head) continue;
                    int const d = torus_dist(nxt.x, nxt.y, e.pos.x, e.pos.y, map_w, map_h);
                    if (d <= 1) score -= 80000.0;
                    else if (d == 2) score -= 30000.0;
                }
            }
            // The queen keeps to open water: free tiles within two steps
            // (a corridor has 4, open sea 12), and off our own bodies.
            if (am_queen && P.queen_open_weight > 0) {
                int open = 0;
                Tile const* t0 = ct.get_tile(nxt);
                for (Direction d1 : Direction::get_direction_list()) {
                    if (!t0 || !t0->get_edge(d1).is_passable() || t0->get_edge(d1).is_portal()) continue;
                    Position const p1 = nxt.add_dir(d1);
                    Tile const* t1 = ct.get_tile(p1);
                    if (!t1 || (t1->get_dragon() && t1->get_dragon()->get_id() != my_id)) continue;
                    ++open;
                    for (Direction d2 : Direction::get_direction_list()) {
                        if (d2 == d1.get_opposite() || !t1->get_edge(d2).is_passable() || t1->get_edge(d2).is_portal()) continue;
                        Tile const* t2 = ct.get_tile(p1.add_dir(d2));
                        if (t2 && !(t2->get_dragon() && t2->get_dragon()->get_id() != my_id)) ++open;
                    }
                }
                score += P.queen_open_weight * open;
            }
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
            if (P.flee_min_len > 0 && (my_len >= P.flee_min_len || surviving || am_queen) && !feeding) {
                for (const auto& e : enemies) {
                    if (!e.is_head || e.pos == crown_target) continue;
                    int const d = torus_dist(nxt.x, nxt.y, e.pos.x, e.pos.y, map_w, map_h);
                    if (d < 5) score -= P.flee_weight * (am_queen ? P.queen_flee_mult : 1.0) * (5 - d) * (5 - d);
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
            if (guard_crown) {
                for (const auto& e : enemies) {
                    if (!e.is_head) continue;
                    int const reach = std::clamp(e.length, 2, P.crown_guard_reach);
                    int const d = torus_dist(nxt.x, nxt.y, e.pos.x, e.pos.y, map_w, map_h);
                    if (d <= 1) score -= 80000.0;
                    else if (d <= reach) score -= P.crown_guard_penalty;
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
                score += (FRONTIER_DEPTH + 1.0 - moves[i].dist_to_frontier) * 400.0 * (crowded_out ? P.crowd_frontier_mult : 1.0);
            }
            if (moves[i].dist_to_fountain < INF_DIST) {
                score += (FOUNTAIN_DEPTH + 1.0 - moves[i].dist_to_fountain) * P.fountain_pull;
            }

            int nidx = to_idx(nxt.x, nxt.y, map_w);
            if (!g_macro.is_spawner[nidx] && g_macro.pearl_countdown[nidx] == -1) {
                score -= 2500.0 * P.barren_repel; // Repel from barren wastelands
            }

            // 6b. Endgame feeding: walk to the champion.
            if (feeding) {
                // Strong enough to beat the pearl pull and the crowding
                // penalties near the King (at 1500 feeders stalled 3-5 off).
                Position const goal = champ_head.x != -1 ? champ_head : g_champ.pos;
                int const d_goal = torus_dist(nxt.x, nxt.y, goal.x, goal.y, map_w, map_h);
                score += (40.0 - std::min(d_goal, 40)) * P.feed_pull;
            } else if (merge_head.x != -1) {
                int const d_goal = torus_dist(nxt.x, nxt.y, merge_head.x, merge_head.y, map_w, map_h);
                score += (40.0 - std::min(d_goal, 40)) * 1500.0;
            }
            // 6b'. Rally: from the election the others walk to the rally point
            // (there they hear the champion, or one of them becomes it), and
            // the champion stays within reach of it.
            if (rally_d >= 0 && round >= P.champ_elect_round && !am_queen && !feeding && merge_head.x == -1 &&
                rally_d > (am_champion ? P.rally_radius : P.rally_radius / 2)) {
                int const nd = g_rally_field[to_idx(nxt.x, nxt.y, map_w)];
                score += (rally_d - std::min<int>(nd, rally_d + 2)) * P.rally_pull;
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
            if ((disperse_x != 0 || disperse_y != 0) && ((!in_dead_zone && moves[i].dist_to_value <= head_value_d) || crowded_out)) {
                int sx = nxt.x - head_pos.x, sy = nxt.y - head_pos.y;
                if (sx > 1) sx = -1; else if (sx < -1) sx = 1;
                if (sy > 1) sy = -1; else if (sy < -1) sy = 1;
                double const norm = std::sqrt(double(disperse_x * disperse_x + disperse_y * disperse_y));
                score += (sx * disperse_x + sy * disperse_y) / norm * P.fan_out_weight * (crowded_out ? P.crowd_fan_mult : 1.0);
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
                // Escort: the two short dragons nearest the queen hold a ring
                // queen_escort_dist from her (near enough to strike a hunter).
                if (our_queen_seen.x != -1 && queen_escort) {
                    int const dq = torus_dist(nxt.x, nxt.y, our_queen_seen.x, our_queen_seen.y, map_w, map_h);
                    score -= P.queen_escort_weight * std::abs(dq - P.queen_escort_dist);
                }
                // Nothing of ours stands next to the queen: boxed in, it dies.
                if (our_queen_seen.x != -1 && torus_dist(nxt.x, nxt.y, our_queen_seen.x, our_queen_seen.y, map_w, map_h) <= P.queen_yield_reach)
                    score -= P.queen_yield_penalty;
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
            if (P.ally_cut_penalty > 0 && !(feeding && champ_head.x != -1) && cuts_off_ally(ct, nxt)) {
                score -= P.ally_cut_penalty;
                // Refused outright: with our other steps refused by the
                // softer rules this one won at -60000 and the ally died for
                // sure (the fallback below then takes any other free tile).
                if (P.ally_cut_hard) moves[i].is_hard_invalid = true, moves[i].why = __LINE__;
            }

            // In a crowd the way on is taken before our next turn: half of
            // our deaths on Schooltime were 2-long dragons with no legal move
            // in the rich room, a free tile beside them filled by another
            // head in between. A step whose every onward tile lies next to
            // another head costs safe_liberty_penalty.
            Tile const* const lib_tile = moves[i].enters_portal ? nullptr : ct.get_tile(nxt);
            if (P.safe_liberty_penalty > 0 && !feeding && lib_tile) {
                Tile const* const nxt_tile = lib_tile;
                int free_on = 0, safe_on = 0;
                for (Direction d2 : Direction::get_direction_list()) {
                    if (d2 == dir.get_opposite() || !nxt_tile->get_edge(d2).is_passable() || g_macro.is_kelp(nxt, d2)) continue;
                    if (nxt_tile->get_edge(d2).is_portal()) { ++free_on; ++safe_on; continue; }
                    Position const y = nxt.add_dir(d2);
                    Tile const* yt = ct.get_tile(y);
                    if (!yt || yt->get_dragon()) continue;
                    ++free_on;
                    bool contested = false;
                    for (auto const& a : allies)
                        if (a.is_head && torus_dist(a.pos.x, a.pos.y, y.x, y.y, map_w, map_h) == 1) contested = true;
                    for (auto const& e : enemies)
                        if (e.is_head && torus_dist(e.pos.x, e.pos.y, y.x, y.y, map_w, map_h) == 1) contested = true;
                    if (!contested) ++safe_on;
                }
                if (safe_on == 0) score -= P.safe_liberty_penalty * (free_on == 0 ? 2.0 : 1.0);
            }

            moves[i].score = score;
        }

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
                    // (when another step lives); the others may get their gut
                    // check against the best step's (P.lookahead_weight, off
                    // by default: it lost games the veto alone won).
                    bool some_live = false;
                    double best_v = -1e18;
                    for (int i = 0; i < 4; ++i) {
                        if (!firsts[i] || la.dies[i]) continue;
                        some_live = true;
                        best_v = std::max(best_v, la.value[i]);
                    }
                    for (int i = 0; i < 4 && some_live; ++i) {
                        if (!firsts[i]) continue;
                        if (la.dies[i]) moves[i].score -= P.lookahead_trap_penalty;
                        else moves[i].score += P.lookahead_weight * (la.value[i] - best_v);
                    }
                }
            }
        }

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
        bool king_free_step = false;
        if (am_king && safe_forward_move_count == 0 && !assassin_incoming) {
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
            if (threat && tail_safe && !am_queen && split_child_has_exit(ct, my_body.data(), traced, my_len)) {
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
        int const shed = am_queen ? (round >= P.queen_stall_round ? 2 : std::max(2, my_len / 2))
                       : am_king ? std::clamp(static_cast<int>(std::lround(my_len * P.king_eject_child_frac)), 2, std::max(2, my_len - 2))
                                 : my_len - 2;
        // A child with no step off our tail dies on its first move and takes
        // the body with it: then the failsafe move below is the better bet.
        bool const child_ok = split_child_has_exit(ct, my_body.data(), traced, my_len);
        // The queen sheds its head only with no free tile to step on (its
        // id stays with the head piece): otherwise the roomiest step below.
        bool queen_has_step = false;
        if (am_queen) {
            for (Direction d : dir_list) {
                if (d == current_facing.get_opposite()) continue;
                if ((cur_head_tile && !cur_head_tile->get_edge(d).is_passable()) || g_macro.is_kelp(head_pos, d)) continue;
                if (cur_head_tile && cur_head_tile->get_edge(d).is_portal()) continue;
                Tile const* t = ct.get_tile(head_pos.add_dir(d));
                if (t && !t->get_dragon()) queen_has_step = true;
            }
        }
        if (my_len >= 4 && !queen_has_step && ct.can_split(shed) && (child_ok || am_queen) && !king_free_step && !body_keep && (safe_forward_move_count == 0 || (assassin_incoming && P.evasion_split && !am_queen))) {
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
                // Forced towards a tunnel too poor to split out of: die outside
                // instead of in it (the body would plug the tube). Kelp tunnels
                // only: a dead end closed by bodies opens as they move (dying
                // there too lost Prisoners Dilemma 1/16). Off by default: even
                // kelp-only it lost PD + Schooltime 1/16 vs 9/16 without it.
                if (P.tunnel_die_outside && moves[i].kelp_tunnel && my_len <= 4 && moves[i].tunnel_pearls < 2) continue;

                // Every move was refused: take the roomiest, measured before
                // the refusal (flood_space is only filled in for accepted
                // moves, so it read 0 for all of them and the first free
                // direction won, often down a dead end: Kings on Trauma
                // walked into the L and harpooned their length away). A dead
                // end comes last: it can only be left by shedding the head.
                int room = std::max(moves[i].flood_space, moves[i].soft_space);
                if (moves[i].soft_dead_end) room -= 1000;
                // Any room at all beats boxing in an ally (it dies for sure) or
                // shutting a farmer in its room.
                if (P.ally_cut_penalty > 0 && cuts_off_ally(ct, p)) room -= 100000;
                if (room::occupied_door(ct, chamber_world, p)) room -= 100000;
                if (P.queen_berth && our_queen_seen.x != -1 &&
                    torus_dist(p.x, p.y, our_queen_seen.x, our_queen_seen.y, map_w, map_h) <= 1) room -= 200000;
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
                if (P.tunnel_die_outside && rank == 1 && moves[i].kelp_tunnel && my_len <= 4 && moves[i].tunnel_pearls < 2) rank = -1;
                // Through a portal the tile beside the edge is not where we
                // land: a locked exit holds an allied head (it would die too).
                if (!blocked && cur_head_tile && cur_head_tile->get_edge(d).is_portal()) {
                    rank = portal_exit_blocked(ct, head_pos, d) ? -1 : 1;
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
        turn_move(ct, final_dir);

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

        // Trade call: we face an enemy head; wingmen in our beams close in.
        if (P.wingman && P.wingman_calls && my_len <= 3 && may_trade_q) {
            for (auto const& e : enemies)
                if (e.is_head && torus_dist(head_pos.x, head_pos.y, e.pos.x, e.pos.y, map_w, map_h) <= P.wingman_engage) {
                    msg_type = MSG_TRADE_CALL; tx = e.pos.x; ty = e.pos.y;
                    break;
                }
        }
        uint64_t payload = encode_sonar_64(msg_type, my_id, tx, ty, my_len);
        // Endgame: announce ourselves as champion, or relay the champion we heard.
        // Before the endgame the crown beacon takes every other round, so pearl
        // and enemy reports still get through.
        bool const crown_beacon = round >= P.champ_elect_round || (king_active && round % 2 == 0) ||
                                  (P.queen_rules && (am_queen || (queen_heard && round % 2 == 0)));
        if (crown_beacon && !g_macro.isolated_map_confirmed) {
            if (am_champion || am_king || am_queen) {
                payload = encode_sonar_64(MSG_CHAMPION, my_id, head_pos.x, head_pos.y, my_len) |
                          (static_cast<uint64_t>(am_queen) << 20);
            } else if (champ_known && g_champ.hops < CHAMP_MAX_HOPS) {
                payload = encode_sonar_64(MSG_CHAMPION, g_champ.id, g_champ.pos.x, g_champ.pos.y, g_champ.len) |
                          (static_cast<uint64_t>(g_champ.hops + 1) << 10) | (static_cast<uint64_t>(g_champ.queen) << 20);
            }
        }

        queue_sonar(Direction::NORTH, payload);
        queue_sonar(Direction::EAST,  payload);
        queue_sonar(Direction::SOUTH, payload);
        queue_sonar(Direction::WEST,  payload);
        // Tell teammates when all we see is barren (one beam, turning each
        // round; the champion beacon keeps all four late on).
        if (window_barren && round < P.champ_elect_round) {
            queue_sonar(Direction::get_direction_list()[round % 4], encode_sonar_64(MSG_BARREN, my_id, head_pos.x, head_pos.y, 0));
        }

        finish_turn(ct);
    }

    return 0;
}
