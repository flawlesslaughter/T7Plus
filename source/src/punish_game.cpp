// Practice Punish: recording and playing punishes on the practice dummy. Off when [PracticePunish] Enabled=0.
//
// What the game does (exe TimeDateStamp 0x63EB1C19):
//   * 0x741FC0  UpdateInputBlock(InputBlock* rcx, uint32 raw edx): every frame for both sides, once for the block at
//       player+0xDEC and once for player+0xE1C. raw: byte0 U 0x01, D 0x02, L 0x04, R 0x08 (screen);
//       byte1 attacks 1=0x40 2=0x80 3=0x10 4=0x20.  Caller 0x743440: raw = InputMgr->vtbl[0x180](player+0x14D8).
//   * player+0x1570: 1 = AI / dummy, 0 = controller. Written every frame by 0x75C1B7, whatever the controller slot says.
//       Changing only the slot (+0x14D8) leaves the CPU AI running. Writing 0 from our hook isn't enough either: the game
//       writes 1 first and the AI acts in between. So the two writes (0x75C1B7 / 0x75C1C2, both
//       `mov [rcx+0x1570], edi` = 89 B9 70 15 00 00) are NOP'd while we drive the dummy, and put back right after.
//       The slot must be 0 or 1: with 2 the game crashes (0x759150 returns null, used at 0x6FDC24).
//   * +0x390 = 1 can act / 0 in stun (0->1 = first free frame; also 0 while just crouching), +0x350 move id
//       (idle 32769, crouch 1668/1698, jab hit reaction 1525), +0x5C stance 1 standing / 2 crouching.
//
// How it works:
//   Playback: on the dummy's first free frame it gets the player's controller slot, so the game treats it as driven by a
//   controller, and the pad hook returns the recorded frames for it. Afterwards its own slot is put back. Your real pad
//   never reaches the dummy.
//   Recording: the dummy has your slot for the whole take, so you control the dummy's character and your own stands still.
//   While standing (WS) slots: the CPU is put straight into the generic crouch guard reaction "cGrd_lR00" with down held.
//   Every character has it under that name (the index differs, so it is looked up by name). The take starts on its first free
//   frame, the same as after blocking a low, for every character and without needing an attacker.
//   It is queued like the game's own guard path does (+0xDBC id, +0xDA0 move ptr, +0xDB0 = +0x1D4): crouching from frame 1,
//   free (+0x390 0->1) at frame 19, then move 1470 / idle.
//
// Everything is logged to t7plus.log ("[Punish] ...").
#include "punish_core.h"
#include "punish_game.h"
#include "t7plus_common.h"
#include "savestate.h"
#include "punish_overlay.h"
#include <atomic>
#include <cmath>
#include "punish_menu.h"
#include "wall_reset.h"
#include <cwchar>
#include <MinHook.h>
#include <random>
#include <map>
#include <cstring>

namespace punish_game {
using namespace t7plus::punish;

constexpr uintptr_t RVA_UPDATE_INPUT_BLOCK = 0x00741FC0;
constexpr uintptr_t RVA_FIGHTER_INPUT      = 0x00743060;   // per fighter per frame: AI path (+0x1570==1) or pad path
constexpr uintptr_t RVA_GET_PAD_INPUT      = 0x00748F00;   // pad path: raw = InputMgr->vtbl[0x180](+0x14D8) -> what the fighter obeys
const uint8_t kFighterInputPrologue[11] = { 0x40, 0x55, 0x41, 0x56, 0x48, 0x8B, 0xEC, 0x48, 0x83, 0xEC, 0x48 };
const uint8_t kGetPadPrologue[15] = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x20 };
constexpr uintptr_t RVA_PLAYERS_ARRAY      = 0x034E9970;
constexpr uint32_t  OFF_INPUT_BLOCK  = 0xDEC;
constexpr uint32_t  OFF_INPUT_BLOCK2 = 0xE1C;
constexpr uint32_t  OFF_CTRL_MODE    = 0x1570;   // forced to 0 every frame during a handover (see above)
constexpr uint32_t  OFF_CTRL_INDEX   = 0x14D8;   // ONLY ever write 0 or 1
constexpr uint32_t  OFF_MOVE_ID      = 0x350;
constexpr uint32_t  OFF_CAN_ACT      = 0x390;
constexpr uint32_t  OFF_STANCE       = 0x5C;
constexpr uint32_t  MOVE_CROUCH_A    = 1668, MOVE_CROUCH_B = 1698;   // crouch idle
constexpr uint32_t  OFF_ACT_FRAME    = 0x39C;    // reaction frame at which the fighter can act (measured 29/29 episodes)
constexpr uint32_t  OFF_CROUCH_REACT = 0x654;    // 0x100 = crouching block/hit reaction (measured)
constexpr uint32_t  MOVE_DOWN_A      = 144, MOVE_DOWN_B = 145;   // lying on the ground after a knockdown
constexpr uint32_t  MOVE_CROUCH_HELD = 32770;                          // CPU holding crouch (Action 1 Crouch / Crouching Guard / Crouch and Follow)
constexpr uint32_t  MOVE_CROUCH_GEN  = 32775;                          // generic crouch (frame counter loops every 1 s)
constexpr uint8_t   kExpectedPrologue[7] = { 0x8B, 0x41, 0x20, 0x4C, 0x8D, 0x51, 0x20 };
constexpr uint32_t  OFF_CUR_MOVE     = 0x218;    // current move ptr (move 0 = idle stance -> move array base when idle)
constexpr uint32_t  OFF_FRAME        = 0x1D4;    // frame counter of the current move
constexpr uint32_t  OFF_NEXT_MOVE    = 0xDA0;    // queued move ptr, written together by the game's own
constexpr uint32_t  OFF_NEXT_FRAME   = 0xDB0;    // = +0x1D4 when queued; hit/guard paths (0x74F7D5, 0x750358)
constexpr uint32_t  OFF_NEXT_ID      = 0xDBC;    // queued move id
constexpr uint32_t  MOVE_IDLE        = 32769;
constexpr uint32_t  kMoveSize        = 0xB0;
constexpr char      kWsGuardMove[]   = "cGrd_lR00";   // generic crouch guard (low) reaction

using UpdateInputBlock_t = void(__fastcall*)(uint8_t* block, uint32_t raw);
UpdateInputBlock_t g_orig = nullptr;
using FighterInput_t = void(__fastcall*)(uint8_t* player);
FighterInput_t g_origFighterInput = nullptr;
using GetPad_t = uint32_t(__fastcall*)(uint8_t* player, uint8_t flag);
GetPad_t g_origGetPad = nullptr;
enum PadMode : uint8_t { PM_PASS, PM_FIXED, PM_HUMAN, PM_NEUTRAL };
PadMode  g_pad[2] = { PM_PASS, PM_PASS }; uint32_t g_padRaw[2] = {};
uint32_t g_lastRet[2] = {};
uint32_t g_padCalls = 0;             // pad-path calls for the dummy (diagnostics)

