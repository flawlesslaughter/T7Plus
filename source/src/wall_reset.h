#pragma once
#include <string>
#include <cstdint>

// Practice restarts (at the wall, sides swapped, repeat the last one), the Guard All and Counter Hit toggles, and everything
// T7+ shows on the game's bottom button bar. See wall_reset.cpp.
namespace wall_reset {
bool Initialize();
void Frame();                                        // once per game frame, game thread, Practice (from punish_game)
// punish_menu's pause-menu confirm hook asks this after each item: true = close the menu (after Keep/Cancel)
bool ConsumeCloseMenu();
// You control the dummy (game Repeat Action standby/recording: the dummy's AI flag is off, no punish takeover)
bool UserOnDummy();
bool MyCharForcedAi();
bool MyGuardActive();
void SnapshotRepeatSlots();   // punish_menu Hook_Confirm, before the game's pause-menu confirm
// Prompt on the game's own bottom bar (game icon tags, e.g. "<#a> Keep"); nullptr = back to the game's text.
void SetGuidePrompt(const char* text, bool show, int level = 0);   // 0 middle, 1 under the top timer, 2 the timer's spot
const std::string& GuidePromptText();   // what the bar prompt shows now ("" = the game's own text)
void KeepGuidePrompt();   // renew every frame while it is up (stale > 0.5 s = dropped, bar put back)
void FighterInputBegin(uint8_t* p);   // around the game's per-fighter input (punish_game hook 0x743060)
void FighterInputEnd(uint8_t* p);   // Share+Square while on the dummy: your own character runs on the CPU's Guard All
void HideAnswerButton();   // buttons pressed since your last fight frame are eaten until released ("Save State?" answer)
uint32_t FilterHumanPad(uint32_t pad, bool track);   // your character's pad read: Share combos are eaten
}
