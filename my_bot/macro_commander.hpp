#pragma once
// Macro Commander: game phase, stigmergic roles and the macro utility terms
// main.cpp adds to its move scores. Every dragon derives its role from what it
// sees and hears (lengths, beacons), with no shared memory.
//
// The genome defaults below are written by tools/optimize_macro.py (CMA-ES
// against the pre-optimisation bot); edit them only by re-running it.
//
// Where it acts (main.cpp): only where the general profile governs, i.e.
// unknown maps, catalogued maps without a hand-tuned profile, and the turns
// before a dragon identifies its map. Hand-tuned profiles stay in charge of
// their maps (kCommanderOnTunedMaps).
//
// How the phases map onto the bot's existing machinery:
//   EXPANSION      harvesters split from length 4 when the split is safe
//   CONSOLIDATION  King & Hive switches on at r_expand: workers leave pearls
//                  the King is closer to and keep out of its path
//   ENDGAME        from r_endgame the King coils (ouroboros) when it leads by
//                  m_safe_stall, other workers screen it; when we do not lead,
//                  interceptors go for the enemy King's head

#include "helper.hpp"

enum class GamePhase { EXPANSION, CONSOLIDATION, ENDGAME };
enum class DragonRole { KING, HARVESTER, INTERCEPTOR };

struct MacroGenome {
    int r_expand = 110;
    int r_endgame = 380;
    int m_safe_stall = 3;
    int d_intercept = 10;
    float w_voronoi = 1.4f;
    float w_pearl_predict = 2.0f;
    float w_king_avoidance = 500.0f;
    float w_interceptor_pull = 3.0f;
};

extern MacroGenome g_macro_genome;

inline constexpr bool kCommanderOnTunedMaps = false;

// Score units. The bot's move scores run in the thousands (a pearl underfoot
// is +35000), so the two small weights are scaled into that range:
// w_pearl_predict 2.0 -> +2000 on a tile spawning next round, and
// w_interceptor_pull 3.0 -> +30000 / distance to the enemy King.
// w_voronoi is per territory tile (flood space is worth ~7-30 per tile) and
// w_king_avoidance is in raw score points.
inline constexpr double kPearlPredictUnit = 1000.0;
inline constexpr double kInterceptorPullUnit = 10000.0;
inline constexpr double kScreenPull = 800.0;   // per tile off the screen ring round the King
inline constexpr int kScreenRing = 4;
inline constexpr int kVoronoiRadius = 8;       // graph steps searched for territory

inline GamePhase macro_phase(int round) {
    if (round < g_macro_genome.r_expand) return GamePhase::EXPANSION;
    if (round < g_macro_genome.r_endgame) return GamePhase::CONSOLIDATION;
    return GamePhase::ENDGAME;
}

// Stigmergic King: at least as long as every friendly dragon this one knows
// of (visible allies, the champion beacon), lowest id on ties.
inline bool macro_is_king(int my_len, int my_id, int longest_ally_len, int longest_ally_id) {
    return my_len > longest_ally_len || (my_len == longest_ally_len && my_id <= longest_ally_id);
}

inline DragonRole macro_role(bool is_king, int my_len, int graph_dist_enemy_king) {
    if (is_king) return DragonRole::KING;
    if (my_len <= 4 && graph_dist_enemy_king <= g_macro_genome.d_intercept) return DragonRole::INTERCEPTOR;
    return DragonRole::HARVESTER;
}

struct MacroPosture {
    GamePhase phase = GamePhase::EXPANSION;
    DragonRole role = DragonRole::HARVESTER;
    int margin = 0;       // our King's length minus the enemy King's (endgame tiebreak estimate)
    bool stall = false;   // ENDGAME and margin >= m_safe_stall: King coils, harvesters screen
    bool strike = false;  // ENDGAME and margin <= 0: interceptors go for the enemy King
};

inline MacroPosture macro_posture(int round, DragonRole role, int my_king_len, int enemy_king_len) {
    MacroPosture m;
    m.phase = macro_phase(round);
    m.role = role;
    m.margin = my_king_len - enemy_king_len;
    if (m.phase == GamePhase::ENDGAME) {
        m.stall = m.margin >= g_macro_genome.m_safe_stall;
        m.strike = m.margin <= 0;
    }
    return m;
}
