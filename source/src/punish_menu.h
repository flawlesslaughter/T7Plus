#pragma once
#include <cstdint>
// The Punish rows and the T7+ Practice Settings pages in the game's own practice menu. See punish_menu.cpp.
namespace punish_menu {
void SyncCpuAction2();   // every fight frame: CPU logic sees Action 2 = none while Punish is selected
void FilterUiInput(uint32_t* mask, uint32_t* res, uintptr_t retRva);   // menu buttons the game just read (HUD Visibility toggles)
bool Initialize();          // after punish_game::Initialize, before MH_EnableHook
bool PunishSelected();      // CPU Opponent Action 2 == Punish
}
