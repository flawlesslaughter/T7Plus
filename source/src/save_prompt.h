#pragma once
#include <cstdint>
// The game's own Yes / No box with our text: "Save State?" ([PracticeSavestate] SavePrompt) and the questions of the binds page.
// savestate.cpp holds the fight still while "Save State?" is up.
namespace save_prompt {
enum class Answer { Waiting, Yes, No };
bool Open(const char* text = "Save State?", bool startOnNo = false, bool okOnly = false);   // text may have two lines; okOnly: one button, any answer closes it
// Open: false = not possible right now (the game has a box of its own up)
bool IsOpen();
Answer Frame();              // every held fight frame
void Close(const char* why);
// From the shared PollUiInput hook: Circle = No, and nothing else in the game hears the pad while the box is up
void FilterUiInput(uint32_t* mask, uint32_t* res, uintptr_t retRva);
} // namespace save_prompt
