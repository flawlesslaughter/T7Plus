// Entry point of t7plus.dll. T7PlusLauncher.exe loads this dll into the game, and everything else is started from here.
//
// Each feature lives in its own file with an Initialize() and a Shutdown(). Initialize() creates that feature's hooks with
// MinHook, and all of them are switched on together at the end.
#include <windows.h>
#include <MinHook.h>
#include <atomic>

#include "t7plus_common.h"
#include "t7plus_addon_api.h"
#include "savestate.h"
#include "frame_timing.h"
#include "steam_p2p.h"
#include "online_rematch.h"
#include "boot_and_menu.h"
#include "customize_unlock.h"
#include "lobby_controls.h"
#include "punish_game.h"
#include "wall_reset.h"
#include "punish_menu.h"

namespace {
std::atomic<bool> g_initDone{false};
T7PlusAddonApi    g_addonApi{};
std::atomic<bool> g_addonApiReady{false};

void __cdecl AddonLogLine(const char* msg) {
    if (msg) t7plus::Log("%s", msg);
}
bool __cdecl AddonPeerHasT7Plus() { return steam_p2p::PeerHasT7Plus(); }
bool __cdecl AddonPeerKnownT7Plus() { return steam_p2p::PeerKnownT7Plus(); }
uint64_t __cdecl AddonGetPeerSteamId() { return steam_p2p::GetPeerSteamId(); }
uint32_t __cdecl AddonGetPeerCaps() { return steam_p2p::GetPeerCaps(); }
void __cdecl AddonAddLocalCaps(uint32_t capBits) { steam_p2p::AddLocalCaps(capBits); }
bool __cdecl AddonSendCustomPacket(uint16_t packetType, uint32_t seq, uint32_t flags) {
    return steam_p2p::SendCustomPacket(packetType, seq, flags);
}
bool __cdecl AddonRegisterPacketHandler(uint16_t packetType, T7PlusPacketCallback fn, void* userCtx) {
    return steam_p2p::RegisterPacketHandler(packetType, fn, userCtx);
}
bool __cdecl AddonRegisterTeardownCallback(T7PlusTeardownCallback fn, void* userCtx) {
    return steam_p2p::RegisterTeardownCallback(fn, userCtx);
}
int __cdecl AddonGetCurrentStageId() { return savestate::QueryCurrentStageId(); }
bool __cdecl AddonApplyNextBattleStage(int stageId) { return online_rematch::ApplyNextBattleStage(stageId); }

void PublishAddonApi() {
    g_addonApi.apiVersion               = T7PLUS_ADDON_API_VERSION;
    g_addonApi.structSize               = sizeof(T7PlusAddonApi);
    g_addonApi.gameBase                 = t7plus::g_base;
    g_addonApi.LogLine                  = &AddonLogLine;
    g_addonApi.PeerHasT7Plus            = &AddonPeerHasT7Plus;
    g_addonApi.PeerKnownT7Plus          = &AddonPeerKnownT7Plus;
    g_addonApi.GetPeerSteamId           = &AddonGetPeerSteamId;
    g_addonApi.GetPeerCaps              = &AddonGetPeerCaps;
    g_addonApi.AddLocalCaps             = &AddonAddLocalCaps;
    g_addonApi.SendCustomPacket         = &AddonSendCustomPacket;
    g_addonApi.RegisterPacketHandler    = &AddonRegisterPacketHandler;
    g_addonApi.RegisterTeardownCallback = &AddonRegisterTeardownCallback;
    g_addonApi.GetCurrentStageId        = &AddonGetCurrentStageId;
    g_addonApi.ApplyNextBattleStage     = &AddonApplyNextBattleStage;
    g_addonApiReady.store(true, std::memory_order_release);
}

DWORD WINAPI InitThread(LPVOID param) {
    Sleep(100);
    if (g_initDone.exchange(true)) return 0;

    HMODULE selfMod = reinterpret_cast<HMODULE>(param);
    if (!t7plus::InitCommon(selfMod)) {
        return 0;
    }

    if (MH_Initialize() != MH_OK) {
        t7plus::Log("[Core] MH_Initialize failed!");
        return 0;
    }

    t7plus::InitStageHooks();
    savestate::Initialize(selfMod);
    online_rematch::Initialize();
    boot_and_menu::Initialize();
    customize_unlock::Initialize();
    lobby_controls::Initialize();
    punish_game::Initialize();
    wall_reset::Initialize();
    if (t7plus::g_cfg.practicePunish) punish_menu::Initialize();
    frame_timing::Init();

    MH_STATUS st = MH_EnableHook(MH_ALL_HOOKS);
    PublishAddonApi();
    t7plus::Log("[Core] MH_EnableHook(MH_ALL_HOOKS) -> %d. Ready (Addon API v%u published).",
                static_cast<int>(st), T7PLUS_ADDON_API_VERSION);

    // Wait for UE4 OnlineSubsystemSteam to load steam_api64.dll and hook ISteamNetworking early
    for (int i = 0; i < 60 && g_initDone.load(); ++i) {
        steam_p2p::Tick();
        if (GetModuleHandleA("steam_api64.dll") != nullptr && i >= 3) {
            // Give SteamAPI_Init a moment, then keep checking until hooked
            steam_p2p::Tick();
        }
        Sleep(1000);
    }
    return 0;
}
} // namespace

extern "C" __declspec(dllexport) const T7PlusAddonApi* __cdecl T7Plus_GetAddonApi(uint32_t expectedVersion) {
    if (expectedVersion != T7PLUS_ADDON_API_VERSION) return nullptr;
    if (!g_addonApiReady.load(std::memory_order_acquire)) return nullptr;
    return &g_addonApi;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID /*lpReserved*/) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        HANDLE hThread = CreateThread(nullptr, 0, InitThread, hModule, 0, nullptr);
        if (hThread) CloseHandle(hThread);
    } else if (ul_reason_for_call == DLL_PROCESS_DETACH) {
        if (g_initDone.exchange(false)) {
            punish_game::Shutdown();
            MH_DisableHook(MH_ALL_HOOKS);
            MH_Uninitialize();
            boot_and_menu::Shutdown();
            online_rematch::Shutdown();
            steam_p2p::Shutdown();
            savestate::Shutdown();
            frame_timing::Shutdown();
            t7plus::ShutdownCommon();
        }
    }
    return TRUE;
}
