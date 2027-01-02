// Practice restarts and toggles, the texts on the bottom button bar, and the Keep / Record again / Cancel prompt of the
// game's own Repeat Action recordings.
//
// Default buttons (they can be changed, see practice_binds.cpp):
//
//  Share + Left / Right : restart at the wall on that screen side, measured from the stage's DEFAULT spawn along its
//                         axis (stage wall query), fighters square to the wall. No wall that side -> nothing happens.
//  Share + Up           : same restart as the last one with the sides swapped (again = swapped back)
//  Share + Down         : repeat the last restart (kind + swap)
//  Share + Cross        : the game's own restart (Restart Position setting); becomes the "last" restart
//  Share + Triangle     : Counter Hit on / off
//  Share + Square       : Action 1 toggle Guard All <-> last other setting (Standing Guard if that was Guard All)
//
// Apply path = the game's own: the battle state machine's practice-restart state (10) runs the full restart and calls
// the placement function, which we hook to use its built-in "exact positions" mode (Restart Position 7 + ctx+0x40..).
#include "wall_reset.h"
#include "t7plus_common.h"
#include "savestate.h"
#include "practice_binds.h"
#include "save_prompt.h"
#include "punish_game.h"
#include "lobby_controls.h"
#include "punish_overlay.h"
#include <windows.h>
#include <MinHook.h>
#include <cmath>
#include <cstring>
#include <utility>
#include <string>
#include <cstdarg>
#include <cstdio>
#include <intrin.h>

