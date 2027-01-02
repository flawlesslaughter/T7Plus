// Practice save states.
//
// Tekken 7's rollback netcode can already store a whole fight and go back to it. Saving makes one of those snapshots and
// loading restores it, so positions, health, moves and timing come back exactly. What a snapshot doesn't cover (broken floors
// and walls, lights, effects) is put back by SyncStageVisualsToSequenceId in t7plus_common.cpp.
//
// Hook_BattleTick runs on every fight frame. Most other features get their per-frame call from there.
//
// The ...SEH functions wrap calls into the game in __try / __except, so an unexpected state is logged and doesn't crash the game.
#include "savestate.h"
#include "save_prompt.h"
#include "practice_binds.h"
#include "punish_game.h"
#include "wall_reset.h"
#include "frame_timing.h"
#include "boot_and_menu.h"
#include "online_rematch.h"
#include "steam_p2p.h"
#include "t7plus_common.h"

#include <MinHook.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace {

// Addresses in TekkenGame-Win64-Shipping.exe (TimeDateStamp 0x63EB1C19)
constexpr uintptr_t RVA_BATTLE_TICK           = 0x006DDBD0;
constexpr uintptr_t RVA_BATTLE_TEARDOWN       = 0x00749CC0;
constexpr uintptr_t RVA_GAME_INSTANCE_PTR     = 0x034CE030;
constexpr uintptr_t RVA_GENGINE_PTR           = 0x037998A8;
constexpr uintptr_t RVA_GET_MODE_STRUCT       = 0x026061B0;
constexpr uintptr_t RVA_GET_BATTLE_STATE      = 0x00248780;
constexpr uintptr_t RVA_PLAYERS_ARRAY         = 0x034E9970;

constexpr uintptr_t RVA_XINPUT_DEV_PTR        = 0x034CE500;
constexpr uintptr_t RVA_INPUT_MGR_PTR         = 0x034CE510;
constexpr uintptr_t RVA_IAT_XINPUT_GET_STATE  = 0x027582D8;

constexpr uintptr_t RVA_GAME_NEW              = 0x009C9D70;
constexpr uintptr_t RVA_GAME_DELETE_SIZED     = 0x025BAD90;
constexpr uintptr_t RVA_SNAPSHOT_CTOR         = 0x00760560;
constexpr uintptr_t RVA_SNAPSHOT_INIT_BUFFERS = 0x007718B0;
constexpr uintptr_t RVA_SNAPSHOT_SAVE         = 0x00783A70;
constexpr uintptr_t RVA_SNAPSHOT_LOAD         = 0x007848D0;
constexpr uintptr_t RVA_SNAPSHOT_DTOR         = 0x00760DB0;

constexpr uintptr_t RVA_GET_FX_MGR            = 0x006E3320;
constexpr uintptr_t RVA_GET_STAGE_SUB_MGR     = 0x006E3330;
constexpr uintptr_t RVA_FX_RESET              = 0x006E8990;
constexpr uintptr_t RVA_GET_SOUND_MGR         = 0x00733180;
constexpr uintptr_t RVA_GET_SYS1              = 0x007332F0;
constexpr uintptr_t RVA_GET_SYS2              = 0x00731900;
constexpr uintptr_t RVA_RAGE_SYNC             = 0x0073E6A0;

constexpr size_t SNAPSHOT_SIZE = 0x1E710;

struct XINPUT_GAMEPAD_MIN {
    WORD  wButtons;
    BYTE  bLeftTrigger;
    BYTE  bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
};
struct XINPUT_STATE_MIN {
    DWORD              dwPacketNumber;
    XINPUT_GAMEPAD_MIN Gamepad;
};
using XInputGetState_t = DWORD(WINAPI*)(DWORD, XINPUT_STATE_MIN*);

