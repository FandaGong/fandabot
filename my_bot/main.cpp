#include "helper.hpp"
#include "params.hpp"
#include "map_strategy.hpp"
#include "map_profiles.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

// Map detection + per-map strategy (see map_strategy.hpp / map_profiles.hpp).
// Kept outside the sandbox block so sandbox rewrites don't drop it.
static mapstrat::Strategist g_strat;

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

    inline void mark_kelp(Position pos, Direction dir) {
        int x = (pos.x % width + width) % width;
        int y = (pos.y % height + height) % height;
        if (dir.value == Direction::NORTH) kelp_north[to_idx(x, y, width)] = 1;
        else if (dir.value == Direction::SOUTH) kelp_north[to_idx(x, (y + 1) % height, width)] = 1;
        else if (dir.value == Direction::WEST)  kelp_west[to_idx(x, y, width)] = 1;
        else if (dir.value == Direction::EAST)  kelp_west[to_idx((x + 1) % width, y, width)] = 1;
    }

    inline bool is_kelp(Position pos, Direction dir) const {
        int x = (pos.x % width + width) % width;
        int y = (pos.y % height + height) % height;
        if (dir.value == Direction::NORTH) return kelp_north[to_idx(x, y, width)] != 0;
        if (dir.value == Direction::SOUTH) return kelp_north[to_idx(x, (y + 1) % height, width)] != 0;
        if (dir.value == Direction::WEST)  return kelp_west[to_idx(x, y, width)] != 0;
        if (dir.value == Direction::EAST)  return kelp_west[to_idx((x + 1) % width, y, width)] != 0;
        return false;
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

        Tile const* t = ct.get_tile(cpos);
        for (Direction dir : Direction::get_direction_list()) {
            if (g_macro.is_kelp(cpos, dir)) continue;
            if (t && !t->get_edge(dir).is_passable()) continue;

            Position nxt = cpos.add_dir(dir);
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
        Tile const* t = ct.get_tile(cpos);

        for (Direction dir : Direction::get_direction_list()) {
            if (g_macro.is_kelp(cpos, dir)) continue;
            if (t && !t->get_edge(dir).is_passable()) continue;

            Position nxt = cpos.add_dir(dir);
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

// ---------------------------------------------------------------------------
// Space Safety & Tail-Reachability Loop Theory
// ---------------------------------------------------------------------------
struct SpaceEvaluation {
    int total_space = 0;
    int pearls_inside = 0;
    bool has_portal = false;
    bool is_cul_de_sac = false;
    bool can_reach_tail = false;
    bool corridor_has_teammate = false;
};

SpaceEvaluation evaluate_space_safety(Controller const& ct, Position start, Direction move_dir, 
                                     int my_len, int my_id, Position my_tail, int w, int h) {
    SpaceEvaluation result;

    Position curr = start;
    Direction cur_dir = move_dir;
    int depth = 0;

    while (depth < 30) {
        Tile const* cur_t = ct.get_tile(curr);
        if (cur_t) {
            for (Direction d : Direction::get_direction_list()) {
                if (cur_t->get_edge(d).is_portal()) {
                    int pid = cur_t->get_edge(d).get_portal_id();
                    if (!g_macro.bad_portals[pid & 0xFF]) {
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

        int forward_exits = 0;
        Direction next_dir = cur_dir;

        for (Direction d : {cur_dir, cur_dir.get_left(), cur_dir.get_right()}) {
            if (!g_macro.is_kelp(curr, d)) {
                if (cur_t && !cur_t->get_edge(d).is_passable()) continue;

                Position p = curr.add_dir(d);
                Tile const* t = ct.get_tile(p);
                if (!t || !t->get_dragon()) {
                    forward_exits++;
                    next_dir = d;
                }
            }
        }

        if (forward_exits == 0) {
            result.is_cul_de_sac = true;
            return result;
        }
        if (forward_exits > 1) break;

        curr = curr.add_dir(next_dir);
        cur_dir = next_dir;
        depth++;
    }

    // Connected Component & Tail Reachability BFS
    g_queue.clear();
    std::fill(g_bfs_visited, g_bfs_visited + (w * h), 0);

    int s_idx = to_idx(start.x, start.y, w);
    g_bfs_visited[s_idx] = 1;
    g_queue.push(s_idx, 0);

    while (!g_queue.empty() && result.total_space < 60) {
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
    Direction cur_dir = move_dir;
    for (int depth = 0; depth < 40; ++depth) {
        Tile const* t = ct.get_tile(curr);
        if (!t) return r;
        DragonPart const* dp = t->get_dragon();
        if (dp && dp->get_id() != my_id) r.occupied = true;
        if (t->has_pearl()) r.pearls++;
        int exits = 0;
        Direction next_dir = cur_dir;
        for (Direction d : {cur_dir, cur_dir.get_left(), cur_dir.get_right()}) {
            if (g_macro.is_kelp(curr, d) || !t->get_edge(d).is_passable()) continue;
            if (t->get_edge(d).is_portal()) return r;
            exits++;
            next_dir = d;
        }
        if (exits == 0) { r.is_pit = true; return r; }
        if (exits > 1) return r;
        curr = curr.add_dir(next_dir);
        cur_dir = next_dir;
    }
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
    out_tx   = (msg >> 14) & 0x3FF;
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
    bool enters_portal = false;
    int open_exits = 0;
    int flood_space = 0;
    int dist_to_pearl = INF_DIST;
    int dist_to_portal = INF_DIST;
    int dist_to_spawner = INF_DIST;
    bool on_pearl = false;
    bool on_spawning_pearl = false;
    bool pit_harvest = false;
    double score = -1e9;
};

static std::vector<Position> g_trail;
static int g_just_exited_portal_id = -1;
static std::vector<Position> g_known_active_pearls;
static Position g_king_pos(-1, -1);

} // namespace

int main() {
    auto [ct, game] = unswbc::init();
    auto const [map_w, map_h] = game.get_map_size();
    g_macro.init(map_w, map_h);

    Position const map_center(map_w / 2, map_h / 2);
    std::vector<Position> claimed_pearl_targets;

    while (unswbc::update(ct, game)) {
        Position const head_pos = ct.get_position();
        Direction const current_facing = ct.get_dir();
        int const my_id = ct.get_id();
        int const my_len = ct.get_length();
        int const my_units = ct.get_unit_count();
        int const round = game.get_round_num();

        g_macro.decrement_timers();

        // Map detection: general profile until one known map matches.
        g_strat.begin_turn(ct, game);
        mapstrat::Profile const& P = g_strat.profile();
        if (g_strat.just_identified()) {
            // Full-map knowledge: kelp and spawners beyond the vision window.
            for (int y = 0; y < map_h; ++y) {
                for (int x = 0; x < map_w; ++x) {
                    for (Direction d : Direction::get_direction_list()) {
                        if (g_strat.known_kelp(x, y, d)) g_macro.mark_kelp(Position(x, y), d);
                    }
                    if (g_strat.known_spawner(x, y)) g_macro.is_spawner[to_idx(x, y, map_w)] = 1;
                }
            }
            ct.set_indicator_string(g_strat.label());
        } else if (g_strat.just_lost()) {
            // The map turned out not to be the one we loaded: forget its layout.
            std::fill(std::begin(g_macro.kelp_north), std::end(g_macro.kelp_north), 0);
            std::fill(std::begin(g_macro.kelp_west), std::end(g_macro.kelp_west), 0);
            std::fill(std::begin(g_macro.is_spawner), std::end(g_macro.is_spawner), 0);
            ct.set_indicator_string(g_strat.label());
        }

        int const head_idx = to_idx(head_pos.x, head_pos.y, map_w);
        g_macro.visit_heatmap[head_idx]++;
        g_trail.push_back(head_pos);
        if (g_trail.size() > 24) g_trail.erase(g_trail.begin());

        // -------------------------------------------------------------------
        // 1. Process Incoming Sonar Messages & Radar Echoes
        // -------------------------------------------------------------------
        claimed_pearl_targets.clear();

        for (uint64_t msg : ct.get_sonar_messages()) {
            int s_type, s_id, s_len, s_tx, s_ty;
            if (decode_sonar_64(msg, s_type, s_id, s_len, s_tx, s_ty)) {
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
        if (echoes.enemy > 0 || echoes.enemy_head > 0) {
            g_macro.enemy_ever_seen = true;
            g_macro.isolated_map_confirmed = false;
        }

        if (!g_macro.enemy_ever_seen && round >= 220) {
            g_macro.isolated_map_confirmed = true;
        }

        // -------------------------------------------------------------------
        // 2. Vision Scan & Real-Time Macro Map Profiling
        // -------------------------------------------------------------------
        std::vector<Position> visible_pearls;
        std::vector<Position> upcoming_spawns;
        std::vector<Position> visible_portals;

        for (Tile const& tile : ct.get_tiles()) {
            Position pos = tile.get_position();
            int p_idx = to_idx(pos.x, pos.y, map_w);
            g_macro.last_seen_round[p_idx] = round;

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
                if (p_time >= 1 && p_time <= 2) {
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
                    if (!part->is_head()) {
                        my_body_segments.push_back(part->get_position());
                        my_tail_pos = part->get_position();
                    }
                } else {
                    allies.push_back(ds);
                }
            }
        }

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
            if (!ally_is_closer) {
                my_voronoi_pearls.push_back(p);
            }
        }

        // -------------------------------------------------------------------
        // 4. Macro-Adaptive Tiered Population Splitting
        // -------------------------------------------------------------------
        int required_split_len = P.split_len_small;
        if (my_units >= 24) required_split_len = P.split_len_large;
        else if (my_units >= 10) required_split_len = P.split_len_mid;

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

        bool const allow_split = (!is_isolated_king && !crowded && my_units < P.max_units && round <= P.split_until_round);

        if (allow_split && my_len >= required_split_len && ct.can_split(2)) {
            ct.do_split(2);
            uint64_t p_msg = encode_sonar_64(MSG_PEARL_CLAIM, my_id, head_pos.x, head_pos.y, my_len - 2);
            ct.send_sonar(Direction::NORTH, p_msg);
            ct.send_sonar(Direction::EAST,  p_msg);
            ct.send_sonar(Direction::SOUTH, p_msg);
            ct.send_sonar(Direction::WEST,  p_msg);
            unswbc::end_turn();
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
                    ct.make_move(current_facing.get_opposite());
                    unswbc::end_turn();
                    continue;
                }
            }
        }

        Tile const* cur_head_tile = ct.get_tile(head_pos);

        // -------------------------------------------------------------------
        // 5. Targeted Kamikaze Assassin (Small Drone vs. Enemy >= 4)
        // -------------------------------------------------------------------
        if (g_strat.may_trade(ct) && my_len <= 3 && !enemies.empty()) {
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
                        if (e.is_head && (e.length >= 4 || e.length > my_len)) {
                            if (step2 == e.pos) {
                                ct.make_moves({d1, d2});
                                unswbc::end_turn();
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
        // 5b. Up-Trade Strike (copied from top-ladder opp: it trades any head
        // that is longer than the attacker, sprinting 2 steps when it has the
        // segment to pay). Enemy lengths are counted from visible parts, so
        // they are lower bounds and the trade is never worse than even. Only
        // expendable dragons strike: a long one is likely our champion.
        // -------------------------------------------------------------------
        if (g_strat.may_trade(ct) && my_len >= 2 && my_len <= 5 && !enemies.empty()) {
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
            std::vector<Direction> strike;
            int strike_gain = 1;
            for (Direction d1 : Direction::get_direction_list()) {
                if (d1 == current_facing.get_opposite()) continue;
                if (cur_head_tile && !cur_head_tile->get_edge(d1).is_passable()) continue;
                if (cur_head_tile && cur_head_tile->get_edge(d1).is_portal()) continue;
                if (g_macro.is_kelp(head_pos, d1)) continue;
                Position step1 = head_pos.add_dir(d1);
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
                    if (!t1->get_edge(d2).is_passable() || t1->get_edge(d2).is_portal()) continue;
                    if (g_macro.is_kelp(step1, d2)) continue;
                    Tile const* t2 = ct.get_tile(step1.add_dir(d2));
                    DragonPart const* occ = t2 ? t2->get_dragon() : nullptr;
                    if (!occ || occ->get_team() == ct.get_team() || !occ->is_head()) continue;
                    int gain = vis_len(occ->get_id()) - my_len;
                    if (gain > strike_gain) { strike_gain = gain; strike = {d1, d2}; }
                }
            }
            if (!strike.empty()) {
                if (strike.size() == 1) ct.make_move(strike[0]);
                else ct.make_moves(strike);
                unswbc::end_turn();
                continue;
            }
        }

        // -------------------------------------------------------------------
        // 6. Adaptive Direction Scoring & Micro-Navigation
        // -------------------------------------------------------------------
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

        int safe_forward_move_count = 0;

        for (size_t i = 0; i < 4; ++i) {
            Direction dir = dir_list[i];
            moves[i].dir = dir;

            if (dir == current_facing.get_opposite()) {
                moves[i].is_hard_invalid = true;
                continue;
            }
            if (cur_head_tile && !cur_head_tile->get_edge(dir).is_passable()) {
                moves[i].is_hard_invalid = true;
                continue;
            }
            if (g_macro.is_kelp(head_pos, dir)) {
                moves[i].is_hard_invalid = true;
                continue;
            }

            // Portal Right-of-Way
            if (cur_head_tile && cur_head_tile->get_edge(dir).is_portal()) {
                int pid = cur_head_tile->get_edge(dir).get_portal_id();
                if (g_macro.bad_portals[pid & 0xFF]) {
                    moves[i].is_hard_invalid = true;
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
                    moves[i].is_hard_invalid = true;
                    continue;
                }

                moves[i].enters_portal = true;
            }

            Position nxt = head_pos.add_dir(dir);

            if (!moves[i].enters_portal) {
                bool hits_self = false;
                for (Position const& bp : my_body_segments) {
                    if (nxt == bp) { hits_self = true; break; }
                }
                if (hits_self) {
                    moves[i].is_hard_invalid = true;
                    continue;
                }

                Tile const* nxt_tile = ct.get_tile(nxt);
                DragonPart const* occupant = nxt_tile ? nxt_tile->get_dragon() : nullptr;

                if (occupant) {
                    if (occupant->get_team() == ct.get_team() || !occupant->is_head()) {
                        moves[i].is_hard_invalid = true;
                        continue;
                    } else {
                        if (g_strat.may_trade(ct) && my_len <= 3 && (occupant->get_id() >= 4 || round <= 430)) {
                            moves[i].score = 120000.0;
                            safe_forward_move_count++;
                            continue;
                        } else {
                            moves[i].is_hard_invalid = true;
                            continue;
                        }
                    }
                }

                SpaceEvaluation safety = evaluate_space_safety(ct, nxt, dir, my_len, my_id, my_tail_pos, map_w, map_h);
                if (safety.corridor_has_teammate) {
                    moves[i].is_hard_invalid = true;
                    continue;
                }

                // Long Dragons NEVER enter cul-de-sacs (unless the map profile
                // harvests pits: eat the dead end, then split out of it)
                bool pit_harvest = false;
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
                if (safety.is_cul_de_sac && !pit_harvest) {
                    bool can_probe = (my_len <= 4 && (my_len + safety.pearls_inside >= 4) && ct.get_unit_count() < game.get_unit_limit() - 2);
                    if (can_probe && scan_pit(ct, nxt, dir, my_id).occupied) can_probe = false;
                    if (!can_probe) {
                        moves[i].is_hard_invalid = true;
                        continue;
                    }
                }

                // Adaptive Volume & Tail-Reachability Loop Theory
                int final_projected_len = my_len + safety.pearls_inside;
                if (!safety.has_portal && !safety.can_reach_tail && safety.total_space < 50 && !safety.is_cul_de_sac) {
                    int safe_margin = (my_len >= 5) ? (4 + static_cast<int>(g_macro.kelp_density * 10)) : 1;
                    if (safety.total_space <= final_projected_len + safe_margin) {
                        moves[i].is_hard_invalid = true;
                        continue;
                    }
                }

                moves[i].flood_space = safety.total_space;
                moves[i].pit_harvest = pit_harvest;

                int open_exits = 0;
                for (Direction d_exit : {dir, dir.get_left(), dir.get_right()}) {
                    if (!g_macro.is_kelp(nxt, d_exit)) {
                        if (nxt_tile && !nxt_tile->get_edge(d_exit).is_passable()) continue;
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
                } else if (nxt_tile && nxt_tile->get_pearl_time() == 1) {
                    moves[i].on_spawning_pearl = true;
                    moves[i].dist_to_pearl = 1;
                } else if (!target_pearls.empty()) {
                    moves[i].dist_to_pearl = find_corridor_dist(ct, nxt, target_pearls, map_w, map_h);
                }

                if (!visible_portals.empty()) {
                    moves[i].dist_to_portal = find_corridor_dist(ct, nxt, visible_portals, map_w, map_h);
                }

                moves[i].dist_to_spawner = find_spawner_starvation_dist(ct, nxt, map_w, map_h);
                safe_forward_move_count++;
            } else {
                moves[i].flood_space = 45;
                moves[i].open_exits = 2;
                safe_forward_move_count++;
            }

            // ---------------------------------------------------------------
            // Adaptive Macro-Scaled Scoring Engine
            // ---------------------------------------------------------------
            double score = 0.0;

            // 1. Space Valuation dynamically scales with Length and Maze Density
            double dynamic_space_w = g_params.weight_space * (1.0 + 2.5 * g_macro.kelp_density) * (std::max(1.0, my_len / 4.0));
            score += moves[i].flood_space * dynamic_space_w;

            if (moves[i].open_exits <= 1 && !moves[i].enters_portal && !moves[i].pit_harvest) {
                score += (my_len >= 5) ? -12000.0 : g_params.weight_open_exit_1;
            }

            // 2. High-Priority Voronoi Pearl Appetite
            if (moves[i].on_pearl) {
                score += 35000.0;
            } else if (moves[i].on_spawning_pearl) {
                score += 15000.0;
            } else if (moves[i].dist_to_pearl < INF_DIST) {
                score += (25.0 - std::min(moves[i].dist_to_pearl, 25)) * 420.0 * P.pearl_pull;
            }

            // 3. High-Value Kamikaze Threat Chasing
            if (g_strat.may_trade(ct) && my_len <= 3) {
                for (const auto& e : enemies) {
                    if (e.is_head && (e.length >= 4 || e.length > my_len)) {
                        int dist_to_target = torus_dist(nxt.x, nxt.y, e.pos.x, e.pos.y, map_w, map_h);
                        score += (10.0 - std::min(dist_to_target, 10)) * 3500.0;
                    }
                }
            }

            // 4. Fearless Adaptive Portal Exploration
            if (moves[i].enters_portal) {
                if (non_portal_exits_now == 0) {
                    score += 50000.0;
                } else if (my_voronoi_pearls.empty()) {
                    // Macro incentive: Portal is our fastest transport to untouched pearl grounds!
                    score += (28000.0 + (g_macro.kelp_density * 8000.0)) * P.portal_pull;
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

            int nidx = to_idx(nxt.x, nxt.y, map_w);
            if (!g_macro.is_spawner[nidx] && g_macro.pearl_countdown[nidx] == -1) {
                score -= 2500.0 * P.barren_repel; // Repel from barren wastelands
            }

            // 7. Map-specific planner and head-contact avoidance (0 on the general profile)
            score += g_strat.move_bonus(ct, dir);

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
                    if (ally.is_head) {
                        int dist = torus_dist(nxt.x, nxt.y, ally.pos.x, ally.pos.y, map_w, map_h);
                        if (dist <= 2) score -= 5000.0;
                        else if (dist <= 4) score -= 1800.0;
                    }
                }
            }

            moves[i].score = score;
        }

        // -------------------------------------------------------------------
        // 7. Tactical Evasion Split (Unavoidable Trap / Incoming Assassin)
        // -------------------------------------------------------------------
        bool assassin_incoming = false;
        if (my_len >= 4 && !enemies.empty()) {
            for (const auto& e : enemies) {
                if (e.is_head && torus_dist(head_pos.x, head_pos.y, e.pos.x, e.pos.y, map_w, map_h) <= 1) {
                    assassin_incoming = true;
                    break;
                }
            }
        }

        if (my_len >= 4 && ct.can_split(my_len - 2) && (safe_forward_move_count == 0 || (assassin_incoming && P.evasion_split))) {
            ct.do_split(my_len - 2);
            uint64_t p_msg = encode_sonar_64(MSG_PEARL_CLAIM, my_id, head_pos.x, head_pos.y, 2);
            ct.send_sonar(Direction::NORTH, p_msg);
            ct.send_sonar(Direction::EAST,  p_msg);
            ct.send_sonar(Direction::SOUTH, p_msg);
            ct.send_sonar(Direction::WEST,  p_msg);
            unswbc::end_turn();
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

        if (!best) {
            int max_salvation_space = -1;
            for (size_t i = 0; i < 4; ++i) {
                Direction d = dir_list[i];
                if (d == current_facing.get_opposite()) continue;
                if (cur_head_tile && !cur_head_tile->get_edge(d).is_passable()) continue;
                if (g_macro.is_kelp(head_pos, d)) continue;

                if (cur_head_tile && cur_head_tile->get_edge(d).is_portal()) {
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

                if (moves[i].flood_space > max_salvation_space) {
                    max_salvation_space = moves[i].flood_space;
                    best = &moves[i];
                }
            }
        }

        // Last Resort: fully trapped, every move is fatal. Blindly holding our
        // facing often rammed an allied head and killed two of ours (h2h deaths
        // with no enemy near). Die on an enemy head if one touches us, else on
        // anything that is not a friendly head.
        if (!best) {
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
                if (rank > best_rank) {
                    best_rank = rank;
                    best = &moves[i];
                }
            }
        }

        Direction final_dir = best ? best->dir : current_facing;

        if (cur_head_tile && cur_head_tile->get_edge(final_dir).is_portal()) {
            g_just_exited_portal_id = cur_head_tile->get_edge(final_dir).get_portal_id();
        } else {
            g_just_exited_portal_id = -1;
        }

        ct.make_move(final_dir);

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

        ct.send_sonar(Direction::NORTH, payload);
        ct.send_sonar(Direction::EAST,  payload);
        ct.send_sonar(Direction::SOUTH, payload);
        ct.send_sonar(Direction::WEST,  payload);

        unswbc::end_turn();
    }

    return 0;
}
