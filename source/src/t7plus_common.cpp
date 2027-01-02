// Settings, log and shared helpers, plus the delay and rollback changes. In this order:
//   1. reading and writing t7plus.ini, the log, our own menu texts
//   2. input delay, offline and online
//   3. the longer rollback window, a steadier ping reading, and frame sync between the two PCs
//   4. putting the stage back (floors, walls, props, lights) for save states and fast restarts
#include "t7plus_common.h"
#include "t7plus_version.h"
#include "steam_p2p.h"
#include "t7plus_addon_api.h"
#include "rollback_log.h"

#include <MinHook.h>
#include <intrin.h>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <share.h>

namespace t7plus {

uintptr_t g_base = 0;
Config    g_cfg{};

namespace {
constexpr uintptr_t RVA_PLAYERS_ARRAY         = 0x034E9970;
constexpr uintptr_t RVA_GAME_INSTANCE_PTR     = 0x034CE030;
constexpr uintptr_t RVA_STAGE_CTRL_VTABLE     = 0x027AEF88;
constexpr uintptr_t RVA_STOP_STAGE_DRAMAS     = 0x002DEF60; // Stops active TekkenDramaActor matinees/particles (OnDramaEnd)
constexpr uintptr_t RVA_SET_STAGE_SEQ_ID      = 0x002DFD70; // Sets [stageCtrl + 0xC0] = targetSeq (needed for FloorHit / FloorBroken / particles)
constexpr uintptr_t RVA_SET_STAGE_SEQ_ALT     = 0x002E1DD0; // Sets [stageCtrl + 0x10] = targetSeq (called by 0x75F5EC)
constexpr uintptr_t RVA_ON_REPLAY_RELOADED    = 0x002E03F0; // Fires OnReplayReloadedStage(now_stageSequenceId, last_stageSequenceId)
constexpr uintptr_t RVA_RESET_GIMMICK_FLAGS   = 0x002E1760;
constexpr uintptr_t RVA_RESYNC_STAGE_WEATHER  = 0x002E1860; // Fires ResyncStageWeather()
constexpr uintptr_t RVA_SYNC_STAGE_GIMMICKS   = 0x002E18A0;
constexpr uintptr_t RVA_WEAKPTR_IS_VALID      = 0x009449D0;
constexpr uintptr_t RVA_WEAKPTR_GET           = 0x00944890;
constexpr uintptr_t RVA_GET_FLOOR_SEQ_ID      = 0x00259030; // [actor + 0x390]
constexpr uintptr_t RVA_GET_RELATED_SEQ_ID    = 0x00259040; // [actor + 0x394]
constexpr uintptr_t RVA_FNAME_CTOR            = 0x00867350; // void FName::FName(uint64_t* out, const wchar_t* str, int findType)
constexpr uintptr_t RVA_FMEMORY_FREE          = 0x007CD730; // void FMemory::Free(void* ptr)
constexpr uintptr_t RVA_FIND_FUNC_BY_NAME     = 0x008D5200; // void* UClass::FindFunctionByName(void* ucls, uint64_t fname, int bIncludeSuper)
constexpr uintptr_t RVA_GUOBJECT_ARRAY_PTR    = 0x03693560; // FUObjectItem* Objects (stride 0x18)
constexpr uintptr_t RVA_GUOBJECT_ARRAY_NUM    = 0x0369356C; // int32_t NumElements

constexpr uintptr_t RVA_DESTR_COMP_CLASS_PTR  = 0x0379E640; // UClass* UDestructibleComponent::StaticClass()
constexpr uintptr_t RVA_DESTR_ACTOR_CLASS_PTR = 0x0379DD08; // UClass* ADestructibleActor::StaticClass()
constexpr uintptr_t RVA_STATIC_MESH_ACT_CLS   = 0x0379E320; // UClass* AStaticMeshActor::StaticClass()
constexpr uintptr_t RVA_MATINEE_CLASS_PTR     = 0x0379DE88; // UClass* AMatineeActor::StaticClass()
constexpr uintptr_t RVA_PPV_CLASS_PTR         = 0x0379DBA0; // UClass* APostProcessVolume::StaticClass()
constexpr uintptr_t RVA_PARTICLE_CLASS_PTR    = 0x0379E768; // UClass* UParticleSystemComponent::StaticClass()
constexpr uintptr_t RVA_LIGHT_COMP_CLASS_PTR  = 0x0379DE30; // UClass* ULightComponent::StaticClass()
constexpr uintptr_t RVA_SKY_COMP_CLASS_PTR    = 0x0379E5C0; // UClass* USkyLightComponent::StaticClass()

constexpr uintptr_t RVA_APPLY_DAMAGE          = 0x013F9AC0; // UDestructibleComponent::ApplyDamage
constexpr uintptr_t RVA_LOC_LOOKUP            = 0x00333F70; // const char*(a, const std::string* key, lang, map)
constexpr uintptr_t RVA_BATTLE_BRIDGE_PTR     = 0x034CE030; // BattleBridge* singleton (+0x4F4 = offline input delay, default 1)
constexpr uintptr_t RVA_SET_OFFLINE_DELAY     = 0x00261410; // void SetOfflineDelay(BattleBridge*, uint32_t delay)
constexpr uintptr_t OFF_BB_OFFLINE_DELAY      = 0x4F4;
constexpr uintptr_t RVA_APPLY_RADIUS_DAMAGE   = 0x013F9BB0; // UDestructibleComponent::ApplyRadiusDamage
constexpr uintptr_t RVA_EXEC_FIRE_IMPULSE     = 0x019F7300; // URadialForceComponent::execFireImpulse
constexpr uintptr_t RVA_ACTOR_DESTROY         = 0x012A9D20; // bool AActor::Destroy(bool bNetForce, bool bShouldModifyLevel)
constexpr uintptr_t RVA_ACTOR_SET_HIDDEN      = 0x012C14F0; // void AActor::SetActorHiddenInGame(bool bNewHidden)
constexpr uintptr_t RVA_ACTOR_SET_COLLISION   = 0x012C1400; // void AActor::SetActorEnableCollision(bool bEnable)
constexpr uintptr_t RVA_MATINEE_SET_POS       = 0x0152E0B0; // void AMatineeActor::SetPosition(float pos, bool bJump)
constexpr uintptr_t RVA_GET_DESTR_MESH        = 0x01403A00; // UDestructibleMesh* GetDestructibleMesh(comp)
constexpr uintptr_t RVA_SET_DESTR_MESH        = 0x014131F0; // void SetDestructibleMesh(comp, mesh)
constexpr uintptr_t RVA_LIGHT_SET_INTENSITY   = 0x01413740; // void ULightComponent::SetIntensity(float)
constexpr uintptr_t RVA_LIGHT_SET_COLOR       = 0x01413A90; // void ULightComponent::SetLightColor(const FLinearColor*, bool bSRGB)
constexpr uintptr_t RVA_SKY_SET_INTENSITY     = 0x0143A2B0; // void USkyLightComponent::SetIntensity(float)
constexpr uintptr_t RVA_SKY_SET_COLOR         = 0x0143A300; // void USkyLightComponent::SetLightColor(const FLinearColor*)
constexpr uint32_t  EXPECTED_TIMESTAMP        = 0x63EB1C19;

struct FLinearColor {
    float r, g, b, a;
};

struct TrackedObj {
    void*   obj;
    int32_t objIndex;
};

struct SavedDestrActorState {
    void*   actor;
    int32_t objIndex;
    uint8_t hidden;
    uint8_t colEnabled;
};

struct SavedMatineeState {
    void*   actor;
    int32_t objIndex;
    float   interpPos;
    uint8_t isPlaying;
};

struct SavedLightState {
    void*    comp;
    int32_t  objIndex;
    void*    owner;
    int32_t  ownerIdx;
    bool     isSkyLight;
    float    intensity;
    uint32_t colorBGRA;
    uint8_t  visible;
    uint8_t  ownerHidden;
};

struct SavedPPVState {
    void*   actor;
    int32_t objIndex;
    float   priority;
    float   blendWeight;
    uint8_t enabled;
    uint8_t hidden;
};

constexpr int MAX_DAMAGED_DESTR   = 256;
constexpr int MAX_SHIELDED_ACTORS = 512;
constexpr int MAX_SAVED_DESTR_ACT = 512;
constexpr int MAX_SAVED_MATINEES  = 128;
constexpr int MAX_SAVED_LIGHTS    = 256;
constexpr int MAX_SAVED_PPVS      = 64;
constexpr int MAX_SAVED_PARTICLES = 512;

TrackedObj           g_damagedDestr[MAX_DAMAGED_DESTR]{};
int                  g_damagedDestrCount      = 0;
int                  g_savedDamagedDestrCount = 0;

TrackedObj           g_shieldedActors[MAX_SHIELDED_ACTORS]{};
int                  g_shieldedActorsCount      = 0;
int                  g_savedShieldedActorsCount = 0;
bool                 g_practiceShieldActive     = false;
uint32_t             g_impulseEventsCount       = 0;
uint32_t             g_savedImpulseEventsCount  = 0;

SavedDestrActorState g_savedDestrActors[MAX_SAVED_DESTR_ACT]{};
int                  g_savedDestrActorCount = 0;

SavedMatineeState    g_savedMatinees[MAX_SAVED_MATINEES]{};
int                  g_savedMatineeCount = 0;

SavedLightState      g_savedLights[MAX_SAVED_LIGHTS]{};
int                  g_savedLightCount = 0;

SavedPPVState        g_savedPPVs[MAX_SAVED_PPVS]{};
int                  g_savedPPVCount = 0;

void*                g_savedParticles[MAX_SAVED_PARTICLES]{};
int                  g_savedParticleCount = 0;

using ApplyDamage_t       = void(__fastcall*)(void* comp, float damage, const void* hitLoc, const void* impulseDir, float impulseStr);
using ApplyRadiusDamage_t = void(__fastcall*)(void* comp, float baseDamage, const void* hurtOrigin, float radius, float impulseStr, uint8_t bFullDamage);
using ExecFireImpulse_t   = void(__fastcall*)(void* context, void* stack, void* result);
using ActorDestroy_t      = uint8_t(__fastcall*)(void* actor, uint8_t bNetForce, uint8_t bShouldModifyLevel);
using SetActorHidden_t    = void(__fastcall*)(void* actor, uint8_t bNewHidden);
using SetActorCol_t       = void(__fastcall*)(void* actor, uint8_t bEnable);
using ProcessEvent_t      = void(__fastcall*)(void* uobj, void* ufunc, void* params);

ApplyDamage_t       g_origApplyDamage       = nullptr;
ApplyRadiusDamage_t g_origApplyRadiusDamage = nullptr;
ExecFireImpulse_t   g_origExecFireImpulse   = nullptr;
ActorDestroy_t      g_origActorDestroy      = nullptr;

bool IsUObjectAlive(void* obj, int32_t expectedIdx) {
    if (!obj || expectedIdx < 0) return false;
    uint8_t* objItems = *reinterpret_cast<uint8_t**>(g_base + RVA_GUOBJECT_ARRAY_PTR);
    int32_t  numObjs  = *reinterpret_cast<int32_t*>(g_base + RVA_GUOBJECT_ARRAY_NUM);
    if (!objItems || expectedIdx >= numObjs) return false;
    uint8_t* item = objItems + static_cast<size_t>(expectedIdx) * 0x18;
    if (*reinterpret_cast<void**>(item) != obj) return false;
    uint32_t internalFlags = *reinterpret_cast<uint32_t*>(item + 0x08);
    if ((internalFlags & 0x30000000u) != 0) return false; // PendingKill or Unreachable
    return true;
}

bool IsUObjectOfClass(uint8_t* uobj, uint8_t* targetCls) {
    if (!uobj || !targetCls) return false;
    uint8_t* cls = *reinterpret_cast<uint8_t**>(uobj + 0x10);
    if (!cls) return false;
    uint8_t* targetBase = targetCls + 0x88;
    int32_t  targetIdx  = *reinterpret_cast<int32_t*>(targetBase + 0x08);
    if (targetIdx > *reinterpret_cast<int32_t*>(cls + 0x90)) return false;
    void** bases = *reinterpret_cast<void***>(cls + 0x88);
    return bases && bases[targetIdx] == targetBase;
}

uint64_t FindFName(const wchar_t* str) {
    using FNameCtor_t = void(__fastcall*)(uint64_t* out, const wchar_t* s, int findType);
    uint64_t fn = 0;
    reinterpret_cast<FNameCtor_t>(g_base + RVA_FNAME_CTOR)(&fn, str, 0); // 0 = FNAME_Find (never allocates)
    return fn;
}

void* FindFunctionSilent(void* uobj, const wchar_t* funcName) {
    if (!uobj) return nullptr;
    uint64_t fn = FindFName(funcName);
    if (fn == 0) return nullptr;
    void* cls = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(uobj) + 0x10);
    if (!cls) return nullptr;
    using FindFuncByName_t = void*(__fastcall*)(void* ucls, uint64_t fname, int bIncludeSuper);
    return reinterpret_cast<FindFuncByName_t>(g_base + RVA_FIND_FUNC_BY_NAME)(cls, fn, 1);
}

int32_t FindPropertyOffset(void* ustruct, const wchar_t* propName) {
    if (!ustruct) return -1;
    uint64_t targetFn = FindFName(propName);
    if (targetFn == 0) return -1;
    for (uint8_t* s = reinterpret_cast<uint8_t*>(ustruct); s; s = *reinterpret_cast<uint8_t**>(s + 0x30)) {
        for (uint8_t* f = *reinterpret_cast<uint8_t**>(s + 0x38); f; f = *reinterpret_cast<uint8_t**>(f + 0x28)) {
            if (*reinterpret_cast<uint64_t*>(f + 0x18) == targetFn) {
                int32_t off = *reinterpret_cast<int32_t*>(f + 0x50);
                if (off >= 0 && off < 0x4000) return off;
                return -1;
            }
        }
    }
    return -1;
}

void CallProcessEvent(void* uobj, void* ufunc, void* params) {
    if (!uobj || !ufunc) return;
    void** vtbl = *reinterpret_cast<void***>(uobj);
    if (vtbl && vtbl[0x1B8 / 8]) {
        reinterpret_cast<ProcessEvent_t>(vtbl[0x1B8 / 8])(uobj, ufunc, params);
    }
}

void RecordDamagedDestructible(void* comp) {
    if (!comp) return;
    __try {
        int32_t idx = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(comp) + 0x0C);
        for (int i = 0; i < g_damagedDestrCount; ++i) {
            if (g_damagedDestr[i].obj == comp) return;
        }
        if (g_damagedDestrCount < MAX_DAMAGED_DESTR) {
            g_damagedDestr[g_damagedDestrCount++] = { comp, idx };
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void RecordShieldedActor(void* actor) {
    if (!actor) return;
    __try {
        int32_t idx = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(actor) + 0x0C);
        for (int i = 0; i < g_shieldedActorsCount; ++i) {
            if (g_shieldedActors[i].obj == actor) return;
        }
        if (g_shieldedActorsCount < MAX_SHIELDED_ACTORS) {
            g_shieldedActors[g_shieldedActorsCount++] = { actor, idx };
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __fastcall Hook_ApplyDamage(void* comp, float damage, const void* hitLoc, const void* impulseDir, float impulseStr) {
    RecordDamagedDestructible(comp);
    g_origApplyDamage(comp, damage, hitLoc, impulseDir, impulseStr);
}

void __fastcall Hook_ApplyRadiusDamage(void* comp, float baseDamage, const void* hurtOrigin, float radius, float impulseStr, uint8_t bFullDamage) {
    RecordDamagedDestructible(comp);
    g_origApplyRadiusDamage(comp, baseDamage, hurtOrigin, radius, impulseStr, bFullDamage);
}

void __fastcall Hook_ExecFireImpulse(void* context, void* stack, void* result) {
    ++g_impulseEventsCount;
    g_origExecFireImpulse(context, stack, result);
}

bool TryShieldDestructibleDestroySEH(void* actor, uint8_t bNetForce, uint8_t bShouldModifyLevel) {
    if (!g_practiceShieldActive || !actor) return false;
    // Blueprint K2_DestroyActor always calls AActor::Destroy(false, true)
    if (bNetForce != 0 || bShouldModifyLevel != 1) return false;
    __try {
        uint8_t* uactor        = reinterpret_cast<uint8_t*>(actor);
        uint8_t* destrActorCls = *reinterpret_cast<uint8_t**>(g_base + RVA_DESTR_ACTOR_CLASS_PTR);
        uint8_t* smActorCls    = *reinterpret_cast<uint8_t**>(g_base + RVA_STATIC_MESH_ACT_CLS);
        bool isDestr = destrActorCls && IsUObjectOfClass(uactor, destrActorCls);
        bool isSM    = !isDestr && smActorCls && IsUObjectOfClass(uactor, smActorCls);
        if (!isDestr && !isSM) return false;

        // Practice: breakable floors, walls and props are not deleted for good when they break.
        // They are hidden and lose their collision instead. It looks the same, but a save state can bring them back.
        RecordShieldedActor(actor);
        reinterpret_cast<SetActorHidden_t>(g_base + RVA_ACTOR_SET_HIDDEN)(actor, 1);
        reinterpret_cast<SetActorCol_t>(g_base + RVA_ACTOR_SET_COLLISION)(actor, 0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uint8_t __fastcall Hook_ActorDestroy(void* actor, uint8_t bNetForce, uint8_t bShouldModifyLevel) {
    if (TryShieldDestructibleDestroySEH(actor, bNetForce, bShouldModifyLevel)) {
        return 1;
    }
    return g_origActorDestroy(actor, bNetForce, bShouldModifyLevel);
}

FILE*            g_logFile   = nullptr;
CRITICAL_SECTION g_logCs{};
bool             g_logCsInit = false;
std::wstring     g_iniPath;

struct MsvcString {
    union {
        char        buf[16];
        const char* ptr;
    };
    size_t size;
    size_t cap;
};

using LocLookup_t = const char*(__fastcall*)(void* a, const void* keyStr, int lang, void* map);
LocLookup_t   g_origLocLookup = nullptr;
LocProviderFn g_locProviders[8]{};
int           g_locProviderCount = 0;

const char* __fastcall Hook_SharedLocLookup(void* a, const void* keyStr, int lang, void* map) {
    if (keyStr) {
        __try {
            // 0x00333F70 takes a const std::string* (MSVC x64 SSO layout: cap >= 16 -> heap ptr at +0x00).
            const auto* ms = reinterpret_cast<const MsvcString*>(keyStr);
            if (ms->size >= 4 && ms->size < 256) {
                const char* key = (ms->cap >= 16) ? ms->ptr : ms->buf;
                if (key && key[0] == 't' && key[1] == '7' && key[2] == 'p' && key[3] == '_') {
                    for (int i = 0; i < g_locProviderCount; ++i) {
                        if (g_locProviders[i]) {
                            if (const char* s = g_locProviders[i](key)) return s;
                        }
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return g_origLocLookup(a, keyStr, lang, map);
}

} // namespace

void SetVanillaNetcode(bool on) {
    g_cfg.vanillaNetcode       = on;
    g_cfg.onlineBaseDelayZero  = !on;
    g_cfg.onlineRollbackFrames = on ? 0 : 6;
}

namespace {

void LoadOrCreateIni(const std::wstring& dir) {
    std::wstring iniPath = dir + L"\\t7plus.ini";
    g_iniPath = iniPath;
    if (GetFileAttributesW(iniPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        FILE* f = nullptr;
        if (_wfopen_s(&f, iniPath.c_str(), L"w") == 0 && f) {
            fprintf(f,
                "; Tekken 7+ Configuration\n"
                "[PracticeSavestate]\n"
                "; Button masks: R3=0x0080 (Save), L3=0x0040 (Load), Back=0x0020, LB=0x0100, RB=0x0200\n"
                "SaveGamepadMask=0x0080\n"
                "LoadGamepadMask=0x0040\n"
                "; 1 = ask Save State? Yes / No when you save (also in the practice menu: T7+ Practice Settings)\n"
                "SavePrompt=0\n"
                "; 0 = pure rollback LoadSnapshot, 1 = also run Replay Rewind VFX/audio cleanup\n"
                "ReplayCleanup=0\n"
                "\n"
                "[Rematch]\n"
                "; Auto-activates online ONLY when opponent is also running Tekken 7+ (100%% vanilla-safe otherwise)\n"
                "OnlineInstantRematch=1\n"
                "; 1 = bypass 14.3s Steam lobby rematch polling via direct P2P channel 77, 0 = wait for lobby IDLE\n"
                "FastLobbySkip=1\n"
                "; 1 = skip 5.6s RTT re-measurement loop on rematch (reuses live RTT from match 1)\n"
                "SkipRttProbeOnRematch=1\n"
                "; 1 = skip ReloadStreamLevel on rematch when no floor/wall/balcony broke (works offline & online)\n"
                "SmartStageReset=1\n"
                "; 1 = online rematch keeps the match-1 HUD (portraits/names/rank) instead of rebuilding it (fixes Ranked crash + swapped portraits)\n"
                "RematchKeepHud=1\n"
                "; 1 = Lobby rematch prompt also offers 'Random Stage' and 'Character Select' (only when opponent has Tekken 7+ v2.0+)\n"
                "RematchOptions=1\n"
                "; Stage IDs Random Stage may pick, e.g. 0,1,2,5 (empty = every normal selectable stage incl. DLC; IDs/names are written to t7plus.log)\n"
                "RandomStagePool=\n"
                "; Offline VS 'Rematch - Random Stage' button: -1 = random from the pool above, or a stage ID to always load (testing)\n"
                "VsRandomStageForce=-1\n"
                "; Same for the online lobby Random Stage (testing; set the same value on BOTH PCs)\n"
                "OnlineRandomStageForce=-1\n"
                "\n"
                "[BootAndMenu]\n"
                "; 1 = skip logo movies & legal screens and auto-advance past Title Screen to Main Menu (keeps custom Splash.bmp)\n"
                "FastBootSkip=1\n"
                "; 1 = clean Main Menu (Online, VS Battle, Practice, Replays, Customization, Options, Exit Game)\n"
                "CleanMainMenu=1\n"
                "; 1 = skip 'GET READY FOR THE NEXT BATTLE' screen when loading into Practice Mode\n"
                "SkipPracticeVsScreen=1\n"
                "; 1 = black screen while Practice loads (0 = off, try this if Practice stays black)\n"
                "PracticeBlackScreen=1\n"
                "; 1 = hide all NEW badges in Customization (and on the main menu Customization entry)\n"
                "HideNewMarks=1\n"
                "; 1 = hide the main menu news panel (bottom right) and its L2/R2/Square controls\n"
                "HideNews=1\n"
                "; 1 = press Start / Options in an online lobby to open Controller Setup (before you confirm)\n"
                "LobbyControllerSetup=1\n"
                "; 1 = offline VS: skip the GET READY FOR THE NEXT BATTLE movie (portraits + loading kept)\n"
                "FastVsLoading=1\n"
                "; 1 = same fast loading screen online (only when the opponent also has Tekken 7+)\n"
                "FastOnlineLoading=1\n"
                "\n"
                "[PracticePunish]\n"
                "; 1 = Tekken 8-style Practice Mode Punish option (0 = disable)\n"
                "Enabled=1\n"
                "FinishGamepadMask=0x0020\n"
                "\n"
                "[PracticeBinds]\n"
                "; Share (0x0020) + one button, 0 = unbound. Set them in the practice menu: T7+ Practice Settings > T7+ Practice Mode Binds\n"
                "CounterHit=0x8020\n"
                "GuardAll=0x4020\n"
                "WallRight=0x0028\n"
                "WallLeft=0x0024\n"
                "SwapSides=0x0021\n"
                "LastReset=0x0022\n"
                "\n"
                "[PracticeHud]\n"
                "; Practice Mode button prompts along the bottom: 1 = shown, 0 = hidden (the buttons work either way).\n"
                "; Also in the practice menu: T7+ Practice Settings > HUD Visibility\n"
                "Restart=1\nGuardAll=1\nCounterHit=1\nWall=0\nSwapLastReset=1\nSaveState=1\nLoadState=1\n"
                "\n"
                "[Settings]\n"
                "; 1 = remove Tekken 7's hardcoded offline +1f input buffer ([BattleBridge+0x4F4]: 1 -> 0). Always stock online.\n"
                "LocalLatencyReduction=1\n"
                "; 0 = improved online delay and rollback, when both players have Tekken 7+ with this at 0\n"
                "; 1 = regular Tekken 7 online delay and rollback, for both players. Instant rematch and fast loading still work.\n"
                "VanillaNetcode=0\n"
                "; 1 = log online delay parts ([OnlineDelay] lines) when they change\n"
                "OnlineDelayLog=1\n"
            );
            fclose(f);
        }
    }

    auto readInt = [&](const wchar_t* sec, const wchar_t* key, int defVal) -> int {
        wchar_t buf[64] = {};
        GetPrivateProfileStringW(sec, key, L"", buf, 64, iniPath.c_str());
        if (buf[0] == L'\0') return defVal;
        return static_cast<int>(wcstol(buf, nullptr, 0));
    };

    g_cfg.savePadMask           = static_cast<WORD>(readInt(L"PracticeSavestate", L"SaveGamepadMask", 0x0080));
    g_cfg.loadPadMask           = static_cast<WORD>(readInt(L"PracticeSavestate", L"LoadGamepadMask", 0x0040));
    g_cfg.savePrompt            = readInt(L"PracticeSavestate", L"SavePrompt", 0) != 0;
    g_cfg.replayCleanup         = readInt(L"PracticeSavestate", L"ReplayCleanup", 0) != 0;

    g_cfg.onlineInstantRematch  = readInt(L"Rematch", L"OnlineInstantRematch", 1) != 0;
    g_cfg.fastLobbySkip         = readInt(L"Rematch", L"FastLobbySkip", 1) != 0;
    g_cfg.skipRttProbeOnRematch = readInt(L"Rematch", L"SkipRttProbeOnRematch", 1) != 0;
    g_cfg.smartStageReset       = readInt(L"Rematch", L"SmartStageReset", 1) != 0;
    g_cfg.rematchKeepHud        = readInt(L"Rematch", L"RematchKeepHud", 1) != 0;
    g_cfg.rematchOptions        = readInt(L"Rematch", L"RematchOptions", 1) != 0;
    g_cfg.vsRandomStageForce    = readInt(L"Rematch", L"VsRandomStageForce", -1);
    g_cfg.onlineRandomStageForce = readInt(L"Rematch", L"OnlineRandomStageForce", -1);
    {
        wchar_t pool[512] = {};
        GetPrivateProfileStringW(L"Rematch", L"RandomStagePool", L"", pool, 512, iniPath.c_str());
        g_cfg.randomStagePool.clear();
        for (const wchar_t* p = pool; *p; ++p) g_cfg.randomStagePool.push_back(static_cast<char>(*p & 0x7F));
    }

    g_cfg.fastBootSkip          = readInt(L"BootAndMenu", L"FastBootSkip", 1) != 0;
    g_cfg.cleanMainMenu         = readInt(L"BootAndMenu", L"CleanMainMenu", 1) != 0;
    g_cfg.skipPracticeVsScreen  = readInt(L"BootAndMenu", L"SkipPracticeVsScreen", 1) != 0;
    g_cfg.practiceBlackScreen   = readInt(L"BootAndMenu", L"PracticeBlackScreen", 1) != 0;
    // Older t7plus.ini: add the line so players can find it and change it
    wchar_t blackBuf[8] = {};
    if (GetPrivateProfileStringW(L"BootAndMenu", L"PracticeBlackScreen", L"", blackBuf, 8, iniPath.c_str()) == 0)
        WritePrivateProfileStringW(L"BootAndMenu", L"PracticeBlackScreen", L"1", iniPath.c_str());
    g_cfg.hideNewMarks          = readInt(L"BootAndMenu", L"HideNewMarks", 1) != 0;
    g_cfg.hideNews              = readInt(L"BootAndMenu", L"HideNews", 1) != 0;
    g_cfg.lobbyControllerSetup  = readInt(L"BootAndMenu", L"LobbyControllerSetup", 1) != 0;
    g_cfg.loadTimingLog         = readInt(L"BootAndMenu", L"LoadTimingLog", 0) != 0;
    g_cfg.fastVsLoading         = readInt(L"BootAndMenu", L"FastVsLoading", 1) != 0;
    g_cfg.fastOnlineLoading     = readInt(L"BootAndMenu", L"FastOnlineLoading", 1) != 0;
    g_cfg.practicePunish        = readInt(L"PracticePunish", L"Enabled", 1) != 0;
    for (int i = 0; i < kPracticeHudCount; ++i)
        g_cfg.practiceHud[i]    = readInt(L"PracticeHud", kPracticeHudKeys[i], g_cfg.practiceHud[i] ? 1 : 0) != 0;
    for (int i = 0; i < kPracticeBindCount; ++i) {                 // Share + one button, or 0 = unbound
        const int v = readInt(L"PracticeBinds", kPracticeBindKeys[i], kPracticeBindDefault[i]), btn = v & ~0x20;
        const bool ok = v == 0 || ((v & 0x20) && btn && !(btn & (btn - 1)) && (btn & ~0xCFCF) == 0);
        g_cfg.practiceBind[i]   = ok ? static_cast<WORD>(v) : kPracticeBindDefault[i];
    }
    g_cfg.punishFinishPadMask   = static_cast<WORD>(readInt(L"PracticePunish", L"FinishGamepadMask", 0x0020));
    g_cfg.localLatencyReduction = readInt(L"Settings", L"LocalLatencyReduction", 1) != 0;
    // One online setting. The old OnlineBaseDelayZero / OnlineRollbackFrames keys are ignored on purpose: older inis
    // were created with rollback 0, and the two must never be set differently.
    SetVanillaNetcode(readInt(L"Settings", L"VanillaNetcode", 0) != 0);
    g_cfg.unlockAsked           = readInt(L"Customization", L"UnlockAsked", 0) != 0;
    g_cfg.onlineFrameSync       = readInt(L"Settings", L"OnlineFrameSync", 1) != 0;
    g_cfg.onlineDelayLog        = readInt(L"Settings", L"OnlineDelayLog", 1) != 0;
    g_cfg.frameTimingLog        = readInt(L"Settings", L"FrameTimingLog", 0) != 0;
    {
        wchar_t dirBuf[MAX_PATH] = {};
        GetPrivateProfileStringW(L"Settings", L"FrameTimingDir", L"", dirBuf, MAX_PATH, iniPath.c_str());
        g_cfg.frameTimingDir = dirBuf;
    }
}

} // namespace

void SaveIniInt(const wchar_t* section, const wchar_t* key, int value) {
    if (g_iniPath.empty() || !section || !key) return;
    wchar_t buf[32] = {};
    _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%d", value);
    WritePrivateProfileStringW(section, key, buf, g_iniPath.c_str());
}

void RegisterLocProvider(LocProviderFn fn) {
    if (!fn) return;
    for (int i = 0; i < g_locProviderCount; ++i) {
        if (g_locProviders[i] == fn) return;
    }
    if (g_locProviderCount < 8) {
        g_locProviders[g_locProviderCount++] = fn;
    }
}

using SetOfflineDelay_t = void(__fastcall*)(void* battleBridge, uint32_t delay);
SetOfflineDelay_t     g_origSetOfflineDelay  = nullptr;
std::atomic<bool>     g_localLatencyActive{false};
std::atomic<uint32_t> g_lastGameOfflineDelay{1};

void __fastcall Hook_SetOfflineDelay(void* battleBridge, uint32_t delay) {
    g_lastGameOfflineDelay.store(delay, std::memory_order_relaxed);
    const bool active = g_localLatencyActive.load(std::memory_order_relaxed);
    // Only strip the normal 1 frame offline delay. Practice's own lag simulation (2 or more) is left alone.
    const uint32_t effective = (active && delay == 1u) ? 0u : delay;
    if (effective != delay) {
        Log("[Latency] SetOfflineDelay intercepted: game=%u -> applied=%u", delay, effective);
    }
    g_origSetOfflineDelay(battleBridge, effective);
}

// ---------------------------------------------------------------------------------------------
// Online input delay. Every online frame the game computes (0x262640..0x262835):
//   [BB+0x4D0] = PingTable[idx].delay + Base + WiFi
//     Base  = 1 at 0x26281B (mov r12d,1), unless the game's own override byte (net+0x1A5E5C) is set
//     idx   = first of 17 rows whose RTT threshold (ms) > [BB+0x4DC] (smoothed RTT)
//     table = 0x34392F0 (low) when cfg byte +0x985 != 0, else 0x3439220 (high); row = {rttMs, delay, col3->BB+0x4E8}
//     WiFi  = 1 when [BB+0x4C6] != 0
//   On-screen delay (0x4C0E20) = PingTable[idx].delay + WiFi  -> it never shows the Base frame.
// With Base 0 the on-screen number is the real delay. Gated on both sides advertising T7P_CAP_ONLINE_BASE0.
// ---------------------------------------------------------------------------------------------
constexpr uintptr_t RVA_ONLINE_BASE_DELAY_INSN = 0x0026281B; // 41 BC 01 00 00 00  mov r12d, 1
constexpr uintptr_t RVA_DELAY_TABLE_HIGH       = 0x03439220;
constexpr uintptr_t RVA_DELAY_TABLE_LOW        = 0x034392F0;
constexpr int       DELAY_TABLE_ROWS           = 17;
uint32_t g_onlineBaseApplied = 1;   // what the instruction currently holds
bool     g_onlineBaseChecked = false, g_onlineBaseOk = false;

void ApplyOnlineBaseDelay(bool isOnline, const char* reason) {
    uint8_t* insn = reinterpret_cast<uint8_t*>(g_base + RVA_ONLINE_BASE_DELAY_INSN);
    if (!g_onlineBaseChecked) {
        g_onlineBaseChecked = true;
        __try {
            g_onlineBaseOk = insn[0] == 0x41 && insn[1] == 0xBC && insn[3] == 0 && insn[4] == 0 && insn[5] == 0 &&
                             (insn[2] == 0 || insn[2] == 1);
        } __except (EXCEPTION_EXECUTE_HANDLER) { g_onlineBaseOk = false; }
        if (!g_onlineBaseOk) Log("[OnlineDelay] WARNING: base delay instruction at 0x%llX not as expected; feature disabled.",
                                 static_cast<unsigned long long>(RVA_ONLINE_BASE_DELAY_INSN));
    }
    if (!g_onlineBaseOk) return;

    const bool peer   = steam_p2p::PeerHasT7Plus();
    const bool peerOn = peer && (steam_p2p::GetPeerCaps() & T7P_CAP_ONLINE_BASE0) != 0;
    const uint32_t want = (isOnline && g_cfg.onlineBaseDelayZero && peerOn) ? 0u : 1u;
    if (want == g_onlineBaseApplied && insn[2] == want) return;

    DWORD oldProt = 0;
    if (!VirtualProtect(insn + 2, 1, PAGE_EXECUTE_READWRITE, &oldProt)) return;
    insn[2] = static_cast<uint8_t>(want);
    VirtualProtect(insn + 2, 1, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), insn, 6);
    Log("[OnlineDelay] Base delay %u -> %u (reason=%s, online=%d, setting=%d, peerT7Plus=%d, peerWantsBase0=%d)",
        g_onlineBaseApplied, want, reason ? reason : "?", isOnline ? 1 : 0, g_cfg.onlineBaseDelayZero ? 1 : 0,
        peer ? 1 : 0, peerOn ? 1 : 0);
    g_onlineBaseApplied = want;
}

// --- Longer online rollback ------------------------------------------------------------------
// Gate at 0x263535: the game may only run ahead while (last confirmed frame + vfunc[+0x1C0]()) >= current frame.
// We replace that ONE call with "mov eax, N". The other use of the vfunc (0x262810, intro delay) stays stock.
// The snapshot ring has 8 slots, so N is capped at 7. The HIGH ping table is lowered at the same time, because a
// longer window alone changes nothing: rollback depth = one-way time - delay. Both are restored after the match.
constexpr uintptr_t RVA_ROLLBACK_LIMIT_CALL = 0x0026353B;   // FF 92 C0 01 00 00  call [rdx+0x1C0]
constexpr uint8_t   kLimitCallStock[6] = { 0xFF, 0x92, 0xC0, 0x01, 0x00, 0x00 };
//                                  rtt <  33 50 67 83 100 117 133 150 167 183 200 217 233 250 267 283 max
constexpr uint32_t  kHighDelayStock[DELAY_TABLE_ROWS]  = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 6, 8, 10, 12 };
// Measured RTTs land on whole-frame steps (..100, 117, 133..), exactly where the stock cut-offs are, so 116 vs 117
// flipped the delay between rounds/PCs. Ours sit halfway between the steps.
constexpr uint32_t  kHighRttStock[DELAY_TABLE_ROWS]    = { 33, 50, 67, 83, 100, 117, 133, 150, 167, 183, 200, 217, 233, 250, 267, 283, 0xFFFFFFFFu };
constexpr uint32_t  kHighRttRollb[DELAY_TABLE_ROWS]    = { 41, 58, 75, 91, 108, 125, 141, 158, 175, 191, 208, 225, 241, 258, 275, 291, 0xFFFFFFFFu };
// Each 16.7 ms step of RTT = half a frame one way. Measured with exact lag: 67 -> 2/2 rollback at delay 0, 100 -> 3/3 at
// delay 0, so 100 gets 1 delay frame; every row keeps rollback at about 2, never 3 on both PCs.
constexpr uint32_t  kHighDelayRollb[DELAY_TABLE_ROWS]  = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 6 };
int  g_rollbackApplied = 0;     // 0 = stock
bool g_rollbackChecked = false, g_rollbackOk = false;

bool WriteProtected(void* dst, const void* src, size_t n) {
    DWORD oldProt = 0;
    if (!VirtualProtect(dst, n, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    std::memcpy(dst, src, n);
    VirtualProtect(dst, n, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), dst, n);
    return true;
}

void ApplyOnlineRollback(bool isOnline, const char* reason) {
    uint8_t*  call  = reinterpret_cast<uint8_t*>(g_base + RVA_ROLLBACK_LIMIT_CALL);
    uint32_t* table = reinterpret_cast<uint32_t*>(g_base + RVA_DELAY_TABLE_HIGH);
    if (!g_rollbackChecked) {
        g_rollbackChecked = true;
        __try {
            g_rollbackOk = std::memcmp(call, kLimitCallStock, 6) == 0;
            for (int i = 0; i < DELAY_TABLE_ROWS; ++i) g_rollbackOk = g_rollbackOk && table[i * 3] == kHighRttStock[i] && table[i * 3 + 1] == kHighDelayStock[i];
        } __except (EXCEPTION_EXECUTE_HANDLER) { g_rollbackOk = false; }
        Log("[OnlineRollback] Limit call and ping table %s", g_rollbackOk ? "verified." : "NOT as expected; feature disabled.");
    }
    if (!g_rollbackOk) return;

    const bool peerOn = steam_p2p::PeerHasT7Plus() && (steam_p2p::GetPeerCaps() & T7P_CAP_ONLINE_ROLLBACK) != 0;
    int want = (isOnline && peerOn) ? g_cfg.onlineRollbackFrames : 0;
    if (want > 7) want = 7;
    if (want < 4) want = 0;
    if (want == g_rollbackApplied) return;

    uint8_t patch[6] = { 0xB8, static_cast<uint8_t>(want), 0x00, 0x00, 0x00, 0x90 };   // mov eax, want ; nop
    if (!WriteProtected(call, want ? patch : kLimitCallStock, 6)) return;
    for (int i = 0; i < DELAY_TABLE_ROWS; ++i) {
        const uint32_t row[2] = { want ? kHighRttRollb[i] : kHighRttStock[i], want ? kHighDelayRollb[i] : kHighDelayStock[i] };
        WriteProtected(&table[i * 3], row, sizeof(row));
    }
    Log("[OnlineRollback] Rollback limit %d -> %d (0 = stock), %s delay table (reason=%s, setting=%d, peerWantsRollback=%d)",
        g_rollbackApplied, want, want ? "LOWER" : "stock", reason ? reason : "?", g_cfg.onlineRollbackFrames, peerOn ? 1 : 0);
    g_rollbackApplied = want;
}

// The game's own limit, for the log (plain getter; same object the gate uses).
int ReadStockRollbackLimit(uint8_t* bb) {
    __try {
        uint8_t* holder = *reinterpret_cast<uint8_t**>(bb + 0x488);
        uint8_t* obj = holder ? *reinterpret_cast<uint8_t**>(holder + 0x10) : nullptr;
        if (!obj) return -1;
        using Fn = int(__fastcall*)(void*);
        return (*reinterpret_cast<Fn**>(obj))[0x1C0 / 8](obj);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// --- Steadier round ping (only while the longer rollback is active) ------------------------
// Stock: at round start the game snapshots the median of its last 16 ping samples (0x3A1770: +0x154 -> +0x158),
// swaps it with the opponent and uses the worse one all round (0x3A1790 returns +0x15C, 0 until agreed).
// With a constant 80 ms of added lag that gave 167/167/117. We replace the value 0x3A1790 hands out:
//   middle of the latest (up to 16) samples seen while FIGHTING, carried across rounds, so round length does not matter;
//   with only 1-2 of those, or none yet, never higher than the intro estimate = min(game value, p10 + one frame).
//   In a fight the game gets only ~1 sample per 2 s.
// Ping ring: obj+0x190 + i*12 = { packetId, sendTime, rttMs }, 16 slots.
constexpr uintptr_t RVA_PING_ROUND_START = 0x003A1770;
constexpr uintptr_t RVA_PING_AGREED      = 0x003A1790;
constexpr uint32_t  kMinIntroSamples = 10, kFightKeep = 16;

struct PingHist {
    uint32_t n = 0; uint16_t bin[1000] = {};
    void Reset() { n = 0; std::memset(bin, 0, sizeof(bin)); }
    void Add(uint32_t ms) { if (ms > 999) ms = 999; if (bin[ms] < 0xFFFF) { ++bin[ms]; ++n; } }
    uint32_t Pct(uint32_t p) const {
        uint32_t need = n * p / 100, sum = 0;
        for (uint32_t i = 0; i < 1000; ++i) { sum += bin[i]; if (sum > need) return i; }
        return 0;
    }
};
PingHist g_pingIntro, g_pingFight;
PingHist g_pingLive;           // intro samples that arrived once the match was running (loading stutter inflates the earlier ones)
bool     g_pingFirstPass = true;
uint32_t g_fightRing[kFightKeep] = {}, g_fightCount = 0;   // latest fight samples of this match

uint32_t FightMedian(uint32_t& n) {
    n = g_fightCount < kFightKeep ? g_fightCount : kFightKeep;
    if (n == 0) return 0;
    uint32_t v[kFightKeep];
    for (uint32_t i = 0; i < n; ++i) {               // insertion sort
        uint32_t x = g_fightRing[i], j = i;
        for (; j > 0 && v[j - 1] > x; --j) v[j] = v[j - 1];
        v[j] = x;
    }
    return v[(n - 1) / 2];
}
uint32_t g_pingSeenId[16] = {}, g_pingSeenMs[16] = {};
uint8_t* g_pingObj = nullptr;
bool     g_pingUsedLogged = false;
char     g_pingLine[400]; int g_pingLineLen = 0; int g_pingLineFight = -1;

// Shared round ping: each PC sends the value it settled on (custom ch-77 packet), then both use the LOWER of the two.
// Loading stutter only ever pushes readings up. Applied during the round intro, before any fighting.
constexpr uint16_t T7P_PKT_ROUND_PING = 0x5250;
uint32_t g_roundSeq = 0, g_roundOwn = 0;                                    // agreed rounds this battle, own value
std::atomic<uint32_t> g_peerRoundSeq{0}, g_peerRoundPing{0};
uint32_t g_roundSharedDone = 0;

void __cdecl OnPeerRoundPing(uint64_t, uint16_t, uint32_t seq, uint32_t ms, void*) {
    g_peerRoundPing.store(ms, std::memory_order_relaxed);
    g_peerRoundSeq.store(seq, std::memory_order_release);
}

void ApplySharedRoundPing(uint8_t* bb, bool fighting) {
    if (!g_rollbackApplied || g_roundSeq == 0 || g_roundSharedDone == g_roundSeq) return;
    if (g_peerRoundSeq.load(std::memory_order_acquire) != g_roundSeq) return;       // theirs has not arrived yet
    uint32_t* raw = reinterpret_cast<uint32_t*>(bb + 0x4D8);
    uint32_t* rtt = reinterpret_cast<uint32_t*>(bb + 0x4DC);
    if (*rtt == 0) return;                                                         // the game has not taken ours yet
    g_roundSharedDone = g_roundSeq;
    const uint32_t peer = g_peerRoundPing.load(std::memory_order_relaxed);
    const bool lower = peer > 0 && peer < g_roundOwn;
    if (lower && !fighting) *raw = *rtt = peer;
    if (g_cfg.onlineDelayLog)
        Log("[OnlinePing] Shared round ping #%u: ours %u, theirs %u -> both use %u ms%s", g_roundSeq, g_roundOwn, peer,
            lower ? peer : g_roundOwn, (lower && fighting) ? " (arrived too late, kept ours)" : "");
}

using PingRoundStart_t = void(__fastcall*)(uint8_t*);
using PingAgreed_t     = uint32_t(__fastcall*)(uint8_t*);
PingRoundStart_t g_origPingRoundStart = nullptr;
PingAgreed_t     g_origPingAgreed     = nullptr;

void FlushPingLine() {
    if (g_pingLineLen > 0) Log("[PingSamples] %s:%s", g_pingLineFight ? "fight" : "intro", g_pingLine);
    g_pingLineLen = 0; g_pingLine[0] = 0;
}

void ResetPingTracking() {
    FlushPingLine();
    g_pingIntro.Reset(); g_pingFight.Reset(); g_pingLive.Reset(); g_pingFirstPass = true; g_fightCount = 0; g_pingObj = nullptr; g_roundSeq = g_roundOwn = g_roundSharedDone = 0; g_peerRoundSeq = 0; g_pingUsedLogged = false;
    std::memset(g_pingSeenId, 0, sizeof(g_pingSeenId)); std::memset(g_pingSeenMs, 0, sizeof(g_pingSeenMs));
}

uint32_t TableDelayFor(uint32_t rtt);

// --- Fine frame sync (only while the longer rollback is active on both PCs) -----------------------------
// The two games start a round with some sub-frame clock offset, and T7's limiter (fixed 60, catches up after late
// frames) keeps it for the whole round, so one PC always rolls back a frame deeper. We compare how far each PC runs
// ahead of the other's inputs over the same 15 frames, and the PC that is further ahead runs a few frames 1 ms longer.
// Nudge = add to the limiter's LastTime double (UEngine::UpdateTimeAndHandleMaxTickRate, 0x17E5572 loads it): the next
// wait ends that much later. LastTime must stay behind the real clock or UE4 aborts with "negative delta time".
constexpr uint16_t  T7P_PKT_LEAD       = 0x5251;
constexpr uintptr_t RVA_LASTTIME_LOAD  = 0x017E5572;   // F2 0F 10 0D rel32  movsd xmm1,[LastTime]
constexpr uint32_t  kSyncWin = 15;
constexpr int32_t   kLeadInvalid = INT32_MIN;      // delay changed around this window (intro -> fight): do not compare it
constexpr double    kEven = 0.35, kMaxPerRoundMs = 40.0;

// id = window + 1; v = (own inputs held ahead * 256) << 16 | uint16(lead * 256). The held count matters: with the +3 delay
// of intros / after a KO a PC really holds 3 or 4 frames of input, so the nominal delay can be a whole frame off.
struct LeadSlot { std::atomic<uint32_t> id{0}; std::atomic<int32_t> v{0}; };
int32_t PackLead(int32_t lead256, int32_t held256) {
    auto clamp16 = [](int32_t x) { return x > 32767 ? 32767 : x < -32767 ? -32767 : x; };
    return static_cast<int32_t>(static_cast<uint32_t>(clamp16(held256)) << 16 | static_cast<uint16_t>(clamp16(lead256)));
}
double LeadOf(int32_t v) { return static_cast<int16_t>(v & 0xFFFF) / 256.0; }
double HeldOf(int32_t v) { return static_cast<int16_t>(static_cast<uint32_t>(v) >> 16) / 256.0; }
LeadSlot g_peerLead[32], g_myLead[32];
double*  g_lastTime = nullptr;
bool     g_syncChecked = false;
uint32_t g_syncMax = 0, g_syncN = 0, g_syncNext = 0, g_syncEval = 0;
int32_t  g_syncSum = 0, g_syncHeld = 0;
int      g_syncDeeper = 0;      // even-but-deeper windows in a row
double   g_syncFightDelay = -1; // delay the fight will use, -1 = ping not agreed yet
uint32_t g_syncDelay = 0, g_syncDelayFrame = 0;   // delay in use, frame it last changed
double   g_syncStep = 4.0, g_syncPending = 0, g_syncTotal = 0, g_syncFirst = -1000;
int      g_syncSign = 0, g_syncSame = 0;
bool     g_syncOff = false, g_syncEvenLogged = false;

void __cdecl OnPeerLead(uint64_t, uint16_t, uint32_t window, uint32_t v, void*) {
    LeadSlot& s = g_peerLead[window % 32];
    s.v.store(static_cast<int32_t>(v), std::memory_order_relaxed);
    s.id.store(window + 1, std::memory_order_release);
}

void FrameSyncNewRound() {
    g_syncStep = 4.0; g_syncPending = 0; g_syncTotal = 0; g_syncFirst = -1000; g_syncSign = g_syncSame = 0;
    g_syncOff = g_syncEvenLogged = false; g_syncN = 0; g_syncSum = g_syncHeld = 0; g_syncDeeper = 0;
    g_syncNext = g_syncEval = g_syncMax / kSyncWin + 1;
}

void FrameSyncNudge() {
    if (g_syncPending == 0 || !g_lastTime) return;
    static double secPerCycle = 0;
    LARGE_INTEGER q;
    if (secPerCycle == 0) { QueryPerformanceFrequency(&q); secPerCycle = 1.0 / double(q.QuadPart); }
    QueryPerformanceCounter(&q);
    const double elapsedMs = (double(q.QuadPart) * secPerCycle + 16777216.0 - *g_lastTime) * 1000.0;   // FPlatformTime::Seconds()
    if (elapsedMs < 0 || elapsedMs > 200.0) return;          // not the clock we think it is, or a hitch: leave it alone
    double step = g_syncPending > 1.0 ? 1.0 : g_syncPending < -1.0 ? -1.0 : g_syncPending;
    if (step > elapsedMs - 0.25) step = elapsedMs - 0.25;    // never past the real clock
    if (g_syncPending > 0 && step <= 0) return;
    *g_lastTime += step / 1000.0;
    g_syncPending -= step;
    if (g_syncPending < 0.01 && g_syncPending > -0.01) g_syncPending = 0;
}

void FrameSyncEvaluate() {
    // Windows are numbered by the shared frame counter, so both PCs compare exactly the same frames.
    while (g_syncEval < g_syncMax / kSyncWin) {
        const uint32_t w = g_syncEval;
        const LeadSlot& p = g_peerLead[w % 32]; const LeadSlot& m = g_myLead[w % 32];
        if (g_syncMax / kSyncWin - w > 20) { ++g_syncEval; continue; }                                  // never arrived
        if (p.id.load(std::memory_order_acquire) != w + 1) return;                                       // still on its way
        ++g_syncEval;
        if (m.id.load(std::memory_order_relaxed) != w + 1 || w < g_syncNext || g_syncOff) continue;
        if (m.v.load() == kLeadInvalid || p.v.load() == kLeadInvalid) continue;
        // Lead in frames of clock, as it is in a fight (where both hold 1 frame of input ahead).
        const double myHeld = HeldOf(m.v.load()), theirHeld = HeldOf(p.v.load());
        const double mine = LeadOf(m.v.load()) + theirHeld - 1.0, theirs = LeadOf(p.v.load()) + myHeld - 1.0, diff = mine - theirs, sum = mine + theirs;
        if (g_syncFirst < -900) g_syncFirst = sum;
        if (diff < kEven && diff > -kEven) {
            // 2/2 is fine and the same for both; only give up when even would mean 3 or more on both PCs.
            const bool tooDeep = g_syncFightDelay >= 0 && mine - g_syncFightDelay > 1.5;
            if (sum <= g_syncFirst + 0.5 || !tooDeep) g_syncDeeper = 0;
            else if (++g_syncDeeper < 2) continue;      // one odd window is not enough to give up
            if (g_syncDeeper) {      // even, but both roll back deeper than before: this ping is better off uneven
                g_syncOff = true; g_syncPending -= g_syncTotal;
                Log("[FrameSync] frame %u: even would mean deeper rollback for both here (%.2f / %.2f), undoing %.1f ms this round", g_syncMax, mine, theirs, g_syncTotal);
            } else if (!g_syncEvenLogged) {
                g_syncEvenLogged = true;
                Log("[FrameSync] frame %u: even (my lead %.2f, theirs %.2f, I shifted %.1f ms this round)", g_syncMax, mine, theirs, g_syncTotal);
            }
            continue;
        }
        g_syncDeeper = 0;
        const int s = diff > 0 ? 1 : -1;
        if (g_syncSign && s != g_syncSign) { g_syncStep = g_syncStep > 2.0 ? g_syncStep / 2 : 1.0; g_syncSame = 0; }
        else if (++g_syncSame >= 4) { g_syncStep = g_syncStep < 2.0 ? g_syncStep * 2 : 4.0; g_syncSame = 0; }
        g_syncSign = s;
        const double step = (diff > 1.5 || diff < -1.5) && g_syncStep >= 4.0 ? 8.0 : g_syncStep;      // far apart: bigger first moves
        if (s > 0 && g_syncTotal + step <= kMaxPerRoundMs) { g_syncPending += step; g_syncTotal += step; }
        Log("[FrameSync] frame %u: my lead %.2f, theirs %.2f (inputs held %.1f / %.1f) -> %s %.1f ms", g_syncMax, mine, theirs, myHeld, theirHeld, s > 0 ? "I wait" : "they wait", step);
        g_syncEvenLogged = false;
        g_syncNext = w + 1 + (g_roundOwn * 60 / 2000 + 14 + kSyncWin - 1) / kSyncWin;   // skip windows measured before the shift shows
    }
}

void FrameSync(bool isOnline) {
    if (!isOnline || !g_rollbackApplied || !g_cfg.onlineFrameSync) {
        if (g_syncMax) { g_syncMax = 0; g_syncDelayFrame = 0; FrameSyncNewRound(); for (int i = 0; i < 32; ++i) g_peerLead[i].id = g_myLead[i].id = 0; }
        return;
    }
    __try {
        if (!g_syncChecked) {
            g_syncChecked = true;
            const uint8_t* c = reinterpret_cast<const uint8_t*>(g_base + RVA_LASTTIME_LOAD);
            if (c[0] == 0xF2 && c[1] == 0x0F && c[2] == 0x10 && c[3] == 0x0D)
                g_lastTime = reinterpret_cast<double*>(const_cast<uint8_t*>(c) + 8 + *reinterpret_cast<const int32_t*>(c + 4));
            Log("[FrameSync] Frame timer %s", g_lastTime ? "found." : "NOT as expected; frame sync disabled.");
        }
        if (!g_lastTime) return;
        uint8_t* bb = *reinterpret_cast<uint8_t**>(g_base + RVA_BATTLE_BRIDGE_PTR);
        uint8_t* holder = bb ? *reinterpret_cast<uint8_t**>(bb + 0x488) : nullptr;
        uint8_t* obj = holder ? *reinterpret_cast<uint8_t**>(holder + 0x10) : nullptr;
        if (!obj) return;
        const uint32_t me = *reinterpret_cast<uint32_t*>(bb + 0x4D4), cur = *reinterpret_cast<uint32_t*>(bb + 0x4C8);
        if (me > 1) return;
        if (cur + 60 < g_syncMax) { g_syncMax = cur; g_syncDelayFrame = cur; FrameSyncNewRound(); }     // new match
        if (cur <= g_syncMax) return;                                           // replayed frame
        const uint32_t delay = *reinterpret_cast<uint32_t*>(bb + 0x4D0), rtt = *reinterpret_cast<uint32_t*>(bb + 0x4DC);
        g_syncFightDelay = rtt ? double(TableDelayFor(rtt)) + g_onlineBaseApplied + (*(bb + 0x4C6) ? 1 : 0) : -1.0;
        if (delay != g_syncDelay) { g_syncDelay = delay; g_syncDelayFrame = cur; }
        if (cur / kSyncWin != g_syncMax / kSyncWin) { g_syncN = 0; g_syncSum = g_syncHeld = 0; }
        g_syncMax = cur;
        const uint32_t* have = reinterpret_cast<const uint32_t*>(obj + 0x40 + 0x1A5E04);
        g_syncSum  += static_cast<int32_t>(cur - have[me ^ 1]);
        g_syncHeld += static_cast<int32_t>(have[me] - cur);
        if (++g_syncN == kSyncWin) {
            const uint32_t w = cur / kSyncWin; const int32_t v = cur - g_syncDelayFrame < 2 * kSyncWin ? kLeadInvalid
                : PackLead(g_syncSum * 256 / static_cast<int32_t>(kSyncWin), g_syncHeld * 256 / static_cast<int32_t>(kSyncWin));
            g_myLead[w % 32].v = v; g_myLead[w % 32].id = w + 1;
            steam_p2p::SendCustomPacket(T7P_PKT_LEAD, w, static_cast<uint32_t>(v));
        }
        FrameSyncEvaluate();
        FrameSyncNudge();
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void __fastcall Hook_PingRoundStart(uint8_t* obj) {
    FrameSyncNewRound();
    g_pingObj = obj;
    if (g_pingFight.n > 0) {
        if (g_cfg.onlineDelayLog)
            Log("[OnlinePing] Last round, while fighting: %u samples, low %u / middle %u / high %u ms", g_pingFight.n,
                g_pingFight.Pct(10), g_pingFight.Pct(50), g_pingFight.Pct(90));
        g_pingFight.Reset();
    }
    g_pingUsedLogged = false;
    g_origPingRoundStart(obj);
}

uint32_t __fastcall Hook_PingAgreed(uint8_t* obj) {
    const uint32_t game = g_origPingAgreed(obj);
    if (game == 0) return 0;                        // the two PCs have not agreed yet; the game asks again next frame
    uint32_t use = game, fightN = 0; const char* why = "game value";
    if (g_rollbackApplied) {
        if (g_pingIntro.n >= kMinIntroSamples) {
            const uint32_t est = g_pingIntro.Pct(10) + 17;
            if (est < use) { use = est; why = "lowest intro samples"; }
        }
        if (g_pingLive.n > 0) {
            const uint32_t live = g_pingLive.Pct(g_pingLive.n < 3 ? 0 : 49);      // 1-2 samples: the lower one
            if (live < use) { use = live; why = "samples since the match started"; }
        }
        const uint32_t fight = FightMedian(fightN);
        if (fightN >= 3 || (fightN > 0 && fight < use)) { use = fight; why = "recent fighting"; }
        if (use == 0) use = 1;                      // 0 would mean "not agreed"
    }
    if (!g_pingUsedLogged) {
        g_pingUsedLogged = true;
        ++g_roundSeq; g_roundOwn = use;
        if (g_rollbackApplied) steam_p2p::SendCustomPacket(T7P_PKT_ROUND_PING, g_roundSeq, use);
        if (g_cfg.onlineDelayLog)
            Log("[OnlinePing] Round ping: game says %u ms (ours %u) -> using %u ms (%s, %u fight samples). Intro samples %u, low %u / middle %u / high %u", game,
                *reinterpret_cast<uint32_t*>(obj + 0x158), use, why, fightN, g_pingIntro.n, g_pingIntro.Pct(10), g_pingIntro.Pct(50), g_pingIntro.Pct(90));
    }
    return use;
}

// Every online battle tick: pick up new samples from the game's ring (read-only).
void SamplePing(bool fighting) {
    if (!g_pingObj) return;
    if (g_pingLineFight != (fighting ? 1 : 0)) { FlushPingLine(); g_pingLineFight = fighting ? 1 : 0; }
    for (int i = 0; i < 16; ++i) {
        const uint32_t* e = reinterpret_cast<const uint32_t*>(g_pingObj + 0x190 + i * 12);
        const uint32_t id = e[0], ms = e[2];
        if (ms == 0 || (id == g_pingSeenId[i] && ms == g_pingSeenMs[i])) continue;
        g_pingSeenId[i] = id; g_pingSeenMs[i] = ms;
        (fighting ? g_pingFight : g_pingIntro).Add(ms);
        if (!fighting && !g_pingFirstPass) g_pingLive.Add(ms);
        if (fighting) g_fightRing[g_fightCount++ % kFightKeep] = ms;
        if (g_cfg.onlineDelayLog) {
            g_pingLineLen += _snprintf_s(g_pingLine + g_pingLineLen, sizeof(g_pingLine) - g_pingLineLen, _TRUNCATE, " %u", ms);
            if (g_pingLineLen > 300) FlushPingLine();
        }
    }
    g_pingFirstPass = false;      // everything seen so far was measured while loading
}

// Table delay for this RTT, to tell real fighting (table + base + wifi) from intros/round ends (table + 3).
uint32_t TableDelayFor(uint32_t rtt) {
    const uint32_t* t = reinterpret_cast<const uint32_t*>(g_base + RVA_DELAY_TABLE_HIGH);
    for (int i = 0; i < DELAY_TABLE_ROWS; ++i) if (rtt < t[i * 3]) return t[i * 3 + 1];
    return t[(DELAY_TABLE_ROWS - 1) * 3 + 1];
}

void TrackPing(bool isOnline) {
    static bool was = false;
    if (!isOnline) { if (was) ResetPingTracking(); was = false; return; }
    was = true;
    __try {
        uint8_t* bb = *reinterpret_cast<uint8_t**>(g_base + RVA_BATTLE_BRIDGE_PTR);
        if (!bb) return;
        const uint32_t rtt = *reinterpret_cast<uint32_t*>(bb + 0x4DC);
        const uint32_t total = *reinterpret_cast<uint32_t*>(bb + 0x4D0);
        const bool fighting = rtt != 0 && total == TableDelayFor(rtt) + g_onlineBaseApplied + (*(bb + 0x4C6) ? 1u : 0u);
        SamplePing(fighting);
        ApplySharedRoundPing(bb, fighting);
    } __except (EXCEPTION_EXECUTE_HANDLER) { g_pingObj = nullptr; }
}

// --- Sync log (read-only): once per 60 online ticks, how far this PC runs ahead of the opponent's inputs ------
// Input block = [[BB+0x488]+0x10]+0x40: entries (player + frame*2)*12 = { input, input2, .. }, 72000 frames;
// +0x1A5E04 + player*4 = frames of input held for that player. Local player index = [BB+0x4D4].
void LogSync(bool isOnline) {
    constexpr uint32_t kFrames = 72000;
    static uint32_t n = 0, sum = 0, lo = 0xFFFFFFFF, hi = 0, waits = 0, lastCur = 0, lastRb = 0;
    static uint32_t seen[2] = {}, prevIn[2] = {}, changes[2] = {};
    if (!isOnline || !g_cfg.onlineDelayLog) { n = sum = hi = waits = lastCur = 0; lo = 0xFFFFFFFF; seen[0] = seen[1] = changes[0] = changes[1] = 0; return; }
    __try {
        uint8_t* bb = *reinterpret_cast<uint8_t**>(g_base + RVA_BATTLE_BRIDGE_PTR);
        uint8_t* holder = bb ? *reinterpret_cast<uint8_t**>(bb + 0x488) : nullptr;
        uint8_t* obj = holder ? *reinterpret_cast<uint8_t**>(holder + 0x10) : nullptr;
        if (!obj) return;
        const uint8_t* blk = obj + 0x40;
        const uint32_t me = *reinterpret_cast<uint32_t*>(bb + 0x4D4);
        if (me > 1) return;
        const uint32_t cur = *reinterpret_cast<uint32_t*>(bb + 0x4C8);
        const uint32_t* have = reinterpret_cast<const uint32_t*>(blk + 0x1A5E04);
        for (uint32_t p = 0; p < 2; ++p) {
            if (have[p] < seen[p] || have[p] - seen[p] > 600) seen[p] = have[p];      // new match / first look
            for (; seen[p] < have[p]; ++seen[p]) {
                const uint32_t in = *reinterpret_cast<const uint32_t*>(blk + (p + size_t(seen[p] % kFrames) * 2) * 12);
                if (in != prevIn[p]) { ++changes[p]; prevIn[p] = in; }
            }
        }
        const uint32_t theirs = have[me ^ 1];
        const uint32_t ahead = cur > theirs ? cur - theirs : 0;
        if (cur + 60 < lastCur) lastCur = 0;          // new match
        if (cur < lastCur) return;                    // a replayed frame: would drag the average down
        if (cur == lastCur) ++waits;
        lastCur = cur;
        ++n; sum += ahead; if (ahead < lo) lo = ahead; if (ahead > hi) hi = ahead;
        if (n >= 60) {
            const uint32_t rb = *reinterpret_cast<uint32_t*>(bb + 0x574);
            Log("[Sync] frame %u | delay %u | ahead of opponent's inputs (rollback depth = this + 1): avg %.2f (%u-%u) | my inputs held %d ahead | input changes: me %u, them %u | rollbacks %u | waiting ticks %u",
                cur, *reinterpret_cast<uint32_t*>(bb + 0x4D0), double(sum) / n, lo, hi, (int)(have[me] - cur), changes[me], changes[me ^ 1],
                rb >= lastRb ? rb - lastRb : rb, waits);
            lastRb = rb; n = sum = hi = waits = 0; lo = 0xFFFFFFFF; changes[0] = changes[1] = 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void LogOnlineDelayTables() {
    __try {
        for (int t = 0; t < 2; ++t) {
            const uint32_t* r = reinterpret_cast<const uint32_t*>(g_base + (t ? RVA_DELAY_TABLE_LOW : RVA_DELAY_TABLE_HIGH));
            char line[512]; int n = 0;
            for (int i = 0; i < DELAY_TABLE_ROWS && n < 480; ++i)
                n += _snprintf_s(line + n, sizeof(line) - n, _TRUNCATE, " <%d:%u/%u", (int)r[i * 3], r[i * 3 + 1], r[i * 3 + 2]);
            Log("[OnlineDelay] Ping table %s (rttMs<: delay/col3):%s", t ? "LOW " : "HIGH", line);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void LogOnlineDelayParts(bool isOnline) {
    static bool     wasOnline = false;
    static uint32_t lastTotal = 0xFFFFFFFF, lastCol3 = 0xFFFFFFFF, lastWifi = 0xFF, lastBase = 0xFF;
    static ULONGLONG lastSummaryMs = 0;
    static uint32_t rttMin = 0xFFFFFFFF, rttMax = 0;
    if (!g_cfg.onlineDelayLog) return;
    rollback_log::OnBattleTick(isOnline);
    if (!isOnline) {
        if (wasOnline) {
            const rollback_log::Stats bt = rollback_log::BattleTotals();
            Log("[OnlineDelay] Left online battle (RTT seen min %u / max %u ms). Rollbacks this battle: %u (%u frames in total, deepest %u).",
                rttMin, rttMax, bt.calls, bt.frames, bt.maxFrames);
            rollback_log::ResetBattle();
        }
        wasOnline = false; lastTotal = lastCol3 = 0xFFFFFFFF; lastWifi = lastBase = 0xFF; rttMin = 0xFFFFFFFF; rttMax = 0;
        return;
    }
    __try {
        uint8_t* bb = *reinterpret_cast<uint8_t**>(g_base + RVA_BATTLE_BRIDGE_PTR);
        if (!bb) return;
        const uint32_t total = *reinterpret_cast<uint32_t*>(bb + 0x4D0);
        const uint32_t rtt   = *reinterpret_cast<uint32_t*>(bb + 0x4DC);
        const uint32_t rttRaw= *reinterpret_cast<uint32_t*>(bb + 0x4D8);
        const uint32_t col3  = *reinterpret_cast<uint32_t*>(bb + 0x4E8);
        const uint32_t wifi  = *(bb + 0x4C6) ? 1u : 0u;
        const uint32_t base  = g_onlineBaseApplied;
        if (rtt < rttMin) rttMin = rtt;
        if (rtt > rttMax) rttMax = rtt;
        const ULONGLONG now = GetTickCount64();
        const bool changed = total != lastTotal || col3 != lastCol3 || wifi != lastWifi || base != lastBase;
        if (!wasOnline) {
            rollback_log::ResetBattle();
            Log("[OnlineRollback] Online battle: game's own rollback limit = %d, limit in use = %d", ReadStockRollbackLimit(bb),
                g_rollbackApplied ? g_rollbackApplied : ReadStockRollbackLimit(bb));
        }
        if (changed || !wasOnline || now - lastSummaryMs >= 10000) {
            const int tableDelay = (int)total - (int)base - (int)wifi;   // what the on-screen number shows (minus WiFi)
            const rollback_log::Stats rb = rollback_log::TakeStats();
            const double secs = wasOnline && lastSummaryMs ? (now - lastSummaryMs) / 1000.0 : 0.0;
            Log("[OnlineDelay] %s total=%u frames (table %d + base %u + wifi %u) | onScreen=%d | rtt=%u ms (raw %u) | col3=%u | rollbacks %u in %.1fs (%u frames, deepest %u)",
                changed ? "CHANGE " : "status ", total, tableDelay, base, wifi, tableDelay + (int)wifi, rtt, rttRaw, col3,
                rb.calls, secs, rb.frames, rb.maxFrames);
            lastTotal = total; lastCol3 = col3; lastWifi = wifi; lastBase = base; lastSummaryMs = now;
        }
        wasOnline = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void ApplyLocalLatencyReduction(bool isOnline, bool peerHasT7Plus, const char* reason) {
    (void)peerHasT7Plus;
    ApplyOnlineBaseDelay(isOnline, reason);
    ApplyOnlineRollback(isOnline, reason);
    TrackPing(isOnline);
    LogSync(isOnline);
    FrameSync(isOnline);
    // Removes Tekken 7's hardcoded offline +1f ring-buffer delay ([BattleBridge+0x4F4]: 1 -> 0).
    // Online matches never read +0x4F4 (they use 0x0026281B), and we still force this OFF online.
    const bool wantActive = g_cfg.localLatencyReduction && !isOnline;
    g_localLatencyActive.store(wantActive, std::memory_order_release);

    const uint32_t gameDelay = g_lastGameOfflineDelay.load(std::memory_order_relaxed);
    const uint32_t target    = (wantActive && gameDelay == 1u) ? 0u : gameDelay;

    __try {
        uint8_t* bb = *reinterpret_cast<uint8_t**>(g_base + RVA_BATTLE_BRIDGE_PTR);
        if (!bb) return;
        uint32_t* pDelay = reinterpret_cast<uint32_t*>(bb + OFF_BB_OFFLINE_DELAY);
        const uint32_t cur = *pDelay;
        if (cur != target) {
            *pDelay = target;
            Log("[Latency] OfflineInputDelay (+0x4F4): %u -> %u (LocalLatencyReduction=%s, online=%d, gameDelay=%u, reason=%s)",
                cur, target,
                g_cfg.localLatencyReduction ? "ON" : "OFF",
                isOnline ? 1 : 0, gameDelay,
                reason ? reason : "?");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void Log(const char* fmt, ...) {
    if (!g_logCsInit) return;
    EnterCriticalSection(&g_logCs);
    if (g_logFile) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        fprintf(g_logFile, "[%02u:%02u:%02u.%03u] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        va_list args;
        va_start(args, fmt);
        vfprintf(g_logFile, fmt, args);
        va_end(args);
        fputc('\n', g_logFile);
        fflush(g_logFile);
    }
    LeaveCriticalSection(&g_logCs);
}

bool InitCommon(HMODULE selfModule) {
    InitializeCriticalSection(&g_logCs);
    g_logCsInit = true;

    wchar_t modPath[MAX_PATH] = {};
    GetModuleFileNameW(selfModule, modPath, MAX_PATH);
    std::wstring dir(modPath);
    size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) dir.resize(slash);

    std::wstring logPath = dir + L"\\t7plus.log";
    g_logFile = _wfsopen(logPath.c_str(), L"w", _SH_DENYWR);  // readable while the game runs
    if (!g_logFile) {   // another copy of the game holds t7plus.log (game started twice): do not lose this one's log
        g_logFile = _wfsopen((dir + L"\\t7plus_2.log").c_str(), L"w", _SH_DENYWR);
        Log("t7plus.log is in use by another copy of the game; logging to t7plus_2.log instead.");
    }

    Log("=== Tekken 7+ (t7plus.dll) v%s ===", T7PLUS_VERSION_STR);

    HMODULE mainMod = GetModuleHandleW(nullptr);
    g_base = reinterpret_cast<uintptr_t>(mainMod);

    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_base);
    auto* nt  = reinterpret_cast<const IMAGE_NT_HEADERS64*>(g_base + dos->e_lfanew);
    uint32_t ts = nt->FileHeader.TimeDateStamp;
    Log("Main module base=0x%llX TimeDateStamp=0x%08X",
        static_cast<unsigned long long>(g_base), ts);
    if (ts != EXPECTED_TIMESTAMP) {
        Log("ABORT: Unexpected TekkenGame-Win64-Shipping.exe TimeDateStamp (expected 0x%08X).", EXPECTED_TIMESTAMP);
        return false;
    }

    LoadOrCreateIni(dir);
    Log("Config: SavePad=0x%04X LoadPad=0x%04X ReplayCleanup=%d OnlineRematch=%d FastLobbySkip=%d SkipRtt=%d SmartStageReset=%d KeepHud=%d RematchOptions=%d StagePool='%s' FastBoot=%d CleanMenu=%d SkipPracticeVS=%d PracticeBlack=%d LocalLatency=%d",
        g_cfg.savePadMask, g_cfg.loadPadMask, g_cfg.replayCleanup ? 1 : 0,
        g_cfg.onlineInstantRematch ? 1 : 0, g_cfg.fastLobbySkip ? 1 : 0,
        g_cfg.skipRttProbeOnRematch ? 1 : 0, g_cfg.smartStageReset ? 1 : 0, g_cfg.rematchKeepHud ? 1 : 0,
        g_cfg.rematchOptions ? 1 : 0, g_cfg.randomStagePool.c_str(),
        g_cfg.fastBootSkip ? 1 : 0, g_cfg.cleanMainMenu ? 1 : 0,
        g_cfg.skipPracticeVsScreen ? 1 : 0, g_cfg.practiceBlackScreen ? 1 : 0, g_cfg.localLatencyReduction ? 1 : 0);
    Log("Config: VanillaNetcode=%d", g_cfg.vanillaNetcode ? 1 : 0);
    Log("Config: OnlineBaseDelayZero=%d OnlineRollbackFrames=%d OnlineDelayLog=%d FrameTimingLog=%d", g_cfg.onlineBaseDelayZero ? 1 : 0, g_cfg.onlineRollbackFrames, g_cfg.onlineDelayLog ? 1 : 0, g_cfg.frameTimingLog ? 1 : 0);
    LogOnlineDelayTables();
    return true;
}

void ShutdownCommon() {
    Log("Tekken 7+ shutdown complete.");
    if (g_logFile) {
        fclose(g_logFile);
        g_logFile = nullptr;
    }
    if (g_logCsInit) {
        DeleteCriticalSection(&g_logCs);
        g_logCsInit = false;
    }
}

int QueryStageSequenceId() {
    __try {
        void** players = reinterpret_cast<void**>(g_base + RVA_PLAYERS_ARRAY);
        if (!players || !players[0]) return -1;
        return *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(players[0]) + 0xAE4);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void InitStageHooks() {
    auto hook = [](uintptr_t rva, LPVOID detour, LPVOID* orig, const char* name) -> bool {
        LPVOID target = reinterpret_cast<LPVOID>(g_base + rva);
        MH_STATUS st = MH_CreateHook(target, detour, orig);
        if (st != MH_OK) {
            Log("[Stage] MH_CreateHook(%s @ 0x%llX) failed: %d", name, static_cast<unsigned long long>(rva), st);
            return false;
        }
        return true;
    };
    bool ok = true;
    ok &= hook(RVA_APPLY_DAMAGE,        reinterpret_cast<LPVOID>(&Hook_ApplyDamage),       reinterpret_cast<LPVOID*>(&g_origApplyDamage),       "ApplyDamage");
    ok &= hook(RVA_APPLY_RADIUS_DAMAGE, reinterpret_cast<LPVOID>(&Hook_ApplyRadiusDamage), reinterpret_cast<LPVOID*>(&g_origApplyRadiusDamage), "ApplyRadiusDamage");
    ok &= hook(RVA_EXEC_FIRE_IMPULSE,   reinterpret_cast<LPVOID>(&Hook_ExecFireImpulse),   reinterpret_cast<LPVOID*>(&g_origExecFireImpulse),   "ExecFireImpulse");
    ok &= hook(RVA_ACTOR_DESTROY,       reinterpret_cast<LPVOID>(&Hook_ActorDestroy),      reinterpret_cast<LPVOID*>(&g_origActorDestroy),      "ActorDestroy");
    ok &= hook(RVA_LOC_LOOKUP,          reinterpret_cast<LPVOID>(&Hook_SharedLocLookup),   reinterpret_cast<LPVOID*>(&g_origLocLookup),         "SharedLocLookup");
    ok &= hook(RVA_SET_OFFLINE_DELAY,   reinterpret_cast<LPVOID>(&Hook_SetOfflineDelay),   reinterpret_cast<LPVOID*>(&g_origSetOfflineDelay),   "SetOfflineDelay");
    // Steadier round ping: verify the two tiny getters byte for byte first.
    const uint8_t startBytes[] = { 0x8B,0x81,0x54,0x01,0,0, 0x89,0x81,0x58,0x01,0,0, 0xC7,0x81,0x5C,0x01,0,0,0,0,0,0, 0xC3 };
    const uint8_t agreedBytes[] = { 0x8B,0x81,0x5C,0x01,0,0, 0xC3 };
    if (std::memcmp(reinterpret_cast<void*>(g_base + RVA_PING_ROUND_START), startBytes, sizeof(startBytes)) == 0 &&
        std::memcmp(reinterpret_cast<void*>(g_base + RVA_PING_AGREED), agreedBytes, sizeof(agreedBytes)) == 0) {
        bool pingOk = hook(RVA_PING_ROUND_START, reinterpret_cast<LPVOID>(&Hook_PingRoundStart), reinterpret_cast<LPVOID*>(&g_origPingRoundStart), "PingRoundStart");
        steam_p2p::RegisterPacketHandler(T7P_PKT_ROUND_PING, &OnPeerRoundPing, nullptr);
        steam_p2p::RegisterPacketHandler(T7P_PKT_LEAD, &OnPeerLead, nullptr);
        pingOk &= hook(RVA_PING_AGREED, reinterpret_cast<LPVOID>(&Hook_PingAgreed), reinterpret_cast<LPVOID*>(&g_origPingAgreed), "PingAgreed");
        Log("[OnlinePing] Round ping hooks created (ok=%d).", pingOk ? 1 : 0);
    } else Log("[OnlinePing] Round ping code NOT as expected; using the game's own value.");
    Log("[Stage] Stage & shared hooks created (ok=%d: ApplyDamage, ApplyRadiusDamage, FireImpulse, ActorDestroyShield, SharedLocLookup, SetOfflineDelay).", ok ? 1 : 0);
}

void SetPracticeDestructibleShield(bool enabled) {
    g_practiceShieldActive = enabled;
}

void ClearStageTracking() {
    g_damagedDestrCount        = 0;
    g_savedDamagedDestrCount   = 0;
    g_shieldedActorsCount      = 0;
    g_savedShieldedActorsCount = 0;
    g_impulseEventsCount       = 0;
    g_savedImpulseEventsCount  = 0;
    g_savedDestrActorCount     = 0;
    g_savedMatineeCount        = 0;
    g_savedLightCount          = 0;
    g_savedPPVCount            = 0;
    g_savedParticleCount       = 0;
}

bool HasDestructibleDamageSinceSave() {
    return (g_damagedDestrCount > g_savedDamagedDestrCount) ||
           (g_shieldedActorsCount > g_savedShieldedActorsCount) ||
           (g_impulseEventsCount > g_savedImpulseEventsCount);
}

namespace stash {
decltype(g_savedDamagedDestrCount) savedDamagedDestrCount;
decltype(g_savedShieldedActorsCount) savedShieldedActorsCount;
decltype(g_savedImpulseEventsCount) savedImpulseEventsCount;
decltype(g_savedDestrActors) savedDestrActors;
decltype(g_savedDestrActorCount) savedDestrActorCount;
decltype(g_savedMatinees) savedMatinees;
decltype(g_savedMatineeCount) savedMatineeCount;
decltype(g_savedLights) savedLights;
decltype(g_savedLightCount) savedLightCount;
decltype(g_savedPPVs) savedPPVs;
decltype(g_savedPPVCount) savedPPVCount;
decltype(g_savedParticles) savedParticles;
decltype(g_savedParticleCount) savedParticleCount;
}
// Visits everything that is saved about the stage. Used when "Save State?" is answered with No, to put the earlier save back.
// One list for both directions, so nothing can be stashed but not restored.
template <class F> static void ForEachSavedStageVar(F&& f) {
    f(g_savedDamagedDestrCount, stash::savedDamagedDestrCount);
    f(g_savedShieldedActorsCount, stash::savedShieldedActorsCount);
    f(g_savedImpulseEventsCount, stash::savedImpulseEventsCount);
    f(g_savedDestrActors, stash::savedDestrActors);
    f(g_savedDestrActorCount, stash::savedDestrActorCount);
    f(g_savedMatinees, stash::savedMatinees);
    f(g_savedMatineeCount, stash::savedMatineeCount);
    f(g_savedLights, stash::savedLights);
    f(g_savedLightCount, stash::savedLightCount);
    f(g_savedPPVs, stash::savedPPVs);
    f(g_savedPPVCount, stash::savedPPVCount);
    f(g_savedParticles, stash::savedParticles);
    f(g_savedParticleCount, stash::savedParticleCount);
}
void StashStageLightSnapshot()   { ForEachSavedStageVar([](auto& live, auto& kept) { std::memcpy(&kept, &live, sizeof live); }); }
void RestoreStageLightSnapshot() { ForEachSavedStageVar([](auto& live, auto& kept) { std::memcpy(&live, &kept, sizeof live); }); }

void CaptureStageLightSnapshot() {
    g_savedDestrActorCount     = 0;
    g_savedMatineeCount        = 0;
    g_savedLightCount          = 0;
    g_savedPPVCount            = 0;
    g_savedParticleCount       = 0;
    g_savedDamagedDestrCount   = g_damagedDestrCount;
    g_savedShieldedActorsCount = g_shieldedActorsCount;
    g_savedImpulseEventsCount  = g_impulseEventsCount;

    __try {
        uint8_t* destrActorCls = *reinterpret_cast<uint8_t**>(g_base + RVA_DESTR_ACTOR_CLASS_PTR);
        uint8_t* matineeCls    = *reinterpret_cast<uint8_t**>(g_base + RVA_MATINEE_CLASS_PTR);
        uint8_t* ppvCls        = *reinterpret_cast<uint8_t**>(g_base + RVA_PPV_CLASS_PTR);
        uint8_t* lightCls      = *reinterpret_cast<uint8_t**>(g_base + RVA_LIGHT_COMP_CLASS_PTR);
        uint8_t* skyCls        = *reinterpret_cast<uint8_t**>(g_base + RVA_SKY_COMP_CLASS_PTR);
        uint8_t* particleCls   = *reinterpret_cast<uint8_t**>(g_base + RVA_PARTICLE_CLASS_PTR);
        uint8_t* objItems      = *reinterpret_cast<uint8_t**>(g_base + RVA_GUOBJECT_ARRAY_PTR);
        int32_t  numObjs       = *reinterpret_cast<int32_t*>(g_base + RVA_GUOBJECT_ARRAY_NUM);
        if (!objItems || numObjs <= 0 || numObjs >= 2000000) return;

        using IsVis_t = uint8_t(__fastcall*)(void* comp);

        for (int32_t i = 0; i < numObjs; ++i) {
            uint8_t* item = objItems + static_cast<size_t>(i) * 0x18;
            void* obj = *reinterpret_cast<void**>(item);
            if (!obj) continue;
            uint32_t internalFlags = *reinterpret_cast<uint32_t*>(item + 0x08);
            if ((internalFlags & 0x30000000u) != 0) continue;

            uint8_t* uobj = reinterpret_cast<uint8_t*>(obj);
            uint32_t objFlags = *reinterpret_cast<uint32_t*>(uobj + 0x08);
            if ((objFlags & 0x50u) != 0) continue; // CDO or Archetype

            if (destrActorCls && g_savedDestrActorCount < MAX_SAVED_DESTR_ACT && IsUObjectOfClass(uobj, destrActorCls)) {
                SavedDestrActorState s{};
                s.actor      = obj;
                s.objIndex   = *reinterpret_cast<int32_t*>(uobj + 0x0C);
                s.hidden     = (*(uobj + 0x7C)) & 1u;
                s.colEnabled = (*(uobj + 0x7E)) & 1u;
                g_savedDestrActors[g_savedDestrActorCount++] = s;
                continue;
            }

            if (matineeCls && g_savedMatineeCount < MAX_SAVED_MATINEES && IsUObjectOfClass(uobj, matineeCls)) {
                SavedMatineeState m{};
                m.actor     = obj;
                m.objIndex  = *reinterpret_cast<int32_t*>(uobj + 0x0C);
                m.interpPos = *reinterpret_cast<float*>(uobj + 0x3E4);
                m.isPlaying = (*(uobj + 0x3E0)) & 1u;
                g_savedMatinees[g_savedMatineeCount++] = m;
                continue;
            }

            if (ppvCls && g_savedPPVCount < MAX_SAVED_PPVS && IsUObjectOfClass(uobj, ppvCls)) {
                SavedPPVState p{};
                p.actor       = obj;
                p.objIndex    = *reinterpret_cast<int32_t*>(uobj + 0x0C);
                p.priority    = *reinterpret_cast<float*>(uobj + 0x770);
                p.blendWeight = *reinterpret_cast<float*>(uobj + 0x778);
                p.enabled     = (*(uobj + 0x77C)) & 1u;
                p.hidden      = (*(uobj + 0x7C)) & 1u;
                g_savedPPVs[g_savedPPVCount++] = p;
                continue;
            }

            bool isLight = lightCls && IsUObjectOfClass(uobj, lightCls);
            bool isSky   = !isLight && skyCls && IsUObjectOfClass(uobj, skyCls);
            if ((isLight || isSky) && g_savedLightCount < MAX_SAVED_LIGHTS) {
                void** vtbl = *reinterpret_cast<void***>(obj);
                uint8_t vis = (vtbl && vtbl[0x3C0 / 8]) ? reinterpret_cast<IsVis_t>(vtbl[0x3C0 / 8])(obj) : 1;
                void* owner = *reinterpret_cast<void**>(uobj + 0x20);
                int32_t ownerIdx = owner ? *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(owner) + 0x0C) : -1;
                uint8_t ownerHidden = (owner && IsUObjectAlive(owner, ownerIdx))
                    ? ((*reinterpret_cast<uint8_t*>(reinterpret_cast<uint8_t*>(owner) + 0x7C)) & 1u)
                    : 0;

                SavedLightState st{};
                st.comp        = obj;
                st.objIndex    = *reinterpret_cast<int32_t*>(uobj + 0x0C);
                st.owner       = owner;
                st.ownerIdx    = ownerIdx;
                st.isSkyLight  = isSky;
                st.intensity   = *reinterpret_cast<float*>(uobj + 0x2A4);
                st.colorBGRA   = *reinterpret_cast<uint32_t*>(uobj + 0x2A8);
                st.visible     = vis;
                st.ownerHidden = ownerHidden;
                g_savedLights[g_savedLightCount++] = st;
                continue;
            }

            if (particleCls && g_savedParticleCount < MAX_SAVED_PARTICLES && IsUObjectOfClass(uobj, particleCls)) {
                g_savedParticles[g_savedParticleCount++] = obj;
                continue;
            }
        }
        Log("[Stage] Captured snapshot: destrActors=%d matinees=%d lights=%d ppvs=%d particles=%d.",
            g_savedDestrActorCount, g_savedMatineeCount, g_savedLightCount, g_savedPPVCount, g_savedParticleCount);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_savedDestrActorCount = 0;
        g_savedMatineeCount    = 0;
        g_savedLightCount      = 0;
        g_savedPPVCount        = 0;
        g_savedParticleCount   = 0;
    }
}

bool SyncStageVisualsToSequenceId(int prevSeq, int targetSeq, bool forceRebuildDamaged) {
    bool prevShield = g_practiceShieldActive;
    __try {
        uint8_t* gi = *reinterpret_cast<uint8_t**>(g_base + RVA_GAME_INSTANCE_PTR);
        if (!gi) return false;
        uint8_t* bridgeMgr = *reinterpret_cast<uint8_t**>(gi + 0x488);
        if (!bridgeMgr) return false;
        void* stageCtrl = *reinterpret_cast<void**>(bridgeMgr + 0x18);
        if (!stageCtrl) return false;

        uintptr_t vtbl = *reinterpret_cast<uintptr_t*>(stageCtrl);
        if (vtbl != g_base + RVA_STAGE_CTRL_VTABLE) {
            Log("[Stage] Unexpected StageController vtable 0x%llX (expected 0x%llX).",
                static_cast<unsigned long long>(vtbl),
                static_cast<unsigned long long>(g_base + RVA_STAGE_CTRL_VTABLE));
            return false;
        }

        auto setActorHidden = reinterpret_cast<SetActorHidden_t>(g_base + RVA_ACTOR_SET_HIDDEN);
        auto setActorCol    = reinterpret_cast<SetActorCol_t>(g_base + RVA_ACTOR_SET_COLLISION);

        // 1. Stop active floor/wall-break drama matinees/effects (OnDramaEnd)
        using VoidSc_t = void(__fastcall*)(void* sc);
        reinterpret_cast<VoidSc_t>(g_base + RVA_STOP_STAGE_DRAMAS)(stageCtrl);

        // 2. Sync StageController sequence ID ([+0x10] and [+0xC0]) back to targetSeq.
        //    Without this, FloorHit (0x2E0D3D) and FloorBroken (0x2E0A5B) never fire when the floor is hit again.
        using SetSeqId_t = void(__fastcall*)(void* sc, int seq);
        reinterpret_cast<SetSeqId_t>(g_base + RVA_SET_STAGE_SEQ_ALT)(stageCtrl, targetSeq);
        reinterpret_cast<SetSeqId_t>(g_base + RVA_SET_STAGE_SEQ_ID)(stageCtrl, targetSeq);
        *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(stageCtrl) + 0xC0) = targetSeq;

        // 3. Reset StageController internal broken-gimmick flags
        reinterpret_cast<VoidSc_t>(g_base + RVA_RESET_GIMMICK_FLAGS)(stageCtrl);

        // 4. Rewind ALL changed AMatineeActors (e.g. the blue light animation of BP_Stg01OnBreakLastFloor)
        int matineesRewound = 0;
        if (g_savedMatineeCount > 0) {
            using MatineeStop_t   = void(__fastcall*)(void* m);
            using MatineeSetPos_t = void(__fastcall*)(void* m, float pos, uint8_t bJump);
            auto setPos = reinterpret_cast<MatineeSetPos_t>(g_base + RVA_MATINEE_SET_POS);

            for (int i = 0; i < g_savedMatineeCount; ++i) {
                const SavedMatineeState& s = g_savedMatinees[i];
                if (!IsUObjectAlive(s.actor, s.objIndex)) continue;
                uint8_t* m = reinterpret_cast<uint8_t*>(s.actor);
                float curPos = *reinterpret_cast<float*>(m + 0x3E4);
                uint8_t curPlaying = (*(m + 0x3E0)) & 1u;
                if (prevSeq == targetSeq && curPlaying && s.isPlaying) continue;     // scenery that just keeps moving (same floor)
                if (curPos != s.interpPos || curPlaying != s.isPlaying) {
                    if (curPlaying && !s.isPlaying) {
                        void** mVtbl = *reinterpret_cast<void***>(s.actor);
                        if (mVtbl && mVtbl[0x5C8 / 8]) {
                            reinterpret_cast<MatineeStop_t>(mVtbl[0x5C8 / 8])(s.actor);
                        }
                    }
                    setPos(s.actor, s.interpPos, 1);
                    ++matineesRewound;
                }
            }
        }

        // 5. Reset BP_FloorBreak & BP_WallBreak Blueprint state and cleanly respawn broken/damaged
        //    ADestructibleActors via ResetDestructibleFloor/Wall, transferring AActor::Tags (FloorHit0/1/2)
        //    and re-running InitMaterialParameters on every new actor.
        uint8_t* gimmickMgr    = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(stageCtrl) + 0x08);
        uint8_t* destrActorCls = *reinterpret_cast<uint8_t**>(g_base + RVA_DESTR_ACTOR_CLASS_PTR);
        int floorActors = 0, floorResets = 0;
        int wallActors  = 0, wallResets  = 0;
        int respawned   = 0, tagsMoved   = 0, tagsHadOld = 0, tagsNewNonNull = 0, matInits = 0, halUpdated = 0;

        struct ReplacedPair { void* oldA; void* newA; };
        ReplacedPair replaced[512]{};
        int replacedCount = 0;

        auto findReplaced = [&](void* oldA) -> void* {
            for (int r = 0; r < replacedCount; ++r) {
                if (replaced[r].oldA == oldA) return replaced[r].newA;
            }
            return nullptr;
        };

        auto isActorTouchedSinceSave = [&](void* a) -> bool {
            for (int k = g_savedShieldedActorsCount; k < g_shieldedActorsCount; ++k) {
                if (g_shieldedActors[k].obj == a) return true;
            }
            for (int k = g_savedDamagedDestrCount; k < g_damagedDestrCount; ++k) {
                void* comp = g_damagedDestr[k].obj;
                if (comp && IsUObjectAlive(comp, g_damagedDestr[k].objIndex)) {
                    void* outer = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(comp) + 0x20);
                    if (outer == a) return true;
                }
            }
            return false;
        };

        g_practiceShieldActive = false; // Allow ResetDestructibleFloor/Wall to cleanly destroy old broken actors

        if (gimmickMgr) {
            using WeakValid_t = uint8_t(__fastcall*)(void* wp);
            using WeakGet_t   = void*(__fastcall*)(void* wp, uint8_t evenIfPending);
            using GetSeq_t    = int(__fastcall*)(void* actor);

            auto weakValid   = reinterpret_cast<WeakValid_t>(g_base + RVA_WEAKPTR_IS_VALID);
            auto weakGet     = reinterpret_cast<WeakGet_t>(g_base + RVA_WEAKPTR_GET);
            auto getFloorSeq = reinterpret_cast<GetSeq_t>(g_base + RVA_GET_FLOOR_SEQ_ID);
            auto getRelSeq   = reinterpret_cast<GetSeq_t>(g_base + RVA_GET_RELATED_SEQ_ID);

            auto readBoolProp = [](void* actor, void* ucls, const wchar_t* name) -> uint8_t {
                int32_t off = FindPropertyOffset(ucls, name);
                return (off >= 0) ? *(reinterpret_cast<uint8_t*>(actor) + off) : 0;
            };
            auto resetBoolProp = [](void* actor, void* ucls, const wchar_t* name) {
                int32_t off = FindPropertyOffset(ucls, name);
                if (off >= 0) *(reinterpret_cast<uint8_t*>(actor) + off) = 0;
            };
            auto resetFloatProp = [](void* actor, void* ucls, const wchar_t* name) {
                int32_t off = FindPropertyOffset(ucls, name);
                if (off >= 0) *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(actor) + off) = 0.0f;
            };

            auto respawnActorArrayProp = [&](void* bpActor, void* ucls, const wchar_t* propName,
                                             void* fnResetDestr, int32_t offOldA, int32_t offNewA,
                                             void* fnGetPrim, int32_t offPrimActor, int32_t offPrimComp,
                                             void* fnInitMat, int32_t offInitComp,
                                             bool unhideNonDestr, bool enableColNonDestr) {
                int32_t off = FindPropertyOffset(ucls, propName);
                if (off < 0) return;
                uint8_t* arr = reinterpret_cast<uint8_t*>(bpActor) + off;
                void**  data = *reinterpret_cast<void***>(arr);
                int32_t num  = *reinterpret_cast<int32_t*>(arr + 8);
                int32_t max  = *reinterpret_cast<int32_t*>(arr + 12);
                if (!data || num <= 0 || num > 512 || num > max) return;

                for (int32_t k = 0; k < num; ++k) {
                    void* a = data[k];
                    if (!a) continue;

                    // If already respawned via another array (e.g., overlap between DestructibleActors & VanishingFloorActors), just update slot.
                    if (void* alreadyNew = findReplaced(a)) {
                        data[k] = alreadyNew;
                        continue;
                    }

                    int32_t aIdx = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(a) + 0x0C);
                    if (!IsUObjectAlive(a, aIdx)) continue;

                    bool isDestr = destrActorCls && IsUObjectOfClass(reinterpret_cast<uint8_t*>(a), destrActorCls);
                    if (isDestr && fnResetDestr && offOldA >= 0 && offOldA <= 48 && offNewA >= 0 && offNewA <= 48) {
                        // Look up saved visibility/collision state from Save State snapshot (default: visible & colliding)
                        int savedIdx = -1;
                        uint8_t targetHidden = 0;
                        uint8_t targetCol    = 1;
                        for (int s = 0; s < g_savedDestrActorCount; ++s) {
                            if (g_savedDestrActors[s].actor == a) {
                                savedIdx     = s;
                                targetHidden = g_savedDestrActors[s].hidden;
                                targetCol    = g_savedDestrActors[s].colEnabled;
                                break;
                            }
                        }

                        // Detach AActor::Tags (TArray<FName>, verified +0x1B0 via ActorHasTag) BEFORE ResetDestructibleFloor
                        // so K2_DestroyActor cannot touch/free the buffer, then transfer to NewActor.
                        void*   oldCls     = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(a) + 0x10);
                        int32_t tagsOff    = oldCls ? FindPropertyOffset(oldCls, L"Tags") : -1;
                        if (tagsOff < 0) tagsOff = 0x1B0;
                        uint8_t* oldTags   = reinterpret_cast<uint8_t*>(a) + tagsOff;
                        void*   savedTagData = *reinterpret_cast<void**>(oldTags);
                        int32_t savedTagNum  = *reinterpret_cast<int32_t*>(oldTags + 8);
                        int32_t savedTagMax  = *reinterpret_cast<int32_t*>(oldTags + 12);
                        bool hasSavedTags = (savedTagData != nullptr && savedTagNum > 0 && savedTagNum <= 32 && savedTagNum <= savedTagMax);
                        if (hasSavedTags) {
                            ++tagsHadOld;
                            *reinterpret_cast<void**>(oldTags)        = nullptr;
                            *reinterpret_cast<int32_t*>(oldTags + 8)  = 0;
                            *reinterpret_cast<int32_t*>(oldTags + 12) = 0;
                        }

                        // Spawn factory-fresh intact BP_DestructibleActorWithAkEvent & cleanly destroy old fractured actor
                        uint8_t rbuf[64]{};
                        *reinterpret_cast<void**>(rbuf + offOldA) = a;
                        CallProcessEvent(bpActor, fnResetDestr, rbuf);
                        void* newActor = *reinterpret_cast<void**>(rbuf + offNewA);

                        bool spawnedOk = false;
                        if (newActor && newActor != a) {
                            int32_t newIdx = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(newActor) + 0x0C);
                            if (IsUObjectAlive(newActor, newIdx)) {
                                spawnedOk = true;
                                // 1. Transfer AActor::Tags ("FloorHit", "Floor0/1/2/3", "F0/F1/F2/F3") to NewActor.
                                if (hasSavedTags) {
                                    uint8_t* newTags    = reinterpret_cast<uint8_t*>(newActor) + tagsOff;
                                    void*   newTagData  = *reinterpret_cast<void**>(newTags);
                                    int32_t newTagMax   = *reinterpret_cast<int32_t*>(newTags + 12);
                                    if (!newTagData) {
                                        *reinterpret_cast<void**>(newTags)        = savedTagData;
                                        *reinterpret_cast<int32_t*>(newTags + 8)  = savedTagNum;
                                        *reinterpret_cast<int32_t*>(newTags + 12) = savedTagMax;
                                        ++tagsMoved;
                                    } else {
                                        ++tagsNewNonNull;
                                        if (newTagMax >= savedTagNum) {
                                            std::memcpy(newTagData, savedTagData, static_cast<size_t>(savedTagNum) * 8);
                                            *reinterpret_cast<int32_t*>(newTags + 8) = savedTagNum;
                                            // Put old buffer back on PendingKill actor so GC frees it cleanly
                                            *reinterpret_cast<void**>(oldTags)        = savedTagData;
                                            *reinterpret_cast<int32_t*>(oldTags + 8)  = savedTagNum;
                                            *reinterpret_cast<int32_t*>(oldTags + 12) = savedTagMax;
                                            ++tagsMoved;
                                        } else {
                                            using FMemFree_t = void(__fastcall*)(void*);
                                            reinterpret_cast<FMemFree_t>(g_base + RVA_FMEMORY_FREE)(newTagData);
                                            *reinterpret_cast<void**>(newTags)        = savedTagData;
                                            *reinterpret_cast<int32_t*>(newTags + 8)  = savedTagNum;
                                            *reinterpret_cast<int32_t*>(newTags + 12) = savedTagMax;
                                            ++tagsMoved;
                                        }
                                    }
                                }

                                // 2. Update BP array slot + saved snapshot table + dedup map
                                data[k] = newActor;
                                if (savedIdx >= 0) {
                                    g_savedDestrActors[savedIdx].actor    = newActor;
                                    g_savedDestrActors[savedIdx].objIndex = newIdx;
                                }
                                if (replacedCount < 512) {
                                    replaced[replacedCount++] = { a, newActor };
                                }

                                // 3. Apply saved visibility/collision state
                                setActorHidden(newActor, targetHidden);
                                setActorCol(newActor, targetCol);

                                // 4. Run BP_FloorBreak::InitMaterialParameters(newComp) so dynamic materials match level boot
                                if (fnGetPrim && fnInitMat &&
                                    offPrimActor >= 0 && offPrimActor <= 48 &&
                                    offPrimComp  >= 0 && offPrimComp  <= 48 &&
                                    offInitComp  >= 0 && offInitComp  <= 48) {
                                    uint8_t pbuf[64]{};
                                    *reinterpret_cast<void**>(pbuf + offPrimActor) = newActor;
                                    CallProcessEvent(bpActor, fnGetPrim, pbuf);
                                    void* newComp = *reinterpret_cast<void**>(pbuf + offPrimComp);
                                    if (newComp) {
                                        uint8_t mbuf[64]{};
                                        *reinterpret_cast<void**>(mbuf + offInitComp) = newComp;
                                        CallProcessEvent(bpActor, fnInitMat, mbuf);
                                        ++matInits;
                                    }
                                }
                                ++respawned;
                            }
                        }
                        if (!spawnedOk && hasSavedTags) {
                            *reinterpret_cast<void**>(oldTags)        = savedTagData;
                            *reinterpret_cast<int32_t*>(oldTags + 8)  = savedTagNum;
                            *reinterpret_cast<int32_t*>(oldTags + 12) = savedTagMax;
                        }
                    } else {
                        if (unhideNonDestr)    setActorHidden(a, 0);
                        if (enableColNonDestr) setActorCol(a, 1);
                    }
                }
            };

            auto checkArrayHasTouched = [&](void* bpActor, void* ucls, const wchar_t* propName) -> bool {
                int32_t off = FindPropertyOffset(ucls, propName);
                if (off < 0) return false;
                uint8_t* arr = reinterpret_cast<uint8_t*>(bpActor) + off;
                void**  data = *reinterpret_cast<void***>(arr);
                int32_t num  = *reinterpret_cast<int32_t*>(arr + 8);
                int32_t max  = *reinterpret_cast<int32_t*>(arr + 12);
                if (!data || num <= 0 || num > 512 || num > max) return false;
                for (int32_t k = 0; k < num; ++k) {
                    if (data[k] && isActorTouchedSinceSave(data[k])) return true;
                }
                return false;
            };

            auto resetGimmickList = [&](size_t beginOff, size_t endOff, bool isFloor, int& totalCount, int& resetCount) {
                uint8_t* it  = *reinterpret_cast<uint8_t**>(gimmickMgr + beginOff);
                uint8_t* end = *reinterpret_cast<uint8_t**>(gimmickMgr + endOff);
                for (; it && it < end; it += 8) {
                    if (!weakValid(it)) continue;
                    void* actor = weakGet(it, 0);
                    if (!actor) continue;
                    ++totalCount;

                    int seqA = getFloorSeq(actor);
                    int seqB = getRelSeq(actor);
                    bool inResetRange = (seqA >= targetSeq) || (seqB >= targetSeq) || (seqA < 0 && seqB < 0);
                    if (!inResetRange) continue;

                    void* ucls = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(actor) + 0x10);
                    if (!ucls) continue;

                    bool wasBroken = (readBoolProp(actor, ucls, L"IsBroken") != 0) ||
                                     (readBoolProp(actor, ucls, L"IsHit") != 0);
                    bool touched   = wasBroken ||
                                     (isFloor && seqA >= targetSeq && seqA <= prevSeq) ||
                                     (isFloor && seqA == targetSeq && forceRebuildDamaged) ||
                                     checkArrayHasTouched(actor, ucls, L"DestructibleActors") ||
                                     checkArrayHasTouched(actor, ucls, isFloor ? L"VanishingFloorActors" : L"VanishingWallActors");

                    if (!touched) continue;

                    void* fnResetDestr = FindFunctionSilent(actor, isFloor ? L"ResetDestructibleFloor" : L"ResetDestructibleWall");
                    int32_t offOldA    = fnResetDestr ? FindPropertyOffset(fnResetDestr, L"Actor")    : -1;
                    int32_t offNewA    = fnResetDestr ? FindPropertyOffset(fnResetDestr, L"NewActor") : -1;
                    void* fnGetPrim    = FindFunctionSilent(actor, L"GetPrimitiveComponentFromActor");
                    int32_t offPrimAct = fnGetPrim ? FindPropertyOffset(fnGetPrim, L"actor")     : -1;
                    int32_t offPrimCmp = fnGetPrim ? FindPropertyOffset(fnGetPrim, L"component") : -1;
                    void* fnInitMat    = FindFunctionSilent(actor, L"InitMaterialParameters");
                    int32_t offInitCmp = fnInitMat ? FindPropertyOffset(fnInitMat, L"component") : -1;

                    // Respawn intact destructible slabs & impact objects.
                    respawnActorArrayProp(actor, ucls, L"DestructibleActors",
                                          fnResetDestr, offOldA, offNewA,
                                          fnGetPrim, offPrimAct, offPrimCmp,
                                          fnInitMat, offInitCmp, true, true);
                    respawnActorArrayProp(actor, ucls, isFloor ? L"VanishingFloorActors" : L"VanishingWallActors",
                                          fnResetDestr, offOldA, offNewA,
                                          fnGetPrim, offPrimAct, offPrimCmp,
                                          fnInitMat, offInitCmp, true, false);
                    respawnActorArrayProp(actor, ucls, L"RelatedBlockingVolumes",
                                          nullptr, -1, -1, nullptr, -1, -1, nullptr, -1, false, true);

                    // Reset BP_FloorBreak / BP_WallBreak state flags & vanish timers
                    resetBoolProp(actor, ucls, L"IsBroken");
                    resetBoolProp(actor, ucls, L"IsHit");
                    if (isFloor) {
                        resetBoolProp(actor, ucls, L"IsBrokenFloorVanished");
                        resetBoolProp(actor, ucls, L"IsHitFloorVanished");
                        resetFloatProp(actor, ucls, L"BrokenFloorVanishingDelayTimer");
                        resetFloatProp(actor, ucls, L"HitFloorVanishingDelayTimer");
                    } else {
                        resetBoolProp(actor, ucls, L"IsBrokenWallVanished");
                        resetBoolProp(actor, ucls, L"IsHitWallVanished");
                        resetFloatProp(actor, ucls, L"BrokenWallVanishingDelayTimer");
                        resetFloatProp(actor, ucls, L"HitWallVanishingDelayTimer");
                    }
                    ++resetCount;
                }
            };

            resetGimmickList(0x40, 0x48, true,  floorActors, floorResets);
            resetGimmickList(0x58, 0x60, false, wallActors,  wallResets);

            // 5B. Remap OldActor -> NewActor pointers inside ATekkenHiddenActorList (gimmickMgr+0x88..0x90)
            //     so falling to Floor 2 / Floor 3 / Floor 4 cleanly unhides the newly respawned floor meshes.
            if (replacedCount > 0) {
                uint8_t* hit  = *reinterpret_cast<uint8_t**>(gimmickMgr + 0x88);
                uint8_t* hend = *reinterpret_cast<uint8_t**>(gimmickMgr + 0x90);
                for (; hit && hit < hend; hit += 8) {
                    if (!weakValid(hit)) continue;
                    void* hal = weakGet(hit, 0);
                    if (!hal) continue;
                    uint8_t* h = reinterpret_cast<uint8_t*>(hal);
                    uint8_t* arrData = *reinterpret_cast<uint8_t**>(h + 0x380);
                    int32_t  arrNum  = *reinterpret_cast<int32_t*>(h + 0x388);
                    if (!arrData || arrNum <= 0 || arrNum > 256) continue;
                    for (int32_t e = 0; e < arrNum; ++e) {
                        uint8_t* entry = arrData + static_cast<size_t>(e) * 0x30;
                        void**  actors = *reinterpret_cast<void***>(entry + 0x10);
                        int32_t aNum   = *reinterpret_cast<int32_t*>(entry + 0x18);
                        if (!actors || aNum <= 0 || aNum > 1024) continue;
                        for (int32_t k = 0; k < aNum; ++k) {
                            if (void* rep = findReplaced(actors[k])) {
                                actors[k] = rep;
                                ++halUpdated;
                            }
                        }
                    }
                }
            }
        }

        g_practiceShieldActive = prevShield;

        // 6. Restore any remaining shielded non-BP actors (e.g., StaticMeshActors)
        int shieldedRestored = 0;
        for (int i = g_savedShieldedActorsCount; i < g_shieldedActorsCount; ++i) {
            void* a = g_shieldedActors[i].obj;
            if (findReplaced(a) != nullptr) continue; // Already cleanly respawned
            if (!IsUObjectAlive(a, g_shieldedActors[i].objIndex)) continue;
            setActorHidden(a, 0);
            setActorCol(a, 1);
            ++shieldedRestored;
        }
        g_shieldedActorsCount = g_savedShieldedActorsCount;

        // 7. Reset damage/impulse counters (also fallback-rebuild any damaged destructible NOT owned by BP_FloorBreak/WallBreak)
        int rebuiltOther = 0;
        using GetDestrMesh_t = void*(__fastcall*)(void* comp);
        using SetDestrMesh_t = void(__fastcall*)(void* comp, void* mesh);
        auto getDestrMesh = reinterpret_cast<GetDestrMesh_t>(g_base + RVA_GET_DESTR_MESH);
        auto setDestrMesh = reinterpret_cast<SetDestrMesh_t>(g_base + RVA_SET_DESTR_MESH);
        for (int i = g_savedDamagedDestrCount; i < g_damagedDestrCount; ++i) {
            void* comp = g_damagedDestr[i].obj;
            if (!IsUObjectAlive(comp, g_damagedDestr[i].objIndex)) continue;
            void* outer = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(comp) + 0x20);
            if (outer && findReplaced(outer) != nullptr) continue;
            void* mesh = getDestrMesh(comp);
            if (!mesh) continue;
            setDestrMesh(comp, nullptr);
            setDestrMesh(comp, mesh);
            ++rebuiltOther;
        }
        g_damagedDestrCount  = g_savedDamagedDestrCount;
        g_impulseEventsCount = g_savedImpulseEventsCount;

        // 8. Sync all WallActors, FloorActors, and StageSequenceActors visibility/collision to targetSeq
        using SyncGimmicks_t = void(__fastcall*)(void* sc, int seq);
        reinterpret_cast<SyncGimmicks_t>(g_base + RVA_SYNC_STAGE_GIMMICKS)(stageCtrl, targetSeq);

        // 8B. Enforce exact saved visibility/collision on all snapshotted ADestructibleActors AFTER SyncStageGimmicks
        //     so upper broken floors stay hidden when loading Floor 2/3/4 savestates, and the target floor stays visible.
        int destrActorsRestored = 0;
        for (int i = 0; i < g_savedDestrActorCount; ++i) {
            const SavedDestrActorState& s = g_savedDestrActors[i];
            if (!IsUObjectAlive(s.actor, s.objIndex)) continue;
            uint8_t* a = reinterpret_cast<uint8_t*>(s.actor);
            uint8_t curHid = (*(a + 0x7C)) & 1u;
            uint8_t curCol = (*(a + 0x7E)) & 1u;
            if (curHid != s.hidden) {
                setActorHidden(s.actor, s.hidden);
                ++destrActorsRestored;
            }
            if (curCol != s.colEnabled) {
                setActorCol(s.actor, s.colEnabled);
            }
        }

        // 9. Fire Blueprint OnReplayReloadedStage(nowSeq, lastSeq), only when the floor really changed. Never ResyncStageWeather():
        //    BP_WeatherChange2Step works the weather out from the match round, which means nothing in Practice. On Abandoned
        //    Temple (stage 9) it would start the storm / night animations after a prop was hit.
        using OnReplayReloaded_t = void(__fastcall*)(void* sc, int nowSeq, int lastSeq);
        if (prevSeq != targetSeq) reinterpret_cast<OnReplayReloaded_t>(g_base + RVA_ON_REPLAY_RELOADED)(stageCtrl, targetSeq, prevSeq);

        // 10. Safety-net restore of any ULightComponent / USkyLightComponent / APostProcessVolume that still differs
        int lightsRestored = 0;
        if (prevSeq != targetSeq && g_savedLightCount > 0) {
            using LightSetInt_t = void(__fastcall*)(void* comp, float val);
            using LightSetCol_t = void(__fastcall*)(void* comp, const FLinearColor* col, uint8_t bSRGB);
            using SkySetInt_t   = void(__fastcall*)(void* comp, float val);
            using SkySetCol_t   = void(__fastcall*)(void* comp, const FLinearColor* col);
            using IsVis_t       = uint8_t(__fastcall*)(void* comp);
            using SetVis_t      = void(__fastcall*)(void* comp, uint8_t bNewVis, uint8_t bProp);

            auto lightSetInt = reinterpret_cast<LightSetInt_t>(g_base + RVA_LIGHT_SET_INTENSITY);
            auto lightSetCol = reinterpret_cast<LightSetCol_t>(g_base + RVA_LIGHT_SET_COLOR);
            auto skySetInt   = reinterpret_cast<SkySetInt_t>(g_base + RVA_SKY_SET_INTENSITY);
            auto skySetCol   = reinterpret_cast<SkySetCol_t>(g_base + RVA_SKY_SET_COLOR);

            for (int i = 0; i < g_savedLightCount; ++i) {
                const SavedLightState& s = g_savedLights[i];
                if (!IsUObjectAlive(s.comp, s.objIndex)) continue;

                uint8_t* uobj = reinterpret_cast<uint8_t*>(s.comp);
                float    curInt = *reinterpret_cast<float*>(uobj + 0x2A4);
                uint32_t curCol = *reinterpret_cast<uint32_t*>(uobj + 0x2A8);
                void**   vtbl   = *reinterpret_cast<void***>(s.comp);
                uint8_t  curVis = (vtbl && vtbl[0x3C0 / 8]) ? reinterpret_cast<IsVis_t>(vtbl[0x3C0 / 8])(s.comp) : s.visible;

                bool changed = false;
                if (curInt != s.intensity) {
                    if (s.isSkyLight) skySetInt(s.comp, s.intensity);
                    else              lightSetInt(s.comp, s.intensity);
                    changed = true;
                }
                if (curCol != s.colorBGRA) {
                    float b = static_cast<float>(s.colorBGRA & 0xFFu) / 255.0f;
                    float g = static_cast<float>((s.colorBGRA >> 8) & 0xFFu) / 255.0f;
                    float r = static_cast<float>((s.colorBGRA >> 16) & 0xFFu) / 255.0f;
                    float a = static_cast<float>((s.colorBGRA >> 24) & 0xFFu) / 255.0f;
                    if (s.isSkyLight) {
                        FLinearColor lin{ std::powf(r, 2.2f), std::powf(g, 2.2f), std::powf(b, 2.2f), a };
                        skySetCol(s.comp, &lin);
                    } else {
                        FLinearColor raw{ r, g, b, a };
                        lightSetCol(s.comp, &raw, 0);
                    }
                    changed = true;
                }
                if (curVis != s.visible && vtbl && vtbl[0x3C8 / 8]) {
                    reinterpret_cast<SetVis_t>(vtbl[0x3C8 / 8])(s.comp, s.visible, 0);
                    changed = true;
                }
                if (s.owner && IsUObjectAlive(s.owner, s.ownerIdx)) {
                    uint8_t curOwnerHid = (*reinterpret_cast<uint8_t*>(reinterpret_cast<uint8_t*>(s.owner) + 0x7C)) & 1u;
                    if (curOwnerHid != s.ownerHidden) {
                        setActorHidden(s.owner, s.ownerHidden);
                        changed = true;
                    }
                }
                if (changed) ++lightsRestored;
            }
        }

        int ppvsRestored = 0;
        if (prevSeq != targetSeq && g_savedPPVCount > 0) {
            for (int i = 0; i < g_savedPPVCount; ++i) {
                const SavedPPVState& s = g_savedPPVs[i];
                if (!IsUObjectAlive(s.actor, s.objIndex)) continue;
                uint8_t* p = reinterpret_cast<uint8_t*>(s.actor);
                bool changed = false;
                if (*reinterpret_cast<float*>(p + 0x770) != s.priority) {
                    *reinterpret_cast<float*>(p + 0x770) = s.priority;
                    changed = true;
                }
                if (*reinterpret_cast<float*>(p + 0x778) != s.blendWeight) {
                    *reinterpret_cast<float*>(p + 0x778) = s.blendWeight;
                    changed = true;
                }
                uint8_t curEn = (*(p + 0x77C)) & 1u;
                if (curEn != s.enabled) {
                    *(p + 0x77C) = (*(p + 0x77C) & ~1u) | (s.enabled & 1u);
                    changed = true;
                }
                uint8_t curHid = (*(p + 0x7C)) & 1u;
                if (curHid != s.hidden) {
                    setActorHidden(s.actor, s.hidden);
                    changed = true;
                }
                if (changed) ++ppvsRestored;
            }
        }

        // 11. Deactivate any UE4 UParticleSystemComponents spawned after save (e.g., SpawnEmitterAtLocation floor dust/smoke)
        int particlesKilled = 0;
        if (g_savedParticleCount > 0) {
            uint8_t* particleCls = *reinterpret_cast<uint8_t**>(g_base + RVA_PARTICLE_CLASS_PTR);
            uint8_t* objItems    = *reinterpret_cast<uint8_t**>(g_base + RVA_GUOBJECT_ARRAY_PTR);
            int32_t  numObjs     = *reinterpret_cast<int32_t*>(g_base + RVA_GUOBJECT_ARRAY_NUM);
            if (particleCls && objItems && numObjs > 0 && numObjs < 2000000) {
                for (int32_t i = 0; i < numObjs; ++i) {
                    uint8_t* item = objItems + static_cast<size_t>(i) * 0x18;
                    void* obj = *reinterpret_cast<void**>(item);
                    if (!obj) continue;
                    uint32_t internalFlags = *reinterpret_cast<uint32_t*>(item + 0x08);
                    if ((internalFlags & 0x30000000u) != 0) continue;
                    uint8_t* uobj = reinterpret_cast<uint8_t*>(obj);
                    uint32_t objFlags = *reinterpret_cast<uint32_t*>(uobj + 0x08);
                    if ((objFlags & 0x50u) != 0) continue;
                    if (!IsUObjectOfClass(uobj, particleCls)) continue;

                    bool existedAtSave = false;
                    for (int j = 0; j < g_savedParticleCount; ++j) {
                        if (g_savedParticles[j] == obj) { existedAtSave = true; break; }
                    }
                    if (!existedAtSave) {
                        void* fnDeact = FindFunctionSilent(obj, L"DeactivateSystem");
                        if (!fnDeact) fnDeact = FindFunctionSilent(obj, L"Deactivate");
                        if (fnDeact) {
                            CallProcessEvent(obj, fnDeact, nullptr);
                            ++particlesKilled;
                        }
                    }
                }
            }
        }

        Log("[Stage] SyncStageVisuals(%d->%d) OK (floors=%d/%d, walls=%d/%d, respawn=%d, tags=%d/%d(nn=%d), hal=%d, matInit=%d, matinees=%d/%d, shielded=%d, destrAct=%d, other=%d, lights=%d/%d, ppvs=%d/%d, fxKilled=%d).",
            prevSeq, targetSeq, floorResets, floorActors, wallResets, wallActors,
            respawned, tagsMoved, tagsHadOld, tagsNewNonNull, halUpdated, matInits,
            matineesRewound, g_savedMatineeCount, shieldedRestored, destrActorsRestored, rebuiltOther,
            lightsRestored, g_savedLightCount, ppvsRestored, g_savedPPVCount, particlesKilled);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_practiceShieldActive = prevShield;
        Log("[Stage] Exception in SyncStageVisuals(%d->%d)!", prevSeq, targetSeq);
        return false;
    }
}

} // namespace t7plus