using BattleTick_t      = void(__fastcall*)(uint8_t bAdvanceSim, float deltaTime);
using BattleTeardown_t  = void(__fastcall*)();
using VoidPtrNoArg_t    = void*(__fastcall*)();
using VoidPtrOneArg_t   = void*(__fastcall*)(void*);
using VoidOneArg_t      = void(__fastcall*)(void*);
using VoidTwoArg_t      = void(__fastcall*)(void*, void*);
using GameNew_t         = void*(__fastcall*)(size_t);
using GameDeleteSized_t = void(__fastcall*)(void*, size_t);
using SoundResetArg_t   = void(__fastcall*)(void*, int);

BattleTick_t      g_origBattleTick     = nullptr;
BattleTeardown_t  g_origBattleTeardown = nullptr;
XInputGetState_t  g_xinputFallback     = nullptr;

struct SavedSlot {
    void*    snapshot    = nullptr;
    void*    p1Ptr       = nullptr;
    void*    p2Ptr       = nullptr;
    void*    stageSubMgr = nullptr;
    int      stageId     = -1;
    int      p1CharId    = -1;
    int      p2CharId    = -1;
    uint32_t savedFrame  = 0;
};
SavedSlot g_slot;
SavedSlot g_pending;            // taken on the frame of the press, waiting for Yes / No; the fight is held meanwhile
uint64_t  g_lastTickMs = 0;
alignas(16) uint8_t g_dummyMgr[0x80] = {};

uint32_t g_prevBtns         = 0;
int      g_lastLoggedMode   = -999;
int      g_lastLoggedStage  = -999;
bool     g_lastPlayersReady = false;
uint64_t g_tickCount        = 0;

int QueryModeAndStageSEH(uintptr_t base, int* outStageId) {
    *outStageId = -1;
    __try {
        void* gameInst = *reinterpret_cast<void**>(base + RVA_GAME_INSTANCE_PTR);
        void* gEngine  = *reinterpret_cast<void**>(base + RVA_GENGINE_PTR);
        if (!gameInst || !gEngine) return -1;
        void* sub = reinterpret_cast<uint8_t*>(gameInst) + 0x460;
        void** vtbl = *reinterpret_cast<void***>(sub);
        if (!vtbl || !vtbl[2]) return -1;
        auto getSub = reinterpret_cast<VoidPtrOneArg_t>(vtbl[2]);
        void* obj = getSub(sub);
        if (!obj) return -1;
        auto getModeStruct = reinterpret_cast<VoidPtrOneArg_t>(base + RVA_GET_MODE_STRUCT);
        void* modeStruct = getModeStruct(obj);
        if (!modeStruct) return -1;
        *outStageId = *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(modeStruct) + 0x14);
        return *reinterpret_cast<int*>(modeStruct);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -2;
    }
}

