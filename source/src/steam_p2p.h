// Talking to the other player's T7Plus. See steam_p2p.cpp.
#pragma once
#include <cstdint>
#include "t7plus_addon_api.h"

namespace steam_p2p {

// Lazily hooks ISteamNetworking::SendP2PPacket once steam_api64.dll initializes.
// Safe to call every tick; cheap atomic no-op once hooked.
void Tick();

// Resets per-match peer handshake state when returning to lobby / menu.
void OnBattleTeardown();

// True if the current online opponent replied to our silent channel-77 handshake.
bool PeerHasT7Plus();
// PeerHasT7Plus(), or the current opponent is the one confirmed as Tekken 7+ earlier this session
// (survives battle teardown; used only for presentation like the fast loading screen).
bool PeerKnownT7Plus();
uint64_t GetPeerSteamId();

// Direct P2P rematch sync (channel 77) to bypass the 14.3s Steam lobby handshake.
void SendRematchGo(uint32_t seq);
bool HasPeerRematchGo(uint32_t seq);
void ResetRematchGo();

// Lobby rematch options (Random Stage / Character Select). Carried in existing packet flags.
bool     PeerSupportsRematchOptions();
void     SetLocalRematchGoExtra(uint32_t extraFlags); // added to every REMATCH_GO we send
uint32_t GetPeerRematchGoFlags();                     // flags of the newest REMATCH_GO from the peer
void     SendLeave();                                 // tell the peer we go back to the lobby (picked it, or let the vote run out)
bool     PeerLeftSince(uint64_t tickMs);              // peer said so at or after this GetTickCount64 time

// Add-on interop (channel 77 capability bits, custom packets >= 16, teardown notifications)
uint32_t GetPeerCaps();
void     OnLocalSettingsChanged();   // main menu only: forget the opponent so the next contact exchanges settings again
void     AddLocalCaps(uint32_t capBits);
bool     SendCustomPacket(uint16_t packetType, uint32_t seq, uint32_t flags);
bool     RegisterPacketHandler(uint16_t packetType, T7PlusPacketCallback fn, void* userCtx);
bool     RegisterTeardownCallback(T7PlusTeardownCallback fn, void* userCtx);

void Shutdown();

} // namespace steam_p2p