namespace wall_reset {
void RestoreBarPosition(const char* why);   // defined below (bar position for the recording prompts)
bool GuardIsOn();               // defined after the anonymous namespace
bool ChIsOn();
void RefreshGuideIfChanged();
namespace {

constexpr uintptr_t RVA_PLACE        = 0x75ECC0;    // void Place(ctx, int reason)
constexpr uintptr_t RVA_PLAYERS      = 0x34E9970;   // fighter* [2]
constexpr uintptr_t RVA_STAGE        = 0x3441928;   // stage object* (getter 0x733190)
constexpr uintptr_t RVA_SETTINGS     = 0x3447820;   // practice settings
constexpr uintptr_t RVA_PLACE_CTX    = 0x3503440;   // ctx the dispatcher passes to Place
constexpr uintptr_t RVA_BATTLE_MGR   = 0x758920;    // returns the battle state machine (state at +0)
constexpr uint32_t  SET_ACTION1      = 0x04;
constexpr uint32_t  SET_SWAP_SIDES   = 0x30;        // practice "swap sides" (0/1)
constexpr uint32_t  SET_RESTART_POS  = 0x1C;        // 1 Default, 3 Wall, 7 = exact positions from ctx
constexpr int       kRestartState    = 10;          // battle state that performs the practice restart (-> Place 13)
constexpr float     kHalfGap         = 1000.f;      // default spawn: each fighter 1000 from the centre (measured)
constexpr int       kHammerheadStage = 52;
constexpr float     kWallStandoff    = 400.f;       // back fighter's centre from the wall face (pressed = ~383-420)
constexpr int32_t   kGuardAll        = 6;           // Action 1 list: Stand 0, Standing Guard 1, ... Guard All 6
constexpr int32_t   kStandingGuard   = 1;

using Place_t      = void(__fastcall*)(uint8_t* ctx, int reason);
using Spawn_t      = void(__fastcall*)(void* stage, float* out, int one, int seq);
using WallQuery_t  = void(__fastcall*)(void* stage, uint8_t* buf, const float* from, const float* to, float radius);
using GetMgr_t     = int32_t*(__fastcall*)();

enum class Kind { None, Default, Left, Right };
const char* KindName(Kind k) { return k == Kind::Left ? "left wall" : k == Kind::Right ? "right wall" : k == Kind::Default ? "default" : "none"; }

Place_t g_origPlace = nullptr;
uint32_t g_prevBtn = 0;
Kind     g_lastKind = Kind::None;
bool     g_resetAfterPrompt = false;   // Keep/Cancel -> back to the start of Repeat Action (the game also resets when its menu closes)
uint32_t g_myAiSaved = 0;             // your character's +0x1570 before the dummy guard toggle
int32_t  g_mgrState = -1; uint32_t g_mgrFlags = 0;   // battle state machine, logged on change (diagnostics)
// pending exact-position restart
bool     g_pending = false;
int      g_pendingAge = 0;
float    g_tx[2] = {}, g_tz[2] = {};
int16_t  g_tyaw[2] = {};
// guard toggle
int32_t  g_toggleOther = -1;      // the setting Share+Square goes back to from Guard All (-1 = none yet)
int32_t  g_act1Seen = -1;         // Action 1 as last seen / written by us (a different value = changed in the menu)
// Share combos never reach your character: while Share is held your pad's directions/buttons are eaten, and a button
// pressed during it stays eaten until you let go of it (no jab from Share+Square, no walk from Share+Right)
volatile bool g_shareHeld = false;
uint32_t g_eat = 0;

uint8_t* Player(int s) { return *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_PLAYERS + s * 8); }
float F(uint8_t* p, uint32_t o) { return *reinterpret_cast<float*>(p + o); }
int16_t Yaw(uint8_t* p) { return *reinterpret_cast<int16_t*>(p + 0xEE); }
int32_t* Setting(uint32_t o) { return reinterpret_cast<int32_t*>(t7plus::g_base + RVA_SETTINGS + o); }
uint8_t* Ctx() { return reinterpret_cast<uint8_t*>(t7plus::g_base + RVA_PLACE_CTX); }

void LogFighters(const char* tag) {
    uint8_t* a = Player(0); uint8_t* b = Player(1);
    if (!a || !b) return;
    t7plus::Log("[Wall] %s: P1 (%.1f, %.1f) yaw %.1f | P2 (%.1f, %.1f) yaw %.1f", tag,
                F(a, 0xE0), F(a, 0xE8), Yaw(a) * 360.0 / 65536.0, F(b, 0xE0), F(b, 0xE8), Yaw(b) * 360.0 / 65536.0);
}

void __fastcall Hook_Place(uint8_t* ctx, int reason) {
    if (!g_pending || ctx != Ctx()) { g_origPlace(ctx, reason); return; }
    // one exact-position restart: the game's mode 7 reads ctx+0x40.. (positions, yaws) when ctx+0x68 is set
    // gates (0x75B600 / 0x75B4F0): ctx+0x99 (or the restart flags) must be set and ctx+0x97 clear, else mode 7 is skipped
    uint8_t saved[0x60]; std::memcpy(saved, ctx + 0x40, sizeof(saved));
    int32_t savedMode = *Setting(SET_RESTART_POS);
    *reinterpret_cast<float*>(ctx + 0x40) = g_tx[0]; *reinterpret_cast<float*>(ctx + 0x48) = g_tz[0];
    *reinterpret_cast<float*>(ctx + 0x50) = g_tx[1]; *reinterpret_cast<float*>(ctx + 0x58) = g_tz[1];
    *reinterpret_cast<int16_t*>(ctx + 0x60) = g_tyaw[0]; *reinterpret_cast<int16_t*>(ctx + 0x62) = g_tyaw[1];
    ctx[0x68] = 1; ctx[0x99] = 1; ctx[0x97] = 0;
    *Setting(SET_RESTART_POS) = 7;
    g_origPlace(ctx, reason);
    *Setting(SET_RESTART_POS) = savedMode;
    std::memcpy(ctx + 0x40, saved, sizeof(saved));
    g_pending = false;
    __try { t7plus::Log("[Wall] placed (reason %d)", reason); LogFighters("  result"); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

bool QuerySpawn(float& x, float& z, float& ang) {
    void* stage = *reinterpret_cast<void**>(t7plus::g_base + RVA_STAGE);
    uint8_t* p1 = Player(0);
    if (!stage || !p1) return false;
    alignas(16) float out[8] = {};
    auto fn = reinterpret_cast<Spawn_t>((*reinterpret_cast<void***>(stage))[0x58 / 8]);
    fn(stage, out, 1, *reinterpret_cast<int32_t*>(p1 + 0xAE4));
    x = out[0]; z = out[2]; ang = out[4];
    return true;
}

// Nearest wall face crossed by the ray c + t*d (d unit). Out: hit point and the face normal pointing back at c.
bool FindWall(float cx, float cz, float dx, float dz, float& hx, float& hz, float& nx, float& nz) {
    void* stage = *reinterpret_cast<void**>(t7plus::g_base + RVA_STAGE);
    if (!stage) return false;
    alignas(16) uint8_t buf[0x260] = {};
    alignas(16) float from[4] = { cx, 1000.f, cz, 1.f };
    alignas(16) float to[4]   = { cx + dx * 40000.f, 1000.f, cz + dz * 40000.f, 1.f };
    auto fn = reinterpret_cast<WallQuery_t>((*reinterpret_cast<void***>(stage))[0x48 / 8]);
    fn(stage, buf, from, to, 50.f);
    uint64_t count = *reinterpret_cast<uint64_t*>(buf + 0x240);
    float best = 1e30f; bool found = false;
    for (uint64_t i = 0; i < count && i < 6; ++i) {
        const float* e = reinterpret_cast<const float*>(buf + i * 0x60);
        float ax = e[0], az = e[2], bx = e[4], bz = e[6];          // bottom edge of the vertical wall quad
        float ex = bx - ax, ez = bz - az;
        float den = dx * ez - dz * ex;                               // ray x segment
        if (fabsf(den) < 1e-6f) continue;
        float t = ((ax - cx) * ez - (az - cz) * ex) / den;           // along the ray
        float s = ((ax - cx) * dz - (az - cz) * dx) / den;           // along the segment
        t7plus::Log("[Wall]   face %llu (%.0f,%.0f)-(%.0f,%.0f): t %.0f s %.2f", static_cast<unsigned long long>(i), ax, az, bx, bz, t, s);
        if (t <= 0.f || s < -0.01f || s > 1.01f || t >= best) continue;
        best = t; found = true;
        hx = cx + dx * t; hz = cz + dz * t;
        float len = sqrtf(ex * ex + ez * ez); nx = -ez / len; nz = ex / len;
        if (nx * (cx - hx) + nz * (cz - hz) < 0.f) { nx = -nx; nz = -nz; }
    }
    return found;
}

// For slanted walls. On most stages the spawn axis hits a face that is square to it. When it hits a slanted one (more than
// ~18 deg off), we sweep +-80 deg, take the face that is most square to the axis (if equal, the nearest), and use the point
// straight in front of the spawn centre on it, pulled in from the ends of the face.
bool FindSquareWall(float cx, float cz, float dx, float dz, float& hx, float& hz, float& nx, float& nz, float minLen = 200.f) {
    void* stage = *reinterpret_cast<void**>(t7plus::g_base + RVA_STAGE);
    if (!stage) return false;
    auto fn = reinterpret_cast<WallQuery_t>((*reinterpret_cast<void***>(stage))[0x48 / 8]);
    float bestScore = -1e30f; bool found = false;
    for (int deg = -80; deg <= 80; deg += 2) {
        float r = deg * 0.017453293f, c = cosf(r), sn = sinf(r);
        float rx = dx * c - dz * sn, rz = dx * sn + dz * c;
        alignas(16) uint8_t buf[0x260] = {};
        alignas(16) float from[4] = { cx, 1000.f, cz, 1.f };
        alignas(16) float to[4]   = { cx + rx * 40000.f, 1000.f, cz + rz * 40000.f, 1.f };
        fn(stage, buf, from, to, 50.f);
        uint64_t count = *reinterpret_cast<uint64_t*>(buf + 0x240);
        for (uint64_t i = 0; i < count && i < 6; ++i) {
            const float* e = reinterpret_cast<const float*>(buf + i * 0x60);
            float ax = e[0], az = e[2], bx = e[4], bz = e[6], ex = bx - ax, ez = bz - az;
            float len = sqrtf(ex * ex + ez * ez); if (len < minLen) continue;     // skip corner bevels
            float fnx = -ez / len, fnz = ex / len;
            float dist = fnx * (cx - ax) + fnz * (cz - az);
            if (dist < 0.f) { fnx = -fnx; fnz = -fnz; dist = -dist; }
            float square = -(fnx * dx + fnz * dz);                                  // 1 = face looks straight back at us
            if (square < 0.5f) continue;                                            // not on this side
            float s = ((cx - ax) * ex + (cz - az) * ez) / (len * len);              // foot of the perpendicular
            float m = (kHalfGap * 0.5f) / len; if (m > 0.5f) m = 0.5f;
            if (s < m) s = m; if (s > 1.f - m) s = 1.f - m;
            float score = square * 10000.f - dist;                                  // squareness first, then nearest
            if (minLen > 200.f) {
                // "Most square" alone could pick a long diagonal face outside the arena. The arena is a rectangle at ~30 deg to the spawn
                // axis, so only faces that look at us (>= 0.7) count, and the nearest of those is the straight wall in front.
                if (square < 0.7f) continue;
                float fx = ax + ex * s - cx, fz = az + ez * s - cz;
                score = -sqrtf(fx * fx + fz * fz);
            }
            if (score <= bestScore) continue;
            bestScore = score; found = true;
            hx = ax + ex * s; hz = az + ez * s; nx = fnx; nz = fnz;
        }
    }
    if (found) t7plus::Log("[Wall]   slanted face: square wall picked at (%.0f, %.0f) normal (%.2f, %.2f)", hx, hz, nx, nz);
    return found;
}

int16_t YawAwayFrom(float x, float z, float mx, float mz) {             // the convention the game's Place produces
    double deg = atan2(static_cast<double>(x - mx), static_cast<double>(z - mz)) * 57.29577951308232;
    return static_cast<int16_t>(static_cast<int32_t>(lround(deg / 360.0 * 65536.0)));
}

bool RequestRestart() {
    int32_t* mgr = reinterpret_cast<GetMgr_t>(t7plus::g_base + RVA_BATTLE_MGR)();
    if (!mgr) { t7plus::Log("[Wall] no battle manager"); return false; }
    t7plus::Log("[Wall] restart requested (battle state %d -> %d)", *mgr, kRestartState);
    if (*mgr == 9 || *mgr == kRestartState) return false;              // a restart is already on its way
    // bit 30 = the flag the game's own button restart carries: with it the restart also turns the camera round for
    // "swap sides" (0x757154 -> 0x6E2AA0), without it the fighters swap but the view follows them (looked unswapped)
    mgr[1] |= 0x40000000;
    *mgr = kRestartState;
    return true;
}

// Sides follow the game's own "swap sides" practice setting (+0x30): the camera keeps P1 on screen-left unless it is
// set, so only that setting really swaps the screen sides. Walls are picked by SCREEN side.
void DoReset(Kind kind) {
    bool swap = *Setting(SET_SWAP_SIDES) != 0;
    if (kind == Kind::Default) {                                       // the game's own restart does default + swap
        t7plus::Log("[Wall] default restart%s", swap ? " (sides swapped)" : "");
        if (RequestRestart()) g_lastKind = kind;
        return;
    }
    float cx, cz, a;
    if (!QuerySpawn(cx, cz, a)) { t7plus::Log("[Wall] no stage spawn: ignored"); return; }
    float ux = cosf(a), uz = sinf(a);                                   // centre -> P1's default spot
    // the wall is always the one on that side of the UNSWAPPED screen (a swap keeps the same wall and only
    // exchanges the fighters; the camera then turns so the swapped fighter is on that side)
    float dx = kind == Kind::Left ? ux : -ux, dz = kind == Kind::Left ? uz : -uz;
    int back = kind == Kind::Left ? 0 : 1;                              // P1 = screen-left unswapped
    if (swap) back = 1 - back;
    float hx, hz, nx, nz;
    if (!FindWall(cx, cz, dx, dz, hx, hz, nx, nz)) {
        t7plus::Log("[Wall] %s: no wall on that side of the default spawn: nothing done", KindName(kind));
        return;
    }
    // Hammerhead (stage 52) only: its spawn axis runs ~60 deg to the arena and hits the 5.8 m corner bevel almost square on, so
    // you would end up in the corner. The main walls are 12.8 m and longer, so skip faces under 8 m and take the long wall that is
    // most square to the axis. Every other stage uses the plain hit along the axis.
    // Stage id: asked from the game, or the last valid one (after a rematch or character select it can briefly read -1).
    static int s_lastStage = -1;
    int sid = savestate::QueryCurrentStageId();
    if (sid >= 0) s_lastStage = sid; else sid = s_lastStage;
    if (sid == kHammerheadStage) {
        float h2x, h2z, n2x, n2z;
        if (FindSquareWall(cx, cz, dx, dz, h2x, h2z, n2x, n2z, 8000.f)) { hx = h2x; hz = h2z; nx = n2x; nz = n2z; }
        t7plus::Log("[Wall] Hammerhead (stage 52) wall rule used");
    }
    float p[2][2];
    float bx = hx + nx * kWallStandoff, bz = hz + nz * kWallStandoff;
    p[back][0] = bx; p[back][1] = bz;
    p[1 - back][0] = bx + nx * 2.f * kHalfGap; p[1 - back][1] = bz + nz * 2.f * kHalfGap;
    float mx = (p[0][0] + p[1][0]) * 0.5f, mz = (p[0][1] + p[1][1]) * 0.5f;
    for (int s2 = 0; s2 < 2; ++s2) { g_tx[s2] = p[s2][0]; g_tz[s2] = p[s2][1]; g_tyaw[s2] = YawAwayFrom(p[s2][0], p[s2][1], mx, mz); }
    t7plus::Log("[Wall] %s%s: wall (%.0f, %.0f) normal (%.2f, %.2f) -> P%d at the wall; P1 (%.0f, %.0f) P2 (%.0f, %.0f)",
                KindName(kind), swap ? " (sides swapped)" : "", hx, hz, nx, nz, back + 1, g_tx[0], g_tz[0], g_tx[1], g_tz[1]);
    g_pending = true; g_pendingAge = 0;
    if (!RequestRestart()) { g_pending = false; return; }
    g_lastKind = kind;
}

const char* Act1Name(int32_t v) {
    static const char* n[] = { "Stand", "Standing Guard", "Stand and Approach", "Crouch", "Crouching Guard",
                                "Crouch and Follow", "Guard All", "Random Guard", "Jump" };
    return v >= 0 && v < 9 ? n[v] : "(other)";
}

// Counter Hit practice setting "Player Attacks" (+0x34): 0 = off, 1 = on
constexpr uint32_t SET_COUNTER_HIT = 0x34;
int32_t g_chOther = -1, g_chSeen = -1;

void TrackCounterHit() {
    int32_t v = *Setting(SET_COUNTER_HIT);
    if (g_chSeen >= 0 && v != g_chSeen && g_chOther >= 0) {
        t7plus::Log("[Wall] Counter Hit changed in the menu (%d): toggle memory cleared", v);
        g_chOther = -1;
    }
    g_chSeen = v;
}

void ToggleCounterHit() {
    int32_t v = *Setting(SET_COUNTER_HIT), to;
    if (v != 0) { g_chOther = v; to = 0; }
    else to = g_chOther > 0 ? g_chOther : 1;
    *Setting(SET_COUNTER_HIT) = to; g_chSeen = to;
    t7plus::Log("[Wall] Share+Triangle: Counter Hit setting +0x34 %d -> %d", v, to);
}

// ---- Toggles while YOU control the dummy (then they act on your own character) ---------------------------------------
// Guard All for your own character, exactly like the dummy's. The fighter input function 0x743060 is hooked by punish_game,
// which calls FighterInputBegin / End around the original: +0x1570 == 1 -> 0x75C8F0 (practice actions; for Guard All it returns
// 0 on purpose) -> 0x7927D0 (CPU AI) -> 0x75C620(0x758CF0()).
// Those look at settings +0x00 (mode: 0 normal, 1 playback, 2 recording; with 2, 0x75C620 does nothing), +0x04 Action 1 and
// +0x6C (the human side, skipped). So for the whole call we set: mode 0, Action 1 = Guard All, human = the dummy's side.
// Swapping only around 0x75C8F0 is not enough: the CPU AI then sees the real settings and attacks.
constexpr uintptr_t RVA_HUMAN_SIDE = 0x344788C;
constexpr int32_t   kRepeatAction  = 13;          // Action 1 value
bool g_myGuard = false;
// With Action 1 = Repeat Action (not recording), Share+Square switches the dummy between Stand and Guard All while it isn't
// playing back, and Action 1 stays Repeat Action.
// Playing = recorder ctx 0x3503440 +0x10 != 0 (0x75C8F0 starts the playback from it).
bool g_dummyGuard = false;
uint8_t* MyFighter();
struct Swap { bool on = false; int32_t mode, act1, human; } g_swap;

// Counter Hit settings: +0x34 "Player Attacks" = 1 (2 is something else: several counter hits in a row);
// +0x38 "Opponent Attacks", 0 / 1.
constexpr uint32_t SET_OPP_COUNTER_HIT = 0x38;

uint8_t* Fighter(int side) {
    return side < 0 || side > 1 ? nullptr : *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_PLAYERS + side * 8);
}
// "You control the dummy" = the record phase of Repeat Action: waiting to record (bar case 0x4611C4 "Start Recording") and
// the recording itself (0x461287 / inside the coroutine 0x5377B0). Not playback: dummy +0x1570 is 0 there too, so that
// flag alone doesn't tell them apart.
bool g_recPhase = false;
volatile uintptr_t g_guideRet = 0;   // return address (RVA) of the bar's last sprintf = which practice bar is up
bool OnDummyNow() {
    if (!g_recPhase && g_guideRet != 0x4611C4 && g_guideRet != 0x461287) return false;
    int ds = punish_game::DummySide();
    uint8_t* d = Fighter(ds);
    return d && !punish_game::Busy() && *reinterpret_cast<uint32_t*>(d + 0x1570) == 0;
}
uint8_t* MyFighter() {
    int ds = punish_game::DummySide();
    return ds < 0 ? nullptr : Fighter(1 - ds);
}
void SetMyGuard(bool on, const char* why) {
    if (on == g_myGuard) return;
    g_myGuard = on;
    if (uint8_t* me = MyFighter()) {                    // put back what the game had
        uint32_t* ai = reinterpret_cast<uint32_t*>(me + 0x1570);
        if (on) { g_myAiSaved = *ai; *ai = 1; } else *ai = g_myAiSaved;
    }
    t7plus::Log("[Wall] your character: %s (%s)", on ? "guard (holds back)" : "stand", why);
}
void ToggleOppCounterHit() {
    int32_t v = *Setting(SET_OPP_COUNTER_HIT), to = v ? 0 : 1;
    *Setting(SET_OPP_COUNTER_HIT) = to;
    t7plus::Log("[Wall] Share+Triangle (on the dummy): Opponent Counter Hit +0x38 %d -> %d", v, to);
}

void TrackAction1() {
    int32_t v = *Setting(SET_ACTION1);
    if (g_act1Seen >= 0 && v != g_act1Seen && g_toggleOther >= 0) {
        t7plus::Log("[Wall] Action 1 changed in the menu (%d %s): guard toggle memory cleared", v, Act1Name(v));
        g_toggleOther = -1;
    }
    g_act1Seen = v;
}

void ToggleGuard() {
    int32_t v = *Setting(SET_ACTION1), to;
    if (v != kGuardAll) { g_toggleOther = v; to = kGuardAll; }
    else to = g_toggleOther >= 0 && g_toggleOther != kGuardAll ? g_toggleOther : kStandingGuard;
    *Setting(SET_ACTION1) = to; g_act1Seen = to;
    punish_game::NoteUserAction1();                                      // the punish code keeps the user's Action 1
    t7plus::Log("[Wall] Share+Square: Action 1 %d (%s) -> %d (%s)", v, Act1Name(v), to, Act1Name(to));
}

// ---- Bottom button guide (practice) ------------------------------------------------------------------------------
// 0x45C1C0 = the guide builder's sprintf (buf 0x200, varargs). The practice battle cases call it from 0x460592.. 0x461DEE.
// Icon tags: <#view> Share, <#a> Cross, <#x> Square, <#y> Triangle, <#leftright>, <#updown>, <#menu> Options.
constexpr uintptr_t RVA_GUIDE_FMT = 0x45C1C0;
using GuideFmt_t = char* (*)(char*, const char*, ...);
GuideFmt_t g_origGuideFmt = nullptr;   // never called: we format ourselves (same 0x200 limit)

constexpr const char* kRestart = "<#view>+<#a> Restart";
// T7+ Practice Settings > HUD Visibility (punish_menu.cpp) switches each prompt. Text only: nothing reads the bar's text back.
enum { HUD_RESTART, HUD_GUARD, HUD_COUNTER, HUD_WALL, HUD_SWAP, HUD_SAVE, HUD_LOAD };   // = t7plus::kPracticeHudKeys
bool HudOn(int i) { return t7plus::g_cfg.practiceHud[i]; }
// ret RVAs (call + 5) of the practice cases that get the full set: plain, Repeat Action (Play / Stop, with and
// without the game's Restart), recording standby (Start Recording) and recording (Finish)
constexpr uintptr_t kFullCases[] = { 0x460597, 0x461534, 0x4608A5, 0x461788, 0x460C45, 0x461A65, 0x4611C4, 0x461287 };
// demo / display variants (Next, Previous, Remove Display...): too long already, only keep Share+X shown
constexpr uintptr_t kAddRestart[] = { 0x46164B, 0x461722, 0x4618E8, 0x4619FF, 0x461BC5, 0x461CDC, 0x461D53 };

// Rebuild: Restart, the game's other Share+ entries (Play / Stop / Start Recording), ours, then the rest (Open Menu...)
std::string g_repeatEntry;                  // the game's Share+O Play entry, kept while Repeat Action stays set
int32_t     g_repeatA1 = -1, g_repeatA2 = -1;

namespace pb = practice_binds;
void AddPrompt(std::string& out, int bind, const char* label) {              // nothing for an unbound one
    const std::string icon = pb::BarIcon(pb::Mask(bind));
    if (!icon.empty()) { out += "   "; out += icon; out += " "; out += label; }
}
// Two binds in one prompt: "Share + A / B label". `both` = the game's icon for the default pair of directions.
void AddPair(std::string& out, int a, int b, uint32_t defA, uint32_t defB, const char* both, const char* labelA, const char* labelB, const char* label) {
    const uint32_t ma = pb::Mask(a), mb = pb::Mask(b);
    if (!ma || !mb) { AddPrompt(out, a, labelA); AddPrompt(out, b, labelB); return; }
    out += "   <#view>+";
    if (ma == defA && mb == defB) out += both;
    else { out += pb::BarIcon(ma & ~0x20u); out += "/"; out += pb::BarIcon(mb & ~0x20u); }
    out += " "; out += label;
}

void RebuildFull(char* buf, uintptr_t ret) {
    char in[0x200]; snprintf(in, sizeof in, "%s", buf);
    const char* share[8]; int ns = 0; const char* other[8]; int no = 0;
    for (char* t = in; *t && ns < 8 && no < 8; ) {
        while (*t == ' ') ++t;
        if (!*t) break;
        char* e = std::strstr(t, "   ");
        if (e) *e = 0;
        if (std::strncmp(t, "<#view>+<#a>", 12) != 0) {
            if (std::strncmp(t, "<#view>+", 8) == 0) share[ns++] = t; else other[no++] = t;
        }
        if (!e) break;
        t = e + 3;
    }
    // Repeat Action: the game drops Play in some states (side change...). Keep it while Actions 1/2 are unchanged.
    int32_t a1 = *Setting(SET_ACTION1), a2 = *Setting(0x08);
    for (int k = 0; k < ns; ++k) if (std::strstr(share[k], "<#view>+<#b>")) {
        if (ret == 0x4608A5 || ret == 0x461788) g_repeatEntry = share[k];        // the Play cases
        g_repeatA1 = a1; g_repeatA2 = a2;
    }
    if (a1 != g_repeatA1 || a2 != g_repeatA2) g_repeatEntry.clear();
    bool hasPlayStop = false;
    for (int k = 0; k < ns; ++k) if (std::strstr(share[k], "<#view>+<#b>")) hasPlayStop = true;
    std::string out;
    auto gameEntries = [&] {                         // Repeat Action: Play / Stop / Start Recording
        if (!hasPlayStop && !g_repeatEntry.empty() && ret != 0x4611C4 && ret != 0x461287) { out += "   "; out += g_repeatEntry; }
        for (int k = 0; k < ns; ++k) { out += "   "; out += share[k]; }
    };
    // live labels: what the toggle is set to now (refreshed by RefreshGuideIfChanged when it changes)
    for (int i : t7plus::kPracticeHudOrder) {
        if (HudOn(i)) switch (i) {
            case HUD_RESTART: out += "   "; out += kRestart; break;
            case HUD_GUARD:   AddPrompt(out, pb::GUARD, GuardIsOn() ? "Guard All : On" : "Guard All : Off"); break;
            case HUD_COUNTER: AddPrompt(out, pb::COUNTER, ChIsOn() ? "Counter Hit : On" : "Counter Hit : Off"); break;
            case HUD_WALL:    AddPair(out, pb::WALL_LEFT, pb::WALL_RIGHT, 0x24, 0x28, "<#leftright>", "Left Wall", "Right Wall", "Wall"); break;
            case HUD_SWAP:    AddPair(out, pb::SWAP, pb::LAST_RESET, 0x21, 0x22, "<#updown>", "Swap", "Last Reset", "Swap / Last Reset"); break;
            case HUD_SAVE:    AddPrompt(out, pb::SAVE, "Save State"); break;
            case HUD_LOAD:    AddPrompt(out, pb::LOAD, "Load State"); break;
        }
        if (i == HUD_RESTART) gameEntries();
    }
    for (int k = 0; k < no; ++k) { out += "   "; out += other[k]; }
    snprintf(buf, 0x200, "%s", out.c_str() + (out.compare(0, 3, "   ") == 0 ? 3 : 0));   // no gap before the first one
    static uintptr_t lastRet = 0;
    if (ret != lastRet) { t7plus::Log("[Wall] guide case %#llx", static_cast<unsigned long long>(ret)); lastRet = ret; }
}

// The guide builder 0x45C470(guide, preset, a3, a4, a5) is already hooked by the Extra Stages add-on, and a function can only
// be hooked once. So we don't hook it, we call it. The practice cases never read a3 / a4. The builder saves the preset at
// guide+0x48 and writes the text straight into the bar's "$Text" (end of the function: 0x46348C, 0x458250).
constexpr uintptr_t RVA_GUIDE_BUILD = 0x45C470;
constexpr uintptr_t RVA_GUIDE_OBJ   = 0x34D5D38;
bool g_lastWasFull = false;                         // the bar currently shows one of our rebuilt practice cases
std::string g_guidePrompt;                          // non-empty: the bar shows this instead of the game's text
uint64_t    g_promptLease = 0;                      // callers renew it every frame; stale -> prompt dropped (never stuck)

char* Hook_GuideFmt(char* buf, const char* fmt, ...) {
    va_list a; va_start(a, fmt);
    vsnprintf(buf, 0x200, fmt, a);
    va_end(a);
    uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base;
    g_guideRet = ret;
    // Our prompts after a recording use the game's own bar and icons. Every preset is formatted through here.
    if (!g_guidePrompt.empty() && GetTickCount64() - g_promptLease > 500) {   // owner gone (left the fight...)
        g_guidePrompt.clear();
        RestoreBarPosition("lease expired");
    }
    if (!g_guidePrompt.empty()) { snprintf(buf, 0x200, "%s", g_guidePrompt.c_str()); g_lastWasFull = false; return buf; }
    RestoreBarPosition("game text");                                           // no-op unless still moved
    for (uintptr_t r : kFullCases) if (r == ret) { RebuildFull(buf, ret); g_lastWasFull = true; return buf; }
    g_lastWasFull = false;
    for (uintptr_t r : kAddRestart) if (HudOn(HUD_RESTART) && r == ret && !std::strstr(buf, "<#view>+<#a>")) {
        char old[0x200]; snprintf(old, sizeof old, "%s", buf);
        snprintf(buf, 0x200, "%s   %s", kRestart, old);
        return buf;
    }
    lobby_controls::AppendGuide(buf, 0x200, ret);
    return buf;
}

}  // namespace

// ---- Repeat Action recording: Keep / Record again / Cancel ------------------------------------------------------
// 0x5377B0 = the game's recording coroutine (this, coroutine ctx, int). Returns 1 when a recording was made.
// Recordings: buffer *(base+0x34E98D8), slot index *(int*)(base+0x34E97D0), 0x3844 bytes per slot.
// Only that slot of the GAME's buffer is backed up / restored: punish recordings are separate and never touched.
// Start during recording sets the pause request (byte +0xA8 of *(base+0x34D5CA8), read by 0x437960); we clear it so
// Start ends the recording and opens our prompt instead of the pause menu.
constexpr uintptr_t RVA_REC_COROUTINE = 0x5377B0, RVA_WAIT_FRAMES = 0x5463D0;
constexpr uintptr_t RVA_REC_BUF = 0x34E98D8, RVA_REC_SLOT = 0x34E97D0, RVA_PAUSE_OBJ = 0x34D5CA8;
constexpr size_t    kRecSlotBytes = 0x3844;
using RecCo_t = uint8_t (__fastcall*)(void*, void*, int);
using Wait_t  = void (__fastcall*)(void*, int);
RecCo_t g_origRecCo = nullptr;
volatile bool g_recPrompt = false;
volatile bool g_closeMenu = false;   // Keep/Cancel done: the pause menu item returns "close" (resume)

uint8_t* RecSlot() {
    uint8_t* buf = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_REC_BUF);
    int slot = *reinterpret_cast<int*>(t7plus::g_base + RVA_REC_SLOT);
    return buf && slot >= 0 && slot < 16 ? buf + static_cast<size_t>(slot) * kRecSlotBytes : nullptr;
}