void* QueryStageSubMgrSEH(uintptr_t base) {
    __try {
        auto getStageSubMgr = reinterpret_cast<VoidPtrNoArg_t>(base + RVA_GET_STAGE_SUB_MGR);
        return getStageSubMgr();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

uint32_t QueryUnifiedButtonsSEH(uintptr_t base) {
    uint32_t btns = 0;
    __try {
        uint8_t* inputMgr = *reinterpret_cast<uint8_t**>(base + RVA_INPUT_MGR_PTR);
        if (inputMgr && *(inputMgr + 0x354) != 0) {
            uint8_t* padDev = *reinterpret_cast<uint8_t**>(inputMgr + 0x60);
            if (padDev) {
                for (int s = 0; s < 4; ++s) {
                    btns |= *reinterpret_cast<uint32_t*>(padDev + 0x114 + s * 0x14);
                }
            }
            btns |= *reinterpret_cast<uint32_t*>(inputMgr + 0x94);
        }

        uint8_t* xdev = *reinterpret_cast<uint8_t**>(base + RVA_XINPUT_DEV_PTR);
        if (xdev) {
            for (int i = 0; i < 4; ++i) {
                uint8_t* slot = xdev + 8 + i * 0x2C;
                if (*(slot + 0x28) != 0) {
                    btns |= *reinterpret_cast<uint16_t*>(slot + 4);
                }
            }
        }

        XInputGetState_t iatFn = *reinterpret_cast<XInputGetState_t*>(base + RVA_IAT_XINPUT_GET_STATE);
        if (!iatFn) iatFn = g_xinputFallback;
        if (iatFn) {
            for (DWORD i = 0; i < 4; ++i) {
                XINPUT_STATE_MIN st{};
                if (iatFn(i, &st) == ERROR_SUCCESS) {
                    btns |= st.Gamepad.wButtons;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return btns;
}

bool QueryPlayersSEH(uintptr_t base, void** outP1, void** outP2, int* outC1, int* outC2, uint32_t* outFrame, int* outPhase) {
    __try {
        void** players = reinterpret_cast<void**>(base + RVA_PLAYERS_ARRAY);
        void* p1 = players[0];
        void* p2 = players[1];
        if (!p1 || !p2) return false;
        if (!*(reinterpret_cast<uint8_t*>(p1) + 0x128) || !*(reinterpret_cast<uint8_t*>(p2) + 0x128)) return false;

        *outP1 = p1;
        *outP2 = p2;
        *outC1 = *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(p1) + 0xD8);
        *outC2 = *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(p2) + 0xD8);

        auto getBS = reinterpret_cast<VoidPtrNoArg_t>(base + RVA_GET_BATTLE_STATE);
        void* bs = getBS();
        if (bs) {
            *outFrame = *reinterpret_cast<uint32_t*>(bs);
            *outPhase = *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(bs) + 0x14);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool DestroySnapshotSEH(uintptr_t base, void* snap, DWORD* outExcCode) {
    if (!snap) return true;
    __try {
        auto dtor = reinterpret_cast<VoidOneArg_t>(base + RVA_SNAPSHOT_DTOR);
        auto del  = reinterpret_cast<GameDeleteSized_t>(base + RVA_GAME_DELETE_SIZED);
        dtor(snap);
        del(snap, SNAPSHOT_SIZE);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outExcCode = GetExceptionCode();
        return false;
    }
}

void* CreateAndSaveSnapshotSEH(uintptr_t base, DWORD* outExcCode, uintptr_t* outFaultRva) {
    void* buf = nullptr;
    __try {
        auto gameNew  = reinterpret_cast<GameNew_t>(base + RVA_GAME_NEW);
        auto ctor     = reinterpret_cast<VoidPtrOneArg_t>(base + RVA_SNAPSHOT_CTOR);
        auto initBufs = reinterpret_cast<VoidTwoArg_t>(base + RVA_SNAPSHOT_INIT_BUFFERS);
        auto saveFn   = reinterpret_cast<VoidTwoArg_t>(base + RVA_SNAPSHOT_SAVE);

        buf = gameNew(SNAPSHOT_SIZE);
        if (!buf) return nullptr;
        ctor(buf);
        initBufs(nullptr, buf);
        saveFn(g_dummyMgr, buf);
        return buf;
    } __except (
        *outExcCode = GetExceptionCode(),
        *outFaultRva = (GetExceptionInformation()->ExceptionRecord->ExceptionAddress
            ? reinterpret_cast<uintptr_t>(GetExceptionInformation()->ExceptionRecord->ExceptionAddress) - base
            : 0),
        EXCEPTION_EXECUTE_HANDLER
    ) {
        return nullptr;
    }
}

bool LoadSnapshotSEH(uintptr_t base, void* snap, bool doReplayCleanup, DWORD* outExcCode, uintptr_t* outFaultRva) {
    __try {
        void** players = reinterpret_cast<void**>(base + RVA_PLAYERS_ARRAY);
        uint8_t preRage0 = players[0] ? *(reinterpret_cast<uint8_t*>(players[0]) + 0x781) : 0;
        uint8_t preRage1 = players[1] ? *(reinterpret_cast<uint8_t*>(players[1]) + 0x781) : 0;

        // Clear sparks, dust and debris first, so they don't carry over into the loaded state.
        auto getFx   = reinterpret_cast<VoidPtrNoArg_t>(base + RVA_GET_FX_MGR);
        auto fxReset = reinterpret_cast<VoidOneArg_t>(base + RVA_FX_RESET);
        if (void* fx = getFx()) fxReset(fx);

        if (doReplayCleanup) {
            auto getSnd = reinterpret_cast<VoidPtrNoArg_t>(base + RVA_GET_SOUND_MGR);
            if (void* snd = getSnd()) {
                void** vtbl = *reinterpret_cast<void***>(snd);
                if (vtbl && vtbl[0x70 / 8]) reinterpret_cast<VoidOneArg_t>(vtbl[0x70 / 8])(snd);
                if (vtbl && vtbl[0x08 / 8]) reinterpret_cast<SoundResetArg_t>(vtbl[0x08 / 8])(snd, 0x20B);
            }

            auto getSys1 = reinterpret_cast<VoidPtrNoArg_t>(base + RVA_GET_SYS1);
            if (void* s1 = getSys1()) {
                void** vtbl = *reinterpret_cast<void***>(s1);
                if (vtbl && vtbl[0x220 / 8]) reinterpret_cast<VoidOneArg_t>(vtbl[0x220 / 8])(s1);
            }

            auto getSys2 = reinterpret_cast<VoidPtrNoArg_t>(base + RVA_GET_SYS2);
            if (void* s2 = getSys2()) {
                void** vtbl = *reinterpret_cast<void***>(s2);
                if (vtbl && vtbl[0x1C8 / 8]) reinterpret_cast<VoidOneArg_t>(vtbl[0x1C8 / 8])(s2);
            }
        }

        auto loadFn = reinterpret_cast<VoidTwoArg_t>(base + RVA_SNAPSHOT_LOAD);
        loadFn(g_dummyMgr, snap);

        if (doReplayCleanup) {
            auto rageSync = reinterpret_cast<VoidOneArg_t>(base + RVA_RAGE_SYNC);
            if (players[0] && *(reinterpret_cast<uint8_t*>(players[0]) + 0x781) != preRage0) {
                rageSync(players[0]);
            }
            if (players[1] && *(reinterpret_cast<uint8_t*>(players[1]) + 0x781) != preRage1) {
                rageSync(players[1]);
            }
        }
        return true;
    } __except (
        *outExcCode = GetExceptionCode(),
        *outFaultRva = (GetExceptionInformation()->ExceptionRecord->ExceptionAddress
            ? reinterpret_cast<uintptr_t>(GetExceptionInformation()->ExceptionRecord->ExceptionAddress) - base
            : 0),
        EXCEPTION_EXECUTE_HANDLER
    ) {
        return false;
    }
}

// Yes: the held save becomes the saved state.
void KeepPending() {
    void* oldSnap = g_slot.snapshot;
    g_slot = g_pending;
    g_pending = SavedSlot{};
    DWORD exc = 0;
    if (oldSnap) DestroySnapshotSEH(t7plus::g_base, oldSnap, &exc);
    t7plus::Log("[Savestate] SAVE OK: snap=%p frame=%u stageId=%d p1Char=%d p2Char=%d",
                g_slot.snapshot, g_slot.savedFrame, g_slot.stageId, g_slot.p1CharId, g_slot.p2CharId);
}

// No: as if the button was never pressed. The earlier saved state (if any) was never touched.
void DropPending(const char* reason) {
    save_prompt::Close(reason);
    if (!g_pending.snapshot) return;
    DWORD exc = 0;
    DestroySnapshotSEH(t7plus::g_base, g_pending.snapshot, &exc);
    g_pending = SavedSlot{};
    t7plus::RestoreStageLightSnapshot();
    t7plus::Log("[Savestate] new save thrown away (%s), earlier save %s", reason, g_slot.snapshot ? "kept" : "none");
}

bool SameMatch(const SavedSlot& s, int stageId, void* stageSubMgr, void* p1, void* p2, int c1, int c2) {
    return s.stageId == stageId && s.stageSubMgr == stageSubMgr && s.p1Ptr == p1 && s.p2Ptr == p2 &&
           s.p1CharId == c1 && s.p2CharId == c2;
}

void InvalidateSavedSlot(const char* reason) {
    DropPending(reason);
    if (!g_slot.snapshot) return;
    DWORD exc = 0;
    bool ok = DestroySnapshotSEH(t7plus::g_base, g_slot.snapshot, &exc);
    t7plus::Log("[Savestate] Cleared slot (%s) ok=%d exc=0x%08X", reason, ok ? 1 : 0, exc);
    g_slot = SavedSlot{};
}

void PollController(bool& savePressed, bool& loadPressed) {
    uint32_t btns = savestate::QueryPlayerButtons();
    const uint32_t edge = btns & ~g_prevBtns;
    g_prevBtns = btns;
    if (practice_binds::Capturing() || save_prompt::IsOpen()) return;                  // a button is being picked in the pause menu
    savePressed = practice_binds::Pressed(practice_binds::SAVE, btns, edge);
    loadPressed = practice_binds::Pressed(practice_binds::LOAD, btns, edge);
}

void __fastcall Hook_BattleTeardown() {
    t7plus::SetPracticeDestructibleShield(false);
    InvalidateSavedSlot("battle/stage teardown");
    t7plus::ClearStageTracking();
    if (!online_rematch::IsInPlaceRematchActive()) {
        steam_p2p::OnBattleTeardown();
        online_rematch::OnBattleTeardown();
    }
    boot_and_menu::OnBattleTeardown();
    g_lastPlayersReady = false;
    g_origBattleTeardown();
}

void __fastcall Hook_BattleTick(uint8_t bAdvanceSim, float deltaTime) {
    ++g_tickCount;
    g_lastTickMs = GetTickCount64();

    // Our messages to the other PC (Steam P2P channel 77) are read here, on the game thread.
    steam_p2p::Tick();

    int stageId = -1;
    int mode = QueryModeAndStageSEH(t7plus::g_base, &stageId);

    // Enforce Local Latency Reduction ([BattleBridge+0x4F4]: 1 -> 0 offline, always stock online)
    t7plus::ApplyLocalLatencyReduction(mode == 4, steam_p2p::PeerHasT7Plus(), "BattleTick");
    t7plus::LogOnlineDelayParts(mode == 4);
    frame_timing::OnBattleTick(bAdvanceSim, deltaTime, mode, stageId);

    if (mode != g_lastLoggedMode) {
        t7plus::Log("[Core] GameMode changed: %d -> %d (Practice=%s, stageId=%d)",
                    g_lastLoggedMode, mode, (mode == 0) ? "YES" : "NO", stageId);
        g_lastLoggedMode = mode;
        if (mode != 0) {
            t7plus::SetPracticeDestructibleShield(false);
            InvalidateSavedSlot("left Practice Mode");
        }
    }
    if (stageId != g_lastLoggedStage) {
        t7plus::Log("[Core] StageId changed: %d -> %d", g_lastLoggedStage, stageId);
        g_lastLoggedStage = stageId;
        t7plus::SetPracticeDestructibleShield(false);
        InvalidateSavedSlot("stage changed");
    }

    if (mode != 0 || bAdvanceSim == 0) {
        g_origBattleTick(bAdvanceSim, deltaTime);
        return;
    }

    void* p1 = nullptr;
    void* p2 = nullptr;
    int c1 = -1, c2 = -1, phase = -1;
    uint32_t frame = 0;
    bool ready = QueryPlayersSEH(t7plus::g_base, &p1, &p2, &c1, &c2, &frame, &phase);
    void* stageSubMgr = QueryStageSubMgrSEH(t7plus::g_base);

    if (ready != g_lastPlayersReady) {
        t7plus::Log("[Savestate] Practice ready=%d p1=%p(char=%d) p2=%p(char=%d) stageId=%d frame=%u",
                    ready ? 1 : 0, p1, c1, p2, c2, stageId, frame);
        g_lastPlayersReady = ready;
        t7plus::SetPracticeDestructibleShield(ready);
        if (!ready) {
            InvalidateSavedSlot("players inactive / loading");
        }
    }

    if (!ready) {
        g_origBattleTick(bAdvanceSim, deltaTime);
        return;
    }

    if ((g_slot.snapshot && !SameMatch(g_slot, stageId, stageSubMgr, p1, p2, c1, c2)) ||
        (g_pending.snapshot && !SameMatch(g_pending, stageId, stageSubMgr, p1, p2, c1, c2))) {
        InvalidateSavedSlot("stage/character/match changed");
    }

    bool savePressed = false, loadPressed = false;
    PollController(savePressed, loadPressed);

    // "Save State?" is up: no fight frame runs until it is answered, then the fight goes on with this very frame
    if (g_pending.snapshot) {
        const save_prompt::Answer a = save_prompt::Frame();
        if (a == save_prompt::Answer::Waiting) return;
        if (a == save_prompt::Answer::Yes) { save_prompt::Close("Yes"); KeepPending(); }
        else DropPending("No");
        wall_reset::HideAnswerButton();                       // the Cross / Circle of the answer is no attack
        savePressed = loadPressed = false;
    }

    if (loadPressed && g_slot.snapshot) {
        int preSeq = t7plus::QueryStageSequenceId();
        bool hadDamage = t7plus::HasDestructibleDamageSinceSave();
        DWORD exc = 0;
        uintptr_t faultRva = 0;
        bool ok = LoadSnapshotSEH(t7plus::g_base, g_slot.snapshot, t7plus::g_cfg.replayCleanup, &exc, &faultRva);
        if (ok) {
            int postSeq = t7plus::QueryStageSequenceId();
            if (postSeq >= 0 && (preSeq != postSeq || hadDamage)) {
                t7plus::SyncStageVisualsToSequenceId(preSeq, postSeq, hadDamage);
            }
            t7plus::Log("[Savestate] LOAD OK: savedFrame=%u (from frame=%u, stageId=%d, seq=%d->%d, dmg=%d)",
                        g_slot.savedFrame, frame, stageId, preSeq, postSeq, hadDamage ? 1 : 0);
        } else {
            t7plus::Log("[Savestate] LOAD FAILED: exc=0x%08X faultRva=0x%llX", exc, static_cast<unsigned long long>(faultRva));
        }
    }

    g_origBattleTick(bAdvanceSim, deltaTime);

    // Practice: lift the black loading screen on the first real frame, once fighters and camera are in place.
    boot_and_menu::OnBattleTickAfter(bAdvanceSim);

    if (savePressed) {
        DWORD exc = 0;
        uintptr_t faultRva = 0;
        void* newSnap = CreateAndSaveSnapshotSEH(t7plus::g_base, &exc, &faultRva);
        if (newSnap) {
            g_pending.snapshot    = newSnap;
            g_pending.p1Ptr       = p1;
            g_pending.p2Ptr       = p2;
            g_pending.stageSubMgr = stageSubMgr;
            g_pending.stageId     = stageId;
            g_pending.p1CharId    = c1;
            g_pending.p2CharId    = c2;
            g_pending.savedFrame  = frame;
            const bool ask = t7plus::g_cfg.savePrompt;
            if (ask) { t7plus::StashStageLightSnapshot(); punish_game::CloseMessage(); }   // the box shares its artwork with that message
            t7plus::CaptureStageLightSnapshot();
            if (ask && save_prompt::Open())
                t7plus::Log("[Savestate] saved at frame %u, asking Save State?", frame);
            else {
                if (ask) t7plus::Log("[Savestate] the game's own box is up: saved without asking");
                KeepPending();
            }
        } else {
            t7plus::Log("[Savestate] SAVE FAILED: exc=0x%08X faultRva=0x%llX", exc, static_cast<unsigned long long>(faultRva));
        }
    }
}

void LoadXInputFallback() {
    HMODULE h = GetModuleHandleA("xinput1_3.dll");
    if (!h) h = LoadLibraryA("xinput1_3.dll");
    if (!h) h = LoadLibraryA("xinput1_4.dll");
    if (h) {
        g_xinputFallback = reinterpret_cast<XInputGetState_t>(GetProcAddress(h, "XInputGetState"));
    }
}

} // namespace

namespace savestate {

int QueryGameMode() {
    int stageId = -1;
    return QueryModeAndStageSEH(t7plus::g_base, &stageId);
}

// The coroutine wait hook also runs when the fight does not: never leave the box behind once the fight is gone for good
void OnWaitFrames() {
    static uint64_t since = 0;
    if (!g_pending.snapshot) { since = 0; return; }
    const uint64_t now = GetTickCount64();
    if (now - g_lastTickMs < 500) { since = 0; return; }
    if (!since) since = now;                                  // one long hitch is not enough
    else if (now - since > 1000) { since = 0; DropPending("the fight stopped"); }
}

uint32_t QueryPadButtons() { return QueryUnifiedButtonsSEH(t7plus::g_base); }
uint32_t QueryPlayerButtons() { return practice_binds::PlayerButtons(QueryPadButtons()); }

int QueryCurrentStageId() {
    int stageId = -1;
    QueryModeAndStageSEH(t7plus::g_base, &stageId);
    return stageId;
}

void Initialize(HMODULE /*selfModule*/) {
    const uint8_t expectedTick[8] = { 0x48, 0x83, 0xEC, 0x58, 0x84, 0xC9, 0x0F, 0x84 };
    const uint8_t* targetTick = reinterpret_cast<const uint8_t*>(t7plus::g_base + RVA_BATTLE_TICK);
    if (std::memcmp(targetTick, expectedTick, sizeof(expectedTick)) != 0) {
        t7plus::Log("[Savestate] ABORT: BattleTick bytes mismatch!");
        return;
    }

    const uint8_t expectedTd[10] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10 };
    const uint8_t* targetTd = reinterpret_cast<const uint8_t*>(t7plus::g_base + RVA_BATTLE_TEARDOWN);
    bool canHookTeardown = (std::memcmp(targetTd, expectedTd, sizeof(expectedTd)) == 0);

    LoadXInputFallback();

    MH_STATUS st = MH_CreateHook(
        reinterpret_cast<LPVOID>(t7plus::g_base + RVA_BATTLE_TICK),
        reinterpret_cast<LPVOID>(&Hook_BattleTick),
        reinterpret_cast<LPVOID*>(&g_origBattleTick)
    );
    if (st != MH_OK) {
        t7plus::Log("[Savestate] MH_CreateHook(BattleTick) failed: %d", static_cast<int>(st));
        return;
    }
    if (canHookTeardown) {
        MH_CreateHook(
            reinterpret_cast<LPVOID>(t7plus::g_base + RVA_BATTLE_TEARDOWN),
            reinterpret_cast<LPVOID>(&Hook_BattleTeardown),
            reinterpret_cast<LPVOID*>(&g_origBattleTeardown)
        );
    }

    t7plus::Log("[Savestate] Hooks created (BattleTick=0x%llX, BattleTeardown=%s).",
                static_cast<unsigned long long>(t7plus::g_base + RVA_BATTLE_TICK),
                g_origBattleTeardown ? "HOOKED" : "OFF");
}

void Shutdown() {
    t7plus::Log("[Savestate] Total BattleTicks observed: %llu",
                static_cast<unsigned long long>(g_tickCount));
}

} // namespace savestate
