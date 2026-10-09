// cpu_guard.hpp: this turn's CPU on the judge's meter.
//
// The judge prices a turn in CPU points, 100M a turn, and a dragon that runs
// out dies ("exceeded CPU limit", no valid action). Our steady clock runs on
// that meter there: 1 ms is 1M points. (In a local run it is wall time, and
// the same turn takes well under a millisecond, so nothing here fires.)
//
// Every search had a cap of its own, but nothing capped the turn: on a 64x64
// map in the judge's sandbox 14-18 dragons a game and side died of it, 14-39
// long, the room planner and the split's pocket test each taking 45-65M of
// one turn. The stops below are points on the turn's clock, in order.
#pragma once
#include <chrono>

namespace cpu {

inline std::chrono::steady_clock::time_point g_turn_start = std::chrono::steady_clock::now();
inline void begin_turn() { g_turn_start = std::chrono::steady_clock::now(); }
inline double ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g_turn_start).count();
}

constexpr double ROOM_SPAN = 30.0;   // the room planner's share of a turn...
constexpr double ROOM_STOP = 55.0;   // ...and no room search past this point
constexpr double SPLIT_STOP = 60.0;  // no growth split is worked out past this (next turn will do)
constexpr double WALK_STOP = 72.0;   // walk lookahead: unknown from here on
constexpr double BAIL = 84.0;        // one safe step now, whatever was still to be decided

}  // namespace cpu