bool ClearPauseRequest() {
    uint8_t* o = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_PAUSE_OBJ);
    if (o && o[0xA8]) { o[0xA8] = 0; return true; }
    return false;
}

volatile bool g_recMade = false;           // set by the stop call (0x755E10), only on the "recording made" path
using Stop_t = uint8_t (__fastcall*)();
Stop_t g_origStop = nullptr;
uint8_t __fastcall Hook_Stop() { g_recMade = true; return g_origStop(); }
using ShowSwf_t = void (__fastcall*)(void*, uint8_t);
ShowSwf_t g_origShowSwf = nullptr;
void __fastcall Hook_ShowSwf(void* swf, uint8_t on) {
    if (g_recMade && on && reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base == 0x537BA5) return;  // tail: menu back up
    g_origShowSwf(swf, on);
}
using WaitSec_t = void (__fastcall*)(void*, double);
WaitSec_t g_origWaitSec = nullptr;
void __fastcall Hook_WaitSec(void* co, double sec) {
    if (g_recMade && reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base == 0x537BCC) return;       // tail: menu fade wait
    g_origWaitSec(co, sec);
}

// Leaving Record without a take (Start while waiting) = the coroutine's "no take" way out, 0x537AF8:
// 0x755C80, 0x75E1C0(slot, 10) = frequency 100 %, 0x75E150(slot, -1) = battle mgr side block +0x40 + slot*4,
// 0x75E220(slot, 0) = slot "Not Set". The recording itself stays in the buffer. If there was a recording before, leaving
// should keep it. The Record row has already set the state to 2 by then, so the values from before come from
// SnapshotRepeatSlots(), taken in punish_menu's Hook_Confirm before the menu row runs.
// Slot table (settings mgr 0x7591F0()): idx = 0x757EC0(mgr) (0/1), state at mgr + 0x74 + (idx*5 + slot)*8,
// frequency at mgr + 0x78 + (idx*5 + slot)*8; per-slot value at battle mgr 0x758920() + side*0x80 + 0x40 + slot*4,
// side = mgr+0x6C ^ 1.
struct RepeatSnap { bool ok = false; int32_t state[5], freq[5], val[5]; } g_repSnap;
int32_t* RepState(int slot, int32_t*& freq, int32_t*& val) {
    uint8_t* m = static_cast<uint8_t*>(reinterpret_cast<void* (__fastcall*)()>(t7plus::g_base + 0x7591F0)());
    uint8_t* b = static_cast<uint8_t*>(reinterpret_cast<void* (__fastcall*)()>(t7plus::g_base + RVA_BATTLE_MGR)());
    if (!m || !b || slot < 0 || slot > 4) return nullptr;
    int idx = reinterpret_cast<int (__fastcall*)(void*)>(t7plus::g_base + 0x757EC0)(m);
    int side = *reinterpret_cast<int32_t*>(m + 0x6C) ^ 1;
    if (idx < 0 || idx > 1 || side < 0 || side > 1) return nullptr;
    freq = reinterpret_cast<int32_t*>(m + 0x78 + (idx * 5 + slot) * 8);
    val = reinterpret_cast<int32_t*>(b + side * 0x80 + 0x40 + slot * 4);
    return reinterpret_cast<int32_t*>(m + 0x74 + (idx * 5 + slot) * 8);
}

