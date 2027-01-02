// Instant online rematch, and the extra options on the rematch menus. See online_rematch.cpp.
#pragma once

namespace online_rematch {

void Initialize();
void Shutdown();
bool IsInPlaceRematchActive();
void OnBattleTeardown();
bool ApplyNextBattleStage(int stageId);

} // namespace online_rematch
