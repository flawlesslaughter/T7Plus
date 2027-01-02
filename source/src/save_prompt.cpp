// The Yes / No box. See save_prompt.h.
#include "save_prompt.h"
#include "t7plus_common.h"
#include "swf_number.h"
#include <windows.h>
#include <cstdio>
#include <cstring>

// The game's own dialog with two buttons (exe 0x63EB1C19). It is a menu task, not part of the fight, so cursor, sounds and
// confirm work while the fight is held. Same place as the "No punish recorded." box (punish_game.cpp, layout notes there).
// Wrapper 0x28 bytes, +0x20 = the dialog: +0x88 movie, +0x98 button kind (0 = tall list, 1 = side by side), +0xB8 frames until
// it is set up, +0xC8 seconds before it listens to buttons, +0xE4 selected button, +0xE9 finished, +0xEA answered.
namespace save_prompt {
namespace {
constexpr uintptr_t RVA_NEW = 0x9C9D70, RVA_CTOR = 0x2A1610, RVA_DELETE = 0x26C590, RVA_TEXT = 0x2A1AD0, RVA_BUTTON = 0x2A1980;
constexpr uintptr_t RVA_ORDER = 0x2A1AA0, RVA_OPEN = 0x2A18E0, RVA_SETUP = 0x49D600;
constexpr uintptr_t RVA_MOVIES = 0x34D65E0, RVA_LIST = 0x34D65F0;
constexpr uintptr_t RVA_CLIP_SCALE = 0x459A30, RVA_CLIP_X = 0x4590F0, RVA_CLIP_Y = 0x459320, RVA_CLIP_GO = 0x453C70;
// The movie does calls like these at the end of the frame, in order and all before it is drawn (swf +0x70 / +0x78 = the list)
constexpr uintptr_t RVA_CALL = 0x450F80, RVA_QUEUE_NUMBER = 0x456430;
constexpr int       QUEUED_NUMBER = 0xD, QUEUED_CLIP_Y = 0xA;
constexpr uintptr_t RVA_IS_CANCEL = 0x2C3E90, RVA_SE_MGR = 0x440D10, RVA_SE_PLAY = 0x441270;
constexpr uintptr_t RET_DLG_POLL[] = { 0x49D5BD, 0x49D57F, 0x49D591 };
constexpr double kW = 58.0, kH = 87.0;       // size of text and buttons, a little bigger than the punish message (55 x 75)
constexpr double kWinH = 66.3;               // the window itself is lower than its contents: no empty strip on top
constexpr double kUp = 30.0;                 // so the contents move up inside it
constexpr double kWinH2 = 78.0, kUp2 = 5.0;  // the same for a text of two lines
constexpr double kTextDown = 12.0;           // one line of text sits a little lower, in the middle of its space
constexpr char    kText[] = "_root.WindowArea_mc.Window_mc.WindowContents_mc.DT_Message_mc";
constexpr char    kContents[]  = "_root.WindowArea_mc.Window_mc.WindowContents_mc";
constexpr int    kY = -115;

template <class T> T Fn(uintptr_t rva) { return reinterpret_cast<T>(t7plus::g_base + rva); }
uint8_t* g_box = nullptr;
int      g_age = 0;
bool     g_cancel = false;
// Height of a part the movie's own layout places: the game's value and ours
struct Placed {
    double game = 0, ours = 0; bool moved = false;
    template <class F> void Expect(double y, F&& where) { game = y; ours = where(y); moved = true; }
    template <class F> void Check(void* m, const char* clip, F&& where) {      // laid out differently after all: follow it
        double y = 0;
        if (!swf_number::Access(m, clip, "y", &y) || (y - ours < 0.1 && ours - y < 0.1)) return;
        t7plus::Log("[Savestate] box layout: %s at %.1f, expected %.1f", strrchr(clip, '.') + 1, y, ours);
        Expect(y, where);
        Fn<void(__fastcall*)(void*, const char*, double)>(RVA_CLIP_Y)(m, clip, ours);
    }
    void Back(void* m, const char* clip) { if (moved) Fn<void(__fastcall*)(void*, const char*, double)>(RVA_CLIP_Y)(m, clip, game); moved = false; }
};
Placed   g_contents, g_text;
constexpr double kGameY = -94.0, kGameY2 = -112.0, kGameTextY = 57.0;   // where the layout puts the contents (one / two lines) and the text
constexpr int    kCheckAge = 4;               // the layout has run for sure
bool     g_twoLines = false;                  // two lines need more of the strip on top

uint8_t* Dlg() { return *reinterpret_cast<uint8_t**>(g_box + 0x20); }
void* SharedMovie() { return *reinterpret_cast<void**>(t7plus::g_base + RVA_MOVIES); }

bool GameBoxUp() {
    uint8_t** b = *reinterpret_cast<uint8_t***>(t7plus::g_base + RVA_LIST);
    uint8_t** e = *reinterpret_cast<uint8_t***>(t7plus::g_base + RVA_LIST + 8);
    for (; b && b < e; ++b) if (*b && *reinterpret_cast<int*>(*b + 0xE0) == 0) return true;
    return false;
}

// The window is narrowed more than it is lowered; the texts get the difference back so they are not squashed.
// All game dialogs share the movie, so it is put back to normal when ours closes.
void Size(bool small) {
    void* m = SharedMovie();
    if (!m) return;
    auto scale = Fn<void(__fastcall*)(void*, const char*, double, double)>(RVA_CLIP_SCALE);
    auto setX  = Fn<void(__fastcall*)(void*, const char*, double)>(RVA_CLIP_X);
    const double k = small ? kH / kW : 1.0, ourWinH = g_twoLines ? kWinH2 : kWinH, up = g_twoLines ? kUp2 : kUp;
    const double winH = small ? ourWinH : kH;
    auto contentsY = [&](double y) { return y * kH / ourWinH - up; };
    auto textY     = [&](double y) { return g_twoLines ? y : y + kTextDown; };
    if (small && g_age == 0) { g_contents.Expect(g_twoLines ? kGameY2 : kGameY, contentsY); g_text.Expect(kGameTextY, textY); }
    if (small && g_age >= kCheckAge) { g_contents.Check(m, kContents, contentsY); g_text.Check(m, kText, textY); }
    if (!small) { g_contents.Back(m, kContents); g_text.Back(m, kText); }
    scale(m, "_root.WindowArea_mc", small ? kW : 100.0, small ? winH : 100.0);
    scale(m, kContents, 100.0, small ? 100.0 * kH / winH : 100.0);
    scale(m, kText, 100.0 * k, 100.0);
    for (int i = 0; i < 2; ++i) {
        char p[160];
        snprintf(p, sizeof p, "_root.WindowArea_mc.Window_mc.WindowContents_mc.Buttons_S_mc.Button_S%d.DT_Button_mc.DT_Button", i);
        scale(m, p, 100.0 * k, 100.0);
        setX(m, p, -93.0 * k);                               // its left edge; keeps the text centred on the button
    }
}

// Same as the game's "set height", but in the list, so it comes after the layout
void QueueY(void* m, const char* clip, double y) {
    Fn<void(__fastcall*)(void*, const char*, double)>(RVA_QUEUE_NUMBER)(m, clip, y);
    int** end = *reinterpret_cast<int***>(static_cast<uint8_t*>(m) + 0x78);
    if (end && end[-1] && *end[-1] == QUEUED_NUMBER) *end[-1] = QUEUED_CLIP_Y;
}

void ShowNow() {                                             // skip the 2 frames of waiting and the 10-frame fade-in
    uint8_t* d = Dlg();
    Fn<void(__fastcall*)(uint8_t*)>(RVA_SETUP)(d);
    *reinterpret_cast<int*>(d + 0xB8) = 0;
    Size(true);
    // The movie places its parts on frame 2 of the fade-in, which "On" skips: the box came up with the old layout and
    // jumped afterwards. So: layout, our heights, then show, all in the same list.
    if (void* m = *reinterpret_cast<void**>(d + 0x88)) {
        Fn<void(__fastcall*)(void*, const char*)>(RVA_CALL)(m, "_root.ResizeWindow");
        QueueY(m, kContents, g_contents.ours);
        QueueY(m, kText, g_text.ours);
        Fn<void(__fastcall*)(void*, const char*, const char*)>(RVA_CLIP_GO)(m, "_root.WindowArea_mc", "On");
    }
}
} // namespace

bool IsOpen() { return g_box != nullptr; }

bool Open(const char* text, bool startOnNo, bool okOnly) {
    if (g_box || !SharedMovie() || GameBoxUp()) return false;
    void* mem = Fn<void*(__fastcall*)(size_t)>(RVA_NEW)(0x28);
    if (!mem) return false;
    uint8_t* w = Fn<uint8_t*(__fastcall*)(void*, int)>(RVA_CTOR)(mem, 0);
    auto button = Fn<void(__fastcall*)(uint8_t*, const char*, int, uint8_t, int)>(RVA_BUTTON);
    Fn<void(__fastcall*)(uint8_t*, const char*)>(RVA_TEXT)(w, text);
    button(w, okOnly ? "OK" : "Yes", 0, 0, -1);
    if (!okOnly) button(w, "No", 1, 0, -1);
    g_twoLines = strchr(text, '\n') != nullptr;
    g_box = w; g_age = 0; g_cancel = false;
    *reinterpret_cast<int*>(Dlg() + 0x98) = 1;               // side by side
    *reinterpret_cast<int*>(Dlg() + 0xE4) = startOnNo ? 1 : 0;
    Fn<void(__fastcall*)(uint8_t*, int)>(RVA_ORDER)(w, kY);
    Fn<void(__fastcall*)(uint8_t*, uint8_t, int, uint8_t)>(RVA_OPEN)(w, 0, 2, 1);      // 0 = listens to the pad, 1 = opening sound
    ShowNow();                                               // +0xC8 stays: an attack pressed right after the save button is no answer
    return true;
}

Answer Frame() {
    if (!g_box) return Answer::No;
    const uint8_t* d = Dlg();
    if (g_cancel) return Answer::No;
    if (d[0xEA]) return *reinterpret_cast<const int*>(d + 0xE4) == 0 ? Answer::Yes : Answer::No;
    if (d[0xE9]) return Answer::No;                          // the game took the box for a message of its own
    if (++g_age == 1) ShowNow(); else Size(true);            // once more in case the hidden movie was not ready for it
    return Answer::Waiting;
}

void Close(const char* why) {
    if (!g_box) return;
    uint8_t* w = g_box; g_box = nullptr;
    Fn<void(__fastcall*)(uint8_t*)>(RVA_DELETE)(w);          // hides the movie at once
    Size(false);
    t7plus::Log("[Savestate] Save State? box closed (%s)", why);
}

void FilterUiInput(uint32_t* mask, uint32_t* res, uintptr_t retRva) {
    if (!g_box || !mask) return;
    bool ours = false;
    for (uintptr_t r : RET_DLG_POLL) ours |= retRva == r;
    if (ours) {
        const bool listening = *reinterpret_cast<double*>(Dlg() + 0xC8) <= 0.0 && !Dlg()[0xEA];
        if (listening && !g_cancel && Fn<uint8_t(__fastcall*)(uint32_t*)>(RVA_IS_CANCEL)(mask)) {
            g_cancel = true;
            if (void* se = Fn<void*(__fastcall*)()>(RVA_SE_MGR)()) Fn<void(__fastcall*)(void*, uint32_t)>(RVA_SE_PLAY)(se, 0xEF);   // the menus' cancel
        }
        *mask &= ~0x10u;                                     // Options is no answer
        if (g_cancel) *mask = 0;
    } else *mask = 0;                                        // no pause menu behind the box
    if (res && res != mask) *res = *mask;
}
} // namespace save_prompt
