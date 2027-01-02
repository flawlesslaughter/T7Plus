#pragma once
#include <cstdint>

// For developers: a CSV with the time of every battle frame, to compare smoothness (e.g. offline delay reduction on and off).
// Nothing in the mod depends on it. [Settings] FrameTimingLog=1 turns it on (default 0), FrameTimingDir says where to write.
// Per launch: ft_<stamp>.csv (battle frames) and pt_<stamp>.csv (every frame that is presented).
// A file named set_on.flag or set_off.flag in that folder switches Offline Delay Reduction for the session (not saved).
namespace frame_timing {
void Init();   // call before MH_EnableHook(MH_ALL_HOOKS); adds the Present hook (pt_*.csv) when enabled
void OnBattleTick(uint8_t bAdvanceSim, float deltaTime, int mode, int stageId);
void Shutdown();
}
