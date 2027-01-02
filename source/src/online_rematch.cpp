// Instant rematch and the rematch menus.
//
// Normally an online rematch tears the battle down, goes back through the lobby (or the ranked session), measures the
// connection again and reloads the stage. When both players have T7Plus:
//   1. both PCs tell each other directly that they are ready (steam_p2p.cpp)
//   2. the game's own offline "Rematch" reset runs in place, so the characters and the HUD stay loaded
//   3. the stage is only reloaded when a floor, wall or balcony broke
// If the other PC doesn't answer in time, the game's normal rematch takes over.
//
// Also here: "Random Stage" and "Character Select" on the lobby's rematch menu, Return to Lobby taking priority, and
// "Rematch - Random Stage" in offline VS.
#include "online_rematch.h"
#include "steam_p2p.h"
#include "savestate.h"
#include "t7plus_common.h"

#include <MinHook.h>
#include <windows.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <intrin.h>
#include <string>

namespace online_rematch {

namespace {

// Addresses in TekkenGame-Win64-Shipping.exe (TimeDateStamp 0x63EB1C19)
constexpr uintptr_t RVA_END5_OFFLINE_RETRY       = 0x003FA310;
constexpr uintptr_t RVA_OFFLINE_RETRY_RESET      = 0x003FA627; // Offline "Rematch, same chars" in-place reset entry
constexpr uintptr_t RVA_END7_PLAYERMATCH_REVENGE = 0x003F9D80;
constexpr uintptr_t RVA_END3_4_RANKED_REVENGE    = 0x003FB4B0;
constexpr uintptr_t RVA_NETWORK_SETUP            = 0x003F8C60;
constexpr uintptr_t RVA_WAIT_FRAMES              = 0x005463D0;
constexpr uintptr_t RVA_IS_RTT_MEASURE_FINISHED  = 0x003A1AC0;
constexpr uintptr_t RVA_GAME_DEBUG_LOG_STUB      = 0x00556170;
constexpr uintptr_t RVA_PRE_RESET_CALL           = 0x002616F0; // First call inside 0x3FA627 (right before the +0xA2 check)

constexpr uintptr_t RVA_GAME_INSTANCE_PTR        = 0x034CE030;
constexpr uintptr_t RVA_NET_MANAGER_PTR          = 0x034D0B80;
constexpr uintptr_t RVA_NET_HAS_ERROR            = 0x0037CC30;
constexpr uintptr_t RVA_MSGBOX_PTR               = 0x034D5218;
constexpr uintptr_t RVA_MSGBOX_CLOSE             = 0x0038CFA0;

// SwfHUD per-match setup (portraits, names, rank panels). Called when a battle loads (0x3F76DA) and by the offline rematch
// reset (0x3FAB8E). In an online in-place rematch that second call goes wrong:
//  - Ranked: its player info lookup (0x3D66E0) returns null for one side, which is used unchecked at 0x4C5C36 -> crash.
//  - Quick Match: portraits and names end up on the opposite side (side XOR [hud+0x43]).
// The players and characters are the same in a rematch, so the HUD of the first match is still right and we keep it.
constexpr uintptr_t RVA_HUD_SETUP                = 0x004C5A70;
constexpr uintptr_t RVA_MATCHINFO_MGR            = 0x003D65E0;
constexpr uintptr_t RVA_PLAYERINFO_BY_SIDE       = 0x003D66E0;

// ---- lobby rematch options ----
// The lobby rematch prompt (SwfPlayerMatchRematch::exec 0x507E90) is the generic SwfDialog: buttons are a
// growable vector of strings, so extra buttons can be added before the dialog opens. Button 0 = Rematch
// (red countdown, 0x508020), button 1 = "tom_msg_250" (exit). The picked index is read back via 0x2A1890 and
// mapped through table 0x284B7C0 {0->accept, 1->refuse}; timer expiry forces refuse.
constexpr uintptr_t RVA_DLG_SET_BUTTON_TEXTID    = 0x002A1970; // (dlgWrapper, const char* textId, int idx, u8 flag, int param)
constexpr uintptr_t RVA_DLG_SET_BUTTON_TEXT      = 0x002A1980; // (dlgWrapper, const char* text,   int idx, u8 flag, int param)
constexpr uintptr_t RVA_DLG_GET_SELECTED         = 0x002A1890; // (dlgWrapper) -> int
constexpr uintptr_t RVA_DLG_UPDATE               = 0x0049D120; // SwfDialog per-frame update (real dialog obj, frame info).
                                                               // Auto-decide: +0xB4 = button, +0xC0 = timer (double, s);
                                                               // +0xEA = already decided, +0xE8 = shown.
// Lobby session sub-state handler for SUBSTAT_SESSION_ROOM_WAIT_FIRST (0x29), called with NetInterCS.
// Vanilla: waits 180 frames, then room countdown -> both "agree" -> 0x30 REMATCH_ROOM_WAIT -> 0x32/0x33 char select.
constexpr uintptr_t RVA_SUBSTATE_ROOM_WAIT_FIRST = 0x00370980;
constexpr uintptr_t RVA_PMREMATCH_SETBTN1_RET    = 0x00507F09; // return addr of "button 1 = tom_msg_250" call in 0x507E90
constexpr uintptr_t RVA_PMREMATCH_GETSEL_RET     = 0x00507F70; // return addr of the final "which button?" read in 0x507E90
// Stage plumbing : battle setup +0x14 = stage id, +0x18 = stage level name.
constexpr uintptr_t RVA_STAGE_DB_PTR             = 0x034CE998;
constexpr uintptr_t RVA_STAGE_DB_IS_VALID        = 0x0032B7B0; // (db, u8 id) -> bool
constexpr uintptr_t RVA_STAGE_DB_NAME            = 0x0032BD20; // (db, u8 id) -> const char*
constexpr uintptr_t RVA_STAGE_DB_SELECTABLE      = 0x0032BE50; // (db, u8 id) -> bool: entry flag +0x26 bit0 = normal selectable
                                                               // stage (the CPU random-stage pick 0x3E3959 uses it; DLC included,
                                                               // ownership is a separate check we deliberately skip)
constexpr uintptr_t RVA_SETUP_SET_STAGE          = 0x002C8BD0; // (setup, int id) sets +0x14 and the level name
constexpr uintptr_t RVA_PLAYERINFO_LIST_PTR      = 0x034D55A0;
constexpr uintptr_t RVA_STAGE_GRID_PTR          = 0x034CE9A0; // stage select screen layout table
constexpr uintptr_t RVA_STAGE_GRID_GET          = 0x0032CF00; // u8(table, col 0..10, row, u8): stage id on that panel, 0xFE '?', 0xFF none (bounds-checked)
constexpr uintptr_t RVA_VSMENU_SETBTN4_RET      = 0x005289E5; // SwfRematchMenu (offline VS): after SetButtonTextId(btn 4 "pause_menu_006")
constexpr uintptr_t RVA_VSMENU_GETSEL_RET       = 0x00528A00; // SwfRematchMenu: getter whose result indexes a 4..5-entry help-text table
constexpr int       VSMENU_RANDOM_BTN           = 1;          // our button; the game's buttons 1..4 are shown one lower (2..5)
constexpr uintptr_t RVA_VSMENU_WAIT_RESULT      = 0x0030F6F0; // int(menu, ctx, flag*): waits for SwfRematchMenu, returns menu+0x30 (only caller 0x3FA427)
constexpr int       VSMENU_RESULT_STAGE_SELECT  = 2;          // end5 0x3FA4DF: next scene 5 = stage select (3 -> scene 4 = character select), battle torn down
constexpr uintptr_t RVA_STAGESELECT_START       = 0x0052F000; // SwfStageSelect::start(self): runs exec 0x52D840 as a task; caller
                                                              // 0x3FDA05 waits for +0x218, then reads stage +0x188 / flag +0x198
constexpr uintptr_t RVA_PLAYERINFO_GET           = 0x003CDA60; // (list, int side) -> entry; entry+0x18 = stage
// NetInterCS (lobby session) = *(NetManager + 0x28): +0x108 battle setup, +0x18A8 nLastRematchStage
// (the lobby-rematch guest loads that stage in its network setup, 0x372059).

constexpr uint32_t CHOICE_REMATCH      = 0;
constexpr uint32_t CHOICE_RANDOM_STAGE = 1;
constexpr uint32_t CHOICE_CHAR_SELECT  = 2;   // larger choice wins: Character Select > Random Stage > Rematch
// Return to Lobby beats all of them, whoever picks first: it is a refusal, so the vote never completes. The other PC is told
// directly (PKT_LEAVE). The game itself only polls the lobby status, where "refused" (0xF) turns back into the same value as
// "still choosing" (0xA) within moments: if that is missed it waits the full 1200 frames ("Connecting...").
constexpr uintptr_t RVA_VOTE_SELECTING           = 0x0037D750; // (NetManager) -> bool: still waiting for a pick (only the 2 calls in end7)
constexpr uint64_t  LEAVE_EARLY_MS               = 10000;      // the opponent's menu can open (and be answered) before ours

using DlgSetText_t    = void(__fastcall*)(void* dlg, const char* text, int idx, uint8_t flag, int param);
using DlgGetSel_t     = int(__fastcall*)(void* dlg);
using DlgUpdate_t     = void(__fastcall*)(uint8_t* dlg, void* frame);
using SubStateFn_t    = void(__fastcall*)(uint8_t* netInterCS);
using StageIsValid_t  = uint8_t(__fastcall*)(void* db, uint8_t id);
using StageName_t     = const char*(__fastcall*)(void* db, uint8_t id);
using StageSel_t      = uint8_t(__fastcall*)(void* db, uint8_t id);
using SetStage_t      = void(__fastcall*)(void* setup, int id);
using PlayerInfoGet_t = uint8_t*(__fastcall*)(void* list, int side);
// Game's own playerInfo stage setter: writes +0x18 id AND the level name string at +0x20.
// Writing only +0x18 left the previous stage's name behind (id/level mismatch -> story-version NPCs).
constexpr uintptr_t RVA_PLAYERINFO_SET_STAGE = 0x003CD750;
using PlayerInfoSetStage_t = void(__fastcall*)(void* entry, int id);

using End7Fn_t        = uint8_t(__fastcall*)(void* thisPtr, void* ctx);
using End34Fn_t       = uint8_t(__fastcall*)(void* thisPtr, void* ctx, uint8_t isQuickMatch);
using End5Fn_t        = uint8_t(__fastcall*)(void* thisPtr, void* ctx);
using NetworkSetup_t  = void(__fastcall*)(void* thisPtr, void* ctx);
using WaitFrames_t    = void(__fastcall*)(void* ctx, int frames);
using VoteSelecting_t = uint8_t(__fastcall*)(void* netMgr);
using IsRttDone_t     = uint8_t(__fastcall*)(void* rttObj);
using NetHasError_t   = uint8_t(__fastcall*)(void* netMgr);
using MsgBoxClose_t   = void(__fastcall*)(void* msgBox);
using PreResetCall_t  = void(__fastcall*)(void* gameInst);
using ResetThunk_t    = uint8_t(__fastcall*)(void* thisPtr, void* ctx, uint8_t needStageReload);
using HudSetup_t      = void(__fastcall*)(void* hud, void* ctx);
using MatchInfoMgr_t  = void*(__fastcall*)();
using PlayerInfo_t    = void*(__fastcall*)(void* mgr, int side);

End7Fn_t        g_origEnd7         = nullptr;
End34Fn_t       g_origEnd34        = nullptr;
End5Fn_t        g_origEnd5         = nullptr;
VoteSelecting_t g_origVoteSelecting = nullptr;
IsRttDone_t     g_origIsRttDone    = nullptr;
PreResetCall_t  g_origPreResetCall = nullptr;
ResetThunk_t    g_resetThunk       = nullptr;
HudSetup_t      g_origHudSetup     = nullptr;
uint8_t*        g_thunkMem         = nullptr;
DlgSetText_t    g_origDlgSetTextId = nullptr;
DlgGetSel_t     g_origDlgGetSel    = nullptr;
DlgUpdate_t     g_origDlgUpdate    = nullptr;
std::atomic<uint8_t*> g_rematchDlg{nullptr};   // real SwfDialog of the open lobby rematch prompt
std::atomic<bool>     g_autoLeaveDone{false};
std::atomic<uint64_t> g_voteLeaveFromMs{0};     // a PKT_LEAVE from this time on belongs to the current vote

// rematch options of the current vote
std::atomic<bool>     g_optionsShown{false};
std::atomic<int>      g_localPickedButton{-1};
std::atomic<uint32_t> g_localChoice{CHOICE_REMATCH};
bool                  g_stageDbDumped = false;
uint64_t              g_rng = 0;

// State tracked across coroutine frames
std::atomic<bool>     g_pmRematchAccepted{false};
std::atomic<bool>     g_sessionIdle{false};
std::atomic<bool>     g_skipRttProbe{false};
// Random Stage and Character Select lead to a full reload with the same opponent, and network_setup would measure the
// connection again (~11 s). Both PCs arm this from the agreed vote result and skip it once.
std::atomic<uint64_t> g_rttSkipArmedMs{0};   // when armed (0 = off)
std::atomic<uint64_t> g_rttSkipFirstUseMs{0};
std::atomic<bool>     g_inPlaceRematchActive{false};
std::atomic<uint32_t> g_rematchSeq{1};

void*                 g_activeOfflineRetryThis = nullptr;
std::atomic<bool>     g_vsRandomShown{false};     // offline VS rematch menu currently has our button
std::atomic<bool>     g_vsRandomPicked{false};    // ...and the cursor is / was on it when the menu closed
std::atomic<int>      g_vsPendingStage{-1};       // stage the next stage select screen must return at once
std::atomic<ULONGLONG> g_vsPendingTick{0};
using VsMenuWait_t     = int(__fastcall*)(void* menu, void* ctx, void* flag);
using StageSelStart_t  = void(__fastcall*)(uint8_t* self);
VsMenuWait_t          g_origVsMenuWait = nullptr;
StageSelStart_t       g_origStageSelStart = nullptr;

// Build small x64 thunk matching 0x3FA310's stack frame so we can jump cleanly into 0x3FA627
// Signature: uint8_t __fastcall ResetThunk(void* rcx=thisPtr, void* rdx=ctx, uint8_t r8b=needStageReload)
bool BuildResetThunk() {
    const uint8_t expectedEntry[8] = { 0x49, 0x8B, 0xCD, 0xE8, 0xC1, 0x70, 0xE6, 0xFF };
    if (std::memcmp(reinterpret_cast<void*>(t7plus::g_base + RVA_OFFLINE_RETRY_RESET), expectedEntry, 8) != 0) {
        t7plus::Log("[Rematch] ABORT: offline retry reset bytes at 0x%llX mismatch!",
                    static_cast<unsigned long long>(RVA_OFFLINE_RETRY_RESET));
        return false;
    }

    g_thunkMem = reinterpret_cast<uint8_t*>(VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!g_thunkMem) return false;

    // Frame layout expected by 0x3FA627..0x3FAC38 epilogue:
    //   mov [rsp+0x10], rbx
    //   push rbp; push rsi; push rdi; push r12; push r13; push r14; push r15
    //   sub rsp, 0x30
    // Registers read by 0x3FA627:
    //   r14 = thisPtr (rcx)
    //   r15 = ctx     (rdx)
    //   r13 = *(void**)(g_base + RVA_GAME_INSTANCE_PTR)
    //   [r14 + 0xAC] = 0 (same characters)
    //   [r14 + 0xA2] = r8b (1 = reload stage/breaks, 0 = skip ReloadStreamLevel)
    //   esi = 0
    uint8_t code[] = {
        0x48, 0x89, 0x5C, 0x24, 0x10,                               // mov [rsp+10h], rbx
        0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, // push rbp,rsi,rdi,r12..r15
        0x48, 0x83, 0xEC, 0x30,                                     // sub rsp, 30h
        0x49, 0x89, 0xCE,                                           // mov r14, rcx
        0x49, 0x89, 0xD7,                                           // mov r15, rdx
        0x48, 0xB8, 0,0,0,0,0,0,0,0,                                // mov rax, &gGameInstancePtr (offset 28)
        0x4C, 0x8B, 0x28,                                           // mov r13, [rax]
        0x41, 0xC6, 0x86, 0xAC, 0x00, 0x00, 0x00, 0x00,             // mov byte ptr [r14+0ACh], 0
        0x45, 0x88, 0x86, 0xA2, 0x00, 0x00, 0x00,                   // mov byte ptr [r14+0A2h], r8b
        0x31, 0xF6,                                                 // xor esi, esi
        0x48, 0xB8, 0,0,0,0,0,0,0,0,                                // mov rax, RVA_OFFLINE_RETRY_RESET (offset 58)
        0xFF, 0xE0                                                  // jmp rax
    };

    uintptr_t globAddr  = t7plus::g_base + RVA_GAME_INSTANCE_PTR;
    uintptr_t resetAddr = t7plus::g_base + RVA_OFFLINE_RETRY_RESET;
    std::memcpy(code + 28, &globAddr, 8);
    std::memcpy(code + 58, &resetAddr, 8);

    std::memcpy(g_thunkMem, code, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), g_thunkMem, sizeof(code));
    g_resetThunk = reinterpret_cast<ResetThunk_t>(g_thunkMem);
    return true;
}

void CloseStaleConnectingDialog() {
    __try {
        uint8_t* mb = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_MSGBOX_PTR);
        if (mb && *reinterpret_cast<void**>(mb + 0x58) != nullptr) {
            auto closeFn = reinterpret_cast<MsgBoxClose_t>(t7plus::g_base + RVA_MSGBOX_CLOSE);
            closeFn(mb);
            t7plus::Log("[Rematch] Closed leftover 'Connecting...' dialog.");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool NetMgrHasError() {
    __try {
        void* nm = *reinterpret_cast<void**>(t7plus::g_base + RVA_NET_MANAGER_PTR);
        if (!nm) return true;
        auto fn = reinterpret_cast<NetHasError_t>(t7plus::g_base + RVA_NET_HAS_ERROR);
        return fn(nm) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
}

// Lobby trace lines: log only when different from the previous one (they are polled per frame).
SRWLOCK g_traceLock = SRWLOCK_INIT;
char    g_lastTrace[256] = {};

void LogLobbyTraceDeduped(const char* line) {
    AcquireSRWLockExclusive(&g_traceLock);
    bool changed = std::strncmp(g_lastTrace, line, sizeof(g_lastTrace)) != 0;
    if (changed) {
        strncpy_s(g_lastTrace, line, _TRUNCATE);
    }
    ReleaseSRWLockExclusive(&g_traceLock);
    if (changed) {
        // Game strings end with a newline; Log adds its own.
        char tmp[256];
        strncpy_s(tmp, line, _TRUNCATE);
        size_t n = std::strlen(tmp);
        while (n > 0 && (tmp[n - 1] == '\n' || tmp[n - 1] == '\r')) tmp[--n] = 0;
        t7plus::Log("[LobbyTrace] %s", tmp);
    }
}

// Player-match session room lives at NetManager+0x3A4 (NetInterCS::SubState_SessionRoomBattleWait):
//   +0x3A5 room sub-state, +0x3A8/+0x3AA member ids, +0x3B8.. per-member status bytes
//   (1 = in battle, 0xE = rematch Accept, 0xF = Refuse; read by IsPlayerMatchRematchSelecting/Accepted),
//   +0x90C rematch phase (1 = choosing -> room keeps waiting, 2 = decided), +0x910 accepted, +0x914 local choice.
// Member list: NetManager+0x2E8..+0x2F0, element size 0x148.
void LogLobbyRoomState(const char* when) {
    __try {
        uint8_t* nm = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_NET_MANAGER_PTR);
        if (!nm) return;
        uint64_t b = *reinterpret_cast<uint64_t*>(nm + 0x2E8);
        uint64_t e = *reinterpret_cast<uint64_t*>(nm + 0x2F0);
        long long members = (e >= b) ? static_cast<long long>((e - b) / 0x148) : -1;
        t7plus::Log("[LobbyRoom] %s: members=%lld subState=%u ids=[%u,%u] status=[%02X,%02X] 90C=%u 910=%u 914=%u",
                    when, members, nm[0x3A5],
                    *reinterpret_cast<uint16_t*>(nm + 0x3A8), *reinterpret_cast<uint16_t*>(nm + 0x3AA),
                    nm[0x3B8], nm[0x3B9],
                    *reinterpret_cast<uint32_t*>(nm + 0x90C), nm[0x910], *reinterpret_cast<uint32_t*>(nm + 0x914));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Put the lobby room back into its normal "battle running" state before network_setup runs.
// SubState_SessionRoomBattleWait (0x36FB50) only acts when every member's status is in {1, 0xA, 0xE, 0xF} (mask 0xC402) and
// NetManager+0x90C != 1. Then it closes the vote (host swap, status reset, room drops to sub-state 2 -> countdown). During a
// normal match the statuses are 0x08, so it just waits.
// network_setup (0x3F92A2) clears +0x90C while a fast rematch still has the Accept statuses (0x0E). The room would then close
// the vote in the middle of the match: the next vote would cancel at once, and the lobby would wait for a match that isn't
// running. So the values from before the vote are put back: status 0x08 for every used slot, 90C = 910 = 914 = 0.
void RestoreLobbyRoomInBattle() {
    __try {
        uint8_t* nm = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_NET_MANAGER_PTR);
        if (!nm) return;
        uint8_t* room = nm + 0x3A4;
        for (int i = 0; i < 8; ++i) {
            if (*reinterpret_cast<uint16_t*>(room + 4 + i * 2) != 0) {
                room[0x14 + i] = 0x08;
            }
        }
        *reinterpret_cast<uint32_t*>(nm + 0x90C) = 0;
        nm[0x910] = 0;
        *reinterpret_cast<uint32_t*>(nm + 0x914) = 0;
        t7plus::Log("[LobbyRoom] Restored room to 'battle running' (status 08, vote flags cleared).");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        t7plus::Log("[LobbyRoom] Exception while restoring room state (ignored).");
    }
}

// ---------------- rematch options: dialog buttons ----------------
void __fastcall Hook_DlgSetButtonTextId(void* dlg, const char* textId, int idx, uint8_t flag, int param) {
    g_origDlgSetTextId(dlg, textId, idx, flag, param);
    const uintptr_t retAddr = reinterpret_cast<uintptr_t>(_ReturnAddress());
    if (retAddr == t7plus::g_base + RVA_VSMENU_SETBTN4_RET) {
        // Offline VS rematch menu (re)built with the game's 5 buttons (0 Rematch, 1 quick change, 2 stage select,
        // 3 character select, 4 main menu). Show: 0 Rematch | 1 Rematch - Random Stage | 2..5 = game's 1..4.
        g_vsRandomPicked.store(false, std::memory_order_relaxed);
        g_vsRandomShown.store(false, std::memory_order_relaxed);
        g_vsPendingStage.store(-1, std::memory_order_relaxed);
        if (!t7plus::g_cfg.rematchOptions) return;
        __try {
            static const char* const kGameIds[4] = { "S2_003_qsel_000", "versus_msg_017", "pause_menu_005", "pause_menu_006" };
            for (int i = 3; i >= 0; --i) g_origDlgSetTextId(dlg, kGameIds[i], i + 2, 0, -1);
            reinterpret_cast<DlgSetText_t>(t7plus::g_base + RVA_DLG_SET_BUTTON_TEXT)(dlg, "Rematch - Random Stage", VSMENU_RANDOM_BTN, 0, -1);
            g_vsRandomShown.store(true, std::memory_order_relaxed);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            t7plus::Log("[VsRandomStage] Exception while adding the button (ignored).");
        }
        return;
    }
    if (retAddr != t7plus::g_base + RVA_PMREMATCH_SETBTN1_RET) return;

    // A new lobby rematch prompt is being built.
    g_optionsShown.store(false, std::memory_order_relaxed);
    g_localPickedButton.store(-1, std::memory_order_relaxed);
    g_localChoice.store(CHOICE_REMATCH, std::memory_order_relaxed);

    if (!t7plus::g_cfg.rematchOptions || !t7plus::g_cfg.onlineInstantRematch || !t7plus::g_cfg.fastLobbySkip) return;
    if (!steam_p2p::PeerSupportsRematchOptions()) {
        t7plus::Log("[RematchOptions] Peer has no v2.0 rematch options -> normal 2-button prompt.");
        return;
    }
    __try {
        // Layout: 0 Rematch (game's own, with countdown) | 1 Random Stage | 2 Character Select |
        //         3 the game's own exit button (textId "tom_msg_250", moved from slot 1 to slot 3).
        auto setText = reinterpret_cast<DlgSetText_t>(t7plus::g_base + RVA_DLG_SET_BUTTON_TEXT);
        setText(dlg, "Rematch - Random Stage", 1, 0, -1);
        setText(dlg, "Character Select", 2, 0, -1);
        g_origDlgSetTextId(dlg, textId, 3, flag, param);
        g_optionsShown.store(true, std::memory_order_relaxed);
        g_autoLeaveDone.store(false, std::memory_order_relaxed);
        g_rematchDlg.store(*reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(dlg) + 0x20), std::memory_order_relaxed);
        t7plus::Log("[RematchOptions] Prompt buttons: 0 Rematch, 1 Random Stage, 2 Character Select, 3 %s.", textId ? textId : "?");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        t7plus::Log("[RematchOptions] Exception while adding buttons (ignored).");
    }
}

// The prompt maps the picked index through a 4-entry table {0 accept, 1 refuse}; translate our layout:
//   1 (Random Stage)      -> 0 = accept the rematch (stage is swapped after both sides agree)
//   2 (Character Select)  -> 0 = accept too; if the opponent accepts any kind of rematch, both jump straight into
//                            the rematch character select after the P2P handshake. The opponent still makes their own pick.
//   3 (game's exit)       -> 1 = refuse
int __fastcall Hook_DlgGetSelected(void* dlg) {
    int idx = g_origDlgGetSel(dlg);
    const uintptr_t retAddr = reinterpret_cast<uintptr_t>(_ReturnAddress());
    if (retAddr == t7plus::g_base + RVA_VSMENU_GETSEL_RET) {
        // Polled every frame; the last value before the menu closes is the pick. The game uses it to index
        // a help-text table that only has entries for its own buttons, so report our button as 0 (Rematch):
        // the menu then closes as a normal rematch and Hook_VsMenuWaitResult turns it into Stage Select.
        if (!g_vsRandomShown.load(std::memory_order_relaxed)) return idx;
        g_vsRandomPicked.store(idx == VSMENU_RANDOM_BTN, std::memory_order_relaxed);
        if (idx == VSMENU_RANDOM_BTN) return 0;
        return (idx > VSMENU_RANDOM_BTN) ? idx - 1 : idx;   // displayed 2..5 -> game's 1..4
    }
    if (retAddr != t7plus::g_base + RVA_PMREMATCH_GETSEL_RET) return idx;
    g_localPickedButton.store(idx, std::memory_order_relaxed);
    if (!g_optionsShown.load(std::memory_order_relaxed)) return idx;
    if (idx == 1) {
        g_localChoice.store(CHOICE_RANDOM_STAGE, std::memory_order_relaxed);
        t7plus::Log("[RematchOptions] Local pick: Rematch - Random Stage.");
        return 0;
    }
    if (idx == 2) {
        g_localChoice.store(CHOICE_CHAR_SELECT, std::memory_order_relaxed);
        t7plus::Log("[RematchOptions] Local pick: Character Select (unless the opponent returns to the lobby).");
        return 0; // accept: the vote completes for both, the choice is resolved after the P2P handshake
    }
    if (idx == 3) {
        t7plus::Log("[RematchOptions] Local pick: game's exit button.");
        return 1;
    }
    g_localChoice.store(CHOICE_REMATCH, std::memory_order_relaxed);
    return idx;
}

bool OpponentLeft() {
    const uint64_t from = g_voteLeaveFromMs.load(std::memory_order_relaxed);
    return from != 0 && steam_p2p::PeerLeftSince(from);
}

// We accepted and the game waits for the opponent's pick: stop as soon as they are known to have left. The game then sees that
// not both accepted and takes its own "opponent declined" path back to the lobby.
uint8_t __fastcall Hook_VoteSelecting(void* netMgr) {
    if (OpponentLeft()) return 0;
    return g_origVoteSelecting(netMgr);
}

// Opponent is going back to the lobby: make OUR prompt pick Return to Lobby as well, through the dialog's own auto-decide
// (same path the game uses for timed dialogs: plays the Decide animation and closes normally).
void __fastcall Hook_DlgUpdate(uint8_t* dlg, void* frame) {
    if (dlg && dlg == g_rematchDlg.load(std::memory_order_relaxed) &&
        !g_autoLeaveDone.load(std::memory_order_relaxed) && OpponentLeft()) {
        __try {
            if (dlg[0xE8] != 0 && dlg[0xEA] == 0) {
                *reinterpret_cast<int32_t*>(dlg + 0xB4) = 3;
                *reinterpret_cast<int32_t*>(dlg + 0xE4) = 3;
                *reinterpret_cast<double*>(dlg + 0xC0)  = 0.001;
                g_autoLeaveDone.store(true, std::memory_order_relaxed);
                t7plus::Log("[RematchOptions] Opponent returned to the lobby -> picking it on this menu too.");
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g_autoLeaveDone.store(true, std::memory_order_relaxed);
        }
    }
    g_origDlgUpdate(dlg, frame);
}

// ---------------- rematch options: stages ----------------
uint8_t* GetNetInterCS() {
    uint8_t* nm = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_NET_MANAGER_PTR);
    return nm ? *reinterpret_cast<uint8_t**>(nm + 0x28) : nullptr;
}

bool StageIsValid(int id) {
    if (id < 0 || id > 0xFE) return false;
    __try {
        void* db = *reinterpret_cast<void**>(t7plus::g_base + RVA_STAGE_DB_PTR);
        if (!db) return false;
        auto isValid = reinterpret_cast<StageIsValid_t>(t7plus::g_base + RVA_STAGE_DB_IS_VALID);
        auto name    = reinterpret_cast<StageName_t>(t7plus::g_base + RVA_STAGE_DB_NAME);
        if (!isValid(db, static_cast<uint8_t>(id))) return false;
        const char* n = name(db, static_cast<uint8_t>(id));
        return n && n[0];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool StageIsSelectable(int id) {
    if (!StageIsValid(id)) return false;
    __try {
        void* db = *reinterpret_cast<void**>(t7plus::g_base + RVA_STAGE_DB_PTR);
        if (!db) return false;
        return reinterpret_cast<StageSel_t>(t7plus::g_base + RVA_STAGE_DB_SELECTABLE)(db, static_cast<uint8_t>(id)) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

const char* StageName(int id) {
    __try {
        void* db = *reinterpret_cast<void**>(t7plus::g_base + RVA_STAGE_DB_PTR);
        if (!db || id < 0 || id > 0xFE) return "?";
        auto name = reinterpret_cast<StageName_t>(t7plus::g_base + RVA_STAGE_DB_NAME);
        const char* n = name(db, static_cast<uint8_t>(id));
        return (n && n[0]) ? n : "?";
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return "?";
    }
}

int GetCurrentStageId() {
    return savestate::QueryCurrentStageId();
}

void DumpStageDbOnce() {
    if (g_stageDbDumped) return;
    g_stageDbDumped = true;
    int count = 0;
    for (int id = 0; id <= 0xFE; ++id) {
        if (StageIsValid(id)) {
            bool sel = StageIsSelectable(id);
            t7plus::Log("[StageDB] id=%d name=%s selectable=%d", id, StageName(id), sel ? 1 : 0);
            if (sel) ++count;
        }
    }
    t7plus::Log("[StageDB] %d selectable stages = default Random Stage pool (t7plus.ini RandomStagePool= overrides).", count);
}

uint32_t NextRandom() {
    if (g_rng == 0) g_rng = GetTickCount64() ^ (reinterpret_cast<uintptr_t>(&g_rng) << 16) ^ 0x9E3779B97F4A7C15ull;
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17;
    return static_cast<uint32_t>(g_rng >> 11);
}

// The stages on the normal stage select screen that the stage DB also marks selectable.
// (The grid also yields story/special variants, e.g. stg09 = Mishima Building with dead NPCs.)
int GetStageSelectPool(int* out, int max) {
    int n = 0;
    int skipped[64]; int ns = 0;
    __try {
        void* grid = *reinterpret_cast<void**>(t7plus::g_base + RVA_STAGE_GRID_PTR);
        if (!grid) return 0;
        using GridGet_t = uint8_t(__fastcall*)(void*, int, int, uint8_t);
        auto get = reinterpret_cast<GridGet_t>(t7plus::g_base + RVA_STAGE_GRID_GET);
        for (int row = 0; row < 32; ++row) {
            for (int col = 0; col <= 10; ++col) {
                uint8_t id = get(grid, col, row, 1);
                if (id >= 0xFE || !StageIsValid(id)) continue;
                if (!StageIsSelectable(id)) {
                    bool seen = false;
                    for (int i = 0; i < ns; ++i) if (skipped[i] == id) { seen = true; break; }
                    if (!seen && ns < 64) skipped[ns++] = id;
                    continue;
                }
                bool dup = false;
                for (int i = 0; i < n; ++i) if (out[i] == id) { dup = true; break; }
                if (!dup && n < max) out[n++] = id;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    static bool logged = false;
    if (!logged && n > 0) {
        logged = true;
        char buf[1024]; int len = 0;
        for (int i = 0; i < n && len < 1000; ++i) len += sprintf_s(buf + len, sizeof(buf) - len, "%s%d:%s", i ? " " : "", out[i], StageName(out[i]));
        t7plus::Log("[StageDB] Random Stage pool (stage select screen + selectable): %d stages: %s", n, buf);
        len = 0; buf[0] = 0;
        for (int i = 0; i < ns && len < 1000; ++i) len += sprintf_s(buf + len, sizeof(buf) - len, "%s%d:%s", i ? " " : "", skipped[i], StageName(skipped[i]));
        t7plus::Log("[StageDB] Left out (on the grid but not selectable): %s", ns ? buf : "none");
    }
    return n;
}

// Our proposal for the next stage (0xFF = none). Excludes the stage just played.
uint32_t PickLocalStageCandidate(int currentStage) {
    int pool[256]; int n = 0;
    const std::string& cfg = t7plus::g_cfg.randomStagePool;
    if (!cfg.empty()) {
        const char* p = cfg.c_str();
        while (*p && n < 256) {
            while (*p && (*p < '0' || *p > '9')) ++p;
            if (!*p) break;
            int v = 0;
            while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); ++p; }
            if (v != currentStage && StageIsValid(v)) pool[n++] = v;   // explicit list: trust the user
        }
    } else {
        int grid[256];
        int g = GetStageSelectPool(grid, 256);
        for (int i = 0; i < g; ++i) if (grid[i] != currentStage) pool[n++] = grid[i];
        if (g == 0) {   // fallback: stage DB selectable flag
            for (int id = 0; id <= 0xFE && n < 256; ++id) {
                if (id != currentStage && StageIsSelectable(id)) pool[n++] = id;
            }
        }
    }
    if (n == 0) return 0xFF;
    return static_cast<uint32_t>(pool[NextRandom() % static_cast<uint32_t>(n)]);
}

uint32_t PickOnlineStageCandidate(int currentStage) {
    int f = t7plus::g_cfg.onlineRandomStageForce;
    if (f >= 0 && StageIsValid(f)) return static_cast<uint32_t>(f);
    return PickLocalStageCandidate(currentStage);
}

// Same answer on both PCs regardless of who is "local": symmetric in (a, b).
uint32_t CombineStageCandidates(uint32_t a, uint32_t b) {
    if (a == 0xFF) return b;
    if (b == 0xFF) return a;
    uint32_t lo = a < b ? a : b, hi = a < b ? b : a;
    return ((a + b) & 1) ? hi : lo;
}

// Point everything the next (fully reloaded) lobby rematch reads the stage from at 'stageId'.
bool ApplyNextBattleStageImpl(int stageId) {
    __try {
        uint8_t* cs = GetNetInterCS();
        if (!cs) return false;
        uint8_t* setup = *reinterpret_cast<uint8_t**>(cs + 0x108);
        if (setup) reinterpret_cast<SetStage_t>(t7plus::g_base + RVA_SETUP_SET_STAGE)(setup, stageId);
        *reinterpret_cast<int32_t*>(cs + 0x18A8) = stageId;               // nLastRematchStage (guest path)
        void* list = *reinterpret_cast<void**>(t7plus::g_base + RVA_PLAYERINFO_LIST_PTR);
        if (list) {
            auto setStage = reinterpret_cast<PlayerInfoSetStage_t>(t7plus::g_base + RVA_PLAYERINFO_SET_STAGE);
            for (int side = 0; side < 2; ++side) {
                uint8_t* p = reinterpret_cast<PlayerInfoGet_t>(t7plus::g_base + RVA_PLAYERINFO_GET)(list, side);
                if (p) setStage(p, stageId);                              // id + level name, like the game does
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Intercept Tekken 7's stripped debug printf (0x556170) to track exact rematch & session transitions
void __cdecl Hook_GameDebugLog(const char* fmt, ...) {
    if (!fmt) return;
    bool isPmRevenge = (std::strncmp(fmt, "CBattleManagerConsole::playermatch_revenge : rematch [", 54) == 0);
    bool isBattleStat = (std::strstr(fmt, "BATTLE_STAT_") != nullptr);
    bool isNetSetup   = (std::strncmp(fmt, "### network_setup", 17) == 0 ||
                         std::strncmp(fmt, "### ErrorOccured", 16) == 0);
    // Lobby (player match) room / rematch-vote trace. Several of these are polled every frame,
    // so they are only logged when the text changes (see LogLobbyTraceDeduped).
    bool isLobbyTrace = (std::strncmp(fmt, "NetManager::IsPlayerMatchRematch", 32) == 0 ||
                         std::strncmp(fmt, "NetInterCS::SubState_SessionRoom", 32) == 0 ||
                         std::strncmp(fmt, "m_bPlayerMatchRematch", 21) == 0 ||
                         std::strncmp(fmt, "NetSeqSession", 13) == 0 ||
                         std::strncmp(fmt, "NetInterCS::ChangenSubProcStat", 30) == 0 ||
                         std::strncmp(fmt, "set stageid nLastRematchStage", 29) == 0);
    // Steam connection problems (why an online match failed to start or dropped), e.g. "OnP2PSessionConnectFail error:4".
    static const char* const kNetErrPrefixes[] = {
        "OnP2PSession", "CloseConnection steamID", "TkSteamClient::On", "kickedout", "UpdateActiveRoomMemberCounter",
        "tk Steam Joining", "UpdateRoomMemberData", "nPseudoDisconnected", "Failed doKickout" };
    bool isNetErr = false;
    for (const char* pre : kNetErrPrefixes) {
        if (std::strncmp(fmt, pre, std::strlen(pre)) == 0) { isNetErr = true; break; }
    }
    if (!isPmRevenge && !isBattleStat && !isNetSetup && !isLobbyTrace && !isNetErr) return;

    char buf[256] = {};
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    if (isLobbyTrace || isBattleStat || isNetErr) {
        LogLobbyTraceDeduped(buf);
    }

    if (isPmRevenge) {
        t7plus::Log("[GameLog] %s", buf);
        if (std::strncmp(buf, "CBattleManagerConsole::playermatch_revenge : rematch [Rematch]", 62) == 0) {
            g_pmRematchAccepted.store(true, std::memory_order_relaxed);
        }
    } else if (isNetSetup) {
        t7plus::Log("[NetSetup] %s", buf);
    } else if (isBattleStat && std::strstr(buf, "[BATTLE_STAT_BATTLE_START_SYNC]->[BATTLE_STAT_IDLE]") != nullptr) {
        g_sessionIdle.store(true, std::memory_order_relaxed);
    }
}

// Diagnostics only (SEH-guarded): what the skipped HUD rebuild would have used.
void LogHudRebuildState(void* hud) {
    __try {
        int mirror = hud ? *(reinterpret_cast<uint8_t*>(hud) + 0x43) : -1;
        auto getMgr  = reinterpret_cast<MatchInfoMgr_t>(t7plus::g_base + RVA_MATCHINFO_MGR);
        auto bySide  = reinterpret_cast<PlayerInfo_t>(t7plus::g_base + RVA_PLAYERINFO_BY_SIDE);
        void* mgr = getMgr();
        void* p0  = bySide(mgr, 0);
        void* p1  = bySide(mgr, 1);
        t7plus::Log("[Rematch] HUD rebuild state: mirror(+0x43)=%d playerInfo side0=%s side1=%s",
                    mirror, p0 ? "ok" : "NULL", p1 ? "ok" : "NULL");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        t7plus::Log("[Rematch] HUD rebuild state: exception while reading (ignored).");
    }
}

void __fastcall Hook_HudSetup(void* hud, void* ctx) {
    if (g_inPlaceRematchActive.load(std::memory_order_acquire) && t7plus::g_cfg.rematchKeepHud) {
        LogHudRebuildState(hud);
        t7plus::Log("[Rematch] Kept match-1 HUD (skipped SwfHUD rebuild).");
        return;
    }
    g_origHudSetup(hud, ctx);
}

void ArmRttSkipForReload(const char* why) {
    if (!t7plus::g_cfg.skipRttProbeOnRematch) return;
    g_rttSkipFirstUseMs.store(0, std::memory_order_relaxed);
    g_rttSkipArmedMs.store(GetTickCount64(), std::memory_order_relaxed);
    t7plus::Log("[Rematch] %s: next connection measurement will be skipped (same opponent).", why);
}

uint8_t __fastcall Hook_IsRttMeasureFinished(void* rttObj) {
    if (g_skipRttProbe.load(std::memory_order_relaxed) && t7plus::g_cfg.skipRttProbeOnRematch) {
        return 1;
    }
    uint64_t armed = g_rttSkipArmedMs.load(std::memory_order_relaxed);
    if (armed) {
        uint64_t now = GetTickCount64();
        uint64_t first = g_rttSkipFirstUseMs.load(std::memory_order_relaxed);
        bool expired = (now - armed > 300000ULL) || (first && now - first > 10000ULL);
        if (expired || !steam_p2p::PeerKnownT7Plus()) {
            g_rttSkipArmedMs.store(0, std::memory_order_relaxed);
            if (first) t7plus::Log("[Rematch] Reload connection-measurement skip finished.");
        } else {
            if (!first) {
                g_rttSkipFirstUseMs.store(now, std::memory_order_relaxed);
                t7plus::Log("[Rematch] Skipping connection measurement on reload (%llu ms after vote).",
                            static_cast<unsigned long long>(now - armed));
            }
            return 1;
        }
    }
    // First match of a room: the game waits for 17 readings (~11.4 s, [obj+0x150] > 16) with everything already loaded.
    // Against another Tekken 7+ player 5 are enough: the ping is read again in the round intro and every round.
    if (t7plus::g_cfg.skipRttProbeOnRematch && rttObj && steam_p2p::PeerKnownT7Plus()) {
        const uint32_t got = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(rttObj) + 0x150);
        if (got >= 5 && got <= 16) {
            static uint64_t lastLog = 0;
            const uint64_t now = GetTickCount64();
            if (now - lastLog > 15000ULL) t7plus::Log("[Rematch] Connection measured with %u readings instead of 17 (both have Tekken 7+).", got);
            lastLog = now;
            return 1;
        }
    }
    return g_origIsRttDone(rttObj);
}

// Smart Floor/Wall-Break Optimization for Offline VS (end5_offline_retry)
// Offline VS "Rematch - Random Stage" = the game's own Stage Select route (battle torn down, same characters,
// stage select screen, normal full battle load) with the stage select screen answered instantly.
int __fastcall Hook_VsMenuWaitResult(void* menu, void* ctx, void* flag) {
    int r = g_origVsMenuWait(menu, ctx, flag);
    if (r != 0 || !g_vsRandomPicked.exchange(false, std::memory_order_relaxed)) return r;
    int cur = GetCurrentStageId();
    int stage = t7plus::g_cfg.vsRandomStageForce;
    if (stage < 0) {
        DumpStageDbOnce();
        uint32_t c = PickLocalStageCandidate(cur);
        stage = (c == 0xFF) ? -1 : static_cast<int>(c);
    }
    if (stage < 0 || !StageIsValid(stage)) {
        t7plus::Log("[VsRandomStage] No valid stage (%d) -> normal rematch.", stage);
        return r;
    }
    g_vsPendingStage.store(stage, std::memory_order_relaxed);
    g_vsPendingTick.store(GetTickCount64(), std::memory_order_relaxed);
    t7plus::Log("[VsRandomStage] Picked: stage %d '%s' (was %d '%s')%s -> Stage Select route, screen auto-answered.",
                stage, StageName(stage), cur, StageName(cur),
                t7plus::g_cfg.vsRandomStageForce >= 0 ? " [forced by VsRandomStageForce]" : "");
    return VSMENU_RESULT_STAGE_SELECT;
}

void __fastcall Hook_StageSelectStart(uint8_t* self) {
    int stage = g_vsPendingStage.exchange(-1, std::memory_order_relaxed);
    if (stage >= 0 && self && GetTickCount64() - g_vsPendingTick.load(std::memory_order_relaxed) < 60000) {
        __try {
            *reinterpret_cast<int32_t*>(self + 0x188) = stage;  // m_selectStageId
            self[0x198] = 0;                                    // not the "random" panel
            self[0x21B] = 1;                                    // exec task counts as started (never runs)
            self[0x218] = 1;                                    // done -> caller reads the stage
            void* list = *reinterpret_cast<void**>(t7plus::g_base + RVA_PLAYERINFO_LIST_PTR);
            uint8_t* p1 = list ? reinterpret_cast<PlayerInfoGet_t>(t7plus::g_base + RVA_PLAYERINFO_GET)(list, 1) : nullptr;
            if (p1) *reinterpret_cast<int32_t*>(p1 + 0xC29C) = 1; // what exec writes for a normal pick (0x52E65E)
            t7plus::Log("[VsRandomStage] Stage select answered instantly: stage %d '%s'.", stage, StageName(stage));
            return;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            t7plus::Log("[VsRandomStage] Exception answering stage select -> showing it normally.");
        }
    }
    g_origStageSelStart(self);
}

void __fastcall Hook_PreResetCall(void* gameInst) {
    if (g_activeOfflineRetryThis && t7plus::g_cfg.smartStageReset) {
        int seqId = t7plus::QueryStageSequenceId();
        if (seqId == 0) {
            // No floor/wall/balcony broke -> clear +0xA2 to skip ReloadStreamLevel cleanly.
            *(reinterpret_cast<uint8_t*>(g_activeOfflineRetryThis) + 0xA2) = 0;
            t7plus::Log("[Rematch] Offline VS: StageSequenceID=0 (unbroken) -> skipped stage_reload!");
        } else {
            t7plus::Log("[Rematch] Offline VS: StageSequenceID=%d (stage broke) -> running stage_reload to restore breaks.", seqId);
        }
        g_activeOfflineRetryThis = nullptr;
    }
    g_origPreResetCall(gameInst);
}

uint8_t __fastcall Hook_End5OfflineRetry(void* thisPtr, void* ctx) {
    g_activeOfflineRetryThis = thisPtr;
    uint8_t ret = g_origEnd5(thisPtr, ctx);
    g_activeOfflineRetryThis = nullptr;
    return ret;
}

// Character Select won the vote on both PCs. Do what the room does when both players accept a match in a
// rematch room (countdown handler 0x370717..0x370760), without the room screen / countdown / "agree":
//   - accepted flag (NetManager+0x910) = 0 -> NetSeqSession takes is_btl_loop=false (0x391B07): no battle reload
//   - room back to quiet "match running" (statuses 08, vote flags 0, room sub-state 5)
//   - NetInterCS+0x90/+0x94 = the two room members, RTT flag (*(NetManager+0x20)+0x6C) = 0,
//     m_bPlayerMatchRematch (+0x18A4) = 0
//   - session sub-state = SUBSTAT_SESSION_REMATCH_ROOM_WAIT (0x30); its handler 0x36FF10 sends the host to
//     REMATCH_CHARA_SELE_HOST (0x32) and the guest to REMATCH_CHARA_SELE_GUEST (0x33).
bool EnterDirectCharacterSelect() {
    __try {
        uint8_t* nm = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_NET_MANAGER_PTR);
        uint8_t* cs = GetNetInterCS();
        if (!nm || !cs) return false;
        uint16_t id0 = *reinterpret_cast<uint16_t*>(nm + 0x3A8);
        uint16_t id1 = *reinterpret_cast<uint16_t*>(nm + 0x3AA);
        int32_t  oldState = *reinterpret_cast<int32_t*>(cs + 0x18);
        if (!id0 || !id1) {
            t7plus::Log("[RematchOptions] Direct character select: room ids missing [%u,%u] -> not possible.", id0, id1);
            return false;
        }
        RestoreLobbyRoomInBattle();                      // statuses 08, 90C/910/914 = 0
        nm[0x3A5] = 5;
        *reinterpret_cast<int32_t*>(cs + 0x90) = id0;
        *reinterpret_cast<int32_t*>(cs + 0x94) = id1;
        uint8_t* rtt = *reinterpret_cast<uint8_t**>(nm + 0x20);
        if (rtt) rtt[0x6C] = 0;
        cs[0x18A4] = 0;
        *reinterpret_cast<int32_t*>(cs + 0x18) = 0x30;   // SUBSTAT_SESSION_REMATCH_ROOM_WAIT
        t7plus::Log("[RematchOptions] Direct character select: ids=[%u,%u], sub-state 0x%X -> 0x30 (REMATCH_ROOM_WAIT -> chara select).",
                    id0, id1, oldState);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        t7plus::Log("[RematchOptions] Direct character select: exception.");
        return false;
    }
}

// Shared fast online in-place rematch executor (used by both Player Match Lobbies & Ranked/Quickmatch)
uint8_t ExecuteOnlineInPlaceRematch(void* thisPtr, void* ctx, const char* modeLabel, bool hasLobby90cTrigger) {
    if (!g_resetThunk) return 0;

    auto waitFrames = reinterpret_cast<WaitFrames_t>(t7plus::g_base + RVA_WAIT_FRAMES);
    auto netSetup   = reinterpret_cast<NetworkSetup_t>(t7plus::g_base + RVA_NETWORK_SETUP);
    uint8_t* netMgr = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_NET_MANAGER_PTR);

    ULONGLONG tStart = GetTickCount64();
    bool didFastLobbySkip = false;

    // Ranked and Quick Match (0x3FB4B0) never touch the lobby: accepting only raises NetManager+0x790 (0x37C9D0) and the session
    // stays alive, so the game never reports START_SYNC -> IDLE there. Waiting for IDLE would always run into the 30 s limit.
    // So these modes use our own "ready" message (T7P_REMATCH_GO on channel 77) as their sync point instead.
    const bool useP2PBarrier = netMgr && (!hasLobby90cTrigger || t7plus::g_cfg.fastLobbySkip);

    if (hasLobby90cTrigger) LogLobbyRoomState("rematch start");

    // Remember how the normal vote ended, so a Random Stage rematch can be handed back to the game's own (full reload) rematch.
    uint32_t snap90C = 0, snap914 = 0; uint8_t snap910 = 0;
    if (netMgr && hasLobby90cTrigger) {
        snap90C = *reinterpret_cast<uint32_t*>(netMgr + 0x90C);
        snap910 = netMgr[0x910];
        snap914 = *reinterpret_cast<uint32_t*>(netMgr + 0x914);
    }
    const uint32_t localChoice = hasLobby90cTrigger ? g_localChoice.load(std::memory_order_relaxed) : CHOICE_REMATCH;
    const int      curStage    = hasLobby90cTrigger ? GetCurrentStageId() : -1;
    const uint32_t localCand   = (localChoice == CHOICE_RANDOM_STAGE) ? PickOnlineStageCandidate(curStage) : 0xFF;
    steam_p2p::SetLocalRematchGoExtra(0x100u | (localChoice << 9) | ((localCand & 0xFF) << 16));

    if (useP2PBarrier) {
        if (hasLobby90cTrigger) {
            // Hold NetManager+0x90C = 1 and +0x910 = 0 before NetSeqSession ticks. That keeps the 14.3 s Steam lobby round trip from starting.
            *reinterpret_cast<uint32_t*>(netMgr + 0x90C) = 1;
            *(netMgr + 0x910) = 0;
        }

        uint32_t seq = g_rematchSeq.fetch_add(1, std::memory_order_relaxed);
        // Never clear g_peerRematchGoSeq here: the faster PC may have sent its message while we were still finishing our menu.
        // HasPeerRematchGo(seq) checks for "this one or newer".
        steam_p2p::SendRematchGo(seq);

        t7plus::Log("[Rematch:%s] P2P rematch barrier (seq=%u, lobbySkip=%d): waiting for peer T7P_REMATCH_GO...",
                    modeLabel, seq, hasLobby90cTrigger ? 1 : 0);

        bool peerReady = false;
        for (int f = 0; f < 720; ++f) { // up to 12 seconds (handles SSD vs HDD timing gaps)
            if (steam_p2p::HasPeerRematchGo(seq)) {
                peerReady = true;
                break;
            }
            if (f > 0 && (f % 20) == 0) {
                steam_p2p::SendRematchGo(seq); // re-ping every ~333ms
            }
            waitFrames(ctx, 1);
            if (NetMgrHasError()) break;
        }

        if (peerReady) {
            // Send one final confirmation GO so a slower peer is guaranteed to receive it immediately
            steam_p2p::SendRematchGo(seq);
            didFastLobbySkip = true;
            t7plus::Log("[Rematch:%s] Peer T7P_REMATCH_GO received in %llu ms!",
                        modeLabel, static_cast<unsigned long long>(GetTickCount64() - tStart));

            if (hasLobby90cTrigger) {
                // Since v2.0 every GO carries the sender's choice and stage candidate (v1.x: bit8 clear -> Rematch).
                uint32_t pf = steam_p2p::GetPeerRematchGoFlags();
                const uint32_t peerChoice = (pf & 0x100u) ? ((pf >> 9) & 7u) : CHOICE_REMATCH;
                const uint32_t peerCand   = (pf & 0x100u) ? ((pf >> 16) & 0xFFu) : 0xFFu;
                const uint32_t finalChoice = (localChoice > peerChoice) ? localChoice : peerChoice;
                t7plus::Log("[RematchOptions] choice local=%u peer=%u -> final=%u (stage now %d '%s', cand local=%u peer=%u)",
                            localChoice, peerChoice, finalChoice, curStage, StageName(curStage), localCand, peerCand);

                if (finalChoice == CHOICE_CHAR_SELECT) {
                    steam_p2p::SendRematchGo(seq);
                    steam_p2p::SetLocalRematchGoExtra(0);
                    if (EnterDirectCharacterSelect()) {
                        LogLobbyRoomState("direct char select");
                        ArmRttSkipForReload("Character Select");
                        return 0; // battle ends, no reload (910=0) -> character select
                    }
                    // Could not set it up -> plain rematch is the safe fallback (the PCs are
                    // only still in sync if this fails on both, so make it clear in the log).
                    t7plus::Log("[RematchOptions] Direct character select FAILED -> continuing as normal rematch.");
                }
                if (finalChoice == CHOICE_RANDOM_STAGE) {
                    uint32_t myCand = localCand;
                    if (myCand == 0xFF) myCand = PickOnlineStageCandidate(curStage); // peer asked, we didn't
                    // Both PCs must end up with the same stage: if we had to pick late, only the peer's
                    // candidate is known to both sides -> prefer it.
                    uint32_t stage = (localCand == 0xFF) ? peerCand : CombineStageCandidates(localCand, peerCand);
                    if (stage == 0xFF) stage = myCand;
                    if (stage != 0xFF && StageIsValid(static_cast<int>(stage))) {
                        bool ok = ApplyNextBattleStageImpl(static_cast<int>(stage));
                        t7plus::Log("[RematchOptions] Random Stage -> id=%u '%s' (apply=%d). Handing over to the game's full-reload lobby rematch.",
                                    stage, StageName(static_cast<int>(stage)), ok ? 1 : 0);
                    } else {
                        t7plus::Log("[RematchOptions] Random Stage: no valid stage (cand=%u) -> same stage, full-reload rematch.", stage);
                    }
                    // Give the peer our final GO, restore the vote flags exactly as End7 returned them,
                    // and let the vanilla accepted-rematch path tear down + load the new stage.
                    steam_p2p::SendRematchGo(seq);
                    *reinterpret_cast<uint32_t*>(netMgr + 0x90C) = snap90C;
                    netMgr[0x910] = snap910;
                    *reinterpret_cast<uint32_t*>(netMgr + 0x914) = snap914;
                    steam_p2p::SetLocalRematchGoExtra(0);
                    LogLobbyRoomState("random-stage handoff");
                    ArmRttSkipForReload("Random Stage");
                    return 0;
                }
            }
        } else if (hasLobby90cTrigger) {
            // The other PC didn't confirm in time: put the normal lobby flags back and let the game do it its own way.
            t7plus::Log("[Rematch:%s] FastLobbySkip timed out -> falling back to normal lobby handshake.", modeLabel);
            *reinterpret_cast<uint32_t*>(netMgr + 0x90C) = 2;
            *(netMgr + 0x910) = 1;
        } else {
            // Ranked / Quick Match have no IDLE signal to wait for: hand straight back to the game's own rematch (0x3FB4B0 already set
            // +9F/+A1/next mode, the same as an unmodded accept).
            t7plus::Log("[Rematch:%s] P2P barrier timed out after %llu ms -> vanilla rematch.",
                        modeLabel, static_cast<unsigned long long>(GetTickCount64() - tStart));
            return 0;
        }
    } else if (!hasLobby90cTrigger) {
        t7plus::Log("[Rematch:%s] NetManager missing -> vanilla rematch.", modeLabel);
        return 0;
    }

    if (!didFastLobbySkip) {
        // Wait for Tekken 7's session layer to reach BATTLE_STAT_IDLE (up to 30 seconds)
        t7plus::Log("[Rematch:%s] Waiting for session BATTLE_STAT_IDLE...", modeLabel);
        int frames = 0;
        while (!g_sessionIdle.load(std::memory_order_relaxed) && frames < 1800) {
            waitFrames(ctx, 1);
            ++frames;
            if (NetMgrHasError()) {
                t7plus::Log("[Rematch:%s] NetManager error during handshake wait -> normal teardown.", modeLabel);
                return 0;
            }
        }
        if (!g_sessionIdle.load(std::memory_order_relaxed)) {
            t7plus::Log("[Rematch:%s] Handshake wait timed out -> normal teardown.", modeLabel);
            return 0;
        }
        t7plus::Log("[Rematch:%s] Session IDLE reached after %d frames (%llu ms).",
                    modeLabel, frames, static_cast<unsigned long long>(GetTickCount64() - tStart));
    }

    // Fast lobby rematch: put the room back to "battle running" before network_setup clears +0x90C,
    // otherwise the room closes the vote mid-match (see RestoreLobbyRoomInBattle).
    if (hasLobby90cTrigger && didFastLobbySkip) {
        RestoreLobbyRoomInBattle();
        LogLobbyRoomState("room restored");
    }

    // Run network_setup without measuring the connection again (saves ~5.6 s).
    CloseStaleConnectingDialog();
    g_skipRttProbe.store(true, std::memory_order_relaxed);
    netSetup(thisPtr, ctx);
    g_skipRttProbe.store(false, std::memory_order_relaxed);

    if (NetMgrHasError()) {
        t7plus::Log("[Rematch:%s] network_setup reported error -> aborting in-place rematch.", modeLabel);
        return 0;
    }

    t7plus::Log("[Rematch:%s] network_setup done in %llu ms total.",
                modeLabel, static_cast<unsigned long long>(GetTickCount64() - tStart));

    // Decide whether we need ReloadStreamLevel based on StageSequenceID (0 = nothing broke)
    int seqId = t7plus::QueryStageSequenceId();
    uint8_t needStageReload = (!t7plus::g_cfg.smartStageReset || seqId != 0) ? 1 : 0;
    t7plus::Log("[Rematch:%s] Running offline retry reset (StageSequenceID=%d -> reloadStage=%d)",
                modeLabel, seqId, static_cast<int>(needStageReload));

    g_inPlaceRematchActive.store(true, std::memory_order_release);
    uint8_t res = g_resetThunk(thisPtr, ctx, needStageReload);
    g_inPlaceRematchActive.store(false, std::memory_order_release);
    CloseStaleConnectingDialog();

    t7plus::Log("[Rematch:%s] In-place rematch reset complete in %llu ms (ret=%u)!",
                modeLabel, static_cast<unsigned long long>(GetTickCount64() - tStart), static_cast<unsigned>(res));
    if (hasLobby90cTrigger) {
        LogLobbyRoomState("rematch done");
    }
    return res;
}

uint8_t __fastcall Hook_End7PlayerMatchRevenge(void* thisPtr, void* ctx) {
    g_pmRematchAccepted.store(false, std::memory_order_relaxed);
    g_sessionIdle.store(false, std::memory_order_relaxed);
    g_optionsShown.store(false, std::memory_order_relaxed);
    g_localPickedButton.store(-1, std::memory_order_relaxed);
    g_localChoice.store(CHOICE_REMATCH, std::memory_order_relaxed);
    if (t7plus::g_cfg.rematchOptions) DumpStageDbOnce();
    t7plus::Log("[RematchOptions] Vote start: current stage id=%d '%s', peer options=%d",
                GetCurrentStageId(), StageName(GetCurrentStageId()), steam_p2p::PeerSupportsRematchOptions() ? 1 : 0);
    LogLobbyRoomState("vote start");
    const uint64_t now = GetTickCount64();
    g_voteLeaveFromMs.store(now > LEAVE_EARLY_MS ? now - LEAVE_EARLY_MS : 1, std::memory_order_relaxed);

    uint8_t ret = g_origEnd7(thisPtr, ctx);
    LogLobbyRoomState("vote result");
    const bool opponentLeft = OpponentLeft();
    g_voteLeaveFromMs.store(0, std::memory_order_relaxed);
    // +0x914: 1 = we accepted, 3 = refused, 0 = the menu ran out without a pick. Anything but 1 ends the vote for both.
    uint8_t* nm = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_NET_MANAGER_PTR);
    if (nm && *reinterpret_cast<uint32_t*>(nm + 0x914) != 1 && !opponentLeft) steam_p2p::SendLeave();
    t7plus::Log("[RematchOptions] Vote end: picked button=%d, local choice=%u, accepted=%d, opponentLeft=%d",
                g_localPickedButton.load(std::memory_order_relaxed), g_localChoice.load(std::memory_order_relaxed),
                g_pmRematchAccepted.load(std::memory_order_relaxed) ? 1 : 0,
                opponentLeft ? 1 : 0);
    g_rematchDlg.store(nullptr, std::memory_order_relaxed);

    if (ret == 0 && g_pmRematchAccepted.load(std::memory_order_relaxed)) {
        if (t7plus::g_cfg.onlineInstantRematch && steam_p2p::PeerHasT7Plus()) {
            t7plus::Log("[Rematch:Lobby] Mutual accept + peer has Tekken 7+ -> triggering instant rematch!");
            return ExecuteOnlineInPlaceRematch(thisPtr, ctx, "Lobby", true);
        } else {
            t7plus::Log("[Rematch:Lobby] Mutual accept, peer has NO Tekken 7+ -> vanilla rematch.");
        }
    }
    return ret;
}

uint8_t __fastcall Hook_End34RankedQuickRevenge(void* thisPtr, void* ctx, uint8_t isQuickMatch) {
    g_sessionIdle.store(false, std::memory_order_relaxed);
    // Clear mutual-accept flag (+0x9C) before calling original handler so we know if it gets set to 1 at 0x3FB7BA
    *(reinterpret_cast<uint8_t*>(thisPtr) + 0x9C) = 0;

    uint8_t ret = g_origEnd34(thisPtr, ctx, isQuickMatch);
    uint8_t accepted = *(reinterpret_cast<uint8_t*>(thisPtr) + 0x9C);

    if (ret == 0 && accepted != 0) {
        const char* label = isQuickMatch ? "QuickMatch" : "Ranked";
        if (t7plus::g_cfg.onlineInstantRematch && steam_p2p::PeerHasT7Plus()) {
            t7plus::Log("[Rematch:%s] Mutual accept + peer has Tekken 7+ -> triggering instant rematch!", label);
            // Ranked / Quick Match don't use the lobby's NetManager+0x90C vote: session sync, ping skip and stage reset only.
            return ExecuteOnlineInPlaceRematch(thisPtr, ctx, label, false);
        } else {
            t7plus::Log("[Rematch:%s] Mutual accept, peer has NO Tekken 7+ -> vanilla rematch.", label);
        }
    }
    return ret;
}

} // namespace

void Initialize() {
    if (!BuildResetThunk()) {
        t7plus::Log("[Rematch] Disabled due to thunk verification failure.");
        return;
    }

    auto hook = [](uintptr_t rva, LPVOID detour, LPVOID* orig, const char* name) -> bool {
        LPVOID target = reinterpret_cast<LPVOID>(t7plus::g_base + rva);
        MH_STATUS st = MH_CreateHook(target, detour, orig);
        if (st != MH_OK) {
            t7plus::Log("[Rematch] MH_CreateHook(%s @ 0x%llX) failed: %d", name, static_cast<unsigned long long>(rva), st);
            return false;
        }
        return true;
    };

    LPVOID dummyOrig = nullptr;
    bool ok = true;
    ok &= hook(RVA_GAME_DEBUG_LOG_STUB,      reinterpret_cast<LPVOID>(&Hook_GameDebugLog),            &dummyOrig, "GameDebugLog");
    ok &= hook(RVA_VOTE_SELECTING,           reinterpret_cast<LPVOID>(&Hook_VoteSelecting),           reinterpret_cast<LPVOID*>(&g_origVoteSelecting), "VoteSelecting");
    ok &= hook(RVA_IS_RTT_MEASURE_FINISHED,  reinterpret_cast<LPVOID>(&Hook_IsRttMeasureFinished),    reinterpret_cast<LPVOID*>(&g_origIsRttDone),    "IsRttMeasureFinished");
    ok &= hook(RVA_PRE_RESET_CALL,           reinterpret_cast<LPVOID>(&Hook_PreResetCall),            reinterpret_cast<LPVOID*>(&g_origPreResetCall), "PreResetCall");
    ok &= hook(RVA_VSMENU_WAIT_RESULT,       reinterpret_cast<LPVOID>(&Hook_VsMenuWaitResult),        reinterpret_cast<LPVOID*>(&g_origVsMenuWait),   "VsMenuWaitResult");
    ok &= hook(RVA_STAGESELECT_START,        reinterpret_cast<LPVOID>(&Hook_StageSelectStart),        reinterpret_cast<LPVOID*>(&g_origStageSelStart),"StageSelectStart");
    ok &= hook(RVA_END5_OFFLINE_RETRY,       reinterpret_cast<LPVOID>(&Hook_End5OfflineRetry),        reinterpret_cast<LPVOID*>(&g_origEnd5),         "End5OfflineRetry");
    ok &= hook(RVA_END7_PLAYERMATCH_REVENGE, reinterpret_cast<LPVOID>(&Hook_End7PlayerMatchRevenge),  reinterpret_cast<LPVOID*>(&g_origEnd7),         "End7PlayerMatchRevenge");
    ok &= hook(RVA_END3_4_RANKED_REVENGE,    reinterpret_cast<LPVOID>(&Hook_End34RankedQuickRevenge), reinterpret_cast<LPVOID*>(&g_origEnd34),        "End34RankedQuickRevenge");
    ok &= hook(RVA_HUD_SETUP,                reinterpret_cast<LPVOID>(&Hook_HudSetup),                reinterpret_cast<LPVOID*>(&g_origHudSetup),     "HudSetup");
    ok &= hook(RVA_DLG_SET_BUTTON_TEXTID,    reinterpret_cast<LPVOID>(&Hook_DlgSetButtonTextId),      reinterpret_cast<LPVOID*>(&g_origDlgSetTextId), "DlgSetButtonTextId");
    ok &= hook(RVA_DLG_UPDATE,               reinterpret_cast<LPVOID>(&Hook_DlgUpdate),               reinterpret_cast<LPVOID*>(&g_origDlgUpdate),    "DlgUpdate");
    ok &= hook(RVA_DLG_GET_SELECTED,         reinterpret_cast<LPVOID>(&Hook_DlgGetSelected),          reinterpret_cast<LPVOID*>(&g_origDlgGetSel),    "DlgGetSelected");

    t7plus::Log("[Rematch] Hooks created (allOk=%d).", ok ? 1 : 0);
}

void Shutdown() {
    g_inPlaceRematchActive.store(false, std::memory_order_relaxed);
    if (g_thunkMem) {
        VirtualFree(g_thunkMem, 0, MEM_RELEASE);
        g_thunkMem = nullptr;
        g_resetThunk = nullptr;
    }
}

bool IsInPlaceRematchActive() {
    return g_inPlaceRematchActive.load(std::memory_order_acquire);
}

void OnBattleTeardown() {
    g_rematchSeq.store(1, std::memory_order_relaxed);
}

bool ApplyNextBattleStage(int stageId) {
    return ApplyNextBattleStageImpl(stageId);
}

} // namespace online_rematch
