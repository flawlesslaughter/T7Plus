#pragma once
#include <cstdint>

// Shared C-ABI interop between core t7plus.dll and optional drop-in add-on DLLs
// (e.g., t7plus_extrastages.dll). Resolved dynamically via GetProcAddress so
// neither DLL has a hard import dependency on the other.

constexpr uint32_t T7PLUS_ADDON_API_VERSION = 1;

// Capability bits advertised in T7PPacket::flags on Steam P2P channel 77
constexpr uint32_t T7P_CAP_FAST_LOBBY_SKIP = 0x00000001u;
constexpr uint32_t T7P_CAP_REMATCH_OPTIONS = 0x00000002u;
constexpr uint32_t T7P_CAP_EXTRA_STAGES    = 0x00000004u;
constexpr uint32_t T7P_CAP_ONLINE_BASE0    = 0x00000008u; // wants online base input delay 0 (both sides must have it)
constexpr uint32_t T7P_CAP_ONLINE_ROLLBACK = 0x00000010u; // wants the longer online rollback window + lower delay table (both sides must have it)

// Custom packet types >= 16 are reserved for optional add-ons (ignored by base t7plus.dll)
constexpr uint16_t T7P_CUSTOM_PKT_MIN      = 16;

using T7PlusPacketCallback   = void(__cdecl*)(uint64_t senderSteamId, uint16_t packetType, uint32_t seq, uint32_t flags, void* userCtx);
using T7PlusTeardownCallback = void(__cdecl*)(void* userCtx);

struct T7PlusAddonApi {
    uint32_t  apiVersion;
    uint32_t  structSize;
    uintptr_t gameBase;

    // Shared logging (writes to t7plus.log)
    void     (__cdecl* LogLine)(const char* msg);

    // Steam P2P channel 77 bridge
    bool     (__cdecl* PeerHasT7Plus)();
    bool     (__cdecl* PeerKnownT7Plus)();
    uint64_t (__cdecl* GetPeerSteamId)();
    uint32_t (__cdecl* GetPeerCaps)();
    void     (__cdecl* AddLocalCaps)(uint32_t capBits);
    bool     (__cdecl* SendCustomPacket)(uint16_t packetType, uint32_t seq, uint32_t flags);
    bool     (__cdecl* RegisterPacketHandler)(uint16_t packetType, T7PlusPacketCallback fn, void* userCtx);
    bool     (__cdecl* RegisterTeardownCallback)(T7PlusTeardownCallback fn, void* userCtx);

    // Stage helpers
    int      (__cdecl* GetCurrentStageId)();
    bool     (__cdecl* ApplyNextBattleStage)(int stageId);
};

// Exported by t7plus.dll:
//   extern "C" __declspec(dllexport) const T7PlusAddonApi* __cdecl T7Plus_GetAddonApi(uint32_t expectedVersion);
using T7PlusGetAddonApi_t = const T7PlusAddonApi*(__cdecl*)(uint32_t expectedVersion);

// Optional export by add-on DLLs:
//   extern "C" __declspec(dllexport) uint32_t __cdecl T7PlusAddon_GetApiVersion();
// When present, T7PlusLauncher.exe waits for the named event "Local\\T7PlusAddonReady_<pid>" (up to 3 s) before it lets the
// game run, so hooks that are needed early (such as UE4's FPakPlatformFile::MountAllPakFiles) are in place before main().