uint8_t __fastcall Hook_RecCo(void* self, void* co, int arg) {
    static uint8_t backup[kRecSlotBytes];
    uint8_t* slot = RecSlot();
    bool haveBackup = false;
    if (slot) { std::memcpy(backup, slot, kRecSlotBytes); haveBackup = true; }
    Wait_t wait = reinterpret_cast<Wait_t>(t7plus::g_base + RVA_WAIT_FRAMES);
    for (;;) {
        g_recMade = false;
        g_recPhase = true;
        uint8_t made = g_origRecCo(self, co, arg);
        g_recPhase = false;
        g_recMade = false;
        bool paused = ClearPauseRequest();
        t7plus::Log("[RepeatRec] recording ended (made %d, pause request %s)", made, paused ? "cleared" : "none");
        if (!made) {
            int32_t *f = nullptr, *v = nullptr, *st = RepState(arg, f, v);
            if (st && g_repSnap.ok && g_repSnap.state[arg] != 0 && haveBackup) {   // there was a take: act as Keep
                uint8_t* now = RecSlot();
                if (now) std::memcpy(now, backup, kRecSlotBytes);
                *st = g_repSnap.state[arg]; *f = g_repSnap.freq[arg]; *v = g_repSnap.val[arg];
                t7plus::Log("[RepeatRec] backed out with no take: slot %d kept (state %d, freq %d, val %d)", arg, *st, *f, *v);
            }
            g_repSnap.ok = false;
            return made;
        }
        // The snapshot stays valid through "Record again". Leaving without a take then brings back the recording from before (like
        // Cancel), and the slot doesn't end up as "Not Set". Cleared by Keep and Cancel.
        g_recPrompt = true;
        punish_overlay::SetPinned(true);
        // the coroutine's tail already re-showed the pause menu movie (0x537B9A): hide it while our prompt is up.
        // Keep / Cancel then close the menu (Hook_MenuItem); Again re-runs the coroutine, which hides it itself.
        void* menuSwf = *reinterpret_cast<void**>(static_cast<uint8_t*>(self) + 0x20);
        using SetVis_t = void (__fastcall*)(void*, uint8_t);
        if (menuSwf) reinterpret_cast<SetVis_t>(t7plus::g_base + 0x459550)(menuSwf, 0);
        using Flag_t = void (__fastcall*)(uint8_t);
        using Guide_t = void (__fastcall*)(void*, uint8_t);
        auto setRun = [](uint8_t on) {
            reinterpret_cast<Flag_t>(t7plus::g_base + 0x437F20)(on);        // as at recording start (0x5378CD)
            reinterpret_cast<Flag_t>(t7plus::g_base + 0x701EB0)(on);        // (0x5378F8)
        };
        setRun(1);
        // The tail's real freeze: 0x48F190 sets byte +0x4B8 of *(base+0x34CE030) (0x261350(obj, 1)); recording start
        // clears it (0x261350(obj, 0) + vtable+0x6D8, at 0x5378E3). Clear it while our prompt is up, set it back after.
        using Byte_t = void (__fastcall*)(void*, uint8_t);
        void* pauseObj = *reinterpret_cast<void**>(t7plus::g_base + 0x34CE030);
        auto freeze = [&](uint8_t on) {
            if (!pauseObj) return;
            reinterpret_cast<Byte_t>(t7plus::g_base + 0x261350)(pauseObj, on);
            if (!on) { using V_t = void (__fastcall*)(void*); (*reinterpret_cast<V_t**>(pauseObj))[0x6D8 / 8](pauseObj); }
        };
        freeze(0);
        // The pause menu's help line ("Control CPU opponent and record their actions.") is its own object *(base+0x34D6780). The
        // coroutine shows it at the end with 0x4C9A70(help, 1, 1), and hides it when a recording starts with (help, 0, 1). We skip the
        // menu itself but not this, so hide it here, or it would stay over the fight. Keep shows it again with the menu.
        using Help_t = void (__fastcall*)(void*, uint8_t, uint8_t);
        auto help = [](uint8_t on) {
            if (void* h = *reinterpret_cast<void**>(t7plus::g_base + 0x34D6780))
                reinterpret_cast<Help_t>(t7plus::g_base + 0x4C9A70)(h, on, 1);
        };
        help(0);
        SetGuidePrompt("Repeat Action recorded   <#a> Keep   <#x> Record again   <#b> Cancel", true);
        uint32_t prev = savestate::QueryPlayerButtons();
        int choice = 0;                                              // 1 keep, 2 again, 3 cancel
        for (int f = 0; f < 60 * 60 && !choice; ++f) {               // 1 min, then Keep
            wait(co, 1);
            ClearPauseRequest();
            KeepGuidePrompt();
            uint32_t b = savestate::QueryPlayerButtons(), edge = b & ~prev; prev = b;
            if (edge & 0x1000) choice = 1; else if (edge & 0x4000) choice = 2; else if (edge & 0x2000) choice = 3;
        }
        if (!choice) choice = 1;
        // let go of the button before the fight sees it again
        for (int f = 0; f < 120 && (savestate::QueryPlayerButtons() & 0xF000); ++f) wait(co, 1);
        g_recPrompt = false;
        punish_overlay::SetPinned(false);
        SetGuidePrompt(nullptr, false);              // game text back, bar hidden (Keep shows it with the menu)
        freeze(1);                                                           // the state the tail left
        setRun(0);                                                           // back to the state the tail left
        // Keep / Cancel: no text, the pause menu comes back like it normally does after a take, so you can record another one or
        // unpause and play. We skipped the coroutine's own "show menu" (Hook_ShowSwf), so show the menu and its bar here.
        auto backToMenu = [&]() {
            punish_overlay::Clear();
            if (menuSwf) g_origShowSwf(menuSwf, 1);
            help(1);
            if (void* guide = *reinterpret_cast<void**>(t7plus::g_base + 0x34D5D38))
                reinterpret_cast<Guide_t>(t7plus::g_base + 0x45C310)(guide, 1);
        };
        RepeatSnap snap = g_repSnap;                     // Cancel needs the slot's state from before this Record
        if (choice != 2) g_repSnap.ok = false;
        if (choice == 1) { backToMenu(); t7plus::Log("[RepeatRec] keep -> pause menu"); return made; }
        if (choice == 3) {
            uint8_t* now = RecSlot();
            if (haveBackup && now) std::memcpy(now, backup, kRecSlotBytes);
            // Cancel after recording over an empty slot: the bytes come back, but the slot would still show as recorded. So put its state
            // back too. Empty: "Not Set" the way the game does it (0x537AF8: 0x75E1C0(mgr, slot, 10), 0x75E150(mgr, slot, -1),
            // 0x75E220(mgr, slot, 0, -1)). Otherwise the saved state, frequency and value.
            int32_t *f = nullptr, *v = nullptr, *stp = RepState(arg, f, v);
            if (stp && snap.ok) {
                if (snap.state[arg] == 0) {
                    void* m = reinterpret_cast<void* (__fastcall*)()>(t7plus::g_base + 0x7591F0)();
                    if (m) {
                        reinterpret_cast<void (__fastcall*)(void*, int, int)>(t7plus::g_base + 0x75E1C0)(m, arg, 10);
                        reinterpret_cast<void (__fastcall*)(void*, int, int)>(t7plus::g_base + 0x75E150)(m, arg, -1);
                        reinterpret_cast<void (__fastcall*)(void*, int, int, int)>(t7plus::g_base + 0x75E220)(m, arg, 0, -1);
                    }
                } else { *stp = snap.state[arg]; *f = snap.freq[arg]; *v = snap.val[arg]; }
                t7plus::Log("[RepeatRec] cancel: slot %d state back to %d", arg, snap.state[arg]);
            } else t7plus::Log("[RepeatRec] cancel: no snapshot (state left as is)");
            punish_overlay::Clear();
            g_closeMenu = true;                                  // Cancel only cancels: no menu, no restart
            t7plus::Log("[RepeatRec] cancel: slot restored %d -> menu closed", haveBackup && now ? 1 : 0);
            return made;
        }
        punish_overlay::Clear();
        // Again: the Record row (0x5358E0) arms the recorder before the coroutine: 0x75E220(0x7591F0(), slot, 2, -1)
        // (slot state 2 -> 0x756730(ctx, 1, slot) = you drive the dummy). Without it, "Record again"
        // would give you control of your own character.
        reinterpret_cast<void (__fastcall*)(void*, int, int, int)>(t7plus::g_base + 0x75E220)(
            reinterpret_cast<void* (__fastcall*)()>(t7plus::g_base + 0x7591F0)(), arg, 2, -1);
        t7plus::Log("[RepeatRec] record again");
    }
}

