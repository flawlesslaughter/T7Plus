#pragma once
#include <cstdint>
// Practice Punish: the part that drives the dummy. Off when [PracticePunish] Enabled=0. See punish_game.cpp.
namespace punish_game {
bool Initialize();   // creates the UpdateInputBlock hook (enabled with MH_ALL_HOOKS); no-op when disabled
void Shutdown();     // gives the dummy its own controller slot back if a punish/recording was running
// for the practice-menu rows (punish_menu.cpp)
bool SlotRecorded(int slot);          // slot 0..9 (0-4 Normal, 5-9 WS)
int  SlotFrames(int slot);
int  SlotFrequency(int slot);         // weight 0..9 (0 = off)
constexpr int kMaxWeight = 9;
void SetSlotFrequency(int slot, int f);
void RequestRecord(int slot);
int  CountdownSeconds();               // Punish Options: 1..3
void SetCountdownSeconds(int s);
void NoteUserAction1();                     // menu: the user changed Action 1
void EnforceUserAction1(const char* where); // put back the user's Action 1 if the game changed it
int  HitsBeforePunish();               // Punish Options: 1..9
void SetHitsBeforePunish(int n);         // starts the countdown once the menu has closed
// UI input (PollUiInput hook): while recording, Options/pause is taken away from the game and stops the take
void FilterUiInput(uint32_t* mask, uint32_t* res);
void OnWaitFrames();   // closes a leftover message when the fight stops
void CloseMessage();   // "No punish recorded." away now
int  DummySide();      // -1 unknown
bool Busy();           // punish handover / playback / recording running
} // namespace punish_game
