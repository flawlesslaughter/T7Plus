// Practice Mode Binds: saving, conflicts, and waiting for a button. The page itself is drawn by punish_menu.cpp.
#include "practice_binds.h"
#include "savestate.h"
#include "t7plus_common.h"

namespace practice_binds {
namespace {
constexpr uint32_t SHARE = 0x20, OPTIONS = 0x10, CROSS_CIRCLE = 0x3000, DIRECTIONS = 0xF;
constexpr uint32_t ALLOWED = 0xCFCF;                  // directions, L3, R3, L1, R1, L2, R2, Square, Triangle (not Options, Share, Cross, Circle)
constexpr uint64_t kWaitMs = 10000;
constexpr uintptr_t RVA_INPUT_MGR_PTR = 0x34CE510;
constexpr uintptr_t RVA_HUMAN_SIDE = 0x344788C;       // practice settings +0x6C: the side you play on, the CPU has the other

const char* const kNames[COUNT] = { "Toggle Counter Hit", "Toggle Guard All", "Reset Right Wall", "Reset Left Wall", "Swap Sides", "Last Reset", "Save State", "Load State" };

struct Button { uint32_t bit; const char* img; const char* tag; };
const Button kButtons[] = {                           // Share first: "Share + button"
    { 0x0020, "VIEW", "<#view>" }, { 0x1000, "A", "<#a>" }, { 0x2000, "B", "<#b>" },
    { 0x4000, "X", "<#x>" }, { 0x8000, "Y", "<#y>" },
    { 0x0100, "LB", "<#lb>" }, { 0x0200, "RB", "<#rb>" }, { 0x0400, "LT", "<#lt>" }, { 0x0800, "RT", "<#rt>" },
    { 0x0040, "L", "<#lsb>" }, { 0x0080, "R", "<#rsb>" }, { 0x0010, "MENU", "<#menu>" },
    // directions: the move list's arrows (numbered pictures, no bar tag of their own)
    { 0x0001, "09", "<img src='$09' vspace='-12'>" }, { 0x0002, "04", "<img src='$04' vspace='-12'>" },
    { 0x0004, "06", "<img src='$06' vspace='-12'>" }, { 0x0008, "07", "<img src='$07' vspace='-12'>" },
};

WORD& Ref(int b) { return b == SAVE ? t7plus::g_cfg.savePadMask : b == LOAD ? t7plus::g_cfg.loadPadMask : t7plus::g_cfg.practiceBind[b]; }
bool OneBit(uint32_t v) { return v && !(v & (v - 1)); }

// Controllers that pressed something so far, one bit each
uint32_t g_seen = 0;

// The practicing player's controller. dev +0x00 = controller of each side (playing on the P2
// side with one controller gives { 1, 0 }, so side P1 is not always controller 0). -1 = none yet.
int PlayerPad(uint8_t* dev) {
    const int side = *reinterpret_cast<int32_t*>(t7plus::g_base + RVA_HUMAN_SIDE) & 1;
    const uint32_t pad = reinterpret_cast<uint32_t*>(dev)[side];
    if (pad < 4 && (g_seen >> pad & 1)) return static_cast<int>(pad);
    for (int i = 0; i < 4; ++i) if (g_seen >> i & 1) return i;
    return -1;
}

// Does Controller Setup give this button an action? The game's table: pad device +0x10, [button bit number][pad] = the
// attacks it presses, 0 = nothing. +0x114 + pad*0x14 = that pad's buttons.
bool InControllerSetup(uint32_t bit) {
    int n = 0;
    while (n < 16 && !(bit >> n & 1)) ++n;
    if (n > 15) return false;
    __try {
        uint8_t* mgr = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_INPUT_MGR_PTR);
        uint8_t* dev = mgr && mgr[0x354] ? *reinterpret_cast<uint8_t**>(mgr + 0x60) : nullptr;
        const int pad = dev ? PlayerPad(dev) : -1;
        return pad >= 0 && reinterpret_cast<uint32_t*>(dev + 0x10)[n * 4 + pad] != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

enum Phase { IDLE, CONFIRM_UP, WAIT, LET_GO };        // confirm still held / waiting / picked, button still held
struct Capture {
    Phase phase = IDLE; int bind = -1;
    uint32_t prev = 0, first = 0;                     // first = button pressed without Share, taken when it is released
    const char* firstNote = nullptr;                  // what already uses that button
    uint64_t since = 0, alive = 0;
} g_cap;
struct Conflict { uint32_t mask = 0; const char* why = nullptr; bool told = false; } g_conflict[COUNT];
const char* const kInSetup = "used in Controller Setup";

void Save(int b) {
    static const wchar_t* const kKeys[2] = { L"SaveGamepadMask", L"LoadGamepadMask" };
    if (b >= SAVE) t7plus::SaveIniInt(L"PracticeSavestate", kKeys[b - SAVE], Mask(b));
    else t7plus::SaveIniInt(L"PracticeBinds", t7plus::kPracticeBindKeys[b], Mask(b));
}

Event Finish(Event e) { g_cap.phase = LET_GO; g_cap.since = GetTickCount64(); return e; }

void SetConflict(int b, uint32_t mask, const char* why) {
    g_conflict[b] = { mask, why, false };
    Ref(b) = 0; Save(b);
    t7plus::Log("[Binds] %s: unbound (%#06x %s)", kNames[b], mask, why);
}

Event Assign(uint32_t mask) {
    const int bind = g_cap.bind;
    for (int i = 0; i < COUNT; ++i) if (i != bind && Mask(i) == mask) {
        Ref(i) = 0; Save(i);
        t7plus::Log("[Binds] %s: unbound (button taken by %s)", kNames[i], kNames[bind]);
    }
    Ref(bind) = static_cast<WORD>(mask); Save(bind);
    g_conflict[bind] = Conflict{};
    t7plus::Log("[Binds] %s = %#06x", kNames[bind], mask);
    return Finish(Event::Bound);
}
} // namespace

WORD Mask(int b) { return Ref(b); }

void NotePad() {
    __try {
        uint8_t* mgr = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_INPUT_MGR_PTR);
        uint8_t* dev = mgr && mgr[0x354] ? *reinterpret_cast<uint8_t**>(mgr + 0x60) : nullptr;
        if (!dev) return;
        for (int pad = 0; pad < 4; ++pad) if (*reinterpret_cast<uint32_t*>(dev + 0x114 + pad * 0x14) & 0xFFFF) g_seen |= 1u << pad;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

bool IsDefault(int b) { return Mask(b) == (b == SAVE ? 0x0080 : b == LOAD ? 0x0040 : t7plus::kPracticeBindDefault[b]); }

uint32_t PlayerButtons(uint32_t all) {
    NotePad();
    if (!(g_seen & (g_seen - 1))) return all;                  // one controller: any way it can be read
    __try {
        uint8_t* mgr = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_INPUT_MGR_PTR);
        uint8_t* dev = mgr && mgr[0x354] ? *reinterpret_cast<uint8_t**>(mgr + 0x60) : nullptr;
        const int pad = dev ? PlayerPad(dev) : -1;
        return pad >= 0 ? *reinterpret_cast<uint32_t*>(dev + 0x114 + pad * 0x14) & 0xFFFF : all;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return all; }
}

bool Pressed(int bind, uint32_t held, uint32_t edge) {
    const uint32_t mask = Mask(bind);
    if (!mask || (held & mask) != mask) return false;
    const uint32_t button = mask & ~SHARE ? mask & ~SHARE : mask;
    if (!(edge & button)) return false;
    if (mask & SHARE) return true;
    if (held & SHARE) for (int i = 0; i < COUNT; ++i) if (Mask(i) == (mask | SHARE)) return false;   // Share + this button is another bind
    return !(OneBit(button) && InControllerSetup(button));      // on its own only while the fighter does not use it
}

std::string MenuIcon(uint32_t mask) {
    std::string s;
    for (const Button& b : kButtons) if (mask & b.bit) {
        if (!s.empty()) s += "+";
        s += "<img src='$"; s += b.img; s += "' width='30' height='30' vspace='-6'>";
    }
    return s;
}
std::string BarIcon(uint32_t mask) {
    std::string s;
    for (const Button& b : kButtons) if (mask & b.bit) { if (!s.empty()) s += "+"; s += b.tag; }
    return s;
}

void ResetAll() {
    for (int i = 0; i < COUNT; ++i) {
        Ref(i) = i == SAVE ? 0x0080 : i == LOAD ? 0x0040 : t7plus::kPracticeBindDefault[i];
        Save(i);
    }
    t7plus::Log("[Binds] all back to the T7+ defaults");
    CheckSetup();
}

void CheckSetup() {
    for (Conflict& c : g_conflict) c = Conflict{};
    for (int b = SAVE; b <= LOAD; ++b) if (OneBit(Mask(b)) && InControllerSetup(Mask(b))) SetConflict(b, Mask(b), kInSetup);
}
bool IsConflict(int b) { return g_conflict[b].why != nullptr; }
std::string ConflictText(int b) { return "Unbound  (" + MenuIcon(g_conflict[b].mask) + " " + g_conflict[b].why + ")"; }
bool NewConflicts() { for (const Conflict& c : g_conflict) if (c.why && !c.told) return true; return false; }
void ConflictsTold() { for (Conflict& c : g_conflict) c.told = true; }
bool AnyUnbound() { for (int i = 0; i < COUNT; ++i) if (!Mask(i)) return true; return false; }

void StartCapture(int bind) {
    g_cap = Capture{};
    g_cap.phase = CONFIRM_UP; g_cap.bind = bind;
    g_cap.since = g_cap.alive = GetTickCount64();
}
void StopCapture() { g_cap = Capture{}; }
int  Waiting() { return g_cap.phase == CONFIRM_UP || g_cap.phase == WAIT ? g_cap.bind : -1; }
bool Capturing() { return g_cap.phase != IDLE && GetTickCount64() - g_cap.alive < 500; }     // menu gone: never stuck

Event Step(bool cancelPressed) {
    if (g_cap.phase == IDLE) return Event::None;
    const uint64_t now = GetTickCount64();
    g_cap.alive = now;
    const uint32_t held = savestate::QueryPlayerButtons(), edge = held & ~g_cap.prev, before = g_cap.prev;
    g_cap.prev = held;
    if (g_cap.phase == LET_GO) {
        if (!held || now - g_cap.since > 3000) StopCapture();
        return Event::None;
    }
    if (g_cap.phase == CONFIRM_UP) {
        if (!(held & 0xF000)) { g_cap.phase = WAIT; g_cap.since = now; }
        return Event::None;
    }
    const bool share = (held & SHARE) != 0;
    if ((cancelPressed && !share) || now - g_cap.since > kWaitMs) return Finish(Event::Cancelled);
    if (edge) g_cap.since = now;
    const auto conflict = [](uint32_t mask, const char* why) { SetConflict(g_cap.bind, mask, why); return Finish(Event::Conflict); };
    if (edge & OPTIONS) {                                       // the pause button: this bind gets no button
        Ref(g_cap.bind) = 0; Save(g_cap.bind);
        g_conflict[g_cap.bind] = Conflict{};
        t7plus::Log("[Binds] %s: unbound (pause button)", kNames[g_cap.bind]);
        return Finish(Event::Unbound);
    }
    if (share && (edge & CROSS_CIRCLE)) return conflict(SHARE | (edge & 0x1000 ? 0x1000u : 0x2000u), "used by Practice Mode");
    const uint32_t cand = edge & ALLOWED, button = cand & (0u - cand);       // two at once: one of them
    if (g_cap.bind < SAVE) return button ? Assign(SHARE | button) : edge ? Event::Redraw : Event::None;

    // Save / Load State: Share + a button, or a button on its own. The first one only counts when it is let go, so it can
    // still become part of Share + button.
    if (share && button) return Assign(SHARE | button);
    if (share && g_cap.first && (held & g_cap.first)) return Assign(SHARE | g_cap.first);
    if (g_cap.first && !(held & g_cap.first)) {
        const uint32_t first = g_cap.first; g_cap.first = 0;
        return g_cap.firstNote ? conflict(first, g_cap.firstNote) : Assign(first);
    }
    if (button && !g_cap.first) {
        g_cap.first = button;
        g_cap.firstNote = (button & DIRECTIONS) ? "used for movement" : InControllerSetup(button) ? kInSetup : nullptr;
    }
    return edge || (before & ~held) ? Event::Redraw : Event::None;
}

std::string WaitingText() {
    std::string s = "Waiting for button:  ";
    if (g_cap.bind < SAVE || (g_cap.prev & SHARE)) return s + MenuIcon(SHARE) + "+ ...";
    return s + (g_cap.first ? MenuIcon(g_cap.first) : "...");
}
} // namespace practice_binds
