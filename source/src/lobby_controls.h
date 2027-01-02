#pragma once
#include <cstdint>

// Controller Setup from inside an online lobby (player match room), before you confirm.
// Opens the game's own SwfControllerSetting panel on top of the room. Changes are saved by the game's own code,
// exactly like Options > Controller Setup. Only this PC is affected; nothing is sent to the other player.
namespace lobby_controls {

void Initialize();
void OnWaitFrames(uintptr_t retRva, void* ctx);              // from the shared WaitFrames hook (boot_and_menu.cpp)
void FilterUiInput(uint32_t* mask, uint32_t* res);           // from the shared PollUiInput hook: lobby is deaf while the panel is open
void AppendGuide(char* buf, uint32_t size, uintptr_t retRva); // from the shared button bar hook (wall_reset.cpp)

} // namespace lobby_controls
