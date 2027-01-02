#pragma once
#include <windows.h>
#include <cstdint>
#include <string>

// Practice Mode Binds: which button does what in Practice (T7+ Practice Settings > T7+ Practice Mode Binds).
namespace practice_binds {
enum Bind { COUNTER, GUARD, WALL_RIGHT, WALL_LEFT, SWAP, LAST_RESET, SAVE, LOAD, COUNT };   // = rows of the page

WORD Mask(int bind);                                  // XInput bits, 0x20 = Share; 0 = unbound
bool IsDefault(int bind);
bool Pressed(int bind, uint32_t held, uint32_t edge); // held = buttons down now, edge = the ones pressed this frame

std::string MenuIcon(uint32_t mask);                  // pictures for the pause menu ("" = unbound)
std::string BarIcon(uint32_t mask);                   // tags for the bottom bar ("" = unbound)

void ResetAll();                                      // every bind back to the T7+ default

// "Waiting for button": one Step per frame of the pause menu while a row is being bound
enum class Event { None, Redraw, Conflict, Bound, Unbound, Cancelled };
void  StartCapture(int bind);
Event Step(bool cancelPressed);
void  StopCapture();
int   Waiting();                                      // the row that waits for a button, -1 = none
bool  Capturing();                                    // waiting, or its last button is not released yet: nobody else may use it
std::string WaitingText();                            // what the waiting row shows

// Conflict = the button is used by something else: the bind is unbound and its row says why until the page is opened again
void NotePad();                                       // every frame: which controllers are being used
uint32_t PlayerButtons(uint32_t all);                 // all = every controller together; with two of them only the practicing player's counts
void CheckSetup();                                    // page opened: forget old conflicts, look for binds Controller Setup uses now
bool IsConflict(int bind);
std::string ConflictText(int bind);
bool NewConflicts();                                  // conflicts the player was not told about yet
void ConflictsTold();
bool AnyUnbound();
}
