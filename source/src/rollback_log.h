#pragma once
#include <cstdint>

// For the log: reads the game's own online rollback counters (no hook, read-only).
// Rollback code: BattleBridge online tick, 0x2630A8: n = frame - first mispredicted frame,
// then 0x7847B0(mgr, n) restores the snapshot and frames are re-run. Right there the game does
//   [NetManager+0xCC] += 1   and   [NetManager+0xD0] += n.
namespace rollback_log {

struct Stats {
    uint32_t calls;        // rollbacks
    uint32_t frames;       // total frames rolled back
    uint32_t maxFrames;    // deepest rollback
};

void   OnBattleTick(bool isOnline);        // call once per battle tick
Stats  TakeStats();                        // returns + resets interval counters
Stats  BattleTotals();                     // totals for the current battle
void   ResetBattle();                      // called when an online battle starts/ends

} // namespace rollback_log
