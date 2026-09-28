#pragma once
// Continuous macro scaling: a handful of strategy knobs derived from the map's
// physical size, kelp density and portals.
//
// Only where no hand-tuned profile governs (main.cpp): unknown maps, catalogued
// maps without a map_profiles.hpp entry, and the turns before a dragon has
// identified its map. Tuned profiles are never overwritten.
//
// Team sync: inputs come from data each dragon shares without talking -- the
// map size and map_db.hpp -- never from what one dragon has seen.
//   * Before the map is identified, by size: one catalogued map of that size
//     gives its exact values, several (16x16, 32x16 and 48x24 each fit 2-3)
//     their mean, none fixed priors (the official maps' median kelp, portal
//     tactics on since they cost nothing without portals).
//   * Once identified: that map's exact kelp density and portals.
// The switch happens when each dragon identifies the map, the same moment it
// already switches profiles, so a split child still detecting runs the size
// estimate for those few turns. Spawn-window kelp is never used: teammates
// spawn in different places and children never see round 1.

#include "map_db.hpp"

#include <algorithm>
#include <cmath>

struct MacroConfig {
    int king_tail_buffer;
    int min_split_length;
    int chamber_airlock_size;
    float voronoi_weight;
    float aggression;
    bool enable_portal_tactics;
    bool enable_kamikaze_torpedoes;
};

inline MacroConfig compute_continuous_macro(int width, int height, float kelp_density, int portal_count) {
    int area = width * height;
    float aspect_ratio = (float)std::max(width, height) / (float)std::min(width, height);

    MacroConfig cfg;

    // 1. King Tail Buffer: Derived from turning radius (2 at 0% kelp) to corridor depth (7 at 40% kelp)
    cfg.king_tail_buffer = std::clamp(static_cast<int>(2.0f + 14.0f * kelp_density), 2, 7);

    // 2. Minimum Split Length: 4 everywhere -- the early economy needs the splits.
    // (6 on small / ribbon maps lost Default Small 0-12 to the previous bot.)
    (void)aspect_ratio;
    cfg.min_split_length = 4;

    // 3. Chamber Airlock Size: Dense kelp requires a 2-tile buffer to prevent doorway straddle jams
    cfg.chamber_airlock_size = (kelp_density > 0.20f) ? 2 : 1;

    // 4. Voronoi Greed: High utility in open water, drops as walls partition space
    cfg.voronoi_weight = std::clamp(1.8f * (1.0f - kelp_density), 0.4f, 2.0f);

    // 5. Aggression: Immediate combat on small arenas, balanced on open oceans, cautious in mazes
    if (area <= 400) {
        cfg.aggression = 1.5f;
    } else {
        cfg.aggression = std::clamp(0.8f - kelp_density + (portal_count > 0 ? 0.2f : 0.0f), 0.2f, 1.0f);
    }
    // Short workers stay kamikaze hunters on every map (the King, length >= 8,
    // never qualifies). Off on large maps lost Trophy 3-9 to the previous bot.
    cfg.enable_kamikaze_torpedoes = true;

    // 6. Portal Tactics
    cfg.enable_portal_tactics = (portal_count > 0);

    return cfg;
}

struct MacroInputs {
    int width = 0, height = 0;
    float kelp_density = 0.0f;
    int portal_count = 0;   // portal pairs
    int catalogued = 0;     // map_db maps of this size (0: priors)
};

inline constexpr float kUnknownKelpPrior = 0.125f;  // median of the official maps
inline constexpr int kUnknownPortalPrior = 1;

// Exact values once the map is identified (catalogued maps without a profile).
inline MacroInputs known_macro_inputs(mapdb::MapInfo const& m) {
    MacroInputs in;
    in.width = m.w;
    in.height = m.h;
    in.kelp_density = m.kelp_density;
    in.portal_count = m.portal_pairs;
    in.catalogued = 1;
    return in;
}

inline MacroInputs synced_macro_inputs(int width, int height) {
    MacroInputs in;
    in.width = width;
    in.height = height;
    float kelp = 0.0f, portals = 0.0f;
    for (int i = 0; i < mapdb::kNumMaps; ++i) {
        mapdb::MapInfo const& m = mapdb::kMaps[i];
        if (m.w != width || m.h != height) continue;
        kelp += m.kelp_density;
        portals += static_cast<float>(m.portal_pairs);
        ++in.catalogued;
    }
    if (in.catalogued == 0) {
        in.kelp_density = kUnknownKelpPrior;
        in.portal_count = kUnknownPortalPrior;
    } else {
        in.kelp_density = kelp / static_cast<float>(in.catalogued);
        in.portal_count = static_cast<int>(std::lround(portals / static_cast<float>(in.catalogued)));
    }
    return in;
}
