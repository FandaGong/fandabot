#include "helper.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace {

using namespace unswbc;

constexpr int MAX_TILES = 64 * 64;
constexpr int INF_DIST = 9999;
constexpr uint32_t SONAR_MAGIC = 0xAu;

// ---------------------------------------------------------------------------
// Genetic Hyperparameter Struct (Hook your Genetic Selector / Optimizer here)
// ---------------------------------------------------------------------------
struct HyperParams {
    double weight_space = 2.5;
    double weight_open_exit_1 = -250.0;
    double weight_pearl_base = 60.0;
    double weight_pearl_midgame = 140.0;
    double weight_pearl_len3 = 2.5;
    double weight_pearl_graveyard = 2.0;
    double weight_pearl_congested = 0.4;
    double weight_frontier_scale = 160.0;
    double weight_barren_penalty = -35.0;
    double weight_evasion_reach1 = -4000.0;
    double weight_teammate_repulsion1 = -4000.0;
    double weight_teammate_repulsion2 = -400.0;
    double weight_portal_scout = 450.0;
    double weight_wolfpack_intercept = 40.0;
    double weight_momentum = 4.0;
};
static HyperParams P;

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

struct FastQueue {
    int data[MAX_TILES];
    int head = 0, tail = 0;
    void clear() { head = tail = 0; }
    void push(int val) { data[tail++] = val; }
    int pop() { return data[head++]; }
    bool empty() const { return head == tail; }
};
static FastQueue g_queue;

// ---------------------------------------------------------------------------
// 1. Global Knowledge & Exploration Tracker
// ---------------------------------------------------------------------------
struct GlobalKnowledge {
    int width = 0, height = 0;
    uint8_t kelp_north[MAX_TILES];
    uint8_t kelp_west[MAX_TILES];
    uint8_t visited[MAX_TILES];

    std::pair<int, int> portal_exits[256];
    bool has_portal_exit[256];

    void init(int w, int h) {
        width = w; height = h;
        std::fill(std::begin(kelp_north), std::end(kelp_north), 0);
        std::fill(std::begin(kelp_west), std::end(kelp_west), 0);
        std::fill(std::begin(visited), std::end(visited), 0);
        std::fill(std::begin(has_portal_exit), std::end(has_portal_exit), false);
    }

    void mark_kelp(Position pos, Direction dir) {
        int x = (pos.x % width + width) % width;
        int y = (pos.y % height + height) % height;
        if (dir.value == Direction::NORTH) kelp_north[to_idx(x, y, width)] = 1;
        else if (dir.value == Direction::SOUTH) kelp_north[to_idx(x, (y + 1) % height, width)] = 1;
        else if (dir.value == Direction::WEST)  kelp_west[to_idx(x, y, width)] = 1;
        else if (dir.value == Direction::EAST)  kelp_west[to_idx((x + 1) % width, y, width)] = 1;
    }

    bool is_kelp(Position pos, Direction dir) const {
        int x = (pos.x % width + width) % width;
        int y = (pos.y % height + height) % height;
        if (dir.value == Direction::NORTH) return kelp_north[to_idx(x, y, width)] != 0;
        if (dir.value == Direction::SOUTH) return kelp_north[to_idx(x, (y + 1) % height, width)] != 0;
        if (dir.value == Direction::WEST)  return kelp_west[to_idx(x, y, width)] != 0;
        if (dir.value == Direction::EAST)  return kelp_west[to_idx((x + 1) % width, y, width)] != 0;
        return false;
    }
};

static GlobalKnowledge g_know;

// ---------------------------------------------------------------------------
// 2. Tarjan's Articulation Point Engine
// ---------------------------------------------------------------------------
struct TarjanEngine {
    int dfn[MAX_TILES];
    int low[MAX_TILES];
    uint8_t is_cut[MAX_TILES];
    int timer = 0;

    void clear(int w, int h) {
        std::fill(dfn, dfn + (w * h), 0);
        std::fill(low, low + (w * h), 0);
        std::fill(is_cut, is_cut + (w * h), 0);
        timer = 0;
    }

    void dfs(Controller const& ct, int u, int p, int w, int h) {
        dfn[u] = low[u] = ++timer;
        int children = 0;
        Position upos(idx_x(u, w), idx_y(u, w));

        for (Direction d : Direction::get_direction_list()) {
            if (g_know.is_kelp(upos, d)) continue;
            Position vpos = upos.add_dir(d);
            int v = to_idx(vpos.x, vpos.y, w);
            if (v == p) continue;

            Tile const* vt = ct.get_tile(vpos);
            if (vt && vt->get_dragon()) continue;

            if (dfn[v]) {
                low[u] = std::min(low[u], dfn[v]);
            } else {
                children++;
                dfs(ct, v, u, w, h);
                low[u] = std::min(low[u], low[v]);
                if (low[v] >= dfn[u] && p != -1) {
                    is_cut[u] = 1;
                }
            }
        }
        if (p == -1 && children > 1) is_cut[u] = 1;
    }
};