Bank     g_bank;
// Recordings belong to the dummy's character (fighter +0xD8). Kept per character for the session; never shared.
constexpr uint32_t OFF_CHARA_ID = 0xD8;
std::map<uint32_t, Bank> g_banksByChara;
uint32_t g_bankChara = 0xFFFFFFFF;
Recorder g_rec;
Player   g_play;
std::mt19937 g_rng{ std::random_device{}() };
bool     g_enabled = false;
bool     g_punishOn = false;         // CPU Opponent Action 2 is set to Punish
int      g_dummySide = -1;
bool     g_handover = false;         // dummy currently forced onto the pad path (CPU AI off)
uint32_t g_prevCanAct = 1, g_prevMove = 0;
bool     g_holdHuman = false;        // after Keep/Again/Cancel: your character ignores the pad until released
int      g_quietFrames = 0;          // after a take: ignore the dummy's state for a moment
bool     g_armed = false;            // dummy was hit/blocked -> fire on its first free frame
bool     g_inReaction = false;       // crouching dummy left crouch idle into a reaction (crouch free edge fallback)
bool     g_wsForced = false;         // WS recording: CPU already put into the crouch-guard reaction
bool     g_recWs = false;            // the running recording is a WS slot
uint8_t* g_moveBase = nullptr;       // dummy's move array (= its current move while idle), cached for the WS setup
int      g_mode = -1, g_modeAge = 0;
bool     g_keyPrev[7] = {}; bool g_padPrev = false;
std::atomic<bool> g_pausePressed{false};  // Options/pause seen by the UI input hook while recording
bool     g_finish = false;           // F8 / pad finish this frame (= the recorder's Start)
int      g_pendingSlot = -1;         // Record from the practice menu: start once the fight runs again
uint32_t g_padConfirmPrev = 0xFFFFFFFF; // pad buttons last frame in Confirm (all set = wait for release)
int      g_countdownSec = 1;         // Punish Options: countdown before recording (1..3 s)
int      g_hitsNeeded = 1;           // Punish Options: blocked/hit actions before the punish (1..9)
int      g_hitCount = 0;             // blocks/hits counted so far (reset after kHitResetFrames without one)
int      g_sinceHit = 0;
uint32_t g_prevFrame = 0;
constexpr int kHitResetFrames = 60;
uintptr_t g_lastAttack = 0;          // the human's move (ptr) that caused the last counted block/hit: one count per attack
uint32_t  g_lastAttackFrame = 0;
int       g_holdFrames = 0;          // after a prompt answer: your character stays neutral at least this long (game input lags our read)
bool      g_waitNeutral = false;     // after a punish: nothing counts until the dummy is back to plain idle/crouch idle
constexpr uint32_t OFF_HIT_3D8 = 0x3D8, OFF_HIT_DB4 = 0xDB4, OFF_HIT_47C = 0x47C;   // written by the hit/guard path (0x74F7D5, 0x750358)
int      g_busy = 0;                 // frames the armed dummy has been unable to act
bool     g_reactCrouch = false;      // the dummy crouched at some point of this reaction
bool     g_knockdown = false;        // this stun went through a knockdown/launch: the CPU handles it
bool     g_crouchSit = false;        // this stun is a crouching reaction (+0x654 & 0x100): WS punish
constexpr int kConfirmStun = 2;      // stun frames before an interaction counts (whiff guard flinch = 1, real >= 19)
bool     g_unconfirmed = false;      // armed, but not yet a confirmed block/hit
bool     g_punishPlayed = false;     // a punish playback was started (its end hands the dummy back to the CPU)
float    g_armY = 0.f;               // dummy height when it was armed (launch / knockdown check)
bool     g_buffering = false;        // playback's first press is being buffered during the stun
bool     g_bufPressedLast = false;   // the buffered press was down on the previous frame
int      g_bufIndex = -1;            // index of the take's first button frame
const std::vector<Frame>* g_bufTake = nullptr;
int      g_bufSlot = -1;
uint32_t g_recFirstMove = 0;        // first attack move the dummy did in the current take
bool     g_recButtonSeen = false;    // a button has been pressed in this take (the first move is captured after it)
uint32_t g_fireMove = 0; int g_fireAge = -1;   // diagnostics: frames from fire to the punish's first move
float    g_prevX = 0.f, g_prevZ = 0.f; bool g_havePos = false;
uint32_t g_resetPrev = 0;
uint32_t g_prevStance = 1;
uint32_t g_bufRaw = 0;
Kind     g_bufKind = Kind::Normal;
constexpr int   kBufferFrom = 6;    // start mashing the first attack this far into the stun (stance has settled)
constexpr int   kMinStun   = 6;      // shorter = not a hit/block (whiff, own movement): no punish
constexpr int   kMaxStun   = 90;     // longer than this = knockdown / juggle: leave the dummy to the game (get-up)
constexpr float kAirborne  = 40.f;   // dummy this much higher than when it was armed = launched
constexpr float kTeleport  = 600.f;  // position jump in one frame = practice position reset (knockback < 250)
constexpr uint32_t OFF_POS_X = 0x160, OFF_POS_Y = 0x164, OFF_POS_Z = 0x168;

uint8_t* PlayerAt(int side) {
    auto** players = reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_PLAYERS_ARRAY);
    return players[side];
}
uint32_t& U32(uint8_t* p, uint32_t off) { return *reinterpret_cast<uint32_t*>(p + off); }

Frame ToFrame(uint32_t raw, bool onRight) {
    Frame f = 0;
    if (raw & 0x01) f |= IN_U;
    if (raw & 0x02) f |= IN_D;
    bool l = raw & 0x04, r = raw & 0x08;
    if (onRight ? l : r) f |= IN_F;
    if (onRight ? r : l) f |= IN_B;
    uint32_t a = (raw >> 8) & 0xFF;
    if (a & 0x40) f |= IN_1;
    if (a & 0x80) f |= IN_2;
    if (a & 0x10) f |= IN_3;
    if (a & 0x20) f |= IN_4;
    return f;
}
uint32_t ToRaw(Frame f, bool onRight) {
    uint32_t r = 0;
    if (f & IN_U) r |= 0x01;
    if (f & IN_D) r |= 0x02;
    if (f & IN_F) r |= onRight ? 0x04 : 0x08;
    if (f & IN_B) r |= onRight ? 0x08 : 0x04;
    uint32_t a = 0;
    if (f & IN_1) a |= 0x40;
    if (f & IN_2) a |= 0x80;
    if (f & IN_3) a |= 0x10;
    if (f & IN_4) a |= 0x20;
    return r | (a << 8);
}
// Fighters start facing each other: side 0 on the left, side 1 on the right.
bool OnRight(int side) { return side == 1; }

constexpr uintptr_t kModeWriteSites[2] = { 0x75C1B7, 0x75C1C2 };
const uint8_t kModeWriteBytes[6] = { 0x89, 0xB9, 0x70, 0x15, 0x00, 0x00 };
bool g_modePatchOk = false;                         // both sites matched at start-up

void SetModeWrites(bool enabled) {
    if (!g_modePatchOk) return;
    static const uint8_t nops[6] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
    for (uintptr_t rva : kModeWriteSites) {
        auto* a = reinterpret_cast<uint8_t*>(t7plus::g_base + rva); DWORD old;
        if (!VirtualProtect(a, 6, PAGE_EXECUTE_READWRITE, &old)) continue;
        memcpy(a, enabled ? kModeWriteBytes : nops, 6);
        VirtualProtect(a, 6, old, &old);
        FlushInstructionCache(GetCurrentProcess(), a, 6);
    }
}

// Handover = dummy driven by the pad path instead of its CPU AI. The dummy also gets the human's slot: on its own
// slot the practice-dummy action system (0x75C8F0 / 0x75C620, checked before the pad read) keeps supplying its input
// and 0x748F00 is never called (the dummy just stands still). The pad hook then decides
// what the dummy really obeys (fixed input, recording playback, or the human's pad) and holds the human neutral.
uint32_t g_savedIndex = 0;
constexpr uintptr_t RVA_PRACTICE_SETTINGS = 0x03447820;   // +4 CPU Opponent Action 1, +8 Action 2
int32_t g_savedAct1 = -1, g_savedAct2 = -1;
int32_t* PracticeAct(int n) { return reinterpret_cast<int32_t*>(t7plus::g_base + RVA_PRACTICE_SETTINGS + 4 * n); }
int32_t g_userAct1 = -1;           // Action 1 as the USER last set it in the menu (only menu input updates it)
int32_t g_watch[16]; bool g_watchInit = false;
void WatchSettings(const char* where) {     // diagnostic: log every change of the practice settings block
    int32_t* p = reinterpret_cast<int32_t*>(t7plus::g_base + RVA_PRACTICE_SETTINGS);
    if (!g_watchInit) { memcpy(g_watch, p, sizeof g_watch); g_watchInit = true; return; }
    for (int i = 0; i < 16; ++i) if (p[i] != g_watch[i]) {
        t7plus::Log("[Punish] settings +0x%02X: %d -> %d (%s, rec %d, handover %d, playing %d)", i * 4, g_watch[i], p[i], where,
                    static_cast<int>(g_rec.state()), g_handover ? 1 : 0, g_play.active() ? 1 : 0);
        g_watch[i] = p[i];
    }
}
int32_t g_recAct1 = -1, g_recAct2 = -1;   // Actions at the start of a recording: forced back until 2 s after it ends
int     g_recGuardTail = 0;
void RecordActionGuard(RecState st) {
    if (st == RecState::Countdown && g_recAct1 < 0) { g_recAct1 = *PracticeAct(1); g_recAct2 = *PracticeAct(2); }
    if (g_recAct1 < 0) return;
    if (st != RecState::Idle) g_recGuardTail = 120;
    if (*PracticeAct(1) != g_recAct1) {
        t7plus::Log("[Punish] Action 1 changed %d -> %d (rec state %d): put back", g_recAct1, *PracticeAct(1), static_cast<int>(st));
        *PracticeAct(1) = g_recAct1;
    }
    if (*PracticeAct(2) != g_recAct2) *PracticeAct(2) = g_recAct2;
    if (st == RecState::Idle && --g_recGuardTail <= 0) g_recAct1 = g_recAct2 = -1;
}
// While we drive the dummy, the game's practice-dummy action system reads the human's pad on the dummy's slot and
// can step CPU Opponent Action 1 (e.g. Stand -> Stand and Approach). Keep both actions fixed.
void GuardActions() {
    if (g_savedAct1 < 0) return;
    if (*PracticeAct(1) != g_savedAct1) { t7plus::Log("[Punish] Action 1 changed %d -> %d during takeover: put back", g_savedAct1, *PracticeAct(1)); *PracticeAct(1) = g_savedAct1; }
    if (*PracticeAct(2) != g_savedAct2) { *PracticeAct(2) = g_savedAct2; }
}
bool BeginHandover() {
    if (g_handover) return true;
    uint8_t* d = PlayerAt(g_dummySide); uint8_t* h = PlayerAt(1 - g_dummySide);
    if (!d || !h || !g_modePatchOk) return false;        // can't switch the AI off -> don't hand over at all
    uint32_t humanIdx = U32(h, OFF_CTRL_INDEX), own = U32(d, OFF_CTRL_INDEX);
    if (humanIdx > 1 || own > 1) return false;           // never hand the game a slot it can't resolve
    g_savedIndex = own;
    g_savedAct1 = *PracticeAct(1); g_savedAct2 = *PracticeAct(2);
    U32(d, OFF_CTRL_INDEX) = humanIdx;
    SetModeWrites(false);
    U32(d, OFF_CTRL_MODE) = 0;                            // pad path from this frame on (FighterInput branches on it)
    g_handover = true;
    return true;
}
void EndHandover() {
    g_punishPlayed = false;
    if (!g_handover) return;
    g_handover = false;
    GuardActions(); g_savedAct1 = g_savedAct2 = -1;
    SetModeWrites(true);
    if (uint8_t* d = g_dummySide >= 0 ? PlayerAt(g_dummySide) : nullptr) {
        U32(d, OFF_CTRL_INDEX) = g_savedIndex;
        U32(d, OFF_CTRL_MODE) = 1;
    }
}

