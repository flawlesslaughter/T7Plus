// Practice save states, and the "once per fight frame" hook that other features run from. See savestate.cpp.
#pragma once
#include <windows.h>
#include <cstdint>

namespace savestate {
void Initialize(HMODULE selfModule);
void Shutdown();
void OnWaitFrames();
// Stage id of the battle currently loaded (live mode struct +0x14), -1 if unknown.
int QueryCurrentStageId();
// Current game mode (0 = Practice), -1 if unknown. Same query the battle tick logs.
int QueryGameMode();
// XInput-style buttons of every pad the game sees (same source as the savestate pad combo).
uint32_t QueryPadButtons();
uint32_t QueryPlayerButtons();     // Practice: the practicing player only, not the controller of the other side

} // namespace savestate