static TarjanEngine g_tarjan;

// ---------------------------------------------------------------------------
// 3. BFS Utilities
// ---------------------------------------------------------------------------
static uint8_t g_bfs_visited[MAX_TILES];
static uint8_t g_smaller_enemy_reach1[MAX_TILES];
static uint8_t g_teammate_critical_exits[MAX_TILES];

int calculate_flood_space(Controller const& ct, Position start, int max_depth, int w, int h) {
    g_queue.clear();
    std::fill(g_bfs_visited, g_bfs_visited + (w * h), 0);

    int s_idx = to_idx(start.x, start.y, w);
    g_bfs_visited[s_idx] = 1;
    g_queue.push(s_idx);
    int count = 0;

    while (!g_queue.empty() && count < max_depth) {
        int curr = g_queue.pop();
        count++;
        Position cpos(idx_x(curr, w), idx_y(curr, w));

        for (Direction dir : Direction::get_direction_list()) {
            if (g_know.is_kelp(cpos, dir)) continue;
            Position nxt = cpos.add_dir(dir);
            int nidx = to_idx(nxt.x, nxt.y, w);
            if (g_bfs_visited[nidx]) continue;

            Tile const* nt = ct.get_tile(nxt);
            if (nt && nt->get_dragon()) continue;

            g_bfs_visited[nidx] = 1;
            g_queue.push(nidx);
        }
    }
    return count;
}

int find_full_map_unvisited_dist(Controller const& ct, Position start, int w, int h) {
    g_queue.clear();
    std::fill(g_bfs_visited, g_bfs_visited + (w * h), 0);

    int s_idx = to_idx(start.x, start.y, w);
    g_bfs_visited[s_idx] = 1;
    g_queue.push(s_idx);

    while (!g_queue.empty()) {
        int curr = g_queue.pop();
        if (!g_know.visited[curr]) {
            return torus_dist(start.x, start.y, idx_x(curr, w), idx_y(curr, w), w, h);
        }
        Position cpos(idx_x(curr, w), idx_y(curr, w));

        for (Direction dir : Direction::get_direction_list()) {
            if (g_know.is_kelp(cpos, dir)) continue;
            Position nxt = cpos.add_dir(dir);
            int nidx = to_idx(nxt.x, nxt.y, w);
            if (g_bfs_visited[nidx]) continue;

            Tile const* nt = ct.get_tile(nxt);
            if (nt && nt->get_dragon()) continue;

            g_bfs_visited[nidx] = 1;
            g_queue.push(nidx);
        }
    }
    return std::max(w, h);
}

// ---------------------------------------------------------------------------
// 4. Sonar Mesh Protocol
// ---------------------------------------------------------------------------
inline uint32_t encode_sonar(int id, int tx, int ty, int len) {
    return (SONAR_MAGIC << 28) |
           ((static_cast<uint32_t>(id) & 0x3F) << 22) |
           ((static_cast<uint32_t>(tx) & 0x3F) << 16) |
           ((static_cast<uint32_t>(ty) & 0x3F) << 10) |
           (static_cast<uint32_t>(len) & 0x3FF);
}

inline bool decode_sonar(uint32_t msg, int& out_id, int& out_tx, int& out_ty, int& out_len) {
    if ((msg >> 28) != SONAR_MAGIC) return false;
    out_id = (msg >> 22) & 0x3F;
    out_tx = (msg >> 16) & 0x3F;
    out_ty = (msg >> 10) & 0x3F;
    out_len = msg & 0x3FF;
    return true;
}

struct EnemyInfo {
    Position head_pos;
    Direction facing;
    int id;
    int length;
};

struct FriendlyInfo {
    Position head_pos;
    int id;
    int length;
};

struct MoveCandidate {
    Direction dir = Direction::NORTH;
    bool is_hard_invalid = false;
    bool is_head_ram = false;
    bool enters_portal = false;
    int open_exits = 0;
    int flood_space = 0;
    int dist_to_pearl = INF_DIST;
    int dist_to_frontier = INF_DIST;
    bool on_pearl = false;
    bool is_conduit_to_frontier = false;
    double score = -1e9;
};

} // namespace

