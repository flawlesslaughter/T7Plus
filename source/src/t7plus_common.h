// Shared by every part of the mod: the settings from t7plus.ini, the log, and helpers that more than one feature needs.
//
// Addresses: RVA_xxx constants are offsets from the start of TekkenGame-Win64-Shipping.exe (g_base + RVA = address in memory).
// They are only right for the exe with TimeDateStamp 0x63EB1C19.
#pragma once
#include <windows.h>
#include <cstdint>
#include <string>

namespace t7plus {

struct Config {
    // Practice Mode Savestate
    WORD savePadMask           = 0x0080; // R3
    WORD loadPadMask           = 0x0040; // L3
    bool replayCleanup         = false;

    // Online Instant Rematch & Stage Reset
    bool onlineInstantRematch  = true;   // Auto-activates ONLY when peer also has Tekken 7+
    bool fastLobbySkip         = true;   // Skip 14.3s Steam lobby re-negotiation via direct P2P sync (falls back safely on timeout)
    bool skipRttProbeOnRematch = true;   // Skip 5.6s RTT re-measurement on rematch (reuses live RTT)
    bool smartStageReset       = true;   // Skip ReloadStreamLevel when no floor/wall/balcony broke (StageSequenceID == 0)
    bool rematchKeepHud        = true;   // Online in-place rematch: keep match-1 HUD instead of the offline HUD rebuild (fixes Ranked crash + swapped portraits)
    bool rematchOptions        = true;   // Lobby rematch prompt gets "Random Stage" + "Character Select" buttons (only when peer also has v2.0+)
    int  vsRandomStageForce = -1;        // Offline VS "Rematch - Random Stage": force this stage id (for testing); -1 = random from pool
    int  onlineRandomStageForce = -1;    // Online lobby "Rematch - Random Stage": force this stage id (for testing, set it on both PCs); -1 = random
    std::string randomStagePool;         // Comma-separated stage IDs for Random Stage; empty = every normal selectable stage (incl. DLC)

    // Boot, Main Menu & Practice Load QoL
    bool fastBootSkip          = true;   // Skip logo movies/legal screens and auto-advance Title Screen straight to Main Menu (keeps Splash.bmp)
    bool cleanMainMenu         = true;   // Reduce Main Menu to Online, VS Battle, Practice, Customization, Options, Exit Game
    bool skipPracticeVsScreen  = true;   // Skip "GET READY FOR THE NEXT BATTLE" screen when entering Practice Mode
    bool practiceBlackScreen   = true;   // black screen while Practice loads (0 = off)
    bool fastOnlineLoading     = true;   // Same fast loading screen online, only when the opponent also has Tekken 7+
    bool fastVsLoading         = true;   // Offline VS: skip the GET READY movie; portraits + real loading kept
    bool loadTimingLog         = false;  // Diagnostic: log timestamps of scene changes / VS loading screen / first live frame
    bool lobbyControllerSetup  = true;   // Start / Options in an online lobby opens Controller Setup (before you confirm)
    bool hideNews              = true;   // Hide the main menu news panel (bottom right) and its L2/R2/Square controls
    bool hideNewMarks          = true;   // Hide all NEW badges in Customization (and the main menu Customization entry)

    // Practice Punish (like Tekken 8). On by default, set [PracticePunish] Enabled=0 in t7plus.ini to disable
    bool practicePunish        = true;
    // T7+ Practice Settings > HUD Visibility: which of our prompts the bottom bar shows (text only, the buttons always work).
    // Order = kPracticeHudKeys: Restart, Guard All, Counter Hit, Wall, Swap / Last Reset, Save State, Load State
    bool savePrompt            = false;  // [PracticeSavestate] SavePrompt: "Save State?" Yes / No box when you save
    bool practiceHud[7]        = { true, true, true, false, true, true, true };
    WORD practiceBind[6]       = { 0x8020, 0x4020, 0x0028, 0x0024, 0x0021, 0x0022 };   // = kPracticeBindKeys, 0x20 = Share, 0 = unbound (practice_binds.cpp)
    WORD punishFinishPadMask   = 0x0020; // pad button that ends a recording (Back/Share; Start would open the pause menu)

