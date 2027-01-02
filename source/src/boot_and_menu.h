// Startup, main menu and loading screens. See boot_and_menu.cpp.
#pragma once
#include <cstdint>

namespace boot_and_menu {

void Initialize();
void Shutdown();
void OnBattleTickAfter(uint8_t bAdvanceSim);
void OnBattleTeardown();

} // namespace boot_and_menu