// Move index by name in a move array (base = the fighter's current move while it is idle). -1 = not found.
int FindMove(uint8_t* base, const char* name) {
    if (!base) return -1;
    for (int i = 0; i < 4000; ++i) {
        const char* n = *reinterpret_cast<const char**>(base + i * kMoveSize);
        if (!n || IsBadReadPtr(n, sizeof kWsGuardMove)) return -1;               // past the end of the array
        if (strcmp(n, name) == 0) return i;
    }
    return -1;
}

// Queue a move exactly like the game's guard-hit path does; the fighter switches to it on its next update.
void QueueMove(uint8_t* pl, uint8_t* base, int idx) {
    U32(pl, OFF_NEXT_ID) = static_cast<uint32_t>(idx);
    *reinterpret_cast<uint8_t**>(pl + OFF_NEXT_MOVE) = base + idx * kMoveSize;
    U32(pl, OFF_NEXT_FRAME) = U32(pl, OFF_FRAME);
}

const wchar_t* KindName(bool ws) { return ws ? L"WS" : L"Standing"; }

void StartPlayback(Kind kind) {
    int s = g_bank.pick(kind, g_rng);
    if (s < 0 || !BeginHandover()) return;
    g_play.begin(g_bank.slots[s]); g_punishPlayed = true;
    t7plus::Log("[Punish] fire %s %d (%zu frames)", kind == Kind::Normal ? "Normal" : "WS",
                s % kSlotsPerKind + 1, g_bank.slots[s].frames.size());
}

int NextSlot(Kind k) {
    for (int i = 0; i < kSlotsPerKind; ++i) if (g_bank.at(k, i).empty()) return Bank::index(k, i);
    static int rr[2] = {};
    return Bank::index(k, rr[static_cast<int>(k)]++ % kSlotsPerKind);   // all full: round-robin (Cancel keeps old)
}

void SayClear();   // below
void CloseDialog(const char* why);   // below
void GameTimerSEH(bool on, int sec);   // below
void ResetAll(const char* why) {
    g_play.stop(); EndHandover(); CloseDialog("reset");
    if (g_rec.state() != RecState::Idle) g_rec = Recorder{};
    g_armed = g_inReaction = false; g_wsForced = false;
    g_pad[0] = g_pad[1] = PM_PASS;
    g_dummySide = -1;
    SayClear();
    GameTimerSEH(false, 0);
    if (why) t7plus::Log("[Punish] reset (%s)", why);
}

