#pragma once
// On-screen text in its own window: countdown, REC timer, and the Keep / Again / Cancel prompt.
// A click-through, topmost, colour-keyed window over the game, drawn with GDI from its own thread. Only shown while the game
// window is in front, and only works in windowed and borderless. The practice prompts themselves now use the game's own bar.
namespace punish_overlay {
void Start();
void Stop();
// big: large centre text (may be empty), subText: line under it. holdMs > 0: clears itself after that long.
void Show(const wchar_t* big, const wchar_t* subText, int holdMs = 0);
void Clear();
void SetCountdownFraction(float f);
void SetPinned(bool on);   // keep showing while the game is paused
void Heartbeat();   // called every fight frame; no heartbeat for 150 ms (game paused / menu) = hidden
}