// The record intro box ("Control your opponent and record their movements.", prc_636) in the recording coroutine
// 0x5377B0: after setting the text (0x537845) it opens the box and waits for a button. Patch 0x53784A:
// mov esi,1 ; jmp 0x5378BE = straight to "box confirmed" (the box is never opened).
void SkipRecordIntro() {
    uint8_t* at = reinterpret_cast<uint8_t*>(t7plus::g_base + 0x53784A);
    const uint8_t want[] = { 0x33, 0xD2, 0x41, 0xB1, 0x01, 0x48, 0x8B, 0xCB, 0x44, 0x8D, 0x42, 0x02, 0xE8 };
    if (std::memcmp(at, want, sizeof want) != 0) { t7plus::Log("[Wall] record intro bytes differ: box kept"); return; }
    uint8_t patch[10] = { 0xBE, 1, 0, 0, 0, 0xE9 };
    int32_t rel = static_cast<int32_t>(0x5378BE - (0x53784A + 10)); std::memcpy(patch + 6, &rel, 4);
    DWORD old; VirtualProtect(at, sizeof patch, PAGE_EXECUTE_READWRITE, &old);
    std::memcpy(at, patch, sizeof patch);
    VirtualProtect(at, sizeof patch, old, &old); FlushInstructionCache(GetCurrentProcess(), at, sizeof patch);
    t7plus::Log("[Wall] record intro box skipped");
}

