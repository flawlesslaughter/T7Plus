// Rollback counter for the log. See rollback_log.h.
#include "rollback_log.h"
#include "t7plus_common.h"
#include <windows.h>

namespace rollback_log {
namespace {

constexpr uintptr_t RVA_NET_MANAGER_HOLDER = 0x034D0B80;   // *(holder + 0x20) = NetManager (0x2404BB0)

Stats    g_interval{};
Stats    g_battle{};
uint32_t g_lastCount = 0, g_lastFrames = 0;
bool     g_haveLast = false;

bool ReadCounters(uint32_t* count, uint32_t* frames) {
    __try {
        uint8_t* holder = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_NET_MANAGER_HOLDER);
        if (!holder) return false;
        uint8_t* nm = *reinterpret_cast<uint8_t**>(holder + 0x20);
        if (!nm) return false;
        *count  = *reinterpret_cast<uint32_t*>(nm + 0xCC);
        *frames = *reinterpret_cast<uint32_t*>(nm + 0xD0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void Add(Stats& s, uint32_t c, uint32_t f, uint32_t deepest) {
    s.calls += c; s.frames += f;
    if (deepest > s.maxFrames) s.maxFrames = deepest;
}

} // namespace

void OnBattleTick(bool isOnline) {
    if (!isOnline) { g_haveLast = false; return; }
    uint32_t c = 0, f = 0;
    if (!ReadCounters(&c, &f)) return;
    // The game may clear its counters between rounds/matches: just start again from the new value.
    if (g_haveLast && c > g_lastCount && f >= g_lastFrames) {
        const uint32_t dc = c - g_lastCount, df = f - g_lastFrames;
        const uint32_t deepest = (df + dc - 1) / dc;   // exact when dc == 1 (normal: at most one per tick)
        Add(g_interval, dc, df, deepest);
        Add(g_battle, dc, df, deepest);
    }
    g_lastCount = c; g_lastFrames = f; g_haveLast = true;
}

void ResetBattle() { g_battle = {}; g_interval = {}; }
Stats TakeStats() { Stats s = g_interval; g_interval = {}; return s; }
Stats BattleTotals() { return g_battle; }

} // namespace rollback_log
