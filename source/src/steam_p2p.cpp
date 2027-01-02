// Talking to the other player's T7Plus.
//
// Small packets go over the Steam connection the game already has with the opponent, on a channel the game doesn't use (77).
// First both sides say hello, which tells us whether the opponent has T7Plus and which features they have on. Without an
// answer every online feature stays off and the match plays like normal Tekken 7.
//
// Older versions ignore packet types and flags they don't know, so different versions can still play each other.
#include "steam_p2p.h"
#include "t7plus_common.h"

#include <MinHook.h>
#include <windows.h>
#include <atomic>
#include <cstring>

namespace steam_p2p {

namespace {

constexpr int      T7P_CHANNEL  = 77;
constexpr uint32_t T7P_MAGIC    = 0x31503754; // "T7P1"
constexpr uint16_t T7P_VERSION  = 1;

enum PacketType : uint16_t {
    PKT_HELLO      = 1,
    PKT_HELLO_ACK  = 2,
    PKT_REMATCH_GO = 3,
    PKT_CHARSEL    = 4,   // sent by v2.2 - v2.15 only: "I picked Character Select". No longer sent or acted on (the choice is in the GO).
    PKT_LEAVE      = 5,   // "I'm going back to the lobby" after a lobby match (older versions ignore unknown types)
};

#pragma pack(push, 1)
struct T7PPacket {
    uint32_t magic;
    uint16_t version;
    uint16_t type;
    uint32_t seq;
    uint32_t flags;
};
#pragma pack(pop)

// Steamworks v1.32 ISteamNetworking vtable layout
// [0] bool SendP2PPacket(CSteamID steamIDRemote, const void* pubData, uint32 cubData, int eP2PSendType, int nChannel)
// [1] bool IsP2PPacketAvailable(uint32* pcubMsgSize, int nChannel)
// [2] bool ReadP2PPacket(void* pubDest, uint32 cubDest, uint32* pcubMsgSize, uint64_t* psteamIDRemote, int nChannel)
using SteamNetworkingFn_t      = void*(__cdecl*)();
using SendP2PPacket_t          = bool(__fastcall*)(void* iface, uint64_t steamIdRemote, const void* pubData, uint32_t cubData, int sendType, int channel);
using IsP2PPacketAvailable_t   = bool(__fastcall*)(void* iface, uint32_t* pcubMsgSize, int channel);
using ReadP2PPacket_t          = bool(__fastcall*)(void* iface, void* pubDest, uint32_t cubDest, uint32_t* pcubMsgSize, uint64_t* pSteamIdRemote, int channel);

constexpr int k_EP2PSendReliable = 2;

std::atomic<bool>     g_hookAttempted{false};
std::atomic<bool>     g_hookInstalled{false};
void*                 g_steamNetIface      = nullptr;
SendP2PPacket_t       g_origSendP2PPacket  = nullptr;
IsP2PPacketAvailable_t g_isP2PAvail        = nullptr;
ReadP2PPacket_t       g_readP2P            = nullptr;
ULONGLONG             g_lastRetryMs        = 0;

std::atomic<uint64_t> g_peerSteamId{0};
std::atomic<uint64_t> g_lastConfirmedT7Peer{0};
std::atomic<bool>     g_sentHelloToPeer{false};
std::atomic<bool>     g_peerHasT7Plus{false};
std::atomic<uint32_t> g_peerRematchGoSeq{0};
std::atomic<uint32_t> g_localRematchGoSeq{0};
// Newest peer GO we already answered. Each side answers a given one only once, otherwise both would answer each other forever.
std::atomic<uint32_t> g_lastEchoedGoSeq{0};
// Features and rematch choice, carried in the 'flags' field so older versions just ignore them.
// HELLO / ACK: bit1 = "supports lobby rematch options".
// REMATCH_GO: bit8 = choice info present, bits 9-11 = choice, bits 16-23 = stage candidate.
constexpr uint32_t    CAP_REMATCH_OPTIONS = 0x2;
std::atomic<uint32_t> g_peerCaps{0};
std::atomic<uint32_t> g_extraLocalCaps{0};
std::atomic<uint32_t> g_peerGoFlags{0};
std::atomic<uint32_t> g_localGoExtra{0};
std::atomic<uint64_t> g_peerLeaveMs{0};      // when the peer's PKT_LEAVE arrived (0 = none)
ULONGLONG             g_lastHelloMs        = 0;

struct PacketHandlerEntry {
    uint16_t             type;
    T7PlusPacketCallback fn;
    void*                ctx;
};
struct TeardownEntry {
    T7PlusTeardownCallback fn;
    void*                  ctx;
};

constexpr int      MAX_CUSTOM_HANDLERS = 16;
constexpr int      MAX_TEARDOWN_CBS    = 16;
SRWLOCK            g_addonLock         = SRWLOCK_INIT;
PacketHandlerEntry g_customHandlers[MAX_CUSTOM_HANDLERS]{};
int                g_customHandlerCount = 0;
TeardownEntry      g_teardownCbs[MAX_TEARDOWN_CBS]{};
int                g_teardownCbCount    = 0;

void DispatchCustomPacket(uint64_t senderId, uint16_t type, uint32_t seq, uint32_t flags) {
    PacketHandlerEntry matched[MAX_CUSTOM_HANDLERS]{};
    int matchedCount = 0;
    AcquireSRWLockShared(&g_addonLock);
    for (int i = 0; i < g_customHandlerCount; ++i) {
        if (g_customHandlers[i].type == type && g_customHandlers[i].fn) {
            matched[matchedCount++] = g_customHandlers[i];
        }
    }
    ReleaseSRWLockShared(&g_addonLock);
    for (int i = 0; i < matchedCount; ++i) {
        matched[i].fn(senderId, type, seq, flags, matched[i].ctx);
    }
}

void NotifyTeardownCallbacks() {
    TeardownEntry snapshot[MAX_TEARDOWN_CBS]{};
    int count = 0;
    AcquireSRWLockShared(&g_addonLock);
    count = g_teardownCbCount;
    for (int i = 0; i < count; ++i) snapshot[i] = g_teardownCbs[i];
    ReleaseSRWLockShared(&g_addonLock);
    for (int i = 0; i < count; ++i) {
        if (snapshot[i].fn) snapshot[i].fn(snapshot[i].ctx);
    }
}

void SendT7PPacket(uint64_t peerId, PacketType type, uint32_t seq) {
    if (!g_steamNetIface || !g_origSendP2PPacket || peerId == 0) return;
    T7PPacket pkt{};
    pkt.magic   = T7P_MAGIC;
    pkt.version = T7P_VERSION;
    pkt.type    = static_cast<uint16_t>(type);
    pkt.seq     = seq;
    pkt.flags   = t7plus::g_cfg.fastLobbySkip ? 1u : 0u;
    if (t7plus::g_cfg.rematchOptions) pkt.flags |= CAP_REMATCH_OPTIONS;
    if (t7plus::g_cfg.onlineBaseDelayZero) pkt.flags |= T7P_CAP_ONLINE_BASE0;
    if (t7plus::g_cfg.onlineRollbackFrames > 0) pkt.flags |= T7P_CAP_ONLINE_ROLLBACK;
    pkt.flags  |= g_extraLocalCaps.load(std::memory_order_relaxed);
    if (type == PKT_REMATCH_GO) pkt.flags |= g_localGoExtra.load(std::memory_order_relaxed);
    g_origSendP2PPacket(g_steamNetIface, peerId, &pkt, sizeof(pkt), k_EP2PSendReliable, T7P_CHANNEL);
}

bool __fastcall Hook_SendP2PPacket(void* iface, uint64_t steamIdRemote, const void* pubData, uint32_t cubData, int sendType, int channel) {
    if (channel != T7P_CHANNEL && steamIdRemote != 0) {
        uint64_t prev = g_peerSteamId.load(std::memory_order_relaxed);
        if (prev != steamIdRemote) {
            g_peerSteamId.store(steamIdRemote, std::memory_order_relaxed);
            g_peerHasT7Plus.store(false, std::memory_order_relaxed);
            g_sentHelloToPeer.store(false, std::memory_order_relaxed);
            g_peerRematchGoSeq.store(0, std::memory_order_relaxed);
            g_lastEchoedGoSeq.store(0, std::memory_order_relaxed);
            g_peerCaps.store(0, std::memory_order_relaxed);
            g_peerGoFlags.store(0, std::memory_order_relaxed);
            g_peerLeaveMs.store(0, std::memory_order_relaxed);
            t7plus::Log("[P2P] Detected online opponent SteamID=%llu (channel=%d)",
                        static_cast<unsigned long long>(steamIdRemote), channel);
        }
        if (!g_sentHelloToPeer.exchange(true, std::memory_order_relaxed)) {
            g_lastHelloMs = GetTickCount64();
            SendT7PPacket(steamIdRemote, PKT_HELLO, 0);
            t7plus::Log("[P2P] Sent T7P_HELLO on ch %d -> %llu",
                        T7P_CHANNEL, static_cast<unsigned long long>(steamIdRemote));
        }
    }
    return g_origSendP2PPacket(iface, steamIdRemote, pubData, cubData, sendType, channel);
}

void TryInstallSteamHook() {
    if (g_hookInstalled.load(std::memory_order_relaxed)) return;
    ULONGLONG now = GetTickCount64();
    if (now - g_lastRetryMs < 1000) return;
    g_lastRetryMs = now;

    HMODULE hSteam = GetModuleHandleA("steam_api64.dll");
    if (!hSteam) return;

    auto pSteamNet = reinterpret_cast<SteamNetworkingFn_t>(GetProcAddress(hSteam, "SteamNetworking"));
    if (!pSteamNet) return;

    void* iface = pSteamNet();
    if (!iface) return;

    void** vtbl = *reinterpret_cast<void***>(iface);
    if (!vtbl || !vtbl[0] || !vtbl[1] || !vtbl[2]) return;

    g_steamNetIface = iface;
    g_isP2PAvail    = reinterpret_cast<IsP2PPacketAvailable_t>(vtbl[1]);
    g_readP2P       = reinterpret_cast<ReadP2PPacket_t>(vtbl[2]);

    MH_STATUS st = MH_CreateHook(vtbl[0], reinterpret_cast<LPVOID>(&Hook_SendP2PPacket),
                                 reinterpret_cast<LPVOID*>(&g_origSendP2PPacket));
    if (st == MH_OK || st == MH_ERROR_ALREADY_CREATED) {
        st = MH_EnableHook(vtbl[0]);
        if (st == MH_OK || st == MH_ERROR_ENABLED) {
            g_hookInstalled.store(true, std::memory_order_relaxed);
            t7plus::Log("[P2P] Hooked ISteamNetworking::SendP2PPacket (%p) cleanly. Silent auto-detect active on ch %d.",
                        vtbl[0], T7P_CHANNEL);
        }
    }
}

void DrainChannelSEH() {
    if (!g_steamNetIface || !g_isP2PAvail || !g_readP2P) return;
    __try {
        uint32_t msgSize = 0;
        int guard = 0;
        while (guard++ < 16 && g_isP2PAvail(g_steamNetIface, &msgSize, T7P_CHANNEL)) {
            uint8_t buf[64] = {};
            uint32_t readBytes = 0;
            uint64_t senderId = 0;
            if (!g_readP2P(g_steamNetIface, buf, sizeof(buf), &readBytes, &senderId, T7P_CHANNEL)) {
                break;
            }
            if (readBytes < sizeof(T7PPacket)) continue;
            T7PPacket pkt{};
            std::memcpy(&pkt, buf, sizeof(pkt));
            if (pkt.magic != T7P_MAGIC || pkt.version != T7P_VERSION) continue;

            if (g_peerSteamId.load(std::memory_order_relaxed) == 0 && senderId != 0) {
                g_peerSteamId.store(senderId, std::memory_order_relaxed);
            }

            if (pkt.type == PKT_HELLO || pkt.type == PKT_HELLO_ACK) {
                const bool theirs = (pkt.flags & T7P_CAP_ONLINE_ROLLBACK) != 0, ours = !t7plus::g_cfg.vanillaNetcode;
                if (!g_peerHasT7Plus.load(std::memory_order_relaxed) || g_peerCaps.load(std::memory_order_relaxed) != pkt.flags)
                    t7plus::Log("[Netcode] Ours: %s, opponent's: %s -> both use %s.", ours ? "improved" : "vanilla",
                                theirs ? "improved" : "vanilla", ours && theirs ? "improved" : "VANILLA");
                g_peerCaps.store(pkt.flags, std::memory_order_relaxed);
            }

            if (pkt.type == PKT_HELLO) {
                bool wasKnown = g_peerHasT7Plus.exchange(true, std::memory_order_relaxed);
                if (senderId) g_lastConfirmedT7Peer.store(senderId, std::memory_order_relaxed);
                SendT7PPacket(senderId, PKT_HELLO_ACK, 0);
                if (!wasKnown) {
                    t7plus::Log("[P2P] Received T7P_HELLO from %llu -> Peer has Tekken 7+! Sent ACK.",
                                static_cast<unsigned long long>(senderId));
                }
            } else if (pkt.type == PKT_HELLO_ACK) {
                if (senderId) g_lastConfirmedT7Peer.store(senderId, std::memory_order_relaxed);
                if (!g_peerHasT7Plus.exchange(true, std::memory_order_relaxed)) {
                    t7plus::Log("[P2P] Received T7P_HELLO_ACK from %llu -> Peer has Tekken 7+! Auto-rematch ARMED.",
                                static_cast<unsigned long long>(senderId));
                }
            } else if (pkt.type == PKT_CHARSEL) {
                t7plus::Log("[P2P] Opponent (older version) picked Character Select.");
            } else if (pkt.type == PKT_LEAVE) {
                if (senderId == g_peerSteamId.load(std::memory_order_relaxed)) {
                    g_peerLeaveMs.store(GetTickCount64(), std::memory_order_relaxed);
                    t7plus::Log("[P2P] Opponent is going back to the lobby.");
                }
            } else if (pkt.type == PKT_REMATCH_GO) {
                g_peerHasT7Plus.store(true, std::memory_order_relaxed);
                uint32_t prevPeerSeq = g_peerRematchGoSeq.load(std::memory_order_relaxed);
                if (pkt.seq >= prevPeerSeq) {
                    g_peerGoFlags.store(pkt.flags, std::memory_order_relaxed);
                }
                if (pkt.seq > prevPeerSeq) {
                    g_peerRematchGoSeq.store(pkt.seq, std::memory_order_relaxed);
                    t7plus::Log("[P2P] Received T7P_REMATCH_GO (seq=%u flags=0x%08X) from %llu",
                                pkt.seq, pkt.flags, static_cast<unsigned long long>(senderId));
                }
                // We were already ready for this rematch: answer at once. The slower PC then always gets our GO, even if we have stopped
                // waiting for it ourselves.
                uint32_t localSeq = g_localRematchGoSeq.load(std::memory_order_relaxed);
                if (localSeq >= pkt.seq && senderId != 0 &&
                    pkt.seq > g_lastEchoedGoSeq.load(std::memory_order_relaxed)) {
                    g_lastEchoedGoSeq.store(pkt.seq, std::memory_order_relaxed);
                    SendT7PPacket(senderId, PKT_REMATCH_GO, localSeq);
                }
            } else if (pkt.type >= T7P_CUSTOM_PKT_MIN) {
                DispatchCustomPacket(senderId, pkt.type, pkt.seq, pkt.flags);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

} // namespace

void Tick() {
    if (!g_hookInstalled.load(std::memory_order_relaxed)) {
        TryInstallSteamHook();
        return;
    }

    DrainChannelSEH();

    // Retry HELLO once after 2 seconds if peer hasn't replied yet (in case peer's P2P session wasn't open yet)
    uint64_t peer = g_peerSteamId.load(std::memory_order_relaxed);
    if (peer != 0 && !g_peerHasT7Plus.load(std::memory_order_relaxed)) {
        ULONGLONG now = GetTickCount64();
        if (g_lastHelloMs != 0 && now - g_lastHelloMs > 2500 && now - g_lastHelloMs < 6000) {
            g_lastHelloMs = now + 10000; // only retry once per match
            SendT7PPacket(peer, PKT_HELLO, 0);
        }
    }
}

void OnBattleTeardown() {
    uint64_t peer = g_peerSteamId.exchange(0, std::memory_order_relaxed);
    bool hadPeer  = g_peerHasT7Plus.exchange(false, std::memory_order_relaxed);
    g_sentHelloToPeer.store(false, std::memory_order_relaxed);
    g_peerRematchGoSeq.store(0, std::memory_order_relaxed);
    g_localRematchGoSeq.store(0, std::memory_order_relaxed);
    g_lastEchoedGoSeq.store(0, std::memory_order_relaxed);
    g_peerCaps.store(0, std::memory_order_relaxed);
    g_peerGoFlags.store(0, std::memory_order_relaxed);
    g_localGoExtra.store(0, std::memory_order_relaxed);
    g_peerLeaveMs.store(0, std::memory_order_relaxed);
    g_lastHelloMs = 0;
    if (peer != 0) {
        t7plus::Log("[P2P] Battle teardown -> cleared peer %llu (wasT7Plus=%d)",
                    static_cast<unsigned long long>(peer), hadPeer ? 1 : 0);
    }
    NotifyTeardownCallbacks();
}

bool PeerHasT7Plus() {
    return g_peerHasT7Plus.load(std::memory_order_relaxed);
}

bool PeerKnownT7Plus() {
    if (g_peerHasT7Plus.load(std::memory_order_relaxed)) return true;
    uint64_t peer = g_peerSteamId.load(std::memory_order_relaxed);
    return peer != 0 && peer == g_lastConfirmedT7Peer.load(std::memory_order_relaxed);
}

uint64_t GetPeerSteamId() {
    return g_peerSteamId.load(std::memory_order_relaxed);
}

void SendRematchGo(uint32_t seq) {
    uint32_t prevLocal = g_localRematchGoSeq.load(std::memory_order_relaxed);
    if (seq > prevLocal) {
        g_localRematchGoSeq.store(seq, std::memory_order_relaxed);
    }
    uint64_t peer = g_peerSteamId.load(std::memory_order_relaxed);
    if (peer != 0) {
        SendT7PPacket(peer, PKT_REMATCH_GO, seq);
        t7plus::Log("[P2P] Sent T7P_REMATCH_GO (seq=%u) -> %llu",
                    seq, static_cast<unsigned long long>(peer));
    }
}

bool HasPeerRematchGo(uint32_t seq) {
    DrainChannelSEH();
    return g_peerRematchGoSeq.load(std::memory_order_relaxed) >= seq;
}

bool PeerSupportsRematchOptions() {
    return g_peerHasT7Plus.load(std::memory_order_relaxed) &&
           (g_peerCaps.load(std::memory_order_relaxed) & CAP_REMATCH_OPTIONS) != 0;
}

void SetLocalRematchGoExtra(uint32_t extraFlags) {
    g_localGoExtra.store(extraFlags, std::memory_order_relaxed);
}

void SendLeave() {
    uint64_t peer = g_peerSteamId.load(std::memory_order_relaxed);
    if (peer != 0 && g_peerHasT7Plus.load(std::memory_order_relaxed)) {
        SendT7PPacket(peer, PKT_LEAVE, 0);
        t7plus::Log("[P2P] Told the opponent we are going back to the lobby.");
    }
}

bool PeerLeftSince(uint64_t tickMs) {
    DrainChannelSEH();
    const uint64_t t = g_peerLeaveMs.load(std::memory_order_relaxed);
    return t != 0 && t >= tickMs;
}

uint32_t GetPeerRematchGoFlags() {
    return g_peerGoFlags.load(std::memory_order_relaxed);
}

void ResetRematchGo() {
    g_peerGoFlags.store(0, std::memory_order_relaxed);
    g_peerRematchGoSeq.store(0, std::memory_order_relaxed);
    g_localRematchGoSeq.store(0, std::memory_order_relaxed);
    g_lastEchoedGoSeq.store(0, std::memory_order_relaxed);
}

uint32_t GetPeerCaps() {
    return g_peerCaps.load(std::memory_order_relaxed);
}

// HELLO (which carries our settings) goes out once per opponent. After a settings change, meeting the same opponent again
// must exchange them again, or the two PCs would run different netcode.
void OnLocalSettingsChanged() {
    g_peerSteamId.store(0, std::memory_order_relaxed);
    g_peerHasT7Plus.store(false, std::memory_order_relaxed);
    g_sentHelloToPeer.store(false, std::memory_order_relaxed);
    g_peerCaps.store(0, std::memory_order_relaxed);
    g_lastHelloMs = 0;
}

void AddLocalCaps(uint32_t capBits) {
    g_extraLocalCaps.fetch_or(capBits, std::memory_order_relaxed);
}

bool SendCustomPacket(uint16_t packetType, uint32_t seq, uint32_t flags) {
    if (packetType < T7P_CUSTOM_PKT_MIN) return false;
    uint64_t peer = g_peerSteamId.load(std::memory_order_relaxed);
    if (!g_steamNetIface || !g_origSendP2PPacket || peer == 0) return false;
    T7PPacket pkt{};
    pkt.magic   = T7P_MAGIC;
    pkt.version = T7P_VERSION;
    pkt.type    = packetType;
    pkt.seq     = seq;
    pkt.flags   = flags;
    return g_origSendP2PPacket(g_steamNetIface, peer, &pkt, sizeof(pkt), k_EP2PSendReliable, T7P_CHANNEL);
}

bool RegisterPacketHandler(uint16_t packetType, T7PlusPacketCallback fn, void* userCtx) {
    if (packetType < T7P_CUSTOM_PKT_MIN || !fn) return false;
    AcquireSRWLockExclusive(&g_addonLock);
    bool ok = false;
    if (g_customHandlerCount < MAX_CUSTOM_HANDLERS) {
        g_customHandlers[g_customHandlerCount++] = { packetType, fn, userCtx };
        ok = true;
    }
    ReleaseSRWLockExclusive(&g_addonLock);
    return ok;
}

bool RegisterTeardownCallback(T7PlusTeardownCallback fn, void* userCtx) {
    if (!fn) return false;
    AcquireSRWLockExclusive(&g_addonLock);
    bool ok = false;
    if (g_teardownCbCount < MAX_TEARDOWN_CBS) {
        g_teardownCbs[g_teardownCbCount++] = { fn, userCtx };
        ok = true;
    }
    ReleaseSRWLockExclusive(&g_addonLock);
    return ok;
}

void Shutdown() {
    g_hookInstalled.store(false, std::memory_order_relaxed);
    g_steamNetIface = nullptr;
}

} // namespace steam_p2p