bool UserOnDummy() { return OnDummyNow(); }
bool MyCharForcedAi() { return g_myGuard; }
bool MyGuardActive() { return g_myGuard && OnDummyNow(); }

// the bar's live labels (Guard/Stand, Counter Hit On/Off): rebuild it with the game's last preset when they change
bool GuardIsOn() {
    if (OnDummyNow()) return g_myGuard;
    if (*Setting(SET_ACTION1) == kRepeatAction) return g_dummyGuard;
    return *Setting(SET_ACTION1) == kGuardAll;
}
bool ChIsOn() { return *Setting(OnDummyNow() ? SET_OPP_COUNTER_HIT : SET_COUNTER_HIT) != 0; }
// The builder only stores the text. The guide's show function 0x45C310(g, 1) applies it (0x453950), but returns early while
// byte +0x50 (shown) is set. So: rebuild, clear +0x50, show.
void RefreshGuideIfChanged() {
    static int last = -1;
    static uint64_t lastBinds = 0;
    uint64_t binds = 0;
    for (int i = 0; i < pb::COUNT; ++i) binds = binds * 1099511628211ull + pb::Mask(i) + 1;
    int now = (GuardIsOn() ? 1 : 0) | (ChIsOn() ? 2 : 0) | (OnDummyNow() ? 4 : 0);
    for (int i = 0; i < t7plus::kPracticeHudCount; ++i) if (HudOn(i)) now |= 8 << i;
    if (now == last && binds == lastBinds) return;
    bool first = last < 0; last = now; lastBinds = binds;
    if (first || g_recPrompt) return;
    uint8_t* g = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_GUIDE_OBJ);
    if (!g || !g_lastWasFull) return;
    int preset = *reinterpret_cast<int32_t*>(g + 0x48);
    t7plus::Log("[Wall] bar labels changed (guard %d, ch %d): rebuilding guide preset %d", now & 1, (now >> 1) & 1, preset);
    reinterpret_cast<void (__fastcall*)(void*, int, int, int, int)>(t7plus::g_base + RVA_GUIDE_BUILD)(g, preset, 0, 0, 0);
}

// Puts a prompt on the game's bottom bar (text with the game's icon tags), or takes it off (nullptr).
// The bar is rebuilt with its current preset (every preset is formatted through Hook_GuideFmt, which swaps the text), and then
// shown (show = true) or hidden. 0x45C310(g, 1) returns early while +0x50 (shown) is set, so that is cleared first.
//
// While a recording prompt is up, the bar sits in the middle of the screen. Afterwards it goes back to exactly where it was.
// The bar's movie (guide swf +0x50, the same UE movie object that SetExternalTexture 0x458380 uses) has the functions
// GetPosition (vtbl +0x2B0, bool (path, float&, float&)) and SetPosition (vtbl +0x2B8, (path, x, y)).
// "_root" of each of the guide's 3 movies (+0x20 / +0x28 / +0x30, whichever is shown) is moved. The saved positions are put back
// when the prompt ends, when the game writes any other bar text (Hook_GuideFmt), or when nobody keeps the prompt alive.
struct FStr { const wchar_t* data; int32_t num, max; };
using GetPos_t = bool (__fastcall*)(void*, const FStr*, float*, float*);
using SetPos_t = void (__fastcall*)(void*, const FStr*, float, float);
struct MovedBar { void* movie; float x, y; };
MovedBar g_moved[3]; int g_nMoved = 0;
constexpr wchar_t kRootPath[] = L"_root";
constexpr wchar_t kAreaPath[] = L"_root.HelpArea_P1_mc";
const FStr kRoot = { kRootPath, 6, 6 };
const FStr kArea = { kAreaPath, 21, 21 };

