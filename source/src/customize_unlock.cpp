// "Unlock all customization items": the question, the unlocking, and the save afterwards.
#include <windows.h>
#include <MinHook.h>
#include <atomic>
#include <cstdint>

#include "t7plus_common.h"
#include "customize_unlock.h"

// How the game does it: 0x337FC0 runs when the main menu opens. With 2000+ matches it sets flag 452 and calls 0x2B87A0, which
// unlocks story, gallery, jukebox and customization. The customization part is 0x3254E0 (items) + 0x31FA10 (player panels).
// We walk the same two lists, so story and gallery progress are left alone.
// On top of that we unlock what the shop sells for Fight Money: the game's own list leaves out 496 of those (five characters).
// Each item is unlocked the way the Customization shop does it (0x406715): set the flag, mark it as seen.

namespace customize_unlock {
namespace {

constexpr uintptr_t RVA_SAVEDATA_MGR_PTR = 0x034CE450;
constexpr uintptr_t OFF_UNLOCK_FLAGS     = 0x1718;      // inside the save data manager
constexpr uintptr_t RVA_ITEM_LIST_PTR    = 0x034CE870;  // customize_item_data
constexpr uintptr_t RVA_PANEL_LIST_PTR   = 0x034CE808;  // character_panel_list
constexpr uintptr_t RVA_LIST_DATA        = 0x00329170;  // data* (list, 0): u16 count at +8, entries from +0x10
constexpr uintptr_t RVA_FLAG_STATE       = 0x002B83A0;  // (flags, id): 1 = locked, 2 = unlocked + new, 0 = unlocked
constexpr uintptr_t RVA_FLAG_SET         = 0x002B8590;  // (flags, id, showDialog, checkIntegrity)
constexpr uintptr_t RVA_FLAG_MARK_SEEN   = 0x002B8470;  // (flags, id): no NEW badge
constexpr uintptr_t RVA_IS_DLC_TYPE     = 0x00324AD0;  // (type): 1 = item type that comes with DLC, never touched here
constexpr uintptr_t RVA_SAVE_MAIN_DATA   = 0x002B0060;  // (mgr, ctx): the game's normal save, waits until done
constexpr uintptr_t RVA_SAVE_WRITE       = 0x002B0110;  // (mgr, ctx): writes the main save, 0 = ok
constexpr uintptr_t RVA_MESSAGE_BOX      = 0x0041A000;  // (owner - 8, ctx, text, button0, button1 or null, 0): 1 = button0
constexpr uintptr_t RVA_MENU_MAIN_INPUT  = 0x004D08C0;  // SwfMainMenuConsole, top level (this, ctx)
constexpr uintptr_t RVA_MENU_SUB_INPUT   = 0x004D0D40;  // SwfMainMenuConsole, submenu   (this, ctx)

constexpr uint32_t  FLAG_COUNT           = 0x8CB * 8;
constexpr uint8_t   TYPE_FIGHT_MONEY     = 3;           // the shop sells it for Fight Money
constexpr int32_t   MAIN_ID_CUSTOMIZATION = 4;

using MenuInput_t  = void(__fastcall*)(uint8_t* menu, void* ctx);
using SaveWrite_t  = uint8_t(__fastcall*)(void* mgr, void* ctx);
using ListData_t   = uint8_t*(__fastcall*)(void* list, int index);
using FlagState_t  = int(__fastcall*)(void* flags, uint32_t id);
using FlagSet_t    = uint8_t(__fastcall*)(void* flags, uint32_t id, uint8_t showDialog, uint8_t check);
using FlagSeen_t   = void(__fastcall*)(void* flags, uint32_t id);
using MessageBox_t = uint8_t(__fastcall*)(void* ownerMinus8, void* ctx, const char* text, const char* b0, const char* b1, uint8_t alt);

struct ListLayout {
    const char* name;
    uintptr_t   listPtr;
    size_t      size, flagId, include, type;
    uint8_t     includeMask;
};
constexpr ListLayout kLists[] = {
    { "items",  RVA_ITEM_LIST_PTR,  0x40, 0x24, 0x20, 0x2C, 0x20 },
    { "panels", RVA_PANEL_LIST_PTR, 0x30, 0x20, 0x2C, 0x25, 0xFF },
};

MenuInput_t g_origMainInput = nullptr;
MenuInput_t g_origSubInput  = nullptr;
SaveWrite_t g_origSaveWrite = nullptr;
std::atomic<bool> g_settingsRequest{false};
bool g_asked = false;       // first-time question already answered
bool g_testNoSave = false;  // [Customization] UnlockTestNoSave=1

template <typename T> T Fn(uintptr_t rva) { return reinterpret_cast<T>(t7plus::g_base + rva); }

bool IsDlcType(uint8_t type) {
    // Same types as the game's own check at 0x324AD0, which is only about 0x29..0x40.
    return type >= 0x29 && type <= 0x40 && Fn<uint8_t(__fastcall*)(uint8_t)>(RVA_IS_DLC_TYPE)(type) != 0;
}

// Counts the items that are still locked, and unlocks them if asked. -1 = the game's lists can't be read.
int LockedItems(bool unlock) {
    __try {
        uint8_t* mgr = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_SAVEDATA_MGR_PTR);
        if (!mgr) return -1;
        void* flags = mgr + OFF_UNLOCK_FLAGS;
        int locked = 0;
        for (const ListLayout& l : kLists) {
            void* list = *reinterpret_cast<void**>(t7plus::g_base + l.listPtr);
            uint8_t* data = list ? Fn<ListData_t>(RVA_LIST_DATA)(list, 0) : nullptr;
            if (!data) return -1;
            const uint32_t count = *reinterpret_cast<uint16_t*>(data + 8);
            for (uint32_t i = 0; i < count; ++i) {
                const uint8_t* e = data + 0x10 + i * l.size;
                const uint32_t id = *reinterpret_cast<const uint32_t*>(e + l.flagId);
                const bool wanted = (e[l.include] & l.includeMask) != 0 || e[l.type] == TYPE_FIGHT_MONEY;
                if (!wanted || id == 0 || id >= FLAG_COUNT || IsDlcType(e[l.type])) continue;
                if (Fn<FlagState_t>(RVA_FLAG_STATE)(flags, id) != 1) continue;
                if (unlock && Fn<FlagSet_t>(RVA_FLAG_SET)(flags, id, 0, 1)) {
                    Fn<FlagSeen_t>(RVA_FLAG_MARK_SEEN)(flags, id);
                    continue;
                }
                ++locked;
            }
        }
        return locked;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// Waits for the player, so it must not be called inside __try (it switches to other game tasks meanwhile).
bool Ask(uint8_t* menu, void* ctx, const char* text, const char* yes, const char* no) {
    return Fn<MessageBox_t>(RVA_MESSAGE_BOX)(menu - 8, ctx, text, yes, no, 0) != 0;
}
void Tell(uint8_t* menu, void* ctx, const char* text) { Ask(menu, ctx, text, "OK", nullptr); }

void RememberAsked() {
    g_asked = true;
    if (!g_testNoSave) t7plus::SaveIniInt(L"Customization", L"UnlockAsked", 1);
}

void AskToUnlock(uint8_t* menu, void* ctx, bool fromSettings) {
    const bool yes = Ask(menu, ctx,
        "Unlock all customization items?\n"
        "WARNING: This changes your save file and could corrupt it.\n"
        "Back up your save first. This also applies to normal Tekken 7.",
        "Yes", "No");
    RememberAsked();
    if (!yes) {
        t7plus::Log("[Unlock] Answer: No.");
        if (!fromSettings) Tell(menu, ctx, "You can unlock everything later in T7+ Settings.");
        return;
    }
    const int before = LockedItems(false);
    const int left   = LockedItems(true);
    t7plus::Log("[Unlock] Answer: Yes. Locked before: %d, still locked: %d.", before, left);
    if (left != 0) {
        Tell(menu, ctx, "Some items could not be unlocked.");
        if (left < 0 || left == before) return;   // nothing changed, nothing to save
    }
    void* mgr = *reinterpret_cast<void**>(t7plus::g_base + RVA_SAVEDATA_MGR_PTR);
    const uint8_t saved = Fn<SaveWrite_t>(RVA_SAVE_MAIN_DATA)(mgr, ctx);
    t7plus::Log("[Unlock] Asked the game to save: %s.", saved ? "ok" : "not saved");
    if (left != 0) return;
    Tell(menu, ctx, saved ? "All customization items unlocked."
                          : "All customization items unlocked, but the game could not save yet.");
}

void __fastcall Hook_MainInput(uint8_t* menu, void* ctx) {
    const bool wasTop = menu[0x4B0] != 0;
    g_origMainInput(menu, ctx);
    if (g_asked || !wasTop || menu[0x4B0] != 0) return;
    if (*reinterpret_cast<int32_t*>(menu + 0x4B4) != MAIN_ID_CUSTOMIZATION) return;
    const int locked = LockedItems(false);
    t7plus::Log("[Unlock] Customization opened for the first time: %d items locked.", locked);
    if (locked > 0) AskToUnlock(menu, ctx, false);
    else g_asked = true;   // nothing to offer (this session)
}

void __fastcall Hook_SubInput(uint8_t* menu, void* ctx) {
    g_origSubInput(menu, ctx);
    if (!g_settingsRequest.exchange(false)) return;
    const int locked = LockedItems(false);
    if (locked == 0)     Tell(menu, ctx, "Customization already unlocked.");
    else if (locked < 0) Tell(menu, ctx, "Customization items can't be read right now.");
    else                 AskToUnlock(menu, ctx, true);
}

uint8_t __fastcall Hook_SaveWrite(void*, void*) {
    t7plus::Log("[Unlock] TEST MODE: the game wanted to save, blocked (UnlockTestNoSave=1).");
    return 0;   // what the game returns after a good save
}

} // namespace

void RequestFromSettings() { g_settingsRequest.store(true); }

void Initialize() {
    g_asked      = t7plus::g_cfg.unlockAsked;
    g_testNoSave = t7plus::g_cfg.unlockTestNoSave;
    auto hook = [](uintptr_t rva, void* detour, void** orig) {
        return MH_CreateHook(reinterpret_cast<LPVOID>(t7plus::g_base + rva), detour, orig) == MH_OK;
    };
    if (g_testNoSave && !hook(RVA_SAVE_WRITE, reinterpret_cast<void*>(&Hook_SaveWrite), reinterpret_cast<void**>(&g_origSaveWrite))) {
        t7plus::Log("[Unlock] TEST MODE: could not block saving, so the unlock is off.");
        return;
    }
    const bool ok = hook(RVA_MENU_MAIN_INPUT, reinterpret_cast<void*>(&Hook_MainInput), reinterpret_cast<void**>(&g_origMainInput))
                 && hook(RVA_MENU_SUB_INPUT,  reinterpret_cast<void*>(&Hook_SubInput),  reinterpret_cast<void**>(&g_origSubInput));
    t7plus::Log("[Unlock] Ready=%d, asked before=%d, saving %s.", ok, g_asked, g_testNoSave ? "BLOCKED (test mode)" : "normal");
}

} // namespace customize_unlock