int main() {
    auto [ct, game] = unswbc::init();
    auto const [map_w, map_h] = game.get_map_size();
    g_know.init(map_w, map_h);

    std::vector<Position> claimed_pearl_targets;

    while (unswbc::update(ct, game)) {
        Position const head_pos = ct.get_position();
        Direction const current_facing = ct.get_dir();
        int const my_id = ct.get_id();
        int const my_len = ct.get_length();
        int const my_units = ct.get_unit_count();
        int const round = game.get_round_num();

        // 1. Swarm Role Specialization
        bool is_harvester = (my_id % 3 == 0 || my_len == 3);
        bool is_scout = (my_id % 3 == 1 && my_len == 2);
        bool is_hunter = (my_id % 3 == 2);

        // 2. Process Sonar Claims
        claimed_pearl_targets.clear();
        for (uint32_t msg : ct.get_sonar_messages()) {
            int s_id, s_tx, s_ty, s_len;
            if (decode_sonar(msg, s_id, s_tx, s_ty, s_len)) {
                if (s_len == 3 && my_len < 3) {
                    claimed_pearl_targets.emplace_back(s_tx, s_ty);
                } else if (s_len > my_len || (s_len == my_len && s_id < my_id)) {
                    claimed_pearl_targets.emplace_back(s_tx, s_ty);
                }
            }
        }

        // 3. Map All Segments in Vision
        std::vector<EnemyInfo> enemies;
        std::vector<FriendlyInfo> friendly_dragons;
        std::vector<Position> own_body_segments;
        int enemy_seg_counts[256] = {0};
        int friendly_seg_counts[256] = {0};

        for (Tile const& tile : ct.get_tiles()) {
            DragonPart const* part = tile.get_dragon();
            if (part) {
                int id = part->get_id();
                if (id >= 0 && id < 256) {
                    if (part->get_team() != ct.get_team()) enemy_seg_counts[id]++;
                    else friendly_seg_counts[id]++;
                }
                if (id == my_id && !part->is_head()) {
                    own_body_segments.push_back(part->get_position());
                }
            }
        }

        for (Tile const& tile : ct.get_tiles()) {
            DragonPart const* part = tile.get_dragon();
            if (part && part->is_head()) {
                int id = part->get_id();
                if (part->get_team() != ct.get_team()) {
                    int elen = (id >= 0 && id < 256) ? std::max(2, enemy_seg_counts[id]) : 2;
                    enemies.push_back({part->get_position(), part->get_dir(), id, elen});
                } else if (id != my_id) {
                    int flen = (id >= 0 && id < 256) ? std::max(2, friendly_seg_counts[id]) : 2;
                    friendly_dragons.push_back({part->get_position(), id, flen});
                }
            }
        }

        // 4. Process Vision & Discover Portals / Kelp
        std::vector<Position> visible_pearls;
        std::vector<Position> upcoming_spawns;

        for (Tile const& tile : ct.get_tiles()) {
            Position pos = tile.get_position();
            g_know.visited[to_idx(pos.x, pos.y, map_w)] = 1;

            if (tile.has_pearl()) {
                bool is_claimed = false;
                for (Position const& cp : claimed_pearl_targets) {
                    if (cp == pos) { is_claimed = true; break; }
                }
                if (!is_claimed) visible_pearls.push_back(pos);
            } else if (tile.get_pearl_time() >= 0 && tile.get_pearl_time() <= 2) {
                upcoming_spawns.push_back(pos);
            }

            for (Direction d : Direction::get_direction_list()) {
                if (!tile.get_edge(d).is_passable()) {
                    g_know.mark_kelp(pos, d);
                }
            }
        }

        bool has_pearl_graveyard = (visible_pearls.size() >= 3);
        bool area_oversaturated = (friendly_dragons.size() >= 2);

        // -------------------------------------------------------------------
        // MACRO 1: Fast-Track Unconditional Early Division
        // If length >= 4 and forward tile is passable, SPLIT IMMEDIATELY.
        // -------------------------------------------------------------------
        if (round < 440 && my_units < 50 && ct.can_split(2)) {
            Position parent_forward = head_pos.add_dir(current_facing);
            Tile const* p_tile = ct.get_tile(parent_forward);
            bool parent_step_safe = !g_know.is_kelp(head_pos, current_facing) && (!p_tile || !p_tile->get_dragon());

            if (parent_step_safe) {
                ct.do_split(2);
                unswbc::end_turn();
                continue;
            }
        }

        // 5. Tarjan & Critical Exits
        g_tarjan.clear(map_w, map_h);
        g_tarjan.dfs(ct, to_idx(head_pos.x, head_pos.y, map_w), -1, map_w, map_h);

        std::fill(g_teammate_critical_exits, g_teammate_critical_exits + (map_w * map_h), 0);
        for (auto const& f : friendly_dragons) {
            if (f.id > my_id) {
                std::vector<Position> f_exits;
                for (Direction fd : Direction::get_direction_list()) {
                    if (g_know.is_kelp(f.head_pos, fd)) continue;
                    Position fp = f.head_pos.add_dir(fd);
                    Tile const* ft = ct.get_tile(fp);
                    if (!ft || !ft->get_dragon()) f_exits.push_back(fp);
                }
                if (f_exits.size() <= 2) {
                    for (Position ep : f_exits) g_teammate_critical_exits[to_idx(ep.x, ep.y, map_w)] = 1;
                }
            }
        }

        // Asymmetric Reach
        std::fill(g_smaller_enemy_reach1, g_smaller_enemy_reach1 + (map_w * map_h), 0);
        for (auto const& e : enemies) {
            if (e.length < my_len) {
                for (Direction d1 : Direction::get_direction_list()) {
                    if (g_know.is_kelp(e.head_pos, d1)) continue;
                    Position p1 = e.head_pos.add_dir(d1);
                    g_smaller_enemy_reach1[to_idx(p1.x, p1.y, map_w)] = 1;
                }
            }
        }

        // -------------------------------------------------------------------
        // 6. Directional Move Scoring
        // -------------------------------------------------------------------
        std::array<MoveCandidate, 4> moves;
        auto const dir_list = Direction::get_direction_list();
        Position chosen_pearl_target(-1, -1);

        double map_scale_factor = std::max(6.0, (map_w * map_h) / P.weight_frontier_scale);
        int base_frontier_dist = find_full_map_unvisited_dist(ct, head_pos, map_w, map_h);
        Tile const* cur_head_tile = ct.get_tile(head_pos);

        for (size_t i = 0; i < 4; ++i) {
            Direction dir = dir_list[i];
            moves[i].dir = dir;

            // HARD INVALID 1: Never move across kelp
            if (g_know.is_kelp(head_pos, dir)) {
                moves[i].is_hard_invalid = true;
                continue;
            }

            // Portals: scouts embrace portals, others proceed if safe
            if (cur_head_tile && cur_head_tile->get_edge(dir).is_portal()) {
                moves[i].enters_portal = true;
            }

            Position nxt = head_pos.add_dir(dir);

            // HARD INVALID 2: Never move into own body
            bool hits_own_body = false;
            for (Position const& bp : own_body_segments) {
                if (nxt == bp) { hits_own_body = true; break; }
            }
            if (hits_own_body) {
                moves[i].is_hard_invalid = true;
                continue;
            }

            Tile const* nxt_tile = ct.get_tile(nxt);
            DragonPart const* occupant = nxt_tile ? nxt_tile->get_dragon() : nullptr;

            // HARD INVALID 3: Friendly body or non-head enemy collision
            if (occupant) {
                if (occupant->get_team() == ct.get_team() || !occupant->is_head()) {
                    moves[i].is_hard_invalid = true;
                    continue;
                } else {
                    int e_id = occupant->get_id();
                    int e_len = (e_id >= 0 && e_id < 256) ? std::max(2, enemy_seg_counts[e_id]) : 2;

                    if (e_len >= my_len) {
                        moves[i].is_head_ram = true;
                        moves[i].score = 80000.0;
                        continue;
                    } else {
                        moves[i].is_hard_invalid = true;
                        continue;
                    }
                }
            }

            int open_exits = 0;
            for (Direction d_exit : {dir, dir.get_left(), dir.get_right()}) {
                if (!g_know.is_kelp(nxt, d_exit)) {
                    Position p_exit = nxt.add_dir(d_exit);
                    Tile const* t_exit = ct.get_tile(p_exit);
                    if (!t_exit || !t_exit->get_dragon()) open_exits++;
                }
            }
            moves[i].open_exits = open_exits;

            int space = calculate_flood_space(ct, nxt, std::max(my_len + 6, 25), map_w, map_h);
            moves[i].flood_space = space;

            int frontier_d = find_full_map_unvisited_dist(ct, nxt, map_w, map_h);
            moves[i].dist_to_frontier = frontier_d;
            if (frontier_d < base_frontier_dist) {
                moves[i].is_conduit_to_frontier = true;
            }

            int nidx = to_idx(nxt.x, nxt.y, map_w);

            // Pearl targeting
            if (nxt_tile && nxt_tile->has_pearl()) {
                bool dangerous_contest = false;
                for (auto const& e : enemies) {
                    if (e.length < my_len) {
                        int e_dist = torus_dist(nxt.x, nxt.y, e.head_pos.x, e.head_pos.y, map_w, map_h);
                        if (e_dist <= 1) dangerous_contest = true;
                    }
                }
                if (!dangerous_contest) {
                    moves[i].on_pearl = true;
                    moves[i].dist_to_pearl = 0;
                    chosen_pearl_target = nxt;
                }
            } else if (!visible_pearls.empty()) {
                int min_d = INF_DIST;
                for (Position const& p : visible_pearls) {
                    int d = torus_dist(nxt.x, nxt.y, p.x, p.y, map_w, map_h);
                    if (d < min_d) {
                        min_d = d;
                        chosen_pearl_target = p;
                    }
                }
                moves[i].dist_to_pearl = min_d;
            }

            // ---------------------------------------------------------------
            // Scoring Evaluation (Parameterized for Genetic Selector)
            // ---------------------------------------------------------------
            double score = 0.0;

            if (space <= my_len) {
                score -= (my_len - space + 1) * 300.0;
            } else {
                score += space * P.weight_space;
            }

            if (open_exits == 0) score -= 1500.0;
            else if (open_exits == 1) score += P.weight_open_exit_1;

            if (g_tarjan.is_cut[nidx]) score -= 150.0;

            if (g_smaller_enemy_reach1[nidx]) score += P.weight_evasion_reach1;
            if (g_teammate_critical_exits[nidx]) score -= 3000.0;

            // Swarm Repulsion
            for (auto const& f : friendly_dragons) {
                int dist = torus_dist(nxt.x, nxt.y, f.head_pos.x, f.head_pos.y, map_w, map_h);
                if (dist <= 1) score += P.weight_teammate_repulsion1;
                else if (dist == 2) score += P.weight_teammate_repulsion2;
            }

            // Pearl Appetite
            double pearl_weight = (round > 60 || has_pearl_graveyard) ? P.weight_pearl_midgame : P.weight_pearl_base;
            if (has_pearl_graveyard) pearl_weight *= P.weight_pearl_graveyard;
            if (my_len == 3) pearl_weight *= P.weight_pearl_len3;
            if (area_oversaturated) pearl_weight *= P.weight_pearl_congested;

            // Role multiplier: Harvesters love pearls; scouts prioritize map conquest
            if (is_harvester) pearl_weight *= 1.4;
            if (is_scout) pearl_weight *= 0.6;

            if (moves[i].on_pearl) {
                score += (my_len == 3) ? 20000.0 : 3000.0;
            } else if (moves[i].dist_to_pearl < INF_DIST) {
                score += (10.0 - std::min(moves[i].dist_to_pearl, 10)) * pearl_weight;
            }

            // Barren tile penalty
            if (g_know.visited[nidx] && !moves[i].is_conduit_to_frontier) {
                score += P.weight_barren_penalty;
            }

            // Frontier Pull
            double frontier_mult = is_scout ? 1.6 : 1.0;
            score += (64.0 - std::min(moves[i].dist_to_frontier, 64)) * map_scale_factor * frontier_mult;

            if (area_oversaturated) {
                score += (64.0 - std::min(moves[i].dist_to_frontier, 64)) * 14.0;
            }

            // MACRO 2: Scout Portal Exploration
            if (moves[i].enters_portal && is_scout) {
                score += P.weight_portal_scout;
            }

            if (dir == current_facing) score += P.weight_momentum;
            moves[i].score = score;
        }

        // -------------------------------------------------------------------
        // 7. Choose & Execute Move
        // -------------------------------------------------------------------
        MoveCandidate* best = nullptr;
        for (size_t i = 0; i < 4; ++i) {
            if (moves[i].is_hard_invalid) continue;
            if (!best || moves[i].score > best->score) best = &moves[i];
        }

        if (!best) {
            for (size_t i = 0; i < 4; ++i) {
                if (!moves[i].is_hard_invalid) {
                    best = &moves[i];
                    break;
                }
            }
        }

        Direction final_choice = best ? best->dir : current_facing;
        ct.make_move(final_choice);

        int tx = (chosen_pearl_target.x != -1) ? chosen_pearl_target.x : head_pos.x;
        int ty = (chosen_pearl_target.y != -1) ? chosen_pearl_target.y : head_pos.y;
        ct.send_sonar(encode_sonar(my_id, tx, ty, my_len));

        unswbc::end_turn();
    }

    return 0;
}
