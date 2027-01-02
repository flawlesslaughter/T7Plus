// Startup, main menu and loading screens:
//   1.  Fast boot: no logo movies, no title screen
//   1b. No first-start popups (the server / region question stays)
//   2.  A shorter main menu with Replays and T7+ Settings, no news panel, no NEW badges
//   3.  Practice and VS load without the "GET READY FOR THE NEXT BATTLE" screen
//
// WaitFrames and PollUiInput are hooked here. The game runs them every frame in every menu, so other features get their
// "once per frame" and "which buttons were pressed" calls from those two hooks.
#include "punish_game.h"
#include "punish_menu.h"
#include "boot_and_menu.h"
#include "save_prompt.h"
#include "savestate.h"
#include "t7plus_common.h"
#include "steam_p2p.h"
#include "customize_unlock.h"
#include "lobby_controls.h"

#include <MinHook.h>
#include <windows.h>
#include <intrin.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cstdarg>
#include <cstdio>

namespace boot_and_menu {

namespace {

// Addresses in TekkenGame-Win64-Shipping.exe (TimeDateStamp 0x63EB1C19)
// --- Boot / Logo / Title / First-Boot & Fresh-Save Dialogs ---
constexpr uintptr_t RVA_CLOGOMODE_EXEC       = 0x00422820; // Plays BNE/NVIDIA/UE4/Legal logos, sets [this+0x60]=1
constexpr uintptr_t RVA_SWFTITLE_EXEC        = 0x00532910; // "Press Any Button" screen (SW_UI_Title)
constexpr uintptr_t RVA_OPENING_MOVIE_PLAY   = 0x0044A020; // SW_UI_Movie play(mgr*, "Opening", player, 0)
constexpr uintptr_t RVA_OPENING_PLAY_RET     = 0x003EE591; // ...its call inside the opening-movie function 0x3EE540
constexpr uintptr_t RVA_OPENING_IS_DONE      = 0x003EE4B0; // bool(self): opening movie finished
constexpr uintptr_t RVA_OPENING_DONE_RET1    = 0x003EE5A6; // the two checks inside 0x3EE540's wait loop
constexpr uintptr_t RVA_OPENING_DONE_RET2    = 0x003EE5E6;
constexpr uintptr_t RVA_SWFTITLE_WAIT_RET    = 0x00532999; // Return addr of WaitFrames(ctx, 0x3C) inside SwfTitle::exec
constexpr uintptr_t RVA_SWFTITLE_POLL_START  = 0x005329A0; // PollUiInput loop inside SwfTitle::exec
constexpr uintptr_t RVA_SWFTITLE_POLL_END    = 0x005329D0;
constexpr uintptr_t RVA_WAIT_FRAMES          = 0x005463D0; // WaitFrames(ctx, nFrames)
constexpr uintptr_t RVA_POLL_UI_INPUT        = 0x003ED5F0; // PollUiInput(uiInputMgr, uint32_t* outMask, int mode)
constexpr uintptr_t RVA_SAVEDATA_MGR_PTR     = 0x034CE450; // Global SaveDataMgr*
constexpr uintptr_t RVA_SAVE_MAIN_DATA       = 0x002B0060; // bool SaveMainData(saveMgr*, ctx)
constexpr uintptr_t RVA_STARTUP_EXEC         = 0x00436090; // CStartUpCheck::exec (save load + EULA + Cosmos + Main Menu prep)
constexpr uintptr_t RVA_STARTUP_COSMOS_LOGIN = 0x00434B20; // Cosmos online auth/config (KEPT for Online Mode; timed in log)
constexpr uintptr_t RVA_STARTUP_TELEMETRY    = 0x00433360; // Bandai Namco telemetry JSON upload (dlc/country/wired/usage)
constexpr uintptr_t RVA_STARTUP_WINRATES     = 0x00432C20; // Global character win-rate HTTP fetch from Bandai Namco Japan
constexpr uintptr_t RVA_GET_INPUT_MGR        = 0x002C57A0; // Input manager singleton getter (used by SwfTitle exit)
constexpr uintptr_t RVA_SET_ACTIVE_INPUTS    = 0x002C5240; // Enables P1/P2 inputs on Title exit
constexpr uintptr_t RVA_STARTUP_EXEC_EULA    = 0x00435D20; // CStartUpCheck::execEULA (EULA + Privacy Policy + Telemetry)
constexpr uintptr_t RVA_SERVER_SELECT_WAIT   = 0x0046C740; // Server/Region selection wait (fresh save) — the black boot screen is lifted here
constexpr uintptr_t RVA_SAVELOAD_ALERT_EXEC  = 0x0052C180; // SwfSaveLoadAlertDialog::exec ("This game uses auto-save...")
constexpr uintptr_t RVA_STARTUP_NOTICE_DLG   = 0x00435EC0; // CStartUpCheck notice dialog helper (S2/S3 save notices vs errors)
constexpr uintptr_t RVA_MAINMENU_FIRST_POPUP = 0x004D3410; // Main Menu first-entry popups (S5 update info, 2 image banners, ESRB)
constexpr uintptr_t RVA_UNLOCK_ADD_PRESENTER = 0x00544B10; // SwfUnlockDialog presenter registration (DLC / Season Pass unlock popups)
constexpr uintptr_t RVA_UNLOCK_WAIT_INPUT    = 0x005445C0; // SwfUnlockDialog::waitInput (returns 1 = Skip All)

// --- Main Menu (SwfMainMenuConsole) ---
constexpr uintptr_t RVA_MAIN_MENU_LABELS     = 0x0343D9B0; // const char*[11] localization keys for $Main0..$Main10
constexpr uintptr_t RVA_MAIN_MENU_IDS        = 0x0343DA08; // int32_t[11] main menu item IDs
constexpr uintptr_t RVA_MAIN_MENU_PLAYGO_EN  = 0x0343DA38; // uint8_t[11] enabled flags during PlayGo
constexpr uintptr_t RVA_MAIN_MENU_NORMAL_EN  = 0x0343DA48; // uint8_t[11] enabled flags normally
constexpr uintptr_t RVA_MAIN_MENU_COUNT_INSN = 0x004D2314; // mov dword ptr [rbx+0x4bc], 0xb  (C7 83 BC 04 00 00 0B 00 00 00)

constexpr uintptr_t RVA_MAIN_MENU_CURSOR     = 0x034D67A8; // int32_t g_mainCursor
constexpr uintptr_t RVA_MAIN_MENU_PREV_CUR   = 0x034D67AC; // int32_t g_prevMainCursor
constexpr uintptr_t RVA_MAIN_MENU_SUB_CUR    = 0x034D67B0; // int32_t g_subCursor
constexpr uintptr_t RVA_MAIN_MENU_SUB_EN     = 0x0343DA34; // uint8_t[4] PlayGo enabled flags for MainID 2 submenu
constexpr uintptr_t RVA_MAIN_MENU_SUB_NORM   = 0x0343DA54; // uint8_t[4] Normal enabled flags for MainID 2 submenu
constexpr uintptr_t RVA_SUBMENU_ID2_COUNT    = 0x004D0DC9; // mov r8d, 4 (41 B8 04 00 00 00) in submenu Up/Down handler
constexpr uintptr_t RVA_SUBMENU_POP          = 0x004CE740; // Populates right-hand submenu rows/labels for current MainID
constexpr uintptr_t RVA_IS_DIRECT_ITEM       = 0x004D1030; // Returns 1 if pressing Cross exits menu, 0 if opens/stays in submenu
constexpr uintptr_t RVA_IS_DIRECT_SUB_RET    = 0x004D0EA6; // Return addr of 0x4D1030 inside submenu confirm handler
constexpr uintptr_t RVA_SUB_DECIDE_PLAY_RET  = 0x004D0ED2; // Return addr of SwfPlayLabel("Decide") after submenu confirm
constexpr uintptr_t RVA_SET_LOC_VAR          = 0x004570E0; // void(swf, varName, locKey, 0, flag, 0x400)
constexpr uintptr_t RVA_SET_TEXT_VAR         = 0x00458250; // void(swf, varName, text, 0, 0, 0x400, 1, 0)
constexpr uintptr_t RVA_STR_SUB_NORMAL       = 0x02832A80; // "Normal"
constexpr uintptr_t RVA_STR_SUB_OFF          = 0x0283277C; // "Off"
constexpr uintptr_t RVA_STR_SUB_SELECT       = 0x0283284C; // "Select"
constexpr uintptr_t RVA_DESC_BAR_PTR         = 0x034D6780; // Bottom description bar widget*
constexpr uintptr_t RVA_SET_DESC_TEXT        = 0x004C9B40; // void(descBar*, int, const char* key)
constexpr uintptr_t RVA_SWF_GOTO_LABEL       = 0x00453E70; // void(swfMovie*, void* clip, const char* label)
constexpr uintptr_t RVA_SWF_GOTO_FRAME       = 0x00454000; // void(swfMovie*, void* clip, int frame1Based)
constexpr uintptr_t RVA_HAS_CHAR_CUST_NEW    = 0x00417580; // bool()
constexpr uintptr_t RVA_SET_NEXT_SCENE       = 0x020FFB80; // void(sceneMgr*, int scene): *(mgr+0x80)=scene
constexpr uintptr_t RVA_SWF_PLAY_LABEL       = 0x00453950; // void(swfMovie*, const char* path, const char* label) (gotoAndPlay-style)
constexpr uintptr_t RVA_UI_MOVIE_STATE       = 0x0044F730; // int(movieMgr*, int movieId): -1 none, 0 playing, !=0 finished
constexpr uintptr_t RVA_MAKUAI_MOVIE_WAIT_RET = 0x004D52AD; // makuai exec: waits for movie 7 ("GET READY") before Start_PanelMove
constexpr uintptr_t RVA_SETUP_MOVIE_WAIT_RET  = 0x003F1C7D; // setup_makuai: waits for movie 7 before returning (delays loading)
constexpr int       MAKUAI_GET_READY_MOVIE   = 7;
constexpr int       STAGE_SELECT_BG_MOVIE    = 8;          // started by stage select at 0x52E048/0x52E055
constexpr uintptr_t RVA_UI_MOVIE_PREPARE     = 0x0044FE10; // void(movieMgr*, int id): clears current (+0x40), sets Rep_STARTMOVIE texture
constexpr uintptr_t RVA_UI_MOVIE_PLAY        = 0x0044FAF0; // void(movieMgr*, int id): plays it, sets current (+0x40)
constexpr uintptr_t RVA_MAKUAI_PREPARE_RET   = 0x004D5284; // makuai exec: prepare(movie 7)
constexpr uintptr_t RVA_MAKUAI_PLAY_RET      = 0x004D5291; // makuai exec: play(movie 7)
constexpr uintptr_t RVA_UI_MOVIE_LOAD        = 0x0044F7F0; // void(movieMgr*, ctx, int id): waits for mgr+0x50, then queues the movie (stage select: 0x52D8D2)
constexpr uintptr_t RVA_UI_MOVIE_ACTIVE      = 0x0044F7E0; // bool(movieMgr*): a movie is current (+0x40 != 0)
constexpr uintptr_t RVA_SETUP_ACTIVE_RET1    = 0x003F1C34; // setup_makuai: "wait until a movie is playing" loop
constexpr uintptr_t RVA_SETUP_ACTIVE_RET2    = 0x003F1C55;
constexpr int       GAMEMODE_OFFLINE_VS      = 6;
constexpr int       GAMEMODE_ONLINE          = 4;          // lobby / quick match / ranked
constexpr uintptr_t RVA_MAINMENU_NEWS_UPDATE = 0x004D1C70; // void(mainMenu*, ctx): per-frame news panel (L2/R2 page, Square enlarge, auto-rotate)
constexpr uintptr_t RVA_SWF_SET_VISIBLE      = 0x00458AD0; // bool(swfMovie*, const char* path, bool visible)
constexpr uintptr_t RVA_STR_NEWS_MC          = 0x02834C60; // "News_mc" (mainMenu+0x480)
// Button-guide format strings for main menu presets 2/5 (top level) and 3/6 (submenu), each used only once
// (0x45C686 / 0x45C72E / 0x45C82F / 0x45C8FE). Pairs are icon+text: Select, Confirm, [Back,] Display News[, L2R2 Change News].
// Cutting the string after the wanted pairs drops the news hints (extra printf args are ignored).
constexpr uintptr_t RVA_GUIDE_FMT_MAIN_P2    = 0x0280E948; // "%s %s   %s %s   %s %s" (preset 2: top level, no L2/R2)
constexpr uintptr_t RVA_GUIDE_FMT_SUB_P3     = 0x0280E9A0; // "%s %s   %s %s   %s %s   %s %s" (preset 3: submenu on enter)
constexpr uintptr_t RVA_GUIDE_FMT_MAIN       = 0x0280EA30; // "%s %s   %s %s   %s %s   %s%s %s" (preset 5)
constexpr size_t    GUIDE_FMT_MAIN_CUT       = 13;         // keep Select, Confirm
constexpr uintptr_t RVA_GUIDE_FMT_SUB        = 0x0280EAA0; // "%s %s   %s %s   %s %s   %s %s   %s%s %s" (preset 6)
constexpr size_t    GUIDE_FMT_SUB_CUT        = 21;         // keep Select, Confirm, Back
// "New" label strings passed to SwfGotoLabel for NEW badges (customization screens + main menu).
// Each call site's alternative is "Off", so swapping the label hides the badge.
constexpr uintptr_t RVA_NEW_LABELS[] = {
    0x028157D4, // SwfCharacterCustomize: character tiles Icon_State_mc
    0x02815884, // SwfCharacterCustomize: category icons Icon_state_%02d_mc
    0x028159DC, // SwfCharacterCustomize: item icons Icon_State_mc
    0x0284604C, // SwfPlayerCustomizeMenu
    0x0284614C, // SwfPlayerCustomizeMenu
    0x028461AC, // SwfPlayerCustomizeMenu
    0x028461DC, // SwfPlayerCustomizeMenu
    0x0284622C, // SwfPlayerCustomizeMenu
    0x0283279C, // Main menu NewMark_mc (vanilla menu path)
    0x028327B4, // Main menu NewMark_mc (vanilla menu path)
    0x02851AEC, // Play-side character select Icon_State_mc
};
constexpr uintptr_t RVA_HAS_PLAYER_CUST_NEW  = 0x00501730; // bool()

constexpr uintptr_t RVA_RESTORE_MENU_CURSOR  = 0x004D20F0; // Restores [this+0x4b0] (main vs sub) on return from mode
constexpr uintptr_t RVA_RESOLVE_MENU_SEL     = 0x004D2560; // Maps (+0x4b4, +0x4b8) -> +0x4ec (final mode enum)
constexpr uintptr_t RVA_UPDATE_MENU_DESC     = 0x004D27A0; // Updates bottom description bar text
constexpr uintptr_t RVA_UPDATE_NEW_BADGES    = 0x004CFD80; // Updates NewMark_mc on top-level slots

// Existing localized string keys in .rdata (all languages supported natively)
constexpr uintptr_t RVA_STR_ONLINE           = 0x028328E0; // "menu_main_12" -> ONLINE
constexpr uintptr_t RVA_STR_VS_BATTLE        = 0x02832A60; // "menu_main_23" -> VS BATTLE
constexpr uintptr_t RVA_STR_PRACTICE         = 0x02832A70; // "menu_main_24" -> PRACTICE
constexpr uintptr_t RVA_STR_CUSTOMIZATION    = 0x02832910; // "menu_main_26" -> CUSTOMIZATION
constexpr uintptr_t RVA_STR_OPTIONS          = 0x02832930; // "menu_main_32" -> OPTIONS
constexpr uintptr_t RVA_STR_EXIT_GAME        = 0x02832978; // "menu_main_37" -> EXIT GAME
constexpr uintptr_t RVA_STR_DESC_VS_BATTLE   = 0x02834C68; // "menu_main_48" -> VS Battle description
constexpr uintptr_t RVA_STR_DESC_PRACTICE    = 0x02834CA8; // "menu_main_49" -> Practice description
constexpr uintptr_t RVA_STR_ON               = 0x02832544; // "On"
constexpr uintptr_t RVA_STR_OFF              = 0x0283255C; // "Off"

// --- Practice Mode "GET READY FOR THE NEXT BATTLE" (setup_makuai) ---
constexpr uintptr_t RVA_SETUP_MAKUAI         = 0x003F0E60; // TEKKEN::SCENE::CBattle::setup_makuai(CBattle*, ctx)
constexpr uintptr_t RVA_PRACTICE_READY       = 0x00437D70; // Called at 0x3F05DF right as Practice finishes loading
constexpr uintptr_t RVA_MAKUAI_BG_PTR        = 0x034D5CE0; // Global loading/fade overlay manager*
constexpr uintptr_t RVA_MAKUAI_BG_CREATE     = 0x00288EC0; // Creates 0x34D5CE0 if null (arg: cbattle + 8)
constexpr uintptr_t RVA_MAKUAI_BG_PREP1      = 0x004498D0; // void(bg*)
constexpr uintptr_t RVA_MAKUAI_BG_PREP2      = 0x00449370; // void(bg*, ctx)
constexpr uintptr_t RVA_UI_MOVIE_MGR_PTR     = 0x034D5D00; // SW_UI_Movie (stage/char select background animation)
constexpr uintptr_t RVA_UI_MOVIE_STOP_HIDE   = 0x0044FCC0; // Stops all movies in SW_UI_Movie & hides it (0x459550(swf, 0))
constexpr uintptr_t RVA_HIDE_TICKER_BAR      = 0x00547B10; // Hides bottom ticker/hint bar (called at 0x3F05E6)
constexpr uintptr_t RVA_SHOW_LOADING_ICON    = 0x004CD560; // Shows corner loading spinner (called at 0x3F02A9)
constexpr uintptr_t RVA_HIDE_LOADING_ICON    = 0x004CD4E0; // Hides corner loading spinner (called at 0x3F05EB)
constexpr uintptr_t RVA_FADE_MGR_PTR         = 0x034CE428; // SW_UI_FadeInOut manager* (3 layers, stride 0x40)
constexpr uintptr_t RVA_FADE_INSTANT_BLACK   = 0x002AAD40; // Instant alpha=1 (solid black) on layer ecx
constexpr uintptr_t RVA_FADE_INSTANT_CLEAR   = 0x002AAD80; // Instant alpha=0 (transparent) on layer ecx
constexpr uintptr_t RVA_FADE_IN_WAIT         = 0x002AB0D0; // FadeIn + wait(ctx, layer, duration)
constexpr uintptr_t RVA_FADE_IN              = 0x002AB150; // FadeIn(layer, duration)
constexpr uintptr_t RVA_FADE_OUT_WAIT        = 0x002AB290; // FadeOut + wait(ctx, layer, duration)
constexpr uintptr_t RVA_GAME_INSTANCE_PTR    = 0x034CE030;
constexpr uintptr_t RVA_GET_MODE_STRUCT      = 0x026061B0;
constexpr uintptr_t RVA_GET_PLAYER_CHAR_ID   = 0x002C8620;
constexpr uintptr_t RVA_CHAR_IS_VALID_DLC    = 0x0031E400;
constexpr uintptr_t RVA_CHAR_MGR_PTR         = 0x034CE7F8;
constexpr uintptr_t RVA_NEGAN_SETUP          = 0x003EEDE0; // Special setup for char 0x31

constexpr int32_t CLEAN_MENU_COUNT       = 8;
constexpr int32_t CUSTOM_ID_VS_BATTLE    = 5; // unused ID in the normal menu (0..12); 0x4D1030 already treats 5 as a direct item
constexpr int32_t CUSTOM_ID_PRACTICE     = 6; // normally Player Info; 0x4D1030 already treats 6 as a direct item
constexpr int32_t MAIN_ID_REPLAY         = 3; // The game's own My Replay & Tips (direct -> mode 8), description included
constexpr int32_t CUSTOM_ID_T7P_SETTINGS = 2; // normally the Offline submenu, unused here; 0x4D1030 already treats 2 as a submenu
constexpr int32_t T7P_SUBMENU_COUNT      = 2; // Row 0: Original Online Netcode and Latency, row 1: Unlock Customization (max 4)

using LogoExec_t          = void(__fastcall*)(void* thisPtr, void* ctx);
using TitleExec_t         = void(__fastcall*)(void* thisPtr, void* ctx);
using WaitFrames_t        = void(__fastcall*)(void* ctx, int frames);
using PollUiInput_t       = uint32_t*(__fastcall*)(void* mgr, uint32_t* outMask, int mode);
using SaveMainData_t      = uint8_t(__fastcall*)(void* saveMgr, void* ctx);
using StartupExec_t       = void(__fastcall*)(void* thisPtr, void* ctx);
using GetInputMgr_t       = void*(__fastcall*)();
using SetActiveInputs_t   = void(__fastcall*)(void* inputMgr, int count, const int* indices, int flag);
using StartupEula_t       = uint8_t(__fastcall*)(void* thisPtr, void* ctx);
using SaveLoadAlertExec_t = void(__fastcall*)(void* thisPtr, void* ctx);
using StartupNoticeDlg_t  = int(__fastcall*)(void* thisPtr, void* ctx, const char* msgKey, int arg4);
using MainMenuFirstPop_t  = void(__fastcall*)(void* taskMgr, void* ctx);
using UnlockAddPres_t     = uint8_t(__fastcall*)(void* thisPtr, void* presenterFn, int key);
using UnlockWaitInput_t   = uint8_t(__fastcall*)(void* thisPtr, void* ctx);
using RestoreMenuCur_t    = void(__fastcall*)(void* thisPtr);
using ResolveMenuSel_t    = void(__fastcall*)(void* thisPtr);
using UpdateMenuDesc_t    = void(__fastcall*)(void* thisPtr);
using UpdateNewBadges_t   = void(__fastcall*)(void* thisPtr);
using SetupMakuai_t       = void(__fastcall*)(void* cbattle, void* ctx);
using VoidNoArg_t         = void(__fastcall*)();
using VoidOnePtr_t        = void(__fastcall*)(void* ptr);
using VoidOneInt_t        = void(__fastcall*)(int val);
using FadeInWait_t        = void(__fastcall*)(void* ctx, int layer, double duration);
using FadeIn_t            = void(__fastcall*)(int layer, double duration);
using FadeOutWait_t       = void(__fastcall*)(void* ctx, int layer, double duration);
using SetDescText_t       = void(__fastcall*)(void* descBar, int idx, const char* key);
using SwfGotoLabel_t      = void(__fastcall*)(void* swfMovie, void* clip, const char* label);
using SwfGotoFrame_t      = void(__fastcall*)(void* swfMovie, void* clip, int frame);
using SetLocVar_t         = void(__fastcall*)(void* swfMovie, const char* varName, const char* key, uint64_t r9, uint8_t a5, uint32_t a6);
using SetTextVar_t        = void(__fastcall*)(void* swfMovie, const char* varName, const char* text, uint64_t r9, uint8_t a5, uint32_t a6, uint8_t a7, uint8_t a8);
using SubmenuPop_t        = void(__fastcall*)(void* thisPtr);
using IsDirectItem_t      = uint8_t(__fastcall*)(void* thisPtr);
using BoolNoArg_t         = uint8_t(__fastcall*)();
using BgCreate_t          = void(__fastcall*)(void* battleSub);
using BgPrep1_t           = void(__fastcall*)(void* bg);
using BgPrep2_t           = void(__fastcall*)(void* bg, void* ctx);
using GetModeStruct_t     = void*(__fastcall*)(void* subObj);
using GetCharId_t         = int(__fastcall*)(void* modeStruct, int playerIdx);
using IsValidDlc_t        = uint8_t(__fastcall*)(void* charMgr, int charId);
using NeganSetup_t        = void*(__fastcall*)(void* battleSub);

LogoExec_t          g_origLogoExec          = nullptr;
using MoviePlay_t     = uint64_t(__fastcall*)(void* mgr, const char* name, void* player, int flag);
using OpeningDone_t   = uint8_t(__fastcall*)(void* self);
MoviePlay_t         g_origMoviePlay         = nullptr;
OpeningDone_t       g_origOpeningDone       = nullptr;
TitleExec_t         g_origTitleExec         = nullptr;
WaitFrames_t        g_origWaitFrames        = nullptr;
PollUiInput_t       g_origPollUiInput       = nullptr;
StartupExec_t       g_origStartupExec       = nullptr;
StartupExec_t       g_origCosmosLogin       = nullptr;
StartupExec_t       g_origStartupTelemetry  = nullptr;
StartupExec_t       g_origStartupWinRates   = nullptr;
StartupExec_t       g_origServerSelectWait  = nullptr;
StartupEula_t       g_origStartupEula       = nullptr;
SaveLoadAlertExec_t g_origSaveLoadAlertExec = nullptr;
StartupNoticeDlg_t  g_origStartupNoticeDlg  = nullptr;
MainMenuFirstPop_t  g_origMainMenuFirstPop  = nullptr;
UnlockAddPres_t     g_origUnlockAddPres     = nullptr;
UnlockWaitInput_t   g_origUnlockWaitInput   = nullptr;
RestoreMenuCur_t    g_origRestoreMenuCur    = nullptr;
ResolveMenuSel_t    g_origResolveMenuSel    = nullptr;
UpdateMenuDesc_t    g_origUpdateMenuDesc    = nullptr;
UpdateNewBadges_t   g_origUpdateNewBadges   = nullptr;
SubmenuPop_t        g_origSubmenuPop        = nullptr;
IsDirectItem_t      g_origIsDirectItem      = nullptr;
std::atomic<bool>   g_suppressNextSubDecide{false};
SwfGotoLabel_t      g_origSwfGotoLabel      = nullptr;
using NewsUpdate_t    = void(__fastcall*)(void* mainMenu, void* ctx);
using SwfSetVisible_t = uint8_t(__fastcall*)(void* swfMovie, const char* path, uint8_t visible);
NewsUpdate_t        g_origNewsUpdate        = nullptr;
using SetNextScene_t  = void(__fastcall*)(void* mgr, int scene);
SetNextScene_t      g_origSetNextScene      = nullptr;
SwfGotoLabel_t      g_origSwfPlayLabel      = nullptr;
using UiMovieState_t  = int(__fastcall*)(void* movieMgr, int movieId);
UiMovieState_t      g_origUiMovieState      = nullptr;
std::atomic<bool>   g_vsGetReadySkipped{false};
using UiMovieCall_t   = void(__fastcall*)(void* movieMgr, int movieId);
UiMovieCall_t       g_origUiMoviePrepare    = nullptr;
UiMovieCall_t       g_origUiMoviePlay       = nullptr;
using UiMovieActive_t = uint8_t(__fastcall*)(void* movieMgr);
UiMovieActive_t     g_origUiMovieActive     = nullptr;
SetupMakuai_t       g_origSetupMakuai       = nullptr;
VoidNoArg_t         g_origPracticeReady     = nullptr;
VoidOneInt_t        g_origFadeInstantClr    = nullptr;
FadeInWait_t        g_origFadeInWait        = nullptr;
FadeIn_t            g_origFadeIn            = nullptr;
FadeOutWait_t       g_origFadeOutWait       = nullptr;

std::atomic<bool>     g_inBootPhase{false};
std::atomic<uint64_t> g_bootPhaseStartMs{0};
std::atomic<bool>     g_inFirstBootTitle{false};
std::atomic<bool>     g_didFirstBootTitle{false};
std::atomic<bool>     g_holdPracticeBlack{false};
std::atomic<uint64_t> g_holdBlackStartMs{0};
// True from skipping the Practice loading screen until the first live tick. Separate from the hold: on a load longer than
// the 15 s limit the hold ends early, but the black must still be cleared on the first live tick.
std::atomic<bool>     g_practiceBlackUp{false};
bool                  g_menuTablesPatched = false;

void SetBlackCurtainInstant(bool solidBlack);
void StopUiBackgroundMovieAndOverlays();

bool IsInBootPhase() {
    if (!g_inBootPhase.load(std::memory_order_acquire)) return false;
    uint64_t startMs = g_bootPhaseStartMs.load(std::memory_order_relaxed);
    if (startMs != 0 && (GetTickCount64() - startMs) > 25000ULL) {
        g_inBootPhase.store(false, std::memory_order_release);
        __try { SetBlackCurtainInstant(false); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        return false;
    }
    return true;
}

void EndBootPhaseIfActive(const char* reason) {
    if (g_inBootPhase.exchange(false, std::memory_order_acq_rel)) {
        uint64_t startMs = g_bootPhaseStartMs.load(std::memory_order_relaxed);
        uint64_t elapsed = startMs ? (GetTickCount64() - startMs) : 0;
        __try { SetBlackCurtainInstant(false); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        t7plus::Log("[Boot] Reached %s (+%llums since CLogoMode). Lifted boot black curtain.",
                    reason, static_cast<unsigned long long>(elapsed));
    }
}

bool PatchBytes(uintptr_t addr, const void* src, size_t len) {
    DWORD oldProt = 0;
    if (!VirtualProtect(reinterpret_cast<LPVOID>(addr), len, PAGE_EXECUTE_READWRITE, &oldProt)) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(addr), src, len);
    DWORD dummy = 0;
    VirtualProtect(reinterpret_cast<LPVOID>(addr), len, oldProt, &dummy);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(addr), len);
    return true;
}

int QueryGameModeSafe(void** outModeStruct = nullptr) {
    __try {
        uint8_t* gi = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_GAME_INSTANCE_PTR);
        if (!gi) return -1;
        uint8_t* sub = gi + 0x460;
        void** vtbl = *reinterpret_cast<void***>(sub);
        if (!vtbl || !vtbl[2]) return -1;
        using GetObj_t = void*(__fastcall*)(void*);
        void* obj = reinterpret_cast<GetObj_t>(vtbl[2])(sub);
        if (!obj) return -1;
        auto getMode = reinterpret_cast<GetModeStruct_t>(t7plus::g_base + RVA_GET_MODE_STRUCT);
        void* ms = getMode(obj);
        if (!ms) return -1;
        if (outModeStruct) *outModeStruct = ms;
        return *reinterpret_cast<int32_t*>(ms);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// ---------------------------------------------------------------------------
// 1. Fast Boot: Skip Logo Movies + Legal + First-Boot Title Screen
//    (the Windows splash image is left alone)
// ---------------------------------------------------------------------------
void __fastcall Hook_CLogoModeExec(void* thisPtr, void* ctx) {
    if (t7plus::g_cfg.fastBootSkip) {
        t7plus::Log("[Boot] Skipping CLogoMode (BNE/NVIDIA/UE4/Legal logos) -> holding solid black curtain until Main Menu.");
        g_bootPhaseStartMs.store(GetTickCount64(), std::memory_order_relaxed);
        g_inBootPhase.store(true, std::memory_order_release);
        __try { SetBlackCurtainInstant(true); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        *(reinterpret_cast<uint8_t*>(thisPtr) + 0x60) = 1;
        return;
    }
    g_origLogoExec(thisPtr, ctx);
}

// Opening movie (Movies\Opening.usm, played once per boot by 0x3EE540). When the file is missing the game treats it as
// finished at once. When it is there, it would play behind the black screen. So we do what the missing-file case does:
// don't start it, and report it as finished (the same way out as pressing Start).

// ---------------------------------------------------------------------------
// Load timing log (LoadTimingLog=1). Only measures, changes nothing.
// It opens on a scene change or setup_makuai and closes on the first live
// battle tick. Everything in between is logged with the time in ms.
// ---------------------------------------------------------------------------
std::atomic<bool> g_tmActive{false};
LARGE_INTEGER     g_tmStart{};
LARGE_INTEGER     g_tmFreq{};
std::atomic<int>  g_tmLines{0};
std::atomic<int>  g_tmTicksIdle{0};
constexpr int     TM_MAX_LINES = 600;
LARGE_INTEGER     g_tmEpoch{};
struct WaitAgg { uintptr_t ret; int calls; int frames; };
WaitAgg           g_tmWaits[48];
int               g_tmWaitCount = 0;
SRWLOCK           g_tmLock = SRWLOCK_INIT;

double TmMs() {
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (g_tmFreq.QuadPart == 0) return 0.0;
    return (now.QuadPart - g_tmStart.QuadPart) * 1000.0 / g_tmFreq.QuadPart;
}

void TmLog(const char* fmt, ...) {
    if (!g_tmActive.load(std::memory_order_relaxed)) return;
    if (g_tmLines.fetch_add(1) >= TM_MAX_LINES) return;
    char buf[512];
    va_list ap; va_start(ap, fmt); _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap); va_end(ap);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    double absMs = g_tmFreq.QuadPart ? (now.QuadPart - g_tmEpoch.QuadPart) * 1000.0 / g_tmFreq.QuadPart : 0.0;
    t7plus::Log("[LoadTiming] abs %9.1f | +%8.1f ms | idleTicks=%d | %s", absMs, TmMs(), g_tmTicksIdle.load(), buf);
}

// Copy a C string from game memory if it looks like printable text.
const char* TmStr(const void* p, char* out, size_t cap) {
    out[0] = 0;
    if (!p) return "(null)";
    __try {
        const char* s = static_cast<const char*>(p);
        size_t i = 0;
        for (; i + 1 < cap && s[i]; ++i) {
            unsigned char c = static_cast<unsigned char>(s[i]);
            if (c < 0x20 || c > 0x7E) return "(ptr)";
            out[i] = s[i];
        }
        out[i] = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return "(bad)";
    }
    return out;
}

void TmClose(const char* why);
// restart=true: close any open window first (used for scene changes).
void TmOpen(const char* why, bool restart = false) {
    if (!t7plus::g_cfg.loadTimingLog) return;
    if (g_tmActive.load(std::memory_order_relaxed)) {
        if (!restart) { TmLog("%s", why); return; }
        TmClose("next scene change");
    }
    QueryPerformanceFrequency(&g_tmFreq);
    if (g_tmEpoch.QuadPart == 0) QueryPerformanceCounter(&g_tmEpoch);
    QueryPerformanceCounter(&g_tmStart);
    g_tmLines.store(0); g_tmTicksIdle.store(0);
    AcquireSRWLockExclusive(&g_tmLock); g_tmWaitCount = 0; ReleaseSRWLockExclusive(&g_tmLock);
    g_tmActive.store(true);
    t7plus::Log("[LoadTiming] ===== window OPEN: %s =====", why);
}

void TmClose(const char* why) {
    if (!g_tmActive.exchange(false)) return;
    t7plus::Log("[LoadTiming] ===== window CLOSE at +%.1f ms (%s), idleTicks=%d, lines=%d =====",
                TmMs(), why, g_tmTicksIdle.load(), g_tmLines.load());
    AcquireSRWLockExclusive(&g_tmLock);
    for (int i = 0; i < g_tmWaitCount; ++i) {
        t7plus::Log("[LoadTiming]   WaitFrames from 0x%llX: calls=%d frames=%d",
                    static_cast<unsigned long long>(g_tmWaits[i].ret), g_tmWaits[i].calls, g_tmWaits[i].frames);
    }
    ReleaseSRWLockExclusive(&g_tmLock);
}

void TmWait(uintptr_t retRva, int frames) {
    if (!g_tmActive.load(std::memory_order_relaxed)) return;
    if (TmMs() > 120000.0) { TmClose("timeout 120 s"); return; }
    bool first = false;
    AcquireSRWLockExclusive(&g_tmLock);
    int i = 0;
    for (; i < g_tmWaitCount; ++i) if (g_tmWaits[i].ret == retRva) break;
    if (i == g_tmWaitCount && g_tmWaitCount < 48) { g_tmWaits[g_tmWaitCount++] = {retRva, 0, 0}; first = true; }
    if (i < g_tmWaitCount) { g_tmWaits[i].calls++; g_tmWaits[i].frames += frames; }
    ReleaseSRWLockExclusive(&g_tmLock);
    if (first) TmLog("first WaitFrames(%d) from 0x%llX", frames, static_cast<unsigned long long>(retRva));
}

uint64_t __fastcall Hook_MoviePlay(void* mgr, const char* name, void* player, int flag) {
    if (reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base == RVA_OPENING_PLAY_RET) {
        t7plus::Log("[Boot] Skipping opening movie (Opening.usm present).");
        return 0;
    }
    {
        char nb[96];
        TmLog("MoviePlay('%s', flag=%d) from 0x%llX", TmStr(name, nb, sizeof(nb)), flag,
              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base));
    }
    return g_origMoviePlay(mgr, name, player, flag);
}

uint8_t __fastcall Hook_OpeningDone(void* self) {
    uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base;
    if (ret == RVA_OPENING_DONE_RET1 || ret == RVA_OPENING_DONE_RET2) return 1;
    return g_origOpeningDone(self);
}

void __fastcall Hook_SwfTitleExec(void* thisPtr, void* ctx) {
    bool shouldAutoSkip = t7plus::g_cfg.fastBootSkip && !g_didFirstBootTitle.load(std::memory_order_relaxed);
    if (shouldAutoSkip) {
        g_didFirstBootTitle.store(true, std::memory_order_release);
        __try {
            // Keep the screen black and stop any title background movie, so the title never flashes up.
            StopUiBackgroundMovieAndOverlays();
            SetBlackCurtainInstant(true);
            // Skips loading SW_UI_Title.swf, the waiting and the fade-out. Only the state changes at the end of the original
            // function are made (0x532BA3..0x532BEF). The SwfTitle destructor (0x4A23D0 -> 0x4DA630) is fine with [this+0x20] == null.
            uint8_t* self = reinterpret_cast<uint8_t*>(thisPtr);
            if (self) {
                self[0x29] = 1;
                auto getInputMgr = reinterpret_cast<GetInputMgr_t>(t7plus::g_base + RVA_GET_INPUT_MGR);
                auto setInputs   = reinterpret_cast<SetActiveInputs_t>(t7plus::g_base + RVA_SET_ACTIVE_INPUTS);
                void* inputMgr   = getInputMgr();
                if (inputMgr) {
                    const int pair[2] = { 0, 1 };
                    setInputs(inputMgr, 2, pair, 0);
                }
                self[0x28] = 1; // Done flag
                t7plus::Log("[Boot] Instant-skipped SwfTitle (no SWF load / no fade).");
                return;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            t7plus::Log("[Boot] Exception in instant SwfTitle skip; falling back to auto-press.");
        }
        g_inFirstBootTitle.store(true, std::memory_order_release);
        g_origTitleExec(thisPtr, ctx);
        g_inFirstBootTitle.store(false, std::memory_order_release);
        return;
    }
    g_origTitleExec(thisPtr, ctx);
}

void __fastcall Hook_WaitFrames(void* ctx, int frames) {
    TmWait(reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base, frames);
    lobby_controls::OnWaitFrames(reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base, ctx);
    punish_game::OnWaitFrames();
    savestate::OnWaitFrames();
    if (g_inFirstBootTitle.load(std::memory_order_relaxed)) {
        uintptr_t retRva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base;
        if (retRva == RVA_SWFTITLE_WAIT_RET && frames > 1) {
            frames = 1;
        }
    }
    g_origWaitFrames(ctx, frames);
}

uint32_t* __fastcall Hook_PollUiInput(void* mgr, uint32_t* outMask, int mode) {
    uint32_t* res = g_origPollUiInput(mgr, outMask, mode);
    lobby_controls::FilterUiInput(outMask, res);
    punish_menu::FilterUiInput(outMask, res, reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base);
    save_prompt::FilterUiInput(outMask, res, reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base);
    punish_game::FilterUiInput(outMask, res);   // Options = stop while a punish is being recorded
    if (g_inFirstBootTitle.load(std::memory_order_relaxed)) {
        uintptr_t retRva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base;
        if (retRva >= RVA_SWFTITLE_POLL_START && retRva <= RVA_SWFTITLE_POLL_END) {
            if (outMask) *outMask |= 0x1000u; // Confirm / Start mask bit checked by `test [rsp+0x80], 0xF010`
            if (res && res != outMask) *res |= 0x1000u;
        }
    }
    return res;
}

// ---------------------------------------------------------------------------
// 1b. Skip First-Time / Fresh-Save Popups (the server / region question stays)
//     Skips: EULA/Privacy/Telemetry, Auto-Save Alert, S2/S3 Save Notices,
//            S4 New Feature, S5 Update Info + Image Banners, ESRB, and
//            the 30+ DLC / Season Pass unlock dialogs.
// ---------------------------------------------------------------------------
void MarkFirstBootNoticesSeen(uint8_t* saveMgr) {
    if (!saveMgr) return;
    saveMgr[0x179EA] = 1; // S4_001_newfeature_001 (Season 4 New Feature popup)
    saveMgr[0x179FE] = 1; // S5_002_updateinfo_004/002 + 2 full-screen image banners
    saveMgr[0x101A2] = 1; // S2_003_ESRB_000 (ESRB rating dialog)
}

uint8_t __fastcall Hook_CStartUpCheckEula(void* thisPtr, void* ctx) {
    if (!t7plus::g_cfg.fastBootSkip) {
        return g_origStartupEula(thisPtr, ctx);
    }
    __try {
        uint8_t* saveMgr = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_SAVEDATA_MGR_PTR);
        uint8_t* self    = reinterpret_cast<uint8_t*>(thisPtr);
        bool hasBothSaves = self && (self[0x6D] != 0) && (self[0x6E] != 0);
        if (saveMgr) {
            bool alreadyAgreed = (saveMgr[0x14784] != 0) && hasBothSaves;
            MarkFirstBootNoticesSeen(saveMgr);
            if (!alreadyAgreed) {
                t7plus::Log("[Boot] Skipping EULA / Privacy Policy / Telemetry (telemetry opted out).");
                saveMgr[0xA1EB]  = 1; // EULA accepted
                saveMgr[0x14785] = 0; // Telemetry opted out
                saveMgr[0x14784] = 1; // Privacy Policy accepted
                if (hasBothSaves) {
                    auto saveMain = reinterpret_cast<SaveMainData_t>(t7plus::g_base + RVA_SAVE_MAIN_DATA);
                    saveMain(saveMgr, ctx);
                }
            }
            return 1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        t7plus::Log("[Boot] Exception in Hook_CStartUpCheckEula; falling back to vanilla.");
    }
    return g_origStartupEula(thisPtr, ctx);
}

void __fastcall Hook_SwfSaveLoadAlertExec(void* thisPtr, void* ctx) {
    if (!t7plus::g_cfg.fastBootSkip) {
        g_origSaveLoadAlertExec(thisPtr, ctx);
        return;
    }
    __try {
        t7plus::Log("[Boot] Skipping Auto-Save Alert dialog (save creation still runs normally).");
        uint8_t* saveMgr = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_SAVEDATA_MGR_PTR);
        if (saveMgr) {
            MarkFirstBootNoticesSeen(saveMgr);
        }
        if (thisPtr) {
            uint8_t* self = reinterpret_cast<uint8_t*>(thisPtr);
            self[0x38] = 1; // Loaded/ready (unblocks 0x435B6C wait -> creates & writes save files)
            self[0x3B] = 1; // Confirmed OK (unblocks 0x52C410 wait after saves finish)
        }
        return;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_origSaveLoadAlertExec(thisPtr, ctx);
}

int __fastcall Hook_CStartUpCheckNoticeDlg(void* thisPtr, void* ctx, const char* msgKey, int arg4) {
    if (t7plus::g_cfg.fastBootSkip && msgKey) {
        if (std::strcmp(msgKey, "S2_001_savemsg_000") == 0 ||
            std::strcmp(msgKey, "S3_002_savemsg_000") == 0) {
            t7plus::Log("[Boot] Skipping informational save-update notice '%s'.", msgKey);
            return 1;
        }
    }
    // A prompt that needs an answer (format save, DLC mismatch, Steam error): the screen has to be visible.
    EndBootPhaseIfActive("StartupPrompt");
    return g_origStartupNoticeDlg(thisPtr, ctx, msgKey, arg4);
}

void __fastcall Hook_ServerSelectWait(void* thisPtr, void* ctx) {
    // Fresh save: the server / region question stays visible.
    EndBootPhaseIfActive("ServerSelect");
    g_origServerSelectWait(thisPtr, ctx);
}

void __fastcall Hook_CStartUpCheckExec(void* thisPtr, void* ctx) {
    uint64_t t0 = GetTickCount64();
    g_origStartupExec(thisPtr, ctx);
    t7plus::Log("[Boot] CStartUpCheck::exec finished in %llums.",
                static_cast<unsigned long long>(GetTickCount64() - t0));
}

void __fastcall Hook_CosmosLogin(void* thisPtr, void* ctx) {
    uint64_t t0 = GetTickCount64();
    g_origCosmosLogin(thisPtr, ctx);
    t7plus::Log("[Boot] Cosmos online login finished in %llums.",
                static_cast<unsigned long long>(GetTickCount64() - t0));
}

void __fastcall Hook_StartupTelemetry(void* thisPtr, void* ctx) {
    if (t7plus::g_cfg.fastBootSkip) {
        t7plus::Log("[Boot] Skipping Bandai Namco startup telemetry upload.");
        return;
    }
    g_origStartupTelemetry(thisPtr, ctx);
}

void __fastcall Hook_StartupWinRates(void* thisPtr, void* ctx) {
    if (t7plus::g_cfg.fastBootSkip) {
        __try {
            // Keep the one-time default the game sets here (50 %, 0x432C55..0x432CE6), but skip the blocking download of the global
            // character win rates.
            uint8_t* saveMgr = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_SAVEDATA_MGR_PTR);
            if (saveMgr) {
                if (saveMgr[0x1535D] == 0) {
                    std::memset(saveMgr + 0x1478C, 0x32, 0xBD1);
                    saveMgr[0x1535D] = 1;
                }
                if (saveMgr[0x179E8] == 0) {
                    std::memset(saveMgr + 0x17908, 0x32, 0xE0);
                    saveMgr[0x179E8] = 1;
                }
            }
            t7plus::Log("[Boot] Skipping global character win-rate HTTP fetch (local defaults preserved).");
            return;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    g_origStartupWinRates(thisPtr, ctx);
}

void __fastcall Hook_MainMenuFirstPopups(void* taskMgr, void* ctx) {
    EndBootPhaseIfActive("MainMenu");
    if (!t7plus::g_cfg.fastBootSkip) {
        g_origMainMenuFirstPop(taskMgr, ctx);
        return;
    }
    __try {
        uint8_t* saveMgr = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_SAVEDATA_MGR_PTR);
        if (saveMgr) {
            bool neededSkip = (saveMgr[0x179FE] == 0 || saveMgr[0x101A2] == 0 || saveMgr[0x179EA] == 0);
            MarkFirstBootNoticesSeen(saveMgr);
            if (neededSkip) {
                t7plus::Log("[Boot] Skipping Main Menu first-entry popups (S5 update notices, image banners, ESRB, S4 new feature).");
            }
        }
        return;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_origMainMenuFirstPop(taskMgr, ctx);
}

uint8_t __fastcall Hook_SwfUnlockAddPresenter(void* thisPtr, void* presenterFn, int key) {
    if (t7plus::g_cfg.fastBootSkip) {
        static std::atomic<bool> loggedOnce{false};
        if (!loggedOnce.exchange(true, std::memory_order_relaxed)) {
            t7plus::Log("[Boot] Suppressing DLC / Season Pass / item unlock popup spam (unlocks still applied & saved).");
        }
        return 0; // nothing to show, and 0x543368..0x54348B still goes through the unlocks and saves them
    }
    return g_origUnlockAddPres(thisPtr, presenterFn, key);
}

uint8_t __fastcall Hook_SwfUnlockWaitInput(void* thisPtr, void* ctx) {
    if (t7plus::g_cfg.fastBootSkip) {
        if (thisPtr) {
            *(reinterpret_cast<uint8_t*>(thisPtr) + 0x169) = 0;
        }
        return 1; // "Skip All" safety net
    }
    return g_origUnlockWaitInput(thisPtr, ctx);
}

// ---------------------------------------------------------------------------
// 2. Clean Main Menu: Online, VS Battle, Practice, Replays, Customization, Options,
//    T7+ Settings, Exit Game
// ---------------------------------------------------------------------------
const char* MainMenuLocText(const char* key) {
    if (!key) return nullptr;
    if (std::strcmp(key, "t7p_main_settings") == 0) {
        return "T7+ Settings";
    }
    if (std::strcmp(key, "t7p_main_replays") == 0) {
        return "Replays";
    }
    if (std::strcmp(key, "t7p_main_settings_desc") == 0) {
        return "Configure Tekken 7+ settings.";
    }
    if (std::strcmp(key, "t7p_set_vanilla") == 0) {
        return t7plus::g_cfg.vanillaNetcode
            ? "Original Online Netcode and Latency: ON"
            : "Original Online Netcode and Latency: OFF";
    }
    if (std::strcmp(key, "t7p_set_vanilla_desc") == 0) {
        return "If the improved online netcode causes problems, turn this ON. Both players will then revert back to the original delay and rollback.";
    }
    if (std::strcmp(key, "t7p_set_unlock") == 0) {
        return "Unlock Customization";
    }
    if (std::strcmp(key, "t7p_set_unlock_desc") == 0) {
        return "Unlock all character and player customization items.";
    }
    return nullptr;
}

void RefreshT7PlusSubmenuLabels(void* swfMovie) {
    if (!swfMovie) return;
    auto setLoc  = reinterpret_cast<SetLocVar_t>(t7plus::g_base + RVA_SET_LOC_VAR);
    auto setText = reinterpret_cast<SetTextVar_t>(t7plus::g_base + RVA_SET_TEXT_VAR);
    setLoc(swfMovie, "$Sub0",      "t7p_set_vanilla", 0, 0, 0x400);
    setLoc(swfMovie, "$Sub0_Glow", "t7p_set_vanilla", 0, 0, 0x400);
    setLoc(swfMovie, "$Sub1",      "t7p_set_unlock", 0, 0, 0x400);
    setLoc(swfMovie, "$Sub1_Glow", "t7p_set_unlock", 0, 0, 0x400);
    for (int i = T7P_SUBMENU_COUNT; i < 10; ++i) {
        char var[32];
        _snprintf_s(var, sizeof(var), _TRUNCATE, "$Sub%d", i);
        setText(swfMovie, var, "", 0, 0, 0x400, 1, 0);
        _snprintf_s(var, sizeof(var), _TRUNCATE, "$Sub%d_Glow", i);
        setText(swfMovie, var, "", 0, 0, 0x400, 1, 0);
    }
}

bool ApplyCleanMainMenuTables() {
    // Verify the exact instruction at 0x004D2314: mov dword ptr [rbx+0x4bc], 0xb
    const uint8_t expectedCountInsn[10] = { 0xC7, 0x83, 0xBC, 0x04, 0x00, 0x00, 0x0B, 0x00, 0x00, 0x00 };
    if (std::memcmp(reinterpret_cast<void*>(t7plus::g_base + RVA_MAIN_MENU_COUNT_INSN), expectedCountInsn, 10) != 0) {
        t7plus::Log("[Menu] ABORT: Main Menu count instruction bytes at 0x%llX mismatch!",
                    static_cast<unsigned long long>(RVA_MAIN_MENU_COUNT_INSN));
        return false;
    }

    // Patch visible top-level item count from 11 (0xB) to 8
    const int32_t newCount = CLEAN_MENU_COUNT;
    if (!PatchBytes(t7plus::g_base + RVA_MAIN_MENU_COUNT_INSN + 6, &newCount, sizeof(newCount))) {
        t7plus::Log("[Menu] Failed to patch item count at 0x%llX.",
                    static_cast<unsigned long long>(RVA_MAIN_MENU_COUNT_INSN + 6));
        return false;
    }

    // Patch label string pointers (0x0343D9B0): 8 clean options
    static const char kSettingsLabelKey[] = "t7p_main_settings";
    static const char kReplaysLabelKey[]  = "t7p_main_replays";     // the game calls it "My Replay & Tips"
    const char* labels[CLEAN_MENU_COUNT] = {
        reinterpret_cast<const char*>(t7plus::g_base + RVA_STR_ONLINE),        // [0] Online
        reinterpret_cast<const char*>(t7plus::g_base + RVA_STR_VS_BATTLE),     // [1] VS Battle
        reinterpret_cast<const char*>(t7plus::g_base + RVA_STR_PRACTICE),      // [2] Practice
        kReplaysLabelKey,                                                      // [3] Replays
        reinterpret_cast<const char*>(t7plus::g_base + RVA_STR_CUSTOMIZATION), // [4] Customization
        reinterpret_cast<const char*>(t7plus::g_base + RVA_STR_OPTIONS),       // [5] Options
        kSettingsLabelKey,                                                     // [6] T7+ SETTINGS
        reinterpret_cast<const char*>(t7plus::g_base + RVA_STR_EXIT_GAME),     // [7] Exit Game (Quit)
    };
    if (!PatchBytes(t7plus::g_base + RVA_MAIN_MENU_LABELS, labels, sizeof(labels))) {
        t7plus::Log("[Menu] Failed to patch label table.");
        return false;
    }

    // Patch Main Menu IDs (0x0343DA08)
    const int32_t ids[CLEAN_MENU_COUNT] = {
        1,                      // [0] Online (Direct -> mode 2)
        CUSTOM_ID_VS_BATTLE,    // [1] VS Battle (Direct -> mode 5 via Hook_ResolveMenuSelection)
        CUSTOM_ID_PRACTICE,     // [2] Practice  (Direct -> mode 6 via Hook_ResolveMenuSelection)
        MAIN_ID_REPLAY,         // [3] Replays (Direct -> mode 8)
        4,                      // [4] Customization (Submenu: Character / Player)
        7,                      // [5] Options (Submenu: all 8 settings pages)
        CUSTOM_ID_T7P_SETTINGS, // [6] T7+ SETTINGS (Submenu: Original Online Netcode and Latency)
        12,                     // [7] Exit Game (Direct -> mode 30)
    };
    if (!PatchBytes(t7plus::g_base + RVA_MAIN_MENU_IDS, ids, sizeof(ids))) {
        t7plus::Log("[Menu] Failed to patch ID table.");
        return false;
    }

    // Ensure all 8 top-level items are enabled, and lock MainID 2 submenu cursor to T7P_SUBMENU_COUNT
    const uint8_t enabled[CLEAN_MENU_COUNT] = { 1, 1, 1, 1, 1, 1, 1, 1 };
    PatchBytes(t7plus::g_base + RVA_MAIN_MENU_PLAYGO_EN, enabled, sizeof(enabled));
    PatchBytes(t7plus::g_base + RVA_MAIN_MENU_NORMAL_EN, enabled, sizeof(enabled));
    uint8_t subEnabled[4] = { 0, 0, 0, 0 };
    for (int i = 0; i < T7P_SUBMENU_COUNT && i < 4; ++i) subEnabled[i] = 1;
    PatchBytes(t7plus::g_base + RVA_MAIN_MENU_SUB_EN,   subEnabled, sizeof(subEnabled));
    PatchBytes(t7plus::g_base + RVA_MAIN_MENU_SUB_NORM, subEnabled, sizeof(subEnabled));

    // Patch hardcoded submenu item count (mov r8d, 4 -> T7P_SUBMENU_COUNT) at 0x004D0DC9
    const uint8_t expectedSubCountInsn[6] = { 0x41, 0xB8, 0x04, 0x00, 0x00, 0x00 };
    if (std::memcmp(reinterpret_cast<void*>(t7plus::g_base + RVA_SUBMENU_ID2_COUNT), expectedSubCountInsn, 6) == 0) {
        const int32_t subCount = T7P_SUBMENU_COUNT;
        PatchBytes(t7plus::g_base + RVA_SUBMENU_ID2_COUNT + 2, &subCount, sizeof(subCount));
    } else {
        t7plus::Log("[Menu] WARNING: Submenu count instruction at 0x%llX mismatch!",
                    static_cast<unsigned long long>(RVA_SUBMENU_ID2_COUNT));
    }

    g_menuTablesPatched = true;
    t7plus::Log("[Menu] Clean Main Menu applied (8 items: Online, VS Battle, Practice, Replays, Customization, Options, T7+ Settings, Exit Game).");
    return true;
}

void __fastcall Hook_SubmenuPop(void* thisPtr) {
    if (g_menuTablesPatched && thisPtr) {
        __try {
            auto* p = reinterpret_cast<uint8_t*>(thisPtr);
            int32_t mainId = *reinterpret_cast<int32_t*>(p + 0x4B4);
            if (mainId == CUSTOM_ID_T7P_SETTINGS) {
                void* swfMovie = *reinterpret_cast<void**>(p + 0x20);
                if (swfMovie) {
                    auto gotoLabel = reinterpret_cast<SwfGotoLabel_t>(t7plus::g_base + RVA_SWF_GOTO_LABEL);
                    auto gotoFrame = reinterpret_cast<SwfGotoFrame_t>(t7plus::g_base + RVA_SWF_GOTO_FRAME);
                    auto playLabel = g_origSwfPlayLabel
                        ? g_origSwfPlayLabel
                        : reinterpret_cast<SwfGotoLabel_t>(t7plus::g_base + RVA_SWF_PLAY_LABEL);
                    const char* strOff    = reinterpret_cast<const char*>(t7plus::g_base + RVA_STR_SUB_OFF);
                    const char* strNormal = reinterpret_cast<const char*>(t7plus::g_base + RVA_STR_SUB_NORMAL);

                    // Clear all 10 submenu icon badges
                    for (int i = 0; i < 10; ++i) {
                        void* iconClip = *reinterpret_cast<void**>(p + 0x430 + static_cast<size_t>(i) * 8);
                        if (iconClip) gotoLabel(swfMovie, iconClip, strOff);
                    }
                    // Show Menu_mc.SubMenu_mc container (frame 5 = same clean layout as Customization)
                    void* subMenuClip = *reinterpret_cast<void**>(p + 0x2E8);
                    if (subMenuClip) gotoFrame(swfMovie, subMenuClip, 5);

                    *reinterpret_cast<int32_t*>(p + 0x4C0) = T7P_SUBMENU_COUNT;
                    int32_t* subCur = reinterpret_cast<int32_t*>(t7plus::g_base + RVA_MAIN_MENU_SUB_CUR);
                    if (*subCur < 0 || *subCur >= T7P_SUBMENU_COUNT) *subCur = 0;

                    for (int i = 0; i < 10; ++i) {
                        void* rowClip = *reinterpret_cast<void**>(p + 0x2F0 + static_cast<size_t>(i) * 8);
                        if (rowClip) playLabel(swfMovie, rowClip, (i < T7P_SUBMENU_COUNT) ? strNormal : strOff);
                    }
                    RefreshT7PlusSubmenuLabels(swfMovie);
                    return;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    g_origSubmenuPop(thisPtr);
}

void __fastcall Hook_UpdateMenuDescription(void* thisPtr);

uint8_t __fastcall Hook_IsDirectItem(void* thisPtr) {
    if (g_menuTablesPatched && thisPtr) {
        uintptr_t retRva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base;
        __try {
            auto* p = reinterpret_cast<uint8_t*>(thisPtr);
            uint8_t onMain = *(p + 0x4B0);
            int32_t mainId = *reinterpret_cast<int32_t*>(p + 0x4B4);
            if (onMain == 0 && mainId == CUSTOM_ID_T7P_SETTINGS) {
                if (retRva == RVA_IS_DIRECT_SUB_RET) {
                    int32_t subIdx = *reinterpret_cast<int32_t*>(t7plus::g_base + RVA_MAIN_MENU_SUB_CUR);
                    if (subIdx == 0) {
                        t7plus::SetVanillaNetcode(!t7plus::g_cfg.vanillaNetcode);
                        t7plus::SaveIniInt(L"Settings", L"VanillaNetcode", t7plus::g_cfg.vanillaNetcode ? 1 : 0);
                        steam_p2p::OnLocalSettingsChanged();
                        void* swfMovie = *reinterpret_cast<void**>(p + 0x20);
                        RefreshT7PlusSubmenuLabels(swfMovie);
                        Hook_UpdateMenuDescription(thisPtr);
                        g_suppressNextSubDecide.store(true, std::memory_order_release);
                        t7plus::Log("[Settings] Toggled Original Online Netcode and Latency -> %s (saved to t7plus.ini).",
                                    t7plus::g_cfg.vanillaNetcode ? "ON" : "OFF");
                    } else if (subIdx == 1) {
                        g_suppressNextSubDecide.store(true, std::memory_order_release);
                        customize_unlock::RequestFromSettings();
                    }
                }
                return 0; // Stay inside T7+ SETTINGS submenu
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return g_origIsDirectItem(thisPtr);
}

void __fastcall Hook_RestoreMenuCursor(void* thisPtr) {
    EndBootPhaseIfActive("MainMenu(RestoreCursor)");
    t7plus::ApplyLocalLatencyReduction(false, false, "MainMenu");
    if (g_menuTablesPatched && thisPtr) {
        auto* p = reinterpret_cast<uint8_t*>(thisPtr);
        int32_t mode = *reinterpret_cast<int32_t*>(p + 0x4EC);

        // Clamp persisted cursor so returning from any state can never index past the list
        int32_t* cur = reinterpret_cast<int32_t*>(t7plus::g_base + RVA_MAIN_MENU_CURSOR);
        int32_t* prevCur = reinterpret_cast<int32_t*>(t7plus::g_base + RVA_MAIN_MENU_PREV_CUR);
        if (*cur < 0 || *cur >= CLEAN_MENU_COUNT) *cur = 0;
        if (*prevCur < 0 || *prevCur >= CLEAN_MENU_COUNT) *prevCur = *cur;

        // VS Battle (mode 5) and Practice (mode 6) are top-level buttons here, not in the Offline submenu. Replays (mode 8) always was.
        if (mode == 5 || mode == 6 || mode == 8) {
            *(p + 0x4B0) = 1; // Stay on top-level Main Menu
            return;
        }
    }
    g_origRestoreMenuCur(thisPtr);
}

void __fastcall Hook_ResolveMenuSelection(void* thisPtr) {
    if (g_menuTablesPatched && thisPtr) {
        auto* p = reinterpret_cast<uint8_t*>(thisPtr);
        int32_t mainId = *reinterpret_cast<int32_t*>(p + 0x4B4);
        if (mainId == CUSTOM_ID_VS_BATTLE) {
            *reinterpret_cast<int32_t*>(p + 0x4EC) = 5; // VS Battle
            return;
        }
        if (mainId == CUSTOM_ID_PRACTICE) {
            *reinterpret_cast<int32_t*>(p + 0x4EC) = 6; // Practice Mode
            return;
        }
    }
    g_origResolveMenuSel(thisPtr);
}

void __fastcall Hook_UpdateMenuDescription(void* thisPtr) {
    if (g_menuTablesPatched && thisPtr) {
        auto* p = reinterpret_cast<uint8_t*>(thisPtr);
        uint8_t onMain = *(p + 0x4B0);
        int32_t mainId = *reinterpret_cast<int32_t*>(p + 0x4B4);
        if (mainId == CUSTOM_ID_T7P_SETTINGS) {
            void* descBar = *reinterpret_cast<void**>(t7plus::g_base + RVA_DESC_BAR_PTR);
            if (descBar) {
                const int32_t subIdx = *reinterpret_cast<int32_t*>(t7plus::g_base + RVA_MAIN_MENU_SUB_CUR);
                const char* key = (onMain != 0) ? "t7p_main_settings_desc"
                                : (subIdx == 1) ? "t7p_set_unlock_desc"
                                : "t7p_set_vanilla_desc";
                auto setDesc = reinterpret_cast<SetDescText_t>(t7plus::g_base + RVA_SET_DESC_TEXT);
                setDesc(descBar, 0, key);
            }
            return;
        }
        if (onMain != 0 && (mainId == CUSTOM_ID_VS_BATTLE || mainId == CUSTOM_ID_PRACTICE)) {
            void* descBar = *reinterpret_cast<void**>(t7plus::g_base + RVA_DESC_BAR_PTR);
            if (descBar) {
                const char* key = reinterpret_cast<const char*>(
                    t7plus::g_base + (mainId == CUSTOM_ID_VS_BATTLE ? RVA_STR_DESC_VS_BATTLE : RVA_STR_DESC_PRACTICE));
                auto setDesc = reinterpret_cast<SetDescText_t>(t7plus::g_base + RVA_SET_DESC_TEXT);
                setDesc(descBar, 0, key);
            }
            return;
        }
    }
    g_origUpdateMenuDesc(thisPtr);
}

void __fastcall Hook_UpdateNewBadges(void* thisPtr) {
    if (!g_menuTablesPatched || !thisPtr) {
        g_origUpdateNewBadges(thisPtr);
        return;
    }

    // Show only the Customization NEW badge (ID 4) and clear the other top-level ones. Otherwise items that are no longer in the
    // menu (Story 0, Gallery 8, Bowling 11) would put their badge on slot 0 (Online).
    auto* p = reinterpret_cast<uint8_t*>(thisPtr);
    void* swfMovie = *reinterpret_cast<void**>(p + 0x20);
    if (!swfMovie) return;

    auto hasCharNew   = reinterpret_cast<BoolNoArg_t>(t7plus::g_base + RVA_HAS_CHAR_CUST_NEW);
    auto hasPlayerNew = reinterpret_cast<BoolNoArg_t>(t7plus::g_base + RVA_HAS_PLAYER_CUST_NEW);
    auto gotoLabel    = reinterpret_cast<SwfGotoLabel_t>(t7plus::g_base + RVA_SWF_GOTO_LABEL);

    uint8_t charNew   = hasCharNew();
    uint8_t playerNew = hasPlayerNew();
    *(p + 0x4F7) = charNew;
    *(p + 0x4F8) = playerNew;
    bool custNew = !t7plus::g_cfg.hideNewMarks && ((charNew != 0) || (playerNew != 0));

    const char* strOn  = reinterpret_cast<const char*>(t7plus::g_base + RVA_STR_ON);
    const char* strOff = reinterpret_cast<const char*>(t7plus::g_base + RVA_STR_OFF);
    int32_t count = *reinterpret_cast<int32_t*>(p + 0x4BC);
    int32_t* ids  = reinterpret_cast<int32_t*>(t7plus::g_base + RVA_MAIN_MENU_IDS);

    for (int32_t i = 0; i < count && i < 11; ++i) {
        void* badgeClip = *reinterpret_cast<void**>(p + 0x30 + static_cast<size_t>(i + 0x49) * 8);
        if (badgeClip) {
            bool show = (ids[i] == 4) && custNew;
            gotoLabel(swfMovie, badgeClip, show ? strOn : strOff);
        }
    }
}

// Hide NEW badges: swap the game's "New" frame label for "Off" at the known badge call sites.
bool CutGuideFormat(uintptr_t rva, size_t cut, const char* expect) {
    char* p = reinterpret_cast<char*>(t7plus::g_base + rva);
    if (strcmp(p, expect) != 0) {
        t7plus::Log("[BootMenu] HideNews: guide format @0x%llX not as expected, left alone.", static_cast<unsigned long long>(rva));
        return false;
    }
    DWORD old = 0;
    if (!VirtualProtect(p + cut, 1, PAGE_READWRITE, &old)) return false;
    p[cut] = 0;
    VirtualProtect(p + cut, 1, old, &old);
    return true;
}

void HideNewsPanel(void* swfMovie) {
    if (!swfMovie) return;
    __try {
        auto setVisible = reinterpret_cast<SwfSetVisible_t>(t7plus::g_base + RVA_SWF_SET_VISIBLE);
        setVisible(swfMovie, reinterpret_cast<const char*>(t7plus::g_base + RVA_STR_NEWS_MC), 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __fastcall Hook_SwfGotoLabel(void* swfMovie, void* clip, const char* label) {
    if (g_tmActive.load(std::memory_order_relaxed)) {
        char a[128], b[64];
        TmLog("gotoLabel '%s' -> '%s' (from 0x%llX)", TmStr(clip, a, sizeof(a)), TmStr(label, b, sizeof(b)),
              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base));
    }
    if (t7plus::g_cfg.hideNews && clip == reinterpret_cast<void*>(t7plus::g_base + RVA_STR_NEWS_MC)) {
        g_origSwfGotoLabel(swfMovie, clip, label);
        HideNewsPanel(swfMovie);
        return;
    }
    if (t7plus::g_cfg.hideNewMarks && label) {
        uintptr_t rva = reinterpret_cast<uintptr_t>(label) - t7plus::g_base;
        for (uintptr_t r : RVA_NEW_LABELS) {
            if (rva == r) { label = "Off"; break; }
        }
    }
    g_origSwfGotoLabel(swfMovie, clip, label);
}

void __fastcall Hook_SetNextScene(void* mgr, int scene) {
    uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base;
    if (t7plus::g_cfg.loadTimingLog) {
        int prev = -1;
        __try { prev = mgr ? *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(mgr) + 0x80) : -1; } __except (EXCEPTION_EXECUTE_HANDLER) {}
        if (prev != scene) {
            char why[96];
            _snprintf_s(why, sizeof(why), _TRUNCATE, "scene %d -> %d (from 0x%llX)", prev, scene, static_cast<unsigned long long>(ret));
            TmOpen(why, true);
            TmLog("SetNextScene %s", why);
        }
    }
    g_origSetNextScene(mgr, scene);
}

void __fastcall Hook_SwfPlayLabel(void* swfMovie, void* clip, const char* label) {
    uintptr_t retRva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base;
    if (retRva == RVA_SUB_DECIDE_PLAY_RET && g_suppressNextSubDecide.exchange(false, std::memory_order_acq_rel)) {
        label = reinterpret_cast<const char*>(t7plus::g_base + RVA_STR_SUB_SELECT);
    }
    if (g_tmActive.load(std::memory_order_relaxed)) {
        char a[128], b[64];
        TmLog("playLabel '%s' -> '%s' (from 0x%llX)", TmStr(clip, a, sizeof(a)), TmStr(label, b, sizeof(b)),
              static_cast<unsigned long long>(retRva));
    }
    g_origSwfPlayLabel(swfMovie, clip, label);
}

int QueryGameModeSafe(void** outModeStruct);
void StopUiBackgroundMovieAndOverlays();
bool FastLoadingMode(int mode);

// Fast VS loading: the two waits for the "GET READY FOR THE NEXT BATTLE" movie (id 7) are told it has
// finished, and the movie is stopped/hidden. The portraits (Start_PanelMove) and real loading are untouched.
// Fast loading screen applies to offline VS, and online when the opponent also runs Tekken 7+.
bool FastLoadingMode(int mode) {
    if (mode == GAMEMODE_OFFLINE_VS) return true;
    return mode == GAMEMODE_ONLINE && t7plus::g_cfg.fastOnlineLoading && steam_p2p::PeerKnownT7Plus();
}

int __fastcall Hook_UiMovieState(void* movieMgr, int movieId) {
    if (movieId == MAKUAI_GET_READY_MOVIE) {
        uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base;
        if ((ret == RVA_MAKUAI_MOVIE_WAIT_RET || ret == RVA_SETUP_MOVIE_WAIT_RET) &&
            FastLoadingMode(QueryGameModeSafe(nullptr))) {
            if (!g_vsGetReadySkipped.exchange(true)) {
                t7plus::Log("[FastVsLoading] Not waiting for 'GET READY' movie (wait at 0x%llX).", static_cast<unsigned long long>(ret));
                TmLog("FastVsLoading: GET READY wait answered (at 0x%llX)", static_cast<unsigned long long>(ret));
            }
            return 1;
        }
    }
    return g_origUiMovieState(movieMgr, movieId);
}

// The makuai would start movie 7 (GET READY); start the stage-select background loop (movie 8) instead,
// so the portraits sit on the usual background and the loading scene stays covered.
bool IsMakuaiGetReadyCall(uintptr_t ret, uintptr_t wantRet, int movieId) {
    return movieId == MAKUAI_GET_READY_MOVIE && ret == wantRet && FastLoadingMode(QueryGameModeSafe(nullptr));
}

// Is this movie id loaded in SW_UI_Movie? (list of entry* at mgr+0x20..+0x28, id at entry+0x24)
bool UiMovieLoaded(void* movieMgr, int id, char* idsOut, size_t cap) {
    bool found = false;
    size_t len = 0;
    if (idsOut && cap) idsOut[0] = 0;
    __try {
        auto* m = static_cast<uint8_t*>(movieMgr);
        void** it  = *reinterpret_cast<void***>(m + 0x20);
        void** end = *reinterpret_cast<void***>(m + 0x28);
        for (int guard = 0; it && it != end && guard < 64; ++it, ++guard) {
            if (!*it) continue;
            int mid = *reinterpret_cast<int*>(static_cast<uint8_t*>(*it) + 0x24);
            if (mid == id) found = true;
            if (idsOut && len + 8 < cap) len += sprintf_s(idsOut + len, cap - len, "%s%d", len ? "," : "", mid);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return found;
}

std::atomic<int> g_vsBgMovie{MAKUAI_GET_READY_MOVIE};

void __fastcall Hook_UiMoviePrepare(void* movieMgr, int movieId) {
    uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base;
    if (IsMakuaiGetReadyCall(ret, RVA_MAKUAI_PREPARE_RET, movieId)) {
        // Prefer stage select's background (8), then character select's (9). If neither is loaded,
        // start no movie at all (never GET READY); the movie waits are answered by the other hooks.
        char ids[128];
        int pick = MAKUAI_GET_READY_MOVIE;
        if (UiMovieLoaded(movieMgr, STAGE_SELECT_BG_MOVIE, ids, sizeof(ids))) pick = STAGE_SELECT_BG_MOVIE;
        else if (UiMovieLoaded(movieMgr, 9, nullptr, 0)) pick = 9;
        g_vsBgMovie.store(pick);
        t7plus::Log("[FastVsLoading] Loading screen background: %s%d (loaded movies: %s).",
                    pick == MAKUAI_GET_READY_MOVIE ? "none, skipped movie " : "movie ", pick, ids[0] ? ids : "none");
        if (pick == MAKUAI_GET_READY_MOVIE) return;
        movieId = pick;
    }
    g_origUiMoviePrepare(movieMgr, movieId);
}

void __fastcall Hook_UiMoviePlay(void* movieMgr, int movieId) {
    uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base;
    if (IsMakuaiGetReadyCall(ret, RVA_MAKUAI_PLAY_RET, movieId)) {
        movieId = g_vsBgMovie.load();
        if (movieId == MAKUAI_GET_READY_MOVIE) return;   // no background available: never play GET READY
    }
    g_origUiMoviePlay(movieMgr, movieId);
}

// Safety: setup_makuai waits until *a* movie is playing before it asks about movie 7. If no
// background movie could be started, that wait would never end, so answer it in offline VS.
uint8_t __fastcall Hook_UiMovieActive(void* movieMgr) {
    uint8_t r = g_origUiMovieActive(movieMgr);
    if (!r) {
        uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base;
        if ((ret == RVA_SETUP_ACTIVE_RET1 || ret == RVA_SETUP_ACTIVE_RET2) && FastLoadingMode(QueryGameModeSafe(nullptr))) {
            t7plus::Log("[FastVsLoading] No loading-screen movie playing; not waiting for one.");
            return 1;
        }
    }
    return r;
}

// Hide main menu news: skip the news handler (no L2/R2 page flip, no Square enlarge,
// no auto-rotate) and keep News_mc (the bottom-right panel) invisible.
void __fastcall Hook_NewsUpdate(void* mainMenu, void* ctx) {
    if (!mainMenu) { g_origNewsUpdate(mainMenu, ctx); return; }
    HideNewsPanel(*reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(mainMenu) + 0x20));
}

// ---------------------------------------------------------------------------
// 3. Practice Mode Instant Load: Skip "GET READY FOR THE NEXT BATTLE" (setup_makuai)
// ---------------------------------------------------------------------------
void StopUiBackgroundMovieAndOverlays() {
    auto hideTicker = reinterpret_cast<VoidNoArg_t>(t7plus::g_base + RVA_HIDE_TICKER_BAR);
    hideTicker();

    void* movieMgr = *reinterpret_cast<void**>(t7plus::g_base + RVA_UI_MOVIE_MGR_PTR);
    if (movieMgr) {
        auto stopHideMovie = reinterpret_cast<VoidOnePtr_t>(t7plus::g_base + RVA_UI_MOVIE_STOP_HIDE);
        stopHideMovie(movieMgr);
    }
}

void SetBlackCurtainInstant(bool solidBlack) {
    if (!solidBlack) {
        if (g_origFadeInstantClr) {
            g_origFadeInstantClr(0);
            g_origFadeInstantClr(1);
        } else {
            auto instantClear = reinterpret_cast<VoidOneInt_t>(t7plus::g_base + RVA_FADE_INSTANT_CLEAR);
            instantClear(0);
            instantClear(1);
        }
        return;
    }

    uint8_t* fadeMgr = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_FADE_MGR_PTR);
    if (!fadeMgr) return;
    for (int layer = 0; layer < 2; ++layer) {
        uint8_t* slot = fadeMgr + static_cast<size_t>(layer) * 0x40;
        // elapsed has to be smaller than duration, not equal: then 0x2AAFEA moves it up to duration and takes the branch at 0x2AB026
        // (solid black). With equal values that branch is skipped and the screen stays clear.
        *reinterpret_cast<double*>(slot + 0x30)   = 0.0001; // duration (> 0)
        *reinterpret_cast<double*>(slot + 0x38)   = 0.0;    // elapsed (< duration)
        *reinterpret_cast<uint64_t*>(slot + 0x40) = 1;      // black color (type 1)
        *reinterpret_cast<uint8_t*>(slot + 0x50)  = 0;      // isFadeIn = 0 -> solid black (alpha = 1.0)
        *reinterpret_cast<uint8_t*>(slot + 0x51)  = 1;      // force Wait + visible refresh immediately
    }
}

bool ShouldBlockEarlyFadeIn() {
    if (!g_holdPracticeBlack.load(std::memory_order_acquire)) return false;
    // Never keep the screen black for longer than 15 s, whatever happens to the load.
    uint64_t startMs = g_holdBlackStartMs.load(std::memory_order_relaxed);
    if (startMs != 0 && (GetTickCount64() - startMs) > 15000ULL) {
        g_holdPracticeBlack.store(false, std::memory_order_release);
        t7plus::Log("[Practice] Black curtain held 15 s (slow load) -> safety release; cleared on the first live tick.");
        return false;
    }
    return true;
}

bool ShouldHoldBootBlack() {
    return t7plus::g_cfg.fastBootSkip && IsInBootPhase();
}

void __fastcall Hook_FadeInstantClear(int layer) {
    if (ShouldBlockEarlyFadeIn() || ShouldHoldBootBlack()) return;
    g_origFadeInstantClr(layer);
}

void __fastcall Hook_FadeInWait(void* ctx, int layer, double duration) {
    TmLog("FadeInWait(layer=%d, %.2fs)", layer, duration);
    if (ShouldBlockEarlyFadeIn() || ShouldHoldBootBlack()) return;
    g_origFadeInWait(ctx, layer, duration);
}

void __fastcall Hook_FadeIn(int layer, double duration) {
    TmLog("FadeIn(layer=%d, %.2fs)", layer, duration);
    if (ShouldBlockEarlyFadeIn() || ShouldHoldBootBlack()) return;
    g_origFadeIn(layer, duration);
}

void __fastcall Hook_FadeOutWait(void* ctx, int layer, double duration) {
    TmLog("FadeOutWait(layer=%d, %.2fs)", layer, duration);
    if (ShouldHoldBootBlack()) {
        auto instantBlack = reinterpret_cast<VoidOneInt_t>(t7plus::g_base + RVA_FADE_INSTANT_BLACK);
        instantBlack(layer);
        return;
    }
    g_origFadeOutWait(ctx, layer, duration);
}

bool UiMovieLoaded(void* movieMgr, int id, char* idsOut, size_t cap);
void __fastcall Hook_SetupMakuai(void* cbattle, void* ctx) {
    void* modeStruct = nullptr;
    int gameMode = QueryGameModeSafe(&modeStruct);
    TmOpen("setup_makuai");
    g_vsGetReadySkipped.store(false);
    TmLog("setup_makuai ENTER (gameMode=%d)", gameMode);

    if (t7plus::g_cfg.skipPracticeVsScreen && gameMode == 0) {
        t7plus::Log("[Practice] Skipping 'GET READY FOR THE NEXT BATTLE' (setup_makuai) -> %s until live.",
                    t7plus::g_cfg.practiceBlackScreen ? "holding blank black curtain" : "black screen off in t7plus.ini, nothing held");

        // Same early way out that setup_makuai takes for game modes 5 and 8 (0x3F0E73..0x3F0EA6 -> 0x3F1CC9). Also stops and hides
        // SW_UI_Movie (0x34D5D00) and keeps the screen black until the first live frame.
        __try {
            void** bgPtr = reinterpret_cast<void**>(t7plus::g_base + RVA_MAKUAI_BG_PTR);
            if (*bgPtr == nullptr) {
                auto createBg = reinterpret_cast<BgCreate_t>(t7plus::g_base + RVA_MAKUAI_BG_CREATE);
                createBg(reinterpret_cast<uint8_t*>(cbattle) + 8);
            }
            if (*bgPtr != nullptr) {
                auto prep1 = reinterpret_cast<BgPrep1_t>(t7plus::g_base + RVA_MAKUAI_BG_PREP1);
                auto prep2 = reinterpret_cast<BgPrep2_t>(t7plus::g_base + RVA_MAKUAI_BG_PREP2);
                prep1(*bgPtr);
                prep2(*bgPtr, ctx);
            }

            // Character 0x31 (Negan) needs his own setup here.
            if (modeStruct) {
                auto getCharId  = reinterpret_cast<GetCharId_t>(t7plus::g_base + RVA_GET_PLAYER_CHAR_ID);
                auto isValidDlc = reinterpret_cast<IsValidDlc_t>(t7plus::g_base + RVA_CHAR_IS_VALID_DLC);
                void* charMgr   = *reinterpret_cast<void**>(t7plus::g_base + RVA_CHAR_MGR_PTR);
                void** neganSlot = reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(cbattle) + 0x80);
                for (int pIdx = 0; pIdx < 2; ++pIdx) {
                    int cid = getCharId(modeStruct, pIdx);
                    if (cid == 0x31 && charMgr && isValidDlc(charMgr, cid) && *neganSlot == nullptr) {
                        auto neganSetup = reinterpret_cast<NeganSetup_t>(t7plus::g_base + RVA_NEGAN_SETUP);
                        *neganSlot = neganSetup(reinterpret_cast<uint8_t*>(cbattle) + 8);
                    }
                }
            }

            // Stop the stage select background and hold the black screen until the first live frame. Fade-ins from stage select or
            // CBattle::exec are blocked until then.
            // [BootAndMenu] PracticeBlackScreen=0: no black, the stage select background and loading icon stay up instead.
            g_practiceBlackUp.store(true, std::memory_order_release);
            if (t7plus::g_cfg.practiceBlackScreen) {
                StopUiBackgroundMovieAndOverlays();
                auto hideLoading = reinterpret_cast<VoidNoArg_t>(t7plus::g_base + RVA_HIDE_LOADING_ICON);
                hideLoading();
                g_holdBlackStartMs.store(GetTickCount64(), std::memory_order_relaxed);
                g_holdPracticeBlack.store(true, std::memory_order_release);
                SetBlackCurtainInstant(true);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            t7plus::Log("[Practice] Exception during fast setup_makuai; falling back to vanilla.");
            g_holdPracticeBlack.store(false, std::memory_order_release);
            g_practiceBlackUp.store(false, std::memory_order_release);
            g_origSetupMakuai(cbattle, ctx);
            return;
        }
        return;
    }

    g_holdPracticeBlack.store(false, std::memory_order_release);

    // Random Stage skips stage select, so its background movie (8) was never loaded. Load it the same way
    // stage select does, so the loading screen can show it behind the portraits instead of GET READY.
    // Online: handshake packets are normally only read during battle ticks, so read any pending
    // ones now (the opponent's HELLO usually arrived in the lobby) before deciding.
    if (gameMode == GAMEMODE_ONLINE && t7plus::g_cfg.fastOnlineLoading) {
        steam_p2p::Tick();
        t7plus::Log("[FastVsLoading] Online loading screen: peer=%llu hasT7Plus=%d knownT7Plus=%d",
                    static_cast<unsigned long long>(steam_p2p::GetPeerSteamId()),
                    steam_p2p::PeerHasT7Plus() ? 1 : 0, steam_p2p::PeerKnownT7Plus() ? 1 : 0);
    }
    if (t7plus::g_cfg.fastVsLoading && FastLoadingMode(gameMode)) {
        if (gameMode == GAMEMODE_ONLINE) t7plus::Log("[FastVsLoading] Online loading screen (peer has Tekken 7+): fast path.");
        __try {
            void* mgr = *reinterpret_cast<void**>(t7plus::g_base + RVA_UI_MOVIE_MGR_PTR);
            if (mgr && !UiMovieLoaded(mgr, STAGE_SELECT_BG_MOVIE, nullptr, 0) && !UiMovieLoaded(mgr, 9, nullptr, 0)) {
                if (*(static_cast<uint8_t*>(mgr) + 0x50) != 0) {   // player ready -> the load call won't wait
                    using UiMovieLoad_t = void(__fastcall*)(void* mgr, void* ctx, int id);
                    reinterpret_cast<UiMovieLoad_t>(t7plus::g_base + RVA_UI_MOVIE_LOAD)(mgr, ctx, STAGE_SELECT_BG_MOVIE);
                    t7plus::Log("[FastVsLoading] Loaded stage-select background (movie %d) for the loading screen.", STAGE_SELECT_BG_MOVIE);
                } else {
                    t7plus::Log("[FastVsLoading] Movie player not ready; background movie not loaded.");
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            t7plus::Log("[FastVsLoading] Exception while loading background movie; skipped.");
        }
    }

    g_origSetupMakuai(cbattle, ctx);
    TmLog("setup_makuai EXIT");
}

void __fastcall Hook_PracticeReady() {
    g_origPracticeReady();
    if (g_holdPracticeBlack.load(std::memory_order_acquire)) {
        __try {
            auto hideLoading = reinterpret_cast<VoidNoArg_t>(t7plus::g_base + RVA_HIDE_LOADING_ICON);
            hideLoading();
            StopUiBackgroundMovieAndOverlays();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
}

} // namespace

void Initialize() {
    auto hook = [](uintptr_t rva, LPVOID detour, LPVOID* orig, const char* name) -> bool {
        LPVOID target = reinterpret_cast<LPVOID>(t7plus::g_base + rva);
        MH_STATUS st = MH_CreateHook(target, detour, orig);
        if (st != MH_OK) {
            t7plus::Log("[BootMenu] MH_CreateHook(%s @ 0x%llX) failed: %d",
                        name, static_cast<unsigned long long>(rva), st);
            return false;
        }
        return true;
    };

    bool ok = true;

    if (t7plus::g_cfg.fastBootSkip) {
        ok &= hook(RVA_CLOGOMODE_EXEC,       reinterpret_cast<LPVOID>(&Hook_CLogoModeExec),          reinterpret_cast<LPVOID*>(&g_origLogoExec),          "CLogoMode::exec");
        ok &= hook(RVA_OPENING_MOVIE_PLAY,   reinterpret_cast<LPVOID>(&Hook_MoviePlay),              reinterpret_cast<LPVOID*>(&g_origMoviePlay),         "OpeningMovie::play");
        ok &= hook(RVA_OPENING_IS_DONE,      reinterpret_cast<LPVOID>(&Hook_OpeningDone),            reinterpret_cast<LPVOID*>(&g_origOpeningDone),       "OpeningMovie::isDone");
        ok &= hook(RVA_SWFTITLE_EXEC,        reinterpret_cast<LPVOID>(&Hook_SwfTitleExec),           reinterpret_cast<LPVOID*>(&g_origTitleExec),         "SwfTitle::exec");
        ok &= hook(RVA_WAIT_FRAMES,          reinterpret_cast<LPVOID>(&Hook_WaitFrames),             reinterpret_cast<LPVOID*>(&g_origWaitFrames),        "WaitFrames");
        ok &= hook(RVA_POLL_UI_INPUT,        reinterpret_cast<LPVOID>(&Hook_PollUiInput),            reinterpret_cast<LPVOID*>(&g_origPollUiInput),       "PollUiInput");
        ok &= hook(RVA_STARTUP_EXEC,         reinterpret_cast<LPVOID>(&Hook_CStartUpCheckExec),      reinterpret_cast<LPVOID*>(&g_origStartupExec),       "CStartUpCheck::exec");
        ok &= hook(RVA_STARTUP_COSMOS_LOGIN, reinterpret_cast<LPVOID>(&Hook_CosmosLogin),            reinterpret_cast<LPVOID*>(&g_origCosmosLogin),       "CStartUpCheck::CosmosLogin");
        ok &= hook(RVA_STARTUP_TELEMETRY,    reinterpret_cast<LPVOID>(&Hook_StartupTelemetry),       reinterpret_cast<LPVOID*>(&g_origStartupTelemetry),  "CStartUpCheck::TelemetryUpload");
        ok &= hook(RVA_STARTUP_WINRATES,     reinterpret_cast<LPVOID>(&Hook_StartupWinRates),        reinterpret_cast<LPVOID*>(&g_origStartupWinRates),   "CStartUpCheck::FetchWinRates");
        ok &= hook(RVA_STARTUP_EXEC_EULA,    reinterpret_cast<LPVOID>(&Hook_CStartUpCheckEula),      reinterpret_cast<LPVOID*>(&g_origStartupEula),       "CStartUpCheck::execEULA");
        ok &= hook(RVA_SERVER_SELECT_WAIT,   reinterpret_cast<LPVOID>(&Hook_ServerSelectWait),       reinterpret_cast<LPVOID*>(&g_origServerSelectWait),  "ServerSelect::wait");
        ok &= hook(RVA_SAVELOAD_ALERT_EXEC,  reinterpret_cast<LPVOID>(&Hook_SwfSaveLoadAlertExec),   reinterpret_cast<LPVOID*>(&g_origSaveLoadAlertExec), "SwfSaveLoadAlertDialog::exec");
        ok &= hook(RVA_STARTUP_NOTICE_DLG,   reinterpret_cast<LPVOID>(&Hook_CStartUpCheckNoticeDlg), reinterpret_cast<LPVOID*>(&g_origStartupNoticeDlg),  "CStartUpCheck::NoticeDialog");
        ok &= hook(RVA_MAINMENU_FIRST_POPUP, reinterpret_cast<LPVOID>(&Hook_MainMenuFirstPopups),    reinterpret_cast<LPVOID*>(&g_origMainMenuFirstPop),  "MainMenuFirstPopups");
        ok &= hook(RVA_UNLOCK_ADD_PRESENTER, reinterpret_cast<LPVOID>(&Hook_SwfUnlockAddPresenter),  reinterpret_cast<LPVOID*>(&g_origUnlockAddPres),     "SwfUnlockDialog::addPresenter");
        ok &= hook(RVA_UNLOCK_WAIT_INPUT,    reinterpret_cast<LPVOID>(&Hook_SwfUnlockWaitInput),     reinterpret_cast<LPVOID*>(&g_origUnlockWaitInput),   "SwfUnlockDialog::waitInput");
        ok &= hook(RVA_FADE_OUT_WAIT,        reinterpret_cast<LPVOID>(&Hook_FadeOutWait),            reinterpret_cast<LPVOID*>(&g_origFadeOutWait),       "FadeOutWait");
    }

    if (t7plus::g_cfg.cleanMainMenu) {
        if (ApplyCleanMainMenuTables()) {
            t7plus::RegisterLocProvider(&MainMenuLocText);
            ok &= hook(RVA_RESTORE_MENU_CURSOR, reinterpret_cast<LPVOID>(&Hook_RestoreMenuCursor),    reinterpret_cast<LPVOID*>(&g_origRestoreMenuCur),  "RestoreMenuCursor");
            ok &= hook(RVA_RESOLVE_MENU_SEL,    reinterpret_cast<LPVOID>(&Hook_ResolveMenuSelection), reinterpret_cast<LPVOID*>(&g_origResolveMenuSel),  "ResolveMenuSelection");
            ok &= hook(RVA_UPDATE_MENU_DESC,    reinterpret_cast<LPVOID>(&Hook_UpdateMenuDescription),reinterpret_cast<LPVOID*>(&g_origUpdateMenuDesc),  "UpdateMenuDescription");
            ok &= hook(RVA_UPDATE_NEW_BADGES,   reinterpret_cast<LPVOID>(&Hook_UpdateNewBadges),      reinterpret_cast<LPVOID*>(&g_origUpdateNewBadges), "UpdateNewBadges");
            ok &= hook(RVA_SUBMENU_POP,         reinterpret_cast<LPVOID>(&Hook_SubmenuPop),           reinterpret_cast<LPVOID*>(&g_origSubmenuPop),      "SubmenuPop");
            ok &= hook(RVA_IS_DIRECT_ITEM,      reinterpret_cast<LPVOID>(&Hook_IsDirectItem),         reinterpret_cast<LPVOID*>(&g_origIsDirectItem),    "IsDirectItem");
        }
    }

    if (t7plus::g_cfg.hideNews) {
        ok &= CutGuideFormat(RVA_GUIDE_FMT_MAIN_P2, GUIDE_FMT_MAIN_CUT, "%s %s   %s %s   %s %s");
        ok &= CutGuideFormat(RVA_GUIDE_FMT_SUB_P3,  GUIDE_FMT_SUB_CUT,  "%s %s   %s %s   %s %s   %s %s");
        ok &= CutGuideFormat(RVA_GUIDE_FMT_MAIN,    GUIDE_FMT_MAIN_CUT, "%s %s   %s %s   %s %s   %s%s %s");
        ok &= CutGuideFormat(RVA_GUIDE_FMT_SUB,     GUIDE_FMT_SUB_CUT,  "%s %s   %s %s   %s %s   %s %s   %s%s %s");
        ok &= hook(RVA_MAINMENU_NEWS_UPDATE, reinterpret_cast<LPVOID>(&Hook_NewsUpdate), reinterpret_cast<LPVOID*>(&g_origNewsUpdate), "MainMenuNewsUpdate(hideNews)");
    }

    if (t7plus::g_cfg.fastVsLoading) {
        ok &= hook(RVA_UI_MOVIE_STATE,   reinterpret_cast<LPVOID>(&Hook_UiMovieState),   reinterpret_cast<LPVOID*>(&g_origUiMovieState),   "UiMovieState(fastVsLoading)");
        ok &= hook(RVA_UI_MOVIE_PREPARE, reinterpret_cast<LPVOID>(&Hook_UiMoviePrepare), reinterpret_cast<LPVOID*>(&g_origUiMoviePrepare), "UiMoviePrepare(fastVsLoading)");
        ok &= hook(RVA_UI_MOVIE_ACTIVE,  reinterpret_cast<LPVOID>(&Hook_UiMovieActive),  reinterpret_cast<LPVOID*>(&g_origUiMovieActive),  "UiMovieActive(fastVsLoading)");
        ok &= hook(RVA_UI_MOVIE_PLAY,    reinterpret_cast<LPVOID>(&Hook_UiMoviePlay),    reinterpret_cast<LPVOID*>(&g_origUiMoviePlay),    "UiMoviePlay(fastVsLoading)");
    }

    if (t7plus::g_cfg.loadTimingLog) {
        ok &= hook(RVA_SET_NEXT_SCENE, reinterpret_cast<LPVOID>(&Hook_SetNextScene), reinterpret_cast<LPVOID*>(&g_origSetNextScene), "SetNextScene(timing)");
    }
    if (t7plus::g_cfg.loadTimingLog || g_menuTablesPatched) {
        ok &= hook(RVA_SWF_PLAY_LABEL, reinterpret_cast<LPVOID>(&Hook_SwfPlayLabel), reinterpret_cast<LPVOID*>(&g_origSwfPlayLabel), "SwfPlayLabel");
    }

    if (t7plus::g_cfg.hideNewMarks || t7plus::g_cfg.hideNews || t7plus::g_cfg.loadTimingLog) {
        ok &= hook(RVA_SWF_GOTO_LABEL, reinterpret_cast<LPVOID>(&Hook_SwfGotoLabel), reinterpret_cast<LPVOID*>(&g_origSwfGotoLabel), "SwfGotoLabel(hideNew)");
    }

    if (t7plus::g_cfg.skipPracticeVsScreen) {
        ok &= hook(RVA_SETUP_MAKUAI,       reinterpret_cast<LPVOID>(&Hook_SetupMakuai),       reinterpret_cast<LPVOID*>(&g_origSetupMakuai),    "SetupMakuai");
        ok &= hook(RVA_PRACTICE_READY,     reinterpret_cast<LPVOID>(&Hook_PracticeReady),     reinterpret_cast<LPVOID*>(&g_origPracticeReady),  "PracticeReady");
    }

    if (t7plus::g_cfg.fastBootSkip || t7plus::g_cfg.skipPracticeVsScreen) {
        ok &= hook(RVA_FADE_INSTANT_CLEAR, reinterpret_cast<LPVOID>(&Hook_FadeInstantClear),  reinterpret_cast<LPVOID*>(&g_origFadeInstantClr), "FadeInstantClear");
        ok &= hook(RVA_FADE_IN_WAIT,       reinterpret_cast<LPVOID>(&Hook_FadeInWait),        reinterpret_cast<LPVOID*>(&g_origFadeInWait),     "FadeInWait");
        ok &= hook(RVA_FADE_IN,            reinterpret_cast<LPVOID>(&Hook_FadeIn),            reinterpret_cast<LPVOID*>(&g_origFadeIn),         "FadeIn");
    }

    t7plus::Log("[BootMenu] Initialized (allOk=%d, FastBoot=%d, CleanMenu=%d, SkipPracticeVS=%d, HideNewMarks=%d, HideNews=%d, FastVsLoading=%d, LoadTimingLog=%d).",
                ok ? 1 : 0,
                t7plus::g_cfg.fastBootSkip ? 1 : 0,
                g_menuTablesPatched ? 1 : 0,
                t7plus::g_cfg.skipPracticeVsScreen ? 1 : 0,
                t7plus::g_cfg.hideNewMarks ? 1 : 0,
                t7plus::g_cfg.hideNews ? 1 : 0,
                t7plus::g_cfg.fastVsLoading ? 1 : 0,
                t7plus::g_cfg.loadTimingLog ? 1 : 0);
}

void Shutdown() {
    g_inBootPhase.store(false, std::memory_order_relaxed);
    g_inFirstBootTitle.store(false, std::memory_order_relaxed);
    g_holdPracticeBlack.store(false, std::memory_order_relaxed);
}

void OnBattleTickAfter(uint8_t bAdvanceSim) {
    if (g_tmActive.load(std::memory_order_relaxed)) {
        if (bAdvanceSim) {
            TmLog("FIRST LIVE battle tick (sim advancing)");
            TmClose("first live tick");
        } else {
            if (g_tmTicksIdle.fetch_add(1) == 0) TmLog("first battle tick (not advancing yet)");
        }
    }
    if (bAdvanceSim && g_practiceBlackUp.exchange(false, std::memory_order_acq_rel)) {
        g_holdPracticeBlack.store(false, std::memory_order_release);
        __try {
            auto hideLoading = reinterpret_cast<VoidNoArg_t>(t7plus::g_base + RVA_HIDE_LOADING_ICON);
            hideLoading();
            StopUiBackgroundMovieAndOverlays();
            SetBlackCurtainInstant(false);
            t7plus::Log("[Practice] First live Practice tick -> lifted black curtain instantly.");
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
}

void OnBattleTeardown() {
    // Put the local delay setting back when a battle ends (e.g. from an online match to the menus).
    t7plus::ApplyLocalLatencyReduction(false, false, "BattleTeardown");
    // Stage select from inside Practice: setup_makuai of the new stage runs before the old stage is torn down. If the black
    // screen were dropped here, the normal loading screen would show. So while Practice is loading it stays black, and the 15 s
    // limit in ShouldBlockEarlyFadeIn still makes sure that it can't get stuck.
    if (!t7plus::g_cfg.practiceBlackScreen || !g_practiceBlackUp.load(std::memory_order_acquire)) return;
    uint64_t startMs = g_holdBlackStartMs.load(std::memory_order_relaxed);
    if (g_holdPracticeBlack.load(std::memory_order_acquire) && startMs != 0 && GetTickCount64() - startMs < 15000ULL) {
        __try { SetBlackCurtainInstant(true); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        t7plus::Log("[Practice] Old stage teardown during a Practice load -> keeping the black curtain.");
        return;
    }
    g_holdPracticeBlack.store(false, std::memory_order_release);
    if (g_practiceBlackUp.exchange(false, std::memory_order_acq_rel)) {
        __try {
            SetBlackCurtainInstant(false);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        t7plus::Log("[Practice] Battle teardown -> black curtain released.");
    }
}

} // namespace boot_and_menu