    // Tekken 7+ Settings (Main Menu -> T7+ Settings)
    bool localLatencyReduction = true;   // 1 = remove hardcoded offline +1f BattleBridge input buffer (always stock online)
    bool vanillaNetcode        = false;  // 1 = online plays like unmodded Tekken 7 (delay, table, rollback, ping, no frame sync) for BOTH players. The next two follow it.
    bool onlineBaseDelayZero   = true;   // 1 = online base delay 1 -> 0, ONLY when the opponent runs Tekken 7+ with this on too
    int  onlineRollbackFrames  = 6;      // 0 = stock rollback limit; 4..7 = raise it to this AND use the lower delay table (both players need it)
    bool onlineFrameSync       = true;   // even out which PC runs ahead (only while the longer rollback is active)
    bool frameTimingLog        = false;  // DEV: per-battle-frame timing CSV (frame_timing.cpp), for smoothness A/B tests
    std::wstring frameTimingDir;           // DEV: CSV folder ([Settings] FrameTimingDir=); empty = <game>\\frametiming
    bool onlineDelayLog        = true;   // log the online delay parts ([OnlineDelay]) whenever they change

    // Unlock Customization (customize_unlock.cpp)
    bool unlockAsked           = false;  // the first-time question was answered
    bool unlockTestNoSave      = false;  // DEV: 1 = the game's main save is never written this session
};

constexpr int kPracticeHudCount = 7;
constexpr const wchar_t* kPracticeHudKeys[kPracticeHudCount] = { L"Restart", L"GuardAll", L"CounterHit", L"Wall", L"SwapLastReset", L"SaveState", L"LoadState" };   // [PracticeHud] in t7plus.ini
constexpr bool kPracticeHudDefault[kPracticeHudCount] = { true, true, true, false, true, true, true };   // same as Config::practiceHud
// Left to right on the bar, top to bottom in the HUD settings.
constexpr int kPracticeHudOrder[kPracticeHudCount] = { 0, 1, 2, 3, 4, 5, 6 };

constexpr int kPracticeBindCount = 6;
constexpr const wchar_t* kPracticeBindKeys[kPracticeBindCount] = { L"CounterHit", L"GuardAll", L"WallRight", L"WallLeft", L"SwapSides", L"LastReset" };   // [PracticeBinds] in t7plus.ini
constexpr WORD kPracticeBindDefault[kPracticeBindCount] = { 0x8020, 0x4020, 0x0028, 0x0024, 0x0021, 0x0022 };   // same as Config::practiceBind

extern uintptr_t g_base;
extern Config    g_cfg;

bool InitCommon(HMODULE selfModule);
void ShutdownCommon();
void Log(const char* fmt, ...);
void SaveIniInt(const wchar_t* section, const wchar_t* key, int value);

// Shared custom localization lookup ("t7p_*" keys via single hook on 0x00333F70)
using LocProviderFn = const char* (*)(const char* key);
void RegisterLocProvider(LocProviderFn fn);

// Applies offline input delay reduction ([BattleBridge + 0x4F4]: 1 -> 0 when ON & offline).
// Online always keeps the normal delay (1), and Practice's own lag simulation (2 or more) is left alone.
void ApplyLocalLatencyReduction(bool isOnline, bool peerHasT7Plus, const char* reason);
void SetVanillaNetcode(bool on);   // the one online setting: switches base delay and rollback together (does not save)
// Online base delay (0x26281B mov r12d,1): 0 only while online AND the peer advertised T7P_CAP_ONLINE_BASE0.
void ApplyOnlineBaseDelay(bool isOnline, const char* reason);
void LogOnlineDelayParts(bool isOnline);   // call every battle tick; logs only on change
void LogOnlineDelayTables();               // once at startup

// Shared Tekken 7 game queries & stage visual sync helpers (SEH-protected)
void InitStageHooks();
void SetPracticeDestructibleShield(bool enabled);
void ClearStageTracking();
void CaptureStageLightSnapshot();
void StashStageLightSnapshot();     // before a capture that may be undone
void RestoreStageLightSnapshot();   // undo it
bool HasDestructibleDamageSinceSave();
int  QueryStageSequenceId();
bool SyncStageVisualsToSequenceId(int prevSeq, int targetSeq, bool forceRebuildDamaged = false);

} // namespace t7plus