bool GameFocused() {
    HWND fg = GetForegroundWindow(); DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

// Every punish message is shown on the game's own prompt bar (moved to the middle of the screen by wall_reset), not in the
// overlay window. Say() sets a message: ms > 0 = for that long, ms <= 0 = while a recording is running (countdown / blocked
// low / recording). The Keep / Record again / Cancel prompt wins. SyncBar() runs every frame: it puts the right text up,
// keeps it alive, and gives the bar back to the game when nothing is left to show.
std::string g_say, g_confirmText, g_barShown;
uint64_t    g_sayUntil = 0;
bool        g_sayPersist = false;
void Say(const wchar_t* w, int ms) {
    std::string t; for (const wchar_t* c = w; *c; ++c) t += static_cast<char>(*c < 128 ? *c : '?');
    g_say = t; g_sayPersist = ms <= 0; g_sayUntil = ms > 0 ? GetTickCount64() + ms : 0;
}
void SayClear() { g_say.clear(); g_confirmText.clear(); }
void ShowConfirm() {
    char sm[200]; const wchar_t* k = KindName(g_recWs); char kn[32] = {};
    for (int i = 0; i < 31 && k[i]; ++i) kn[i] = static_cast<char>(k[i] < 128 ? k[i] : '?');
    snprintf(sm, sizeof sm, "%s %d: %.1f s recorded   <#a> Keep   <#x> Record again   <#b> Cancel",
             kn, g_rec.slot() % kSlotsPerKind + 1, g_rec.recordedFrames() / 60.0);
    g_confirmText = sm;
}
// The countdown uses the game's own Repeat Action record timer (HUD_Top_mc.RecordTimer_mc).
// From the record coroutine 0x5377B0: hud = *(base+0x34D6648); 0x4C0F00(hud, on) shows / hides it, 0x4C0E70(hud, seconds)
// sets "$PracticeTimer" in whole seconds. We want tenths, so we write "$PracticeTimer" ourselves with the same call that
// 0x4C0E70 makes: 0x458250(swf = *hud, "$PracticeTimer", text, 0, 0, 0x400, 1, 0). sec = tenths of a second.
using SetText_t = void (__fastcall*)(void*, const char*, const char*, uint8_t, uint8_t, int, uint8_t, uint8_t);
void* g_timerHud = nullptr; int g_timerSec = -1;
void GameTimerSEH(bool on, int sec) {
    __try {
        void* hud = *reinterpret_cast<void**>(t7plus::g_base + 0x34D6648);
        if (hud != g_timerHud) { g_timerHud = nullptr; g_timerSec = -1; }        // new HUD (new fight): nothing shown on it
        if (!hud) return;
        using Show_t = void (__fastcall*)(void*, uint8_t);
        using Set_t  = void (__fastcall*)(void*, int);
        if (on) {
            if (!g_timerHud) { reinterpret_cast<Show_t>(t7plus::g_base + 0x4C0F00)(hud, 1); g_timerHud = hud; }
            if (sec != g_timerSec) {
                char t[16]; snprintf(t, sizeof t, "%d.%d", sec / 10, sec % 10);
                void* swf = *reinterpret_cast<void**>(hud);
                if (swf) reinterpret_cast<SetText_t>(t7plus::g_base + 0x458250)(swf, "$PracticeTimer", t, 0, 0, 0x400, 1, 0);
                g_timerSec = sec;
            }
        } else if (g_timerHud) {
            reinterpret_cast<Show_t>(t7plus::g_base + 0x4C0F00)(hud, 0); g_timerHud = nullptr; g_timerSec = -1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { g_timerHud = nullptr; g_timerSec = -1; }
}

void SyncBar() {
    RecState st = g_rec.state();
    // only for the countdown, gone at 0
    if (st == RecState::Countdown) GameTimerSEH(true, g_rec.countdownFramesLeft() * 10 / 60);
    else                           GameTimerSEH(false, 0);
    bool running = st == RecState::Countdown || st == RecState::WaitTrigger || st == RecState::Recording;
    std::string want;
    if (st == RecState::Confirm && !g_confirmText.empty()) want = g_confirmText;
    else if (!g_say.empty() && (g_sayPersist ? running : GetTickCount64() < g_sayUntil)) want = g_say;
    if (!g_barShown.empty() && wall_reset::GuidePromptText() != g_barShown) g_barShown.clear();   // dropped / taken over
    if (want != g_barShown) {
        if (!want.empty()) wall_reset::SetGuidePrompt(want.c_str(), true, st == RecState::Recording ? 2 : st == RecState::Countdown ? 1 : 0);
        else if (!g_barShown.empty()) wall_reset::SetGuidePrompt(nullptr, true);
        g_barShown = want;
    }
    if (!g_barShown.empty()) wall_reset::KeepGuidePrompt();
}

// Keys for testing (F5-F11) come from a separate developer dll that isn't part of T7Plus. It calls the T7Plus_DevKey export
// below. Without it nothing here reads the keyboard.
std::atomic<uint32_t> g_devHits{0};
void PollKeys() {
    SyncBar();
    bool hit[7] = {};
    uint32_t dh = g_devHits.exchange(0);
    for (int i = 0; i < 7; ++i) hit[i] = (dh >> i) & 1;
    bool pausePressed = g_pausePressed.exchange(false);

    RecState st = g_rec.state();
    g_finish = pausePressed && (st == RecState::Recording || st == RecState::WaitTrigger);
    if (pausePressed && st == RecState::Countdown) {                  // pause during 3-2-1 = cancel
        g_rec = Recorder{}; st = RecState::Idle;
        t7plus::Log("[Punish] countdown cancelled (pause)");
        Say(L"Recording cancelled", 1500);
    }

    bool menuPunish = punish_menu::PunishSelected();
    if (menuPunish != g_punishOn && !hit[0]) {
        g_punishOn = menuPunish; g_armed = false;
        t7plus::Log("[Punish] punish %s (CPU Opponent Action 2)", g_punishOn ? "ON" : "OFF");
    }
    // A menu recording waits for the dummy to be up. Never wait forever: any pose it can act from for 0.5 s counts, and
    // after 3 s the recording starts whatever it is doing.
    static int waitFrames = 0, freeFrames = 0;
    if (g_pendingSlot < 0) waitFrames = freeFrames = 0;
    bool dummyUp = false;
    if (uint8_t* dp = g_dummySide >= 0 ? PlayerAt(g_dummySide) : nullptr) {
        uint32_t mv = U32(dp, OFF_MOVE_ID);
        dummyUp = U32(dp, OFF_CAN_ACT) == 1 && (mv == MOVE_IDLE || mv == MOVE_CROUCH_A || mv == MOVE_CROUCH_B || mv == MOVE_CROUCH_HELD || mv == MOVE_CROUCH_GEN);
        if (g_pendingSlot >= 0 && st == RecState::Idle && !g_play.active() && !dummyUp) {
            freeFrames = U32(dp, OFF_CAN_ACT) == 1 ? freeFrames + 1 : 0;
            if (++waitFrames == 30 || waitFrames == 120)
                t7plus::Log("[Punish] waiting for the dummy: move %u, can act %u, stance %u, actions %d/%d", mv, U32(dp, OFF_CAN_ACT), U32(dp, OFF_STANCE), *PracticeAct(1), *PracticeAct(2));
            if (freeFrames >= 30 || waitFrames >= 180) {
                t7plus::Log("[Punish] dummy not in a known idle pose (move %u) after %d frames: starting anyway", mv, waitFrames);
                dummyUp = true;
            }
        }
    }
    if (g_pendingSlot >= 0 && st == RecState::Idle && !g_play.active() && !dummyUp) {
        Say(L"Waiting for the opponent to get up...", 300);
    }
    if (g_pendingSlot >= 0 && st == RecState::Idle && !g_play.active() && dummyUp) {
        int s = g_pendingSlot; g_pendingSlot = -1;
        bool ws = s >= kSlotsPerKind;
        g_rec.start(s, false, g_countdownSec * 60); g_wsForced = false; g_recWs = ws;
        t7plus::Log("[Punish] record %s %d (menu): countdown %d", ws ? "WS" : "Normal", s % kSlotsPerKind + 1, g_countdownSec);
        st = g_rec.state();
    }
    // Confirm prompt on the pad: Cross Keep / Square Record again / Circle Cancel (XInput bits). Buttons held when
    // the take ended must be released first.
    uint32_t pb = savestate::QueryPadButtons();
    bool padKeep = false, padAgain = false, padCancel = false;
    if (st == RecState::Confirm && (pb & 0x0020)) g_padConfirmPrev = 0xFFFFFFFF;   // Share held (= reset combo): ignore, wait for release
    else if (st == RecState::Confirm) {
        if (g_padConfirmPrev == 0xFFFFFFFF) { if (!(pb & 0xF000)) g_padConfirmPrev = 0; }
        else {
            uint32_t edge = pb & ~g_padConfirmPrev; g_padConfirmPrev = pb;
            padKeep = edge & 0x1000; padCancel = edge & 0x2000; padAgain = edge & 0x4000;
        }
    } else g_padConfirmPrev = 0xFFFFFFFF;
    hit[3] = hit[3] || (st == RecState::Confirm && padKeep);
    hit[4] = hit[4] || padAgain;
    hit[5] = hit[5] || padCancel;
    if (hit[0]) {
        g_punishOn = !g_punishOn; g_armed = false;
        t7plus::Log("[Punish] punish %s", g_punishOn ? "ON" : "OFF");
        Say(g_punishOn ? L"Punish ON" : L"Punish OFF", 1500);
    }
    if ((hit[1] || hit[2]) && st == RecState::Idle && !g_play.active()) {
        bool ws = hit[2];
        int s = NextSlot(ws ? Kind::WhileStanding : Kind::Normal);
        g_rec.start(s, false, g_countdownSec * 60); g_wsForced = false; g_recWs = ws;
        t7plus::Log("[Punish] record %s %d: countdown %d", ws ? "WS" : "Normal", s % kSlotsPerKind + 1, g_countdownSec);
    }
    if (st == RecState::Confirm) {
        int s = g_rec.slot();
        if (hit[3]) {
            g_rec.confirm(ConfirmChoice::Keep, g_bank);
            g_bank.slots[s].firstMove = g_recFirstMove;
            t7plus::Log("[Punish] slot %d starts with move %u", s % kSlotsPerKind + 1, g_recFirstMove);
            t7plus::Log("[Punish] slot %d kept (%zu frames, freq %d)", s % kSlotsPerKind + 1,
                        g_bank.slots[s].frames.size(), g_bank.slots[s].frequency);
            wchar_t sm[96]; swprintf(sm, 96, L"%s %d saved", KindName(g_recWs), s % kSlotsPerKind + 1);
            Say(sm, 1500);
        } else if (hit[4]) {
            g_rec.confirm(ConfirmChoice::Again, g_bank); g_wsForced = false; g_holdHuman = true;
            t7plus::Log("[Punish] record again: countdown %d", g_countdownSec);
        } else if (hit[5]) {
            g_rec.confirm(ConfirmChoice::Cancel, g_bank);
            t7plus::Log("[Punish] take cancelled (slot unchanged)");
            Say(L"Cancelled (previous recording kept)", 1500);
        }
    }
    if (hit[6] && g_rec.state() == RecState::Idle) {
        g_bank = Bank{}; t7plus::Log("[Punish] all slots cleared");
        Say(L"All punish recordings cleared", 1500);
    }
}

// ---- "No punish recorded." / "No punish selected.": a short message that never touches your inputs ----
// The game's own dialog without a button: a 0x28-byte wrapper (+0x20 = the dialog: +0x88 movie, +0xC0 seconds until it closes
// by itself, +0xE0 movie kind, +0xE9 finished, +0xEA closing). It updates and fades by itself and reads no pad without a button.
// All dialogs of a kind share one movie: a new one takes it from the old one (which then reports finished with no movie), so
// we never open ours while the game has one up.
constexpr uintptr_t RVA_DLG_NEW = 0x9C9D70, RVA_DLG_CTOR = 0x2A1610, RVA_DLG_DELETE = 0x26C590, RVA_DLG_TEXT = 0x2A1AD0;
constexpr uintptr_t RVA_DLG_ORDER = 0x2A1AA0, RVA_DLG_OPEN = 0x2A18E0;
constexpr uintptr_t RVA_DLG_MOVIES = 0x34D65E0, RVA_DLG_LIST = 0x34D65F0;    // movie per kind; {begin, end} of the live dialogs
constexpr double kMsgSeconds = 0.6;           // fully visible; the game fades it out in 0.17 s after that
uint8_t* g_dlg = nullptr;
std::string g_dlgText;
int      g_dlgAge = 0;
bool     g_dlgOn = false;
uint64_t g_dlgBeat = 0;

// Size and place: much smaller than normal, in the gap between the fighters. The movie (SW_UI_Dialog_Steam) is a 1920x1080 stage;
// WindowArea_mc (window 940 wide) sits at (960, 510 + the order value, which is a y offset). The window is narrowed more than
// it is lowered, so the text gets the difference back and is not squashed. Only parts the movie's own timeline never touches
// are scaled, and the shared movie is put back to 100 % for the game's dialogs.
constexpr uintptr_t RVA_CLIP_SCALE = 0x459A30;   // (movie, path, x %, y %)
constexpr uintptr_t RVA_CLIP_GO    = 0x453C70;   // (movie, path, label): "Start" = 10-frame fade-in, "On" = fully there
constexpr double kDlgW = 55.0, kDlgH = 75.0;     // % of the normal size
constexpr int    kDlgY = -115;                   // centre at 395 of 1080 (the game's own boxes: 200 = 710)
void SizeDialog(bool small) {
    void* m = *reinterpret_cast<void**>(t7plus::g_base + RVA_DLG_MOVIES);
    if (!m) return;
    auto scale = reinterpret_cast<void(__fastcall*)(void*, const char*, double, double)>(t7plus::g_base + RVA_CLIP_SCALE);
    scale(m, "_root.WindowArea_mc", small ? kDlgW : 100.0, small ? kDlgH : 100.0);
    scale(m, "_root.WindowArea_mc.Window_mc.WindowContents_mc.DT_Message_mc", small ? 100.0 * kDlgH / kDlgW : 100.0, 100.0);
}

bool DialogInUse() {
    uint8_t** b = *reinterpret_cast<uint8_t***>(t7plus::g_base + RVA_DLG_LIST);
    uint8_t** e = *reinterpret_cast<uint8_t***>(t7plus::g_base + RVA_DLG_LIST + 8);
    for (; b && b < e; ++b) if (*b && *reinterpret_cast<int*>(*b + 0xE0) == 0) return true;
    return false;
}

void CloseDialog(const char* why) {
    if (!g_dlg) return;
    uint8_t* w = g_dlg; g_dlg = nullptr;
    reinterpret_cast<void(__fastcall*)(uint8_t*)>(t7plus::g_base + RVA_DLG_DELETE)(w);   // hides the movie
    SizeDialog(false);
    t7plus::Log("[Punish] message gone (%s)", why);
}

void OpenDialog(const char* text) {
    if (g_dlg) {
        uint8_t* d = *reinterpret_cast<uint8_t**>(g_dlg + 0x20);
        if (g_dlgText == text && !d[0xE9] && !d[0xEA]) { *reinterpret_cast<double*>(d + 0xC0) = kMsgSeconds; return; }   // still up: longer
        CloseDialog("next one");
    }
    if (!*reinterpret_cast<void**>(t7plus::g_base + RVA_DLG_MOVIES) || DialogInUse()) {
        t7plus::Log("[Punish] \"%s\": the game's dialog is in use, shown on the bar", text);
        std::wstring w(text, text + strlen(text)); Say(w.c_str(), 1500);
        return;
    }
    void* mem = reinterpret_cast<void*(__fastcall*)(size_t)>(t7plus::g_base + RVA_DLG_NEW)(0x28);
    if (!mem) return;
    uint8_t* w = reinterpret_cast<uint8_t*(__fastcall*)(void*, int)>(t7plus::g_base + RVA_DLG_CTOR)(mem, 0);
    reinterpret_cast<void(__fastcall*)(uint8_t*, const char*)>(t7plus::g_base + RVA_DLG_TEXT)(w, text);
    reinterpret_cast<void(__fastcall*)(uint8_t*, int)>(t7plus::g_base + RVA_DLG_ORDER)(w, kDlgY);
    reinterpret_cast<void(__fastcall*)(uint8_t*, uint8_t, int, uint8_t)>(t7plus::g_base + RVA_DLG_OPEN)(w, 1, 2, 0);   // 1 = no pad, 0 = no sound
    *reinterpret_cast<double*>(*reinterpret_cast<uint8_t**>(w + 0x20) + 0xC0) = kMsgSeconds;
    *reinterpret_cast<double*>(*reinterpret_cast<uint8_t**>(w + 0x20) + 0xC8) = 0.0;     // no 0.17 s wait before the time counts
    SizeDialog(true);
    g_dlg = w; g_dlgText = text; g_dlgAge = 0; g_dlgOn = false; g_dlgBeat = GetTickCount64();
    t7plus::Log("[Punish] message: %s", text);
}

void DialogFrame() {                                         // every fight frame
    if (!g_dlg) return;
    ++g_dlgAge; g_dlgBeat = GetTickCount64();
    const uint8_t* d = *reinterpret_cast<uint8_t**>(g_dlg + 0x20);
    if (d[0xE9]) { CloseDialog("time"); return; }
    if (d[0xE8] && !g_dlgOn) {                               // the game has just started its slow fade-in: skip to the end of it
        g_dlgOn = true;
        if (void* m = *reinterpret_cast<void* const*>(d + 0x88))
            reinterpret_cast<void(__fastcall*)(void*, const char*, const char*)>(t7plus::g_base + RVA_CLIP_GO)(m, "_root.WindowArea_mc", "On");
    }
    if (g_dlgAge <= 12) SizeDialog(true);                    // the window is set up a few frames after opening
}

// The punish had to happen but nothing can play. Only when that is true for every slot: having just no while-standing punish
// is normal use, no dialog for it.
void TellNoPunish() {
    bool recorded = false;
    for (const Slot& s : g_bank.slots) if (!s.empty()) { recorded = true; if (s.frequency > 0) return; }
    OpenDialog(recorded ? "No punish selected." : "No punish recorded.");
}

constexpr Frame kDirMask = IN_U | IN_D | IN_F | IN_B;

void StopBuffer() { g_buffering = false; g_bufTake = nullptr; g_bufIndex = -1; g_bufSlot = -1; }

// Picks the slot for this reaction and finds its first button press (the part worth buffering).
bool PrepareBuffer(Kind k) {
    int s = g_bank.pick(k, g_rng);
    if (s < 0) return false;
    const std::vector<Frame>& f = g_bank.slots[s].frames;
    int b = -1;
    for (int i = 0; i < static_cast<int>(f.size()); ++i) if (f[i] & ~kDirMask) { b = i; break; }
    g_bufSlot = s; g_bufTake = &f; g_bufIndex = b; g_bufKind = k;
    return true;
}

// During the dummy's stun: the take's first button frame is pressed / released on alternate frames, so a fresh
// press is always in the game's input buffer when the stun ends -> the punish comes out on the first free frame.
void BufferFrame(Kind k) {
    if (g_buffering && g_bufKind != k) StopBuffer();                    // turned out to be a crouching reaction
    if (!g_buffering) {
        if (!PrepareBuffer(k) || g_bufIndex < 0 || !BeginHandover()) return;
        g_buffering = true; g_bufPressedLast = false;
    }
    Frame f = (*g_bufTake)[g_bufIndex];
    bool press = !g_bufPressedLast;
    g_bufRaw = ToRaw(press ? f : (f & kDirMask), OnRight(g_dummySide));
    g_bufPressedLast = press;
}

void FirePunish(Kind k, int busy, bool cameOut = false) {
    int s = -1, start = 0;
    if (g_buffering && (g_bufKind == k || cameOut) && g_bufSlot >= 0) {
        s = g_bufSlot;
        start = g_bufIndex;
        if (cameOut) {                                                  // first attack already out: skip its whole press
            const std::vector<Frame>& f = g_bank.slots[s].frames;
            Frame btn = f[g_bufIndex] & (IN_1 | IN_2 | IN_3 | IN_4);
            while (start < static_cast<int>(f.size()) && (f[start] & btn)) ++start;
        }
    } else {
        StopBuffer();
        s = g_bank.pick(k, g_rng);
        if (s < 0) { t7plus::Log("[Punish] no punish: no %s recording with weight > 0", k == Kind::Normal ? "standing" : "WS"); EndHandover(); TellNoPunish(); return; }
    }
    bool buffered = g_buffering && g_bufPressedLast;
    StopBuffer();
    if (!BeginHandover()) return;
    g_play.begin(g_bank.slots[s]); g_punishPlayed = true;
    for (int i = 0; i < start; ++i) g_play.next();
    t7plus::Log("[Punish] fire %s %d (%zu frames, from frame %d, stun %d, first press %s)", k == Kind::Normal ? "Normal" : "WS",
                s % kSlotsPerKind + 1, g_bank.slots[s].frames.size(), start, busy, buffered ? "buffered" : "on the free frame");
    g_fireMove = U32(PlayerAt(g_dummySide), OFF_MOVE_ID); g_fireAge = 0;
}

// Practice position reset (Share + Cross, or the dummy teleporting) stops a punish at once.
void CheckReset(uint8_t* d) {
    uint32_t pb = savestate::QueryPadButtons();
    uint32_t combo = (pb & 0x0020) && (pb & 0x1000);
    bool edge = combo && !g_resetPrev; g_resetPrev = combo;
    float x = *reinterpret_cast<float*>(d + OFF_POS_X), z = *reinterpret_cast<float*>(d + OFF_POS_Z);
    const float jump = g_havePos ? fabsf(x - g_prevX) + fabsf(z - g_prevZ) : 0.f;
    bool teleport = jump > kTeleport;
    // An electric makes the dummy's position jump this far on the 2nd frame of its reaction (without this check
    // every electric would count as a position reset). A real reset puts the dummy back in its idle: a jump inside a hit / block reaction only
    // counts as one if the dummy is idle or free again within the next 3 frames.
    static int watch = 0;
    const uint32_t mv = U32(d, OFF_MOVE_ID); const bool canAct = U32(d, OFF_CAN_ACT) == 1;
    if (teleport && g_armed && !g_play.active() && !g_buffering && !canAct && mv < 0x8000) {
        t7plus::Log("[Punish] position jump %.0f in a reaction (move %u, your move %u): not a reset", jump, mv, U32(PlayerAt(1 - g_dummySide), OFF_MOVE_ID));
        teleport = false; watch = 3;
    } else if (watch > 0) {
        --watch;
        if (g_armed && (canAct || mv == MOVE_IDLE)) { teleport = true; watch = 0; }
    }
    g_prevX = x; g_prevZ = z; g_havePos = true;
    if ((edge || teleport) && g_rec.state() == RecState::Idle && (g_play.active() || g_buffering || g_armed)) {
        g_play.stop(); StopBuffer(); EndHandover(); g_armed = false; g_quietFrames = 10; g_hitCount = 0;   // reset = fresh count
        t7plus::Log("[Punish] position reset (%s, jump %.0f, move %u): punish stopped", edge ? "Share+Cross" : "teleport", jump, mv);
    }
}

// Once per frame, at the start of the dummy's FighterInput (before it reads any input), so a punish fires on the
// very frame the dummy becomes free. Decides what both sides' pad path returns this frame.
void NoteUserAction1() {
    int32_t v = *PracticeAct(1);
    if (v != g_userAct1) t7plus::Log("[Punish] Action 1 set by you in the menu: %d", v);
    g_userAct1 = v;
}
void EnforceUserAction1(const char* where) {
    WatchSettings(where);
    if (g_userAct1 < 0) { g_userAct1 = *PracticeAct(1); return; }
    if (*PracticeAct(2) != 0x20) return;                       // only while Punish is selected
    if (*PracticeAct(1) != g_userAct1) {
        t7plus::Log("[Punish] Action 1 %d -> %d by the game (%s): put back to your %d", g_userAct1, *PracticeAct(1), where, g_userAct1);
        *PracticeAct(1) = g_userAct1;
        WatchSettings(where);
    }
}

void SwitchBankIfCharaChanged(uint8_t* d) {
    uint32_t c = U32(d, OFF_CHARA_ID);
    if (c == g_bankChara) return;
    if (g_bankChara != 0xFFFFFFFF) g_banksByChara[g_bankChara] = g_bank;
    auto it = g_banksByChara.find(c);
    g_bank = it != g_banksByChara.end() ? it->second : Bank{};
    if (g_play.active()) g_play = Player{};
    if (g_rec.state() != RecState::Idle) g_rec = Recorder{};
    EndHandover(); g_armed = false; g_hitCount = 0; g_pendingSlot = -1;
    t7plus::Log("[Punish] dummy character %u -> %u: %s recordings", g_bankChara, c, it != g_banksByChara.end() ? "its own" : "no");
    g_bankChara = c;
}

void Tick(uint8_t* d) {
    punish_overlay::Heartbeat();
    SwitchBankIfCharaChanged(d);
    if (g_handover) GuardActions();
    if (g_holdFrames > 0) --g_holdFrames;
    EnforceUserAction1("fight");
    RecordActionGuard(g_rec.state());
    punish_menu::SyncCpuAction2();
    PollKeys();
    CheckReset(d);
    DialogFrame();
    const int ds = g_dummySide, hs = 1 - ds;
    g_pad[0] = g_pad[1] = PM_PASS;

    uint32_t canAct = U32(d, OFF_CAN_ACT), move = U32(d, OFF_MOVE_ID), stance = U32(d, OFF_STANCE);
    bool crouchIdle = move == MOVE_CROUCH_A || move == MOVE_CROUCH_B || move == MOVE_CROUCH_GEN;
    bool freeEdge = (g_prevCanAct == 0 && canAct == 1) || (g_inReaction && crouchIdle);
    if (stance == 2 && !crouchIdle && g_prevMove != move && (g_prevMove == MOVE_CROUCH_A || g_prevMove == MOVE_CROUCH_B))
        g_inReaction = true;
    if (freeEdge || stance != 2) g_inReaction = false;

    if (move == MOVE_IDLE) g_moveBase = *reinterpret_cast<uint8_t**>(d + OFF_CUR_MOVE);

    RecState st = g_rec.state();
    if (st == RecState::Countdown || st == RecState::WaitTrigger || st == RecState::Recording) {
        g_armed = false;
        // ---- recording: you control the dummy, your character is held still ----
        if (!BeginHandover()) {
            t7plus::Log("[Punish] recording aborted (can't switch the CPU off)"); g_rec = Recorder{};
            Say(L"Recording not possible (see t7plus.log)", 2500);
        } else {
            if (st == RecState::Countdown) {
                g_pad[ds] = PM_FIXED; g_padRaw[ds] = g_recWs ? ToRaw(IN_D, OnRight(ds)) : 0;   // WS: start crouched; inputs only pre-rolled
                int cf = g_rec.countdownFramesLeft();
                punish_overlay::SetCountdownFraction(static_cast<float>(cf) / g_rec.countdownLength());
                wchar_t sm[96]; swprintf(sm, 96, L"Get ready: record %s punish %d", KindName(g_recWs),
                                         g_rec.slot() % kSlotsPerKind + 1);                 // the game's timer counts
                Say(sm, 0);
            }
            if (st == RecState::WaitTrigger) {
                if (!g_wsForced) {                                                            // countdown over: blocked-low reaction
                    int idx = FindMove(g_moveBase, kWsGuardMove);
                    if (idx >= 0) { QueueMove(d, g_moveBase, idx); g_wsForced = true;
                                    t7plus::Log("[Punish] WS setup: %s (move %d), recording starts on its first free frame", kWsGuardMove, idx); }
                    else { t7plus::Log("[Punish] WS setup: %s not found, recording WS aborted", kWsGuardMove); g_rec = Recorder{}; }
                    Say(L"Blocked low...", 0);
                }
                g_pad[ds] = PM_FIXED; g_padRaw[ds] = ToRaw(IN_D, OnRight(ds));               // stay crouched until free
                if (g_wsForced && g_prevCanAct == 0 && canAct == 1) {
                    g_rec.trigger();
                    t7plus::Log("[Punish] recording WS from the first free frame (stance %u)", stance);
                }
            }
            if (st == RecState::Countdown) { g_recFirstMove = 0; g_recButtonSeen = false; }
            if (st == RecState::Recording && g_recButtonSeen && g_recFirstMove == 0 && move != g_prevMove && move < 0x8000 && !crouchIdle && canAct == 0)
                g_recFirstMove = move;                                  // the punish's first move (for the buffer)
            if (g_rec.state() == RecState::Recording) g_pad[ds] = PM_HUMAN;
            if (g_rec.state() != RecState::Idle) g_pad[hs] = PM_NEUTRAL;
        }
    } else if (st == RecState::Confirm) {
        g_armed = false; g_quietFrames = 30;               // a take never counts as "the dummy was hit"
        g_holdHuman = true; g_holdFrames = 20;
        if (g_handover) EndHandover();
        g_pad[hs] = PM_NEUTRAL;                              // the pad answers the prompt, don't move your character
    } else if (g_play.active()) {
        g_pad[ds] = PM_FIXED; g_padRaw[ds] = ToRaw(g_play.next(), OnRight(ds));
    } else {
        if (g_handover && g_punishPlayed) {                 // punish playback finished -> CPU (NOT the in-stun neutral hold)
            EndHandover(); g_punishPlayed = false; g_quietFrames = 20; g_waitNeutral = true; g_hitCount = 0;
        } else if (g_handover && !g_armed) {                // a neutral hold whose stun ended without a punish
            t7plus::Log("[Punish] hold released without a punish (armed ended)"); EndHandover();
        }
        if (g_waitNeutral && canAct == 1 && (move >= 0x8000 || crouchIdle)) g_waitNeutral = false;
        if (g_waitNeutral) { g_armed = false; g_hitCount = 0; }
        if (g_holdHuman) g_pad[hs] = PM_NEUTRAL;            // released in PadOverride once the game's own input is clear
        if (g_quietFrames > 0) {
            --g_quietFrames;
            if (g_armed) t7plus::Log("[Punish] armed cancelled: quiet period after a punish/take");
            g_armed = false;
        }
        else if (g_punishOn && st == RecState::Idle && !g_waitNeutral) {
            float y = *reinterpret_cast<float*>(d + OFF_POS_Y);
            uint32_t frame = U32(d, OFF_FRAME);
            // a new block/hit reaction: can-act drops into a new move, or (already in stun) the reaction restarts
            bool generic = move >= 0x8000;                      // shared idle/crouch states, not reactions
            uint8_t* hp = PlayerAt(hs);
            uintptr_t atk = *reinterpret_cast<uintptr_t*>(hp + OFF_CUR_MOVE);
            uint32_t atkId = U32(hp, OFF_MOVE_ID), atkFrame = U32(hp, OFF_FRAME);
            bool humanAttacking = atkId < 0x8000 && U32(hp, OFF_CAN_ACT) == 0;      // the human is in a move, not idle/walking
            bool freshAttack = humanAttacking && (atk != g_lastAttack || atkFrame < g_lastAttackFrame);
            bool reaction = canAct == 0 && !generic && !crouchIdle &&
                            ((g_prevCanAct == 1 && move != g_prevMove) || (g_prevCanAct == 0 && (move != g_prevMove || frame < g_prevFrame)));
            // One interaction = one stretch of block/hit stun. Jailed follow-ups (dummy never free in between) are the
            // same interaction; a hit after the dummy could act again (b1 -> 2) is a new one.
            bool stunStart = (g_prevCanAct == 1 && canAct == 0 && move != g_prevMove) || (g_inReaction && !g_armed);
            bool hitEvent = reaction && stunStart && humanAttacking;
            (void)freshAttack;
            if (humanAttacking) g_lastAttackFrame = atkFrame;
            if (hitEvent) {
                g_sinceHit = 0; g_lastAttack = atk; g_lastAttackFrame = atkFrame;    // counted once confirmed (stun >= 2)
            } else if (canAct == 1 && !g_armed && ++g_sinceHit > kHitResetFrames) g_hitCount = 0;   // 1 s free with nothing: reset
            g_prevFrame = frame;
            // ---- one interaction = one stretch of stun, measured with the game's own fields:
            //   +0x39C  frame of the current reaction at which the dummy can act (canAct flips when +0x1D4 reaches it;
            //           in this hook the last stun frame is the one with frame >= +0x39C and canAct still 0)
            //   +0x654  0x100 while the dummy is in a crouching block/hit reaction (cleared when it rises, 1470)
            //   knockdown/launch = the stun passes through generic states (>= 0x8000) or lying moves 144/145
            if (hitEvent && !g_armed) { g_armed = true; g_busy = 0; g_knockdown = false; g_crouchSit = false; g_unconfirmed = true; }
            if (g_armed) {
                if (canAct == 0) ++g_busy;
                // A whiff near the dummy makes the Guard All CPU flinch into its guard pose (1441/1442) for ONE frame
                // (measured: every false fire had stun 1; real blocks/hits >= 19). Only a stun that is still going on
                // its 2nd frame is a block/hit: count it then.
                if (g_unconfirmed && canAct == 0 && g_busy >= kConfirmStun) {
                    g_unconfirmed = false; ++g_hitCount;
                    t7plus::Log("[Punish] hit/block %d/%d (move %u, stance %u)", g_hitCount, g_hitsNeeded, move, stance);
                }
                if (g_unconfirmed && freeEdge) {
                    t7plus::Log("[Punish] ignored: guard flinch of %d frame(s) (move %u) - not a block/hit", g_busy, move);
                    g_armed = false; g_unconfirmed = false;
                }
                bool punishThis = !g_unconfirmed && g_hitCount >= g_hitsNeeded;
                if (U32(d, OFF_CROUCH_REACT) & 0x100) g_crouchSit = true;
                uint32_t actAt = U32(d, OFF_ACT_FRAME);
                if (!g_knockdown && canAct == 0 && (move >= 0x8000 || move == MOVE_DOWN_A || move == MOVE_DOWN_B)) {
                    g_knockdown = true;
                    t7plus::Log("[Punish] knockdown/launch (move %u): left to the CPU (normal get-up)", move);
                    EndHandover();
                }
                if (g_knockdown) {
                    if (freeEdge) { g_armed = false; g_hitCount = 0; }
                } else if (punishThis && canAct == 0 && g_busy >= 2 && actAt > 0 && frame >= actAt) {
                    Kind k = g_crouchSit ? Kind::WhileStanding : Kind::Normal;
                    t7plus::Log("[Punish] last stun frame (move %u frame %u, actionable at %u, crouch reaction %d, stun %d): punish pressed",
                                move, frame, actAt, g_crouchSit ? 1 : 0, g_busy);
                    g_armed = false; g_hitCount = 0;
                    FirePunish(k, g_busy);
                } else if (punishThis && canAct == 0 && g_busy >= 2 && !humanAttacking) {
                    // your attack is over: hold the dummy neutral for the rest of the stun so the CPU can't crouch / act on
                    // its own before the punish (seen: Guard All crouching mid-stun, 1786). During your string the CPU
                    // keeps guarding itself (jailed lows etc.).
                    if (BeginHandover()) { g_pad[ds] = PM_FIXED; g_padRaw[ds] = 0; }
                } else if (freeEdge && g_armed) {
                    if (!punishThis) {
                        t7plus::Log("[Punish] waiting: %d of %d interactions", g_hitCount, g_hitsNeeded);
                        EndHandover(); g_armed = false;
                    } else {
                        Kind k = g_crouchSit ? Kind::WhileStanding : Kind::Normal;
                        t7plus::Log("[Punish] FALLBACK: free frame reached without the timed press (move %u frame %u actionable at %u)",
                                    move, frame, actAt);
                        g_armed = false; g_hitCount = 0;
                        FirePunish(k, g_busy);
                    }
                }
            }
            if (g_play.active()) { g_pad[ds] = PM_FIXED; g_padRaw[ds] = ToRaw(g_play.next(), OnRight(ds)); }
        }
    }
    if (g_fireAge >= 0) {
        if (move != g_fireMove) { t7plus::Log("[Punish] punish move %u started %d frame(s) after the fire", move, g_fireAge); g_fireAge = -1; }
        else if (++g_fireAge > 20) { t7plus::Log("[Punish] no new move within 20 frames of the fire"); g_fireAge = -1; }
    }
    g_prevCanAct = canAct; g_prevMove = move; g_prevStance = stance;
}

// Called from the pad hook with what the dummy is obeying this frame: drives the recorder.
void RecorderFrame(uint32_t raw) {
    RecState before = g_rec.state();
    if (before == RecState::Recording && (raw & 0xF000)) g_recButtonSeen = true;   // 1/2/3/4 down on the dummy's pad
    if (before != RecState::Countdown && before != RecState::WaitTrigger && before != RecState::Recording) return;
    g_rec.tick(before == RecState::WaitTrigger ? 0 : ToFrame(raw, OnRight(g_dummySide)), g_finish);   // countdown: pre-roll
    g_finish = false;
    RecState now = g_rec.state();
    if (now == RecState::Recording) {
        if (before != RecState::Recording) t7plus::Log("[Punish] recording (stops 1 s after the last input, pause, or 30 s)");
        Say(L"Recording stops 1s after your last input", 0);   // in the countdown prompt's spot
    }
    if (now == RecState::Confirm) {
        EndHandover();
        t7plus::Log("[Punish] take %d frames: Cross Keep / Square Again / Circle Cancel (dummy pad calls %u)",
                    g_rec.recordedFrames(), g_padCalls);
        ShowConfirm();
    }
}

int SideOf(uint8_t* p) {
    if (!p) return -1;
    if (p == PlayerAt(0)) return 0;
    if (p == PlayerAt(1)) return 1;
    return -1;
}

void FighterInputPre(uint8_t* p) {
    uint8_t* p0 = PlayerAt(0); uint8_t* p1 = PlayerAt(1);
    if (!p0 || !p1) return;
    int side = p == p0 ? 0 : (p == p1 ? 1 : -1);
    if (side < 0) return;
    if (side == 0 && ++g_modeAge >= 30) { g_modeAge = 0; g_mode = savestate::QueryGameMode(); }
    if (g_mode != 0) {
        if (g_handover || g_play.active() || g_rec.state() != RecState::Idle) ResetAll("left Practice");
        else if (g_dummySide >= 0) ResetAll(nullptr);          // re-detect the dummy next Practice
        return;
    }
    if (side == 0) wall_reset::Frame();                        // once per frame, game thread, Practice only
    // which side is the CPU dummy: re-checked every frame (you can swap to P1/P2 without leaving Practice), but never
    // while we drive the dummy ourselves (handover/recording/playback put it on the human's controller)
    if (!g_handover && !g_play.active() && g_rec.state() == RecState::Idle && !wall_reset::MyCharForcedAi()) {
        bool ai0 = U32(p0, OFF_CTRL_MODE) == 1, ai1 = U32(p1, OFF_CTRL_MODE) == 1;
        int ds = ai0 != ai1 ? (ai0 ? 0 : 1) : g_dummySide;
        if (ds != g_dummySide) {
            t7plus::Log("[Punish] dummy = side %d%s", ds, g_dummySide >= 0 ? " (sides changed)" : "");
            g_dummySide = ds; g_armed = false; g_hitCount = 0;
        }
    }
    if (g_dummySide >= 0 && side == g_dummySide) Tick(p);
}

void __fastcall Hook_FighterInput(uint8_t* p) {
    __try { if (g_enabled) FighterInputPre(p); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    __try { if (g_enabled) wall_reset::FighterInputBegin(p); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    g_origFighterInput(p);
    __try { wall_reset::FighterInputEnd(p); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

uint32_t PadOverride(uint8_t* p, uint8_t flag) {
    int side = SideOf(p);
    if (side >= 0 && g_dummySide >= 0 && flag && g_mode == 0 && side != g_dummySide && g_pad[side] == PM_NEUTRAL)
        return g_origGetPad(p, flag) & 0x10;                 // buffered/command reads too: the prompt button never reaches your character
    if (side < 0 || g_dummySide < 0 || flag || g_mode != 0) return g_origGetPad(p, flag);
    PadMode m = g_pad[side];
    uint32_t ret = g_origGetPad(p, flag);                   // PM_HUMAN: the dummy is on the human's slot already
    uint32_t pad = ret;                                      // what the human's pad says (dummy has the human's slot)
    if (side != g_dummySide && g_holdHuman && g_rec.state() == RecState::Idle) {
        if ((pad & 0xFF00) || g_holdFrames > 0) { g_lastRet[side] = pad & 0x10; return pad & 0x10; }   // button still down / just answered
        g_holdHuman = false;
    }
    if (m == PM_FIXED)   ret = g_padRaw[side] | (ret & 0x10);
    if (m == PM_NEUTRAL) ret &= 0x10;
    g_lastRet[side] = ret;
    if (side == g_dummySide) { ++g_padCalls; RecorderFrame(g_handover ? pad : ret); }
    return ret;
}

uint32_t __fastcall Hook_GetPad(uint8_t* p, uint8_t flag) {
    if (!g_enabled) return g_origGetPad(p, flag);
    __try {
        uint32_t r = PadOverride(p, flag);
        int side = SideOf(p);
        if (side >= 0 && g_dummySide >= 0 && g_mode == 0) {
            bool onDummy = wall_reset::UserOnDummy();                 // game Repeat Action recording: your pad drives the dummy
            if (side == (onDummy ? g_dummySide : 1 - g_dummySide)) r = wall_reset::FilterHumanPad(r, flag == 0);
        }
        return r;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return g_origGetPad(p, flag);
}

// Input blocks (+0xDEC / +0xE1C) only feed the input display / history; mirror what the fighter really obeyed.
void __fastcall Hook_UpdateInputBlock(uint8_t* block, uint32_t raw) {
    __try {
        if (g_enabled && g_dummySide >= 0 && g_mode == 0) {
            for (int s = 0; s < 2; ++s) {
                uint8_t* p = PlayerAt(s);
                if (p && (block == p + OFF_INPUT_BLOCK || block == p + OFF_INPUT_BLOCK2) && g_pad[s] != PM_PASS)
                    raw = g_lastRet[s];
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    g_orig(block, raw);
}

bool SlotRecorded(int slot) { return slot >= 0 && slot < kSlots && !g_bank.slots[slot].empty(); }
int  SlotFrames(int slot)   { return SlotRecorded(slot) ? static_cast<int>(g_bank.slots[slot].frames.size()) : 0; }
int  SlotFrequency(int slot) { return slot >= 0 && slot < kSlots ? g_bank.slots[slot].frequency : 0; }
void SetSlotFrequency(int slot, int f) { g_bank.setFrequency(slot, f); }
void RequestRecord(int slot) { if (slot >= 0 && slot < kSlots) g_pendingSlot = slot; }
int  CountdownSeconds() { return g_countdownSec; }
int  HitsBeforePunish() { return g_hitsNeeded; }
void SetHitsBeforePunish(int n) { g_hitsNeeded = n < 1 ? 1 : (n > 9 ? 9 : n); g_hitCount = 0; }
void SetCountdownSeconds(int s) { g_countdownSec = s < 1 ? 1 : (s > 3 ? 3 : s); }

void FilterUiInput(uint32_t* mask, uint32_t* res) {
    RecState st = g_rec.state();
    bool block = st == RecState::Countdown || st == RecState::WaitTrigger || st == RecState::Recording
              || st == RecState::Confirm || g_pendingSlot >= 0;
    if (!block) return;
    constexpr uint32_t kOptions = 0x10;
    bool p = (mask && (*mask & kOptions)) || (res && (*res & kOptions));
    if (mask) *mask &= ~kOptions;
    if (res) *res &= ~kOptions;
    if (p && st != RecState::Confirm) g_pausePressed = true;
}

void CloseMessage() { CloseDialog("Save State? box"); }

// From the coroutine wait hook, which also runs while the fight does not (pause menu, leaving): no message left over there.
void OnWaitFrames() {
    if (g_dlg && GetTickCount64() - g_dlgBeat > 150) CloseDialog("fight paused or over");
}

bool HookAt(uintptr_t rva, const uint8_t* expect, size_t n, LPVOID detour, LPVOID* orig, const char* name) {
    auto* fn = reinterpret_cast<uint8_t*>(t7plus::g_base + rva);
    if (memcmp(fn, expect, n) != 0) { t7plus::Log("[Punish] ABORT: %s bytes mismatch (different exe?)", name); return false; }
    if (MH_CreateHook(fn, detour, orig) != MH_OK) { t7plus::Log("[Punish] hook %s failed", name); return false; }
    return true;
}

bool Initialize() {
    g_enabled = t7plus::g_cfg.practicePunish;
    if (!g_enabled) return true;                                   // nothing hooked when off
    g_modePatchOk = true;
    for (uintptr_t rva : kModeWriteSites)
        if (memcmp(reinterpret_cast<uint8_t*>(t7plus::g_base + rva), kModeWriteBytes, 6) != 0) g_modePatchOk = false;
    if (!g_modePatchOk) t7plus::Log("[Punish] AI-flag write bytes mismatch: recording/playback disabled");
    bool ok = HookAt(RVA_UPDATE_INPUT_BLOCK, kExpectedPrologue, sizeof kExpectedPrologue,
                     reinterpret_cast<LPVOID>(&Hook_UpdateInputBlock), reinterpret_cast<LPVOID*>(&g_orig), "UpdateInputBlock")
           && HookAt(RVA_FIGHTER_INPUT, kFighterInputPrologue, sizeof kFighterInputPrologue,
                     reinterpret_cast<LPVOID>(&Hook_FighterInput), reinterpret_cast<LPVOID*>(&g_origFighterInput), "FighterInput")
           && HookAt(RVA_GET_PAD_INPUT, kGetPadPrologue, sizeof kGetPadPrologue,
                     reinterpret_cast<LPVOID>(&Hook_GetPad), reinterpret_cast<LPVOID*>(&g_origGetPad), "GetPadInput");
    if (!ok) { g_enabled = false; return false; }
    punish_overlay::Start();
    t7plus::Log("[Punish] TEST BUILD on: F5 punish on/off, F6 rec Normal, F7 rec WS, F8 finish/Keep, F9 again, F10 cancel, F11 clear");
    return true;
}

int  DummySide() { return g_dummySide; }
bool Busy() { return g_handover || g_play.active() || g_rec.state() != RecState::Idle; }

void Shutdown() {
    if (g_enabled) { EndHandover(); punish_overlay::Stop(); }
}

} // namespace punish_game

extern "C" __declspec(dllexport) void __cdecl T7Plus_DevKey(int idx) {   // 0..6 = F5..F11, called by the developer dll only
    if (idx >= 0 && idx < 7) punish_game::g_devHits.fetch_or(1u << idx);
}