void* GuideMovieSEH(int i) {
    __try {
        uint8_t* g = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_GUIDE_OBJ);
        if (!g) return nullptr;
        uint8_t* swf = *reinterpret_cast<uint8_t**>(g + 0x20 + 8 * i);
        return swf ? *reinterpret_cast<void**>(swf + 0x50) : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
bool GetPosSEH(void* m, const FStr* p, float* x, float* y) {
    __try { return reinterpret_cast<GetPos_t>((*reinterpret_cast<void***>(m))[0x2B0 / 8])(m, p, x, y); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool SetPosSEH(void* m, const FStr* p, float x, float y) {
    __try { reinterpret_cast<SetPos_t>((*reinterpret_cast<void***>(m))[0x2B8 / 8])(m, p, x, y); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
void RestoreBarPosition(const char* why) {
    if (!g_nMoved) return;
    for (int k = 0; k < g_nMoved; ++k) {
        bool still = false;                                  // only a movie the guide still owns (never a freed one)
        for (int i = 0; i < 3; ++i) if (GuideMovieSEH(i) == g_moved[k].movie) still = true;
        if (still) SetPosSEH(g_moved[k].movie, &kRoot, g_moved[k].x, g_moved[k].y);
        t7plus::Log("[Wall] bar position restored (%s): movie %d -> (%.0f, %.0f)%s", why, k, g_moved[k].x, g_moved[k].y,
                    still ? "" : " skipped, movie gone");
    }
    g_nMoved = 0;
}
// How far the bar moves up, in units of its 1920x1080 movie. Its text normally starts at x ~103, y ~1008. The prompts go to
// the open area between the fighters, centred with an estimate of the text's width.
constexpr float kBarUp = 575.f,   // middle of the screen
               kBarTextLeft = 103.f, kStageW = 1920.f, kCharW = 10.f, kIconW = 38.f;
float EstimateBarWidth(const char* t) {
    float w = 0;
    for (const char* c = t; *c; ++c) {
        if (*c == '<' && c[1] == '#') { const char* e = std::strchr(c, '>'); if (e) { w += kIconW; c = e; continue; } }
        w += kCharW;
    }
    return w;
}
void MoveBarToMiddle(const char* text, float up) {
    if (!g_nMoved) {                                        // save where each movie is now (restored exactly later)
        for (int i = 0; i < 3; ++i) {
            void* m = GuideMovieSEH(i);
            if (!m) continue;
            bool dup = false; for (int k = 0; k < g_nMoved; ++k) if (g_moved[k].movie == m) dup = true;
            if (dup) continue;
            float rx = 0, ry = 0;
            if (!GetPosSEH(m, &kRoot, &rx, &ry)) { t7plus::Log("[Wall] bar movie %d: GetPosition(_root) failed", i); continue; }
            g_moved[g_nMoved++] = { m, rx, ry };
        }
    }
    float dx = kStageW / 2 - (kBarTextLeft + EstimateBarWidth(text) / 2);
    for (int k = 0; k < g_nMoved; ++k) SetPosSEH(g_moved[k].movie, &kRoot, g_moved[k].x + dx, g_moved[k].y - up);
}

// The countdown prompt sits just under the game's record timer (top centre).
constexpr float kBarUpHigh = 725.f;   // under the number of the timer
constexpr float kBarUpTimer = 801.f;   // in the timer's own place, for the prompt during a recording
void SetGuidePrompt(const char* text, bool show, int level) {
    g_guidePrompt = text ? text : "";
    g_promptLease = GetTickCount64();
    if (text) MoveBarToMiddle(text, level == 2 ? kBarUpTimer : level == 1 ? kBarUpHigh : kBarUp); else RestoreBarPosition("prompt done");
    uint8_t* g = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_GUIDE_OBJ);
    if (!g) return;
    __try {
        int preset = *reinterpret_cast<int32_t*>(g + 0x48);
        reinterpret_cast<void (__fastcall*)(void*, int, int, int, int)>(t7plus::g_base + RVA_GUIDE_BUILD)(g, preset, 0, 0, 0);
        if (show) *reinterpret_cast<uint8_t*>(g + 0x50) = 0;
        reinterpret_cast<void (__fastcall*)(void*, uint8_t)>(t7plus::g_base + 0x45C310)(g, show ? 1 : 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    t7plus::Log("[Wall] bar prompt %s", text ? text : "(off)");
}

void KeepGuidePrompt() { g_promptLease = GetTickCount64(); }
const std::string& GuidePromptText() { return g_guidePrompt; }   // every frame while a recording prompt is up

// Called by punish_game's FighterInput hook (0x743060) around the game's per-fighter input.
void FighterInputBegin(uint8_t* p) {
    int ds = punish_game::DummySide();
    if (ds < 0) return;
    if (g_dummyGuard && p == Fighter(ds) && *Setting(SET_ACTION1) == kRepeatAction && !OnDummyNow()) {
        void* playing = *reinterpret_cast<void**>(t7plus::g_base + RVA_PLACE_CTX + 0x10);
        static int lastPlaying = -1;
        if ((playing != nullptr) != lastPlaying) { lastPlaying = playing != nullptr; t7plus::Log("[Wall] Repeat Action dummy: %s", playing ? "playing back (no guard swap)" : "idle -> Guard All"); }
        if (playing) return;
        int32_t* st = reinterpret_cast<int32_t*>(t7plus::g_base + RVA_SETTINGS);
        g_swap = { true, st[0], *Setting(SET_ACTION1), *reinterpret_cast<int32_t*>(t7plus::g_base + RVA_HUMAN_SIDE) };
        st[0] = 0; *Setting(SET_ACTION1) = kGuardAll;
        return;
    }
    if (!g_myGuard || p != MyFighter()) return;
    *reinterpret_cast<uint32_t*>(p + 0x1570) = 1;
    int32_t* st = reinterpret_cast<int32_t*>(t7plus::g_base + RVA_SETTINGS);
    int32_t* hu = reinterpret_cast<int32_t*>(t7plus::g_base + RVA_HUMAN_SIDE);
    g_swap = { true, st[0], *Setting(SET_ACTION1), *hu };
    st[0] = 0; *Setting(SET_ACTION1) = kGuardAll; *hu = ds;
}
void FighterInputEnd(uint8_t*) {
    if (!g_swap.on) return;
    int32_t* st = reinterpret_cast<int32_t*>(t7plus::g_base + RVA_SETTINGS);
    st[0] = g_swap.mode; *Setting(SET_ACTION1) = g_swap.act1;
    *reinterpret_cast<int32_t*>(t7plus::g_base + RVA_HUMAN_SIDE) = g_swap.human;
    g_swap.on = false;
}

void SnapshotRepeatSlots() {
    __try {
        RepeatSnap s;
        for (int i = 0; i < 5; ++i) {
            int32_t *f = nullptr, *v = nullptr, *st = RepState(i, f, v);
            if (!st) return;
            s.state[i] = *st; s.freq[i] = *f; s.val[i] = *v;
        }
        s.ok = true; g_repSnap = s;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

bool ConsumeCloseMenu() { bool c = g_closeMenu; g_closeMenu = false; return c; }

bool Initialize() {
    SkipRecordIntro();
    {
        LPVOID r = reinterpret_cast<LPVOID>(t7plus::g_base + RVA_REC_COROUTINE);
        const uint8_t rw[] = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x44, 0x89, 0x44, 0x24, 0x18, 0x55, 0x56, 0x57 };
        if (std::memcmp(r, rw, sizeof rw) == 0 &&
            MH_CreateHook(r, reinterpret_cast<LPVOID>(&Hook_RecCo), reinterpret_cast<LPVOID*>(&g_origRecCo)) == MH_OK)
            t7plus::Log("[RepeatRec] Keep / Again / Cancel on");
        else t7plus::Log("[RepeatRec] hook failed: off");
        struct H { uintptr_t rva; const uint8_t* want; size_t n; LPVOID det; LPVOID* orig; const char* name; };
        static const uint8_t wStop[] = { 0x48, 0x8D, 0x0D, 0x29, 0xD6, 0xDA, 0x02, 0xE9 };
        static const uint8_t wShow[] = { 0x88, 0x91, 0xC4, 0x00, 0x00, 0x00, 0xC6, 0x81, 0xC5 };
        static const uint8_t wWait[] = { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x40, 0x0F, 0x29, 0x74, 0x24, 0x30 };
        H hs[] = { { 0x755E10, wStop, sizeof wStop, (LPVOID)&Hook_Stop, (LPVOID*)&g_origStop, "rec stop" },
                   { 0x459550, wShow, sizeof wShow, (LPVOID)&Hook_ShowSwf, (LPVOID*)&g_origShowSwf, "swf show" },
                   { 0x5463E0, wWait, sizeof wWait, (LPVOID)&Hook_WaitSec, (LPVOID*)&g_origWaitSec, "wait seconds" } };
        for (H& x : hs) {
            LPVOID t = reinterpret_cast<LPVOID>(t7plus::g_base + x.rva);
            bool ok = std::memcmp(t, x.want, x.n) == 0 && MH_CreateHook(t, x.det, x.orig) == MH_OK;
            t7plus::Log("[RepeatRec] hook %s: %s", x.name, ok ? "ok" : "FAILED");
        }
    }
    {
        LPVOID g = reinterpret_cast<LPVOID>(t7plus::g_base + RVA_GUIDE_FMT);
        const uint8_t gw[] = { 0x48, 0x89, 0x54, 0x24, 0x10, 0x4C, 0x89, 0x44, 0x24, 0x18, 0x4C, 0x89, 0x4C, 0x24, 0x20, 0x53 };
        if (std::memcmp(g, gw, sizeof(gw)) == 0 &&
            MH_CreateHook(g, reinterpret_cast<LPVOID>(&Hook_GuideFmt), reinterpret_cast<LPVOID*>(&g_origGuideFmt)) == MH_OK)
            t7plus::Log("[Wall] practice button guide: Share prompts added");
        else t7plus::Log("[Wall] button guide hook failed: prompts unchanged");
    }
    LPVOID target = reinterpret_cast<LPVOID>(t7plus::g_base + RVA_PLACE);
    const uint8_t want[] = { 0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x57 };   // start of the function in exe 0x63EB1C19
    if (std::memcmp(target, want, sizeof(want)) != 0) { t7plus::Log("[Wall] placement prologue mismatch: off"); return false; }
    if (MH_CreateHook(target, reinterpret_cast<LPVOID>(&Hook_Place), reinterpret_cast<LPVOID*>(&g_origPlace)) != MH_OK) {
        t7plus::Log("[Wall] MH_CreateHook(Place) failed: off");
        return false;
    }
    t7plus::Log("[Wall] on: Share+Left/Right wall, Up swap, Down repeat, Square guard toggle");
    return true;
}

static bool     g_eatAnswer = false;
static uint32_t g_lastPad = 0;                                          // what you held on the last fight frame
void HideAnswerButton() { g_eatAnswer = true; }

uint32_t FilterHumanPad(uint32_t pad, bool track) {
    if (g_eatAnswer) { g_eat |= pad & 0xF000 & ~g_lastPad; if (track) g_eatAnswer = false; }
    if (track) g_lastPad = pad;
    // directions + all four buttons. Share+Cross is ours (fast default restart), so the game's own slower
    // Share+Cross must not see Cross either (it reads it from this pad)
    // 0x0300 = Rage Art / Rage Drive, by default on R1 / L1: Share + R1 can be a bind
    constexpr uint32_t kMask = 0xF30F;
    if (track) {
        if (g_shareHeld) g_eat |= pad & kMask;
        g_eat &= pad;                                                   // released -> no longer eaten
    }
    if (g_recPrompt) return pad & ~kMask;
    return pad & ~(g_eat | (g_shareHeld ? kMask : 0));
}

void Frame() {
    __try {
        {   // Opponent Counter Hit: back to what the menu had before the record phase
            static bool was = false; static int32_t before = 0;
            bool on = OnDummyNow();
            if (on && !was) before = *Setting(SET_OPP_COUNTER_HIT);
            if (!on && was && *Setting(SET_OPP_COUNTER_HIT) != before) {
                t7plus::Log("[Wall] record phase over: Opponent Counter Hit +0x38 back to %d", before);
                *Setting(SET_OPP_COUNTER_HIT) = before;
            }
            was = on;
        }
        if (g_myGuard && !OnDummyNow()) SetMyGuard(false, "the dummy is the CPU again");
        if (g_myGuard) if (uint8_t* me = MyFighter()) *reinterpret_cast<uint32_t*>(me + 0x1570) = 1;
        if (g_dummyGuard && *Setting(SET_ACTION1) != kRepeatAction && !g_swap.on) g_dummyGuard = false;   // menu picked something else
        RefreshGuideIfChanged();
        TrackAction1();
        TrackCounterHit();
        if (int32_t* mgr = reinterpret_cast<GetMgr_t>(t7plus::g_base + RVA_BATTLE_MGR)()) {
            uint32_t fl = static_cast<uint32_t>(mgr[1]);
            if (mgr[0] != g_mgrState || fl != g_mgrFlags)
                t7plus::Log("[Wall] battle state %d -> %d, flags %#x -> %#x, timer %d", g_mgrState, mgr[0], g_mgrFlags, fl, mgr[0x54 / 4]);
            g_mgrState = mgr[0]; g_mgrFlags = fl;
            if (g_resetAfterPrompt && mgr[0] == 1) {           // fight running again after the menu closed
                g_resetAfterPrompt = false;
                t7plus::Log("[RepeatRec] back to the start (reset after Keep/Cancel)");
                DoReset(g_lastKind == Kind::None ? Kind::Default : g_lastKind);
            }
        }
        if (g_pending && ++g_pendingAge > 60) { t7plus::Log("[Wall] restart never came: request dropped"); g_pending = false; }
        uint32_t b = savestate::QueryPlayerButtons();
        uint32_t edge = b & ~g_prevBtn; g_prevBtn = b;
        g_shareHeld = (b & 0x0020) != 0;
        if (pb::Capturing() || save_prompt::IsOpen()) return;                                    // a button is being picked in the pause menu
        if (!(b & 0x0020) || g_pending) return;                         // Share held, nothing in flight
        if (edge & 0x1000) {                                            // fast default restart, never swapped
            *Setting(SET_SWAP_SIDES) = 0;
            DoReset(Kind::Default);
            return;
        }
        if (pb::Pressed(pb::WALL_LEFT, b, edge)) { *Setting(SET_SWAP_SIDES) = 0; DoReset(Kind::Left); }
        else if (pb::Pressed(pb::WALL_RIGHT, b, edge)) { *Setting(SET_SWAP_SIDES) = 0; DoReset(Kind::Right); }
        else if (pb::Pressed(pb::SWAP, b, edge)) {
            *Setting(SET_SWAP_SIDES) = *Setting(SET_SWAP_SIDES) ? 0 : 1;
            t7plus::Log("[Wall] swap sides -> %d", *Setting(SET_SWAP_SIDES));
            DoReset(g_lastKind == Kind::None ? Kind::Default : g_lastKind);
        }
        else if (pb::Pressed(pb::LAST_RESET, b, edge)) DoReset(g_lastKind == Kind::None ? Kind::Default : g_lastKind);
        else if (pb::Pressed(pb::GUARD, b, edge)) {
            if (OnDummyNow()) SetMyGuard(!g_myGuard, "Share+Square");
            else if (*Setting(SET_ACTION1) == kRepeatAction) {
                g_dummyGuard = !g_dummyGuard;
                t7plus::Log("[Wall] Share+Square in Repeat Action: dummy %s (Action 1 stays Repeat Action)", g_dummyGuard ? "Guard All" : "Stand");
            }
            else ToggleGuard();
        }
        else if (pb::Pressed(pb::COUNTER, b, edge)) { if (OnDummyNow()) ToggleOppCounterHit(); else ToggleCounterHit(); }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_pending = false;
        t7plus::Log("[Wall] exception in Frame: request dropped");
    }
}

}  // namespace wall_reset
