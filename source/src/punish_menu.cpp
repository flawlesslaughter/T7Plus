// Our rows and pages in the game's own practice menu (pause menu, Action Settings tab): Punish, Punish Options,
// Hits before punish, and T7+ Practice Settings with its HUD settings and Practice Mode Binds pages.
//
// How that menu works (exe TimeDateStamp 0x63EB1C19):
//
//   * Row sets: static tables of 0x18-byte rows { const char* labelKey; const char* descKey; int8 id; } ending in a
//     null row. The Action Settings set is picked from CPU Opponent Action 1 in the row builder 0x536690
//     (Action1 8 / 12 / 13 -> 0x285C1B0 / 0x285C470 / 0x285C2D0, otherwise the default 0x285C050 loaded by the
//     `lea rax` at 0x536A42) and stored in rowsPtr[tab] at 0x343F2D0. The builder runs on menu open, tab switch and
//     after every confirm (via the refresh 0x539D30), so changing Action 2 rebuilds the rows.
//   * Confirm on a row: 0x537F90(menu, ctx, tab, row) -> switch on the row id (5..0x34; anything else is ignored).
//     Returning 1 closes the menu (same exit as "Return to Game").
//   * Values: 0x539D30(menu, tab) writes $menu%d (label), $value%d (value text), $percent%d and the
//     Row_%02d_mc.Percent_mc / Arrow_L_mc / Arrow_R_mc states ("On"/"Off") for every row (n = 1-based row).
//   * Popup list (as used by CPU Opponent Action 1): 0x5351D0(menu, ctx, list, row, count, &idx, tab) runs inside the
//     menu coroutine until Cross (returns 1) or Circle (0); labels come from $sub%d = list[i].label key. Its per-frame
//     cursor helper 0x2C42D0 gets the repeat-button word that 0x2C3E40(&buttons, &value, count, 0, 0) steps left/right.
//   * CPU Opponent Action 2 = dword at 0x3447828 (settings 0x3447820 + 8). Its option list is 0x343E4E0: 0x20-byte
//     entries { int value; const char* label; const char* desc; uint8 lastFlag; }, 16 actions + Not Set, used by the
//     popup (0x5380C6 start / 0x5380CF end / count imm 0x11 at 0x53811F) and the value text (0x53A132 / 0x53A13C,
//     0x53A190). Fight code only compares Action 2 against specific values, so an extra value is inert there.
//   * Localised text: 0x333F70(?, key, lang, map) -> UTF-8 text; hooked for our own "t7p_" keys.
#include "punish_menu.h"
#include "wall_reset.h"
#include "punish_game.h"
#include "t7plus_common.h"
#include "practice_binds.h"
#include "save_prompt.h"
#include "swf_number.h"
#include <MinHook.h>
#include <cstring>
#include <string>
#include <intrin.h>
#include <cstdio>

namespace punish_menu {
namespace {

constexpr uintptr_t RVA_SETTINGS          = 0x03447820;
constexpr uint32_t  OFF_ACTION2           = 8;
constexpr uintptr_t RVA_ROWS_PTR          = 0x0343F2D0;   // rowsPtr[tab]
constexpr uintptr_t RVA_DEFAULT_ROWS      = 0x0285C050;
constexpr uintptr_t RVA_ACTION2_LIST      = 0x0343E4E0;
constexpr int       kAction2Count         = 17;
constexpr uintptr_t RVA_ROW_BUILDER       = 0x00536690;
constexpr uintptr_t RVA_ROW_CONFIRM       = 0x00537F90;
constexpr uintptr_t RVA_ROW_REFRESH       = 0x00539D30;
constexpr uintptr_t RVA_LOC_LOOKUP        = 0x00333F70;
constexpr uintptr_t RVA_SET_TEXT_VAR      = 0x00458250;
constexpr uintptr_t RVA_SET_LOC_VAR       = 0x004570E0;   // (swf, var, key, 0, byte 0, 0x400): localised text
constexpr uintptr_t RVA_POPUP             = 0x005351D0;   // (menu, ctx, list, row, count, &idx, tab) -> true = picked
// The practice menu's own loop (0x535FA0): our pages replace rowsPtr[0] and let the loop redraw everything.
constexpr uintptr_t RET_MENU_OPEN         = 0x0053604E;   // the builder call made once when the menu opens
constexpr uintptr_t RET_MENU_POLL_A       = 0x0053612A;   // the loop's two reads of the pressed buttons
constexpr uintptr_t RET_MENU_POLL_B       = 0x0053638F;
constexpr uintptr_t RVA_TAB_STEP          = 0x002C4120;   // (held*, &tab, 4, 0, pressed*) -> LB/RB changed the tab
constexpr uintptr_t RVA_TAB_TITLES        = 0x0053B690;   // (menu): writes the 4 tab names ($navi1..4)
constexpr uintptr_t RVA_SHOW_DESC         = 0x0053B760;   // (menu): the description line of the selected row
constexpr uintptr_t RVA_CLIP_X            = 0x004590F0;   // (swf, clip, x)
constexpr double    kIconX                = -40.0;        // where the percentage text normally sits inside its clip
constexpr uintptr_t RVA_SWF_GOTO          = 0x00453E70;   // (swf, clip, frame label)
constexpr uintptr_t RVA_IS_CONFIRM        = 0x002C3ED0;   // (uint32* pressed) -> confirm button (either region's layout)
constexpr uintptr_t RVA_IS_CANCEL         = 0x002C3E90;
constexpr uintptr_t RVA_CURSOR_UPDOWN     = 0x002C42D0;   // (repeatBtns*, &idx, count, 0, pressedBtns*) per popup frame
constexpr uintptr_t RVA_STEP_VALUE        = 0x002C3E40;
constexpr uintptr_t RVA_SE_MGR            = 0x00440D10;
constexpr uintptr_t RVA_SE_PLAY           = 0x00441270;
constexpr uint32_t  SE_CURSOR             = 0x111;

constexpr int       kPunishValue          = 0x20;         // Action 2 value for Punish (game uses 0..16)
constexpr int       kJumpValue            = 0x10;         // dropped from the Action 2 list to make room
constexpr int8_t    ID_PUNISH_OPTIONS     = 0x40;
constexpr int8_t    ID_HITS               = 0x41;         // "Hits before punish  < N >" (main menu, left/right)
constexpr int8_t    ID_T7P_SETTINGS       = 0x42;         // "T7+ PRACTICE SETTINGS" (under Controller Setup, every Action 1)
constexpr int8_t    ID_HUD_HEADING        = 0x43;         // T7+ page row 0: heading, the cursor skips it
constexpr int8_t    ID_HUD_FIRST          = 0x48;         // .. 0x4E: one row per prompt
constexpr int8_t    ID_HUD_SETTINGS       = 0x44;         // T7+ settings page: opens the HUD page
constexpr int8_t    ID_SAVE_PROMPT        = 0x4F;         // ask "Save State?" before a save counts
constexpr int8_t    ID_BINDS              = 0x45;         // T7+ settings page: opens the binds page
constexpr int8_t    ID_BIND_FIRST         = 0x50;         // .. 0x5C: the rows of the binds page
constexpr int       kFirstHudRow          = 1;
constexpr int8_t    ID_CONTROLLER_SETUP   = 0x2F;
constexpr uintptr_t RVA_ROW_LEFTRIGHT     = 0x00535AA0;   // (menu, buttons) per frame: Repeat Action left/right
constexpr int       kSlots                = 10;
constexpr int       kFirstSlotRow         = 1;            // row 0 = countdown (Hits before punish is a main-menu row)
constexpr int       kPopupRows            = kSlots + kFirstSlotRow;

struct Row { const char* label; const char* desc; int64_t id; };
struct Opt { int32_t value; int32_t pad; const char* label; const char* desc; uint64_t last; };
static_assert(sizeof(Row) == 0x18 && sizeof(Opt) == 0x20, "layout");

struct NearBlock {                                  // allocated within +-2 GB of the exe (rip-relative leas)
    Opt opts[kAction2Count];
    Row rows[24];
    Opt slots[kPopupRows];                          // the Punish Options popup
    Row altRows[3][24];                             // the row sets for Action 1 = 8 / 12 / 13 (same + our row)
    int32_t aiAction2;                              // what the CPU logic reads as Action 2 (Punish -> 0 = none)
};
NearBlock* g_near = nullptr;
bool g_ok = false;
uint8_t* g_popupMenu = nullptr;                     // set while our popup is open (left/right = frequency)
int  g_lastRow = kFirstSlotRow;
// The T7+ page is shown in the practice menu's own panel instead of the Action Settings rows
enum { PAGE_NONE, PAGE_SETTINGS, PAGE_HUD, PAGE_BINDS };        // menu list > T7+ settings > HUD settings / Practice Mode Binds
int      g_page = PAGE_NONE;
uint8_t* g_pageMenu = nullptr;
int      g_pageReturnRow = 0;                       // the settings row in the main list
bool     g_pageBack = false;                        // Circle was pressed (sent through the loop as a confirm)
enum { SET_ROW_HUD, SET_ROW_BINDS, SET_ROW_SAVE_PROMPT, SET_ROW_COUNT };
Row      g_setRows[SET_ROW_COUNT + 1];
Row      g_hudRows[kFirstHudRow + t7plus::kPracticeHudCount + 1];
// Practice Mode Binds page: column titles, two info rows, the Share binds, an info row, Save / Load State, back to the defaults
enum { BIND_HEAD, BIND_INFO_FIXED, BIND_INFO_SHARE, BIND_SHARE_FIRST, BIND_INFO_SAVE = BIND_SHARE_FIRST + practice_binds::SAVE,
       BIND_SAVE_FIRST, BIND_REVERT = BIND_SAVE_FIRST + 2, BIND_ROW_COUNT };
Row      g_bindRows[BIND_ROW_COUNT + 1];
// Boxes of the binds page. Leaving it: OK box for new conflicts, then Yes / No when something is unbound, then the button that was pressed
enum Ask { ASK_NONE, ASK_REVERT, ASK_CONFLICTS, ASK_UNBOUND };
Ask      g_ask = ASK_NONE;
int      g_askTries = 0;                            // frames a leaving box could not be opened
bool     g_leaveMenu = false;                       // left with Options: the whole menu closes
bool     g_iconsMoved = false;
bool     g_linesMoved = false;
// row sets the builder picks by CPU Opponent Action 1, besides the default one: { lea site, table }
struct AltSet { uintptr_t lea, rows; };
const AltSet kAltSets[3] = { { 0x536A5D, 0x285C1B0 }, { 0x536A54, 0x285C470 }, { 0x536A4B, 0x285C2D0 } };

// game functions
using Builder_t   = void(__fastcall*)(uint8_t* menu);
using Confirm_t   = uint8_t(__fastcall*)(uint8_t* menu, void* ctx, int tab, int row);
using Refresh_t   = void(__fastcall*)(uint8_t* menu, int tab);
using Loc_t       = const char*(__fastcall*)(void* a, const char* key, int lang, void* map);
using SetText_t   = void(__fastcall*)(void* swf, const char* var, const char* text, uint64_t r9, uint8_t a5, uint32_t a6, uint8_t a7, uint8_t a8);
using SetLoc_t    = void(__fastcall*)(void* swf, const char* var, const char* key, uint64_t r9, uint8_t a5, uint32_t a6);
using Popup_t     = uint8_t(__fastcall*)(uint8_t* menu, void* ctx, const Opt* list, int row, int count, int* idx, int tab);
using UpDown_t    = int(__fastcall*)(uint32_t* repeat, int* idx, int count, const uint8_t* enabled, uint32_t* pressed);   // enabled: 64-bit pointer (main menu), or 0
using Step_t      = int(__fastcall*)(uint32_t* buttons, int* value, int count, int a4, uint64_t a5);
using SeMgr_t     = void*(__fastcall*)();
using SePlay_t    = void(__fastcall*)(void* mgr, uint32_t id);
Builder_t g_origBuilder = nullptr; Confirm_t g_origConfirm = nullptr; Refresh_t g_origRefresh = nullptr;
Loc_t g_origLoc = nullptr; UpDown_t g_origUpDown = nullptr, g_origTabStep = nullptr;

template <class T> T Fn(uintptr_t rva) { return reinterpret_cast<T>(t7plus::g_base + rva); }
uint8_t* Base() { return reinterpret_cast<uint8_t*>(t7plus::g_base); }
int32_t Act1() { return *reinterpret_cast<int32_t*>(Base() + RVA_SETTINGS + 4); }
int32_t& Action2() { return *reinterpret_cast<int32_t*>(Base() + RVA_SETTINGS + OFF_ACTION2); }
Row* RowsOf(int tab) { return reinterpret_cast<Row**>(Base() + RVA_ROWS_PTR)[tab]; }

// ---- our text ("t7p_" keys) ----
struct Text { const char* key; const char* en; };
const Text kTexts[] = {
    { "t7p_punish_desc", "After a hit or block, the CPU opponent performs one of your recorded punishes." },
    { "t7p_opt",         "Punish Options" },
    { "t7p_opt_desc",    "Record the punishes the CPU opponent uses and set how often each is used." },
    { "t7p_sn_desc", "Confirm: record (countdown, then you control the CPU opponent; it stops 1 s after your last input).  Left/Right: how often it is used." },
    { "t7p_sw_desc", "Confirm: record a while-standing punish (used when the CPU is crouching, e.g. after blocking a low).  Left/Right: how often it is used." },
    { "t7p_hrow", "Hits before punish" },
    { "t7p_cd_desc", "Left/Right: seconds counted down before a recording starts." },
    { "t7p_ps",       "T7+ PRACTICE SETTINGS" },
    { "t7p_ps_desc",  "Change the T7+ settings for Practice Mode." },
    { "t7p_ps_title", "T7+ SETTINGS" },
    { "t7p_hud",       "T7+ HUD Settings" },
    { "t7p_hud_desc",  "Choose which T7+ prompts are shown at the bottom of the screen." },
    { "t7p_hud_title", "HUD SETTINGS" },
    { "t7p_hud_head", "T7+ HUD" },
    { "t7p_blank",    " " },
    { "t7p_v0", "Reset Position" },
    { "t7p_v1", "Toggle Guard All" },
    { "t7p_v2", "Toggle Counter Hit" },
    { "t7p_v3", "Wall Reset" },
    { "t7p_v4", "Swap Sides / Last Position Reset" },
    { "t7p_v5", "Save State" },
    { "t7p_v6", "Load State" },
    { "t7p_binds",       "T7+ Practice Mode Binds" },
    { "t7p_binds_desc",  "Choose the buttons for the T7+ Practice Mode functions." },
    { "t7p_binds_title", "PRACTICE MODE BINDS" },
    { "t7p_bhead", "T7+ Function" },
    { "t7p_bi0", "Cannot be rebound" },                  // the other two info rows have one centred line instead (InfoLine)
    { "t7p_brev", "Revert to T7+ Default Binds" },
    { "t7p_brev_desc", "Set every bind on this page back to the T7+ default." },
    { "t7p_b0", "Toggle Counter Hit" },
    { "t7p_b1", "Toggle Guard All" },
    { "t7p_b2", "Reset Right Wall" },
    { "t7p_b3", "Reset Left Wall" },
    { "t7p_b4", "Swap Sides" },
    { "t7p_b5", "Last Reset" },
    { "t7p_b6", "Save State" },
    { "t7p_b7", "Load State" },
    { "t7p_sp", "Save State Prompt" },
    { "t7p_sp_desc", "Ask \"Save State?\" when you press the save button. The game is held until you answer." },
    { "t7p_hv_desc", "Show or hide this prompt at the bottom of the screen. The buttons still work when it is hidden." },
    { "t7p_hits_desc", "Left/Right: how many of your moves the CPU blocks or is hit by before it punishes (resets after 1 s)." },
};
const char* kCountdownKey = "t7p_cd";
const char* kHitsKey = "t7p_hits";
const char* kSlotKey[kSlots] = { "t7p_s0", "t7p_s1", "t7p_s2", "t7p_s3", "t7p_s4", "t7p_s5", "t7p_s6", "t7p_s7", "t7p_s8", "t7p_s9" };
const char* kHudKey[t7plus::kPracticeHudCount]  = { "t7p_v0", "t7p_v1", "t7p_v2", "t7p_v3", "t7p_v4", "t7p_v5", "t7p_v6" };
const char* kBindKey[practice_binds::COUNT] = { "t7p_b0", "t7p_b1", "t7p_b2", "t7p_b3", "t7p_b4", "t7p_b5", "t7p_b6", "t7p_b7" };
const char* kHudName[t7plus::kPracticeHudCount] = { "Restart", "Guard All", "Counter Hit", "Wall", "Swap / Last Reset", "Save State", "Load State" };
char g_slotText[kSlots][96];
char g_cdText[48];
char g_hitsText[48];

const char* SlotText(int s) {
    char name[40];
    if (s < 5) snprintf(name, sizeof name, "Punish %d", s + 1);
    else snprintf(name, sizeof name, "While Standing Punish %d", s - 4);
    if (punish_game::SlotRecorded(s))
        snprintf(g_slotText[s], sizeof g_slotText[s], "%s  -  %.1f s  -  &lt; %d &gt;", name,
                 punish_game::SlotFrames(s) / 60.0, punish_game::SlotFrequency(s));
    else snprintf(g_slotText[s], sizeof g_slotText[s], "%s  -  Not Recorded", name);
    return g_slotText[s];
}

const char* OurText(const char* key) {
    if (!key || key[0] != 't' || key[1] != '7' || key[2] != 'p' || key[3] != '_') return nullptr;
    if (key[4] == 's' && key[5] >= '0' && key[5] <= '9' && key[6] == 0) return SlotText(key[5] - '0');
    if (strcmp(key, kHitsKey) == 0) {
        snprintf(g_hitsText, sizeof g_hitsText, "Hits before punish  -  &lt; %d &gt;", punish_game::HitsBeforePunish());
        return g_hitsText;
    }
    if (strcmp(key, kCountdownKey) == 0) {
        snprintf(g_cdText, sizeof g_cdText, "Countdown before recording  -  &lt; %d s &gt;", punish_game::CountdownSeconds());
        return g_cdText;
    }
    const bool waiting = practice_binds::Waiting() >= 0;
    if (strcmp(key, "t7p_bs_desc") == 0) return waiting ? "Press the button to use together with Share.  Options: unbind.  Circle / B: cancel."
        : "Confirm: choose the button to use together with Share.";
    if (strcmp(key, "t7p_bl_desc") == 0) return waiting ? "Press a button, or hold Share and press a button.  Options: unbind.  Circle / B: cancel."
        : "Confirm: choose a button not used in Controller Setup, or Share + any button.";
    for (const Text& t : kTexts) if (strcmp(t.key, key) == 0) return t.en;
    return nullptr;
}

const char* __fastcall Hook_Loc(void* a, const char* key, int lang, void* map) {
    __try { if (const char* t = OurText(key)) return t; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return g_origLoc(a, key, lang, map);
}

// ---- rows ----
bool OurTableActive() {
    if (!g_near) return false;
    const Row* r = RowsOf(0);
    return r == g_near->rows || r == g_near->altRows[0] || r == g_near->altRows[1] || r == g_near->altRows[2];
}

const Row kSettingsRow = { "t7p_ps", "t7p_ps_desc", ID_T7P_SETTINGS };
void BuildAltRows() {                               // once: the game's rows + our settings row under Controller Setup
    for (int t = 0; t < 3; ++t) {
        const Row* src = reinterpret_cast<const Row*>(Base() + kAltSets[t].rows); int n = 0;
        for (int i = 0; src[i].label && n < 22; ++i) {
            g_near->altRows[t][n++] = src[i];
            if (static_cast<int8_t>(src[i].id) == ID_CONTROLLER_SETUP) g_near->altRows[t][n++] = kSettingsRow;
        }
        g_near->altRows[t][n] = { nullptr, nullptr, 0 };
    }
}

void BuildRows() {
    Row* out = g_near->rows; int n = 0;
    const Row* def = reinterpret_cast<const Row*>(Base() + RVA_DEFAULT_ROWS);
    for (int i = 0; def[i].label && n < 21; ++i) {
        out[n++] = def[i];
        if (static_cast<int8_t>(def[i].id) == ID_CONTROLLER_SETUP) out[n++] = kSettingsRow;
        if (static_cast<int8_t>(def[i].id) == 6 && Action2() == kPunishValue)
        {
            out[n++] = { "t7p_opt", "t7p_opt_desc", ID_PUNISH_OPTIONS };
            out[n++] = { "t7p_hrow", "t7p_hits_desc", ID_HITS };
        }
    }
    out[n] = { nullptr, nullptr, 0 };
}

Row* PageRows() { return g_page == PAGE_HUD ? g_hudRows : g_page == PAGE_BINDS ? g_bindRows : g_setRows; }

void __fastcall Hook_Builder(uint8_t* menu) {
    __try { if (g_ok) BuildRows(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    const bool opening = reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base == RET_MENU_OPEN;
    g_origBuilder(menu);
    __try {
        if (opening) {                                          // a menu that just opened never starts inside a T7+ page
            if (g_page) *reinterpret_cast<int32_t*>(menu + 0x4C) = g_pageReturnRow;
            g_page = PAGE_NONE; g_pageBack = false; practice_binds::StopCapture();
            if (g_ask) { g_ask = ASK_NONE; save_prompt::Close("menu opened"); }
        }
        if (g_page) reinterpret_cast<Row**>(Base() + RVA_ROWS_PTR)[0] = PageRows();
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

int8_t RowId(int tab, int row) {
    Row* r = RowsOf(tab);
    return r ? static_cast<int8_t>(r[row].id) : 0;
}

void Se(uint32_t id) { if (void* m = Fn<SeMgr_t>(RVA_SE_MGR)()) Fn<SePlay_t>(RVA_SE_PLAY)(m, id); }

void SetVar(uint8_t* menu, const char* fmt, int n, const char* text) {
    char var[64]; snprintf(var, sizeof var, fmt, n);
    Fn<SetText_t>(RVA_SET_TEXT_VAR)(*reinterpret_cast<void**>(menu + 0x20), var, text, 0, 0, 0x400, 1, 0);
}

void ShowHitsRow(uint8_t* menu, int n) {
    char v[32]; snprintf(v, sizeof v, "&lt; %d &gt;", punish_game::HitsBeforePunish());
    SetVar(menu, "$value%d", n, v);
}

// ---- T7+ Practice Settings: a page in the menu's own panel ----
void* Swf(uint8_t* menu) { return *reinterpret_cast<void**>(menu + 0x20); }

// Middle column: the row's percentage box (Repeat Action uses it). Own image tags instead of the bar's <#view> ones,
// which are always 38 high and sit low; 30 high with this offset is level with the text.
void SetIcon(uint8_t* menu, int row, const char* html) {
    SetVar(menu, "$percent%d", row + 1, html);
    char clip[80]; snprintf(clip, sizeof clip, "MainMenu_mc.Menu_mc.Row_%02d_mc.Percent_mc", row + 1);
    Fn<void(__fastcall*)(void*, const char*, const char*)>(RVA_SWF_GOTO)(Swf(menu), clip, "On");
}
std::string HudIcons(int i) {                                   // same order as kPracticeHudKeys
    namespace pb = practice_binds;
    auto pair = [](int a, int b, uint32_t defA, uint32_t defB, const char* both) {      // two binds in one prompt, as on the bar
        const uint32_t ma = pb::Mask(a), mb = pb::Mask(b);
        if (!ma || !mb) return pb::MenuIcon(ma | mb);           // only one of them has a button
        if (ma != defA || mb != defB) return pb::MenuIcon(ma) + "/" + pb::MenuIcon(mb & ~0x20u);
        return pb::MenuIcon(0x20) + "+<img src='$" + both + "' width='30' height='30' vspace='-6'>";
    };
    switch (i) {
        case 0: return pb::MenuIcon(0x1020);                    // Share + Cross is fixed
        case 1: return pb::MenuIcon(pb::Mask(pb::GUARD));
        case 2: return pb::MenuIcon(pb::Mask(pb::COUNTER));
        case 3: return pair(pb::WALL_LEFT, pb::WALL_RIGHT, 0x24, 0x28, "LEFT_RIGHT");
        case 4: return pair(pb::SWAP, pb::LAST_RESET, 0x21, 0x22, "UP_DOWN");
        case 5: return pb::MenuIcon(pb::Mask(pb::SAVE));
        default: return pb::MenuIcon(pb::Mask(pb::LOAD));
    }
}

// Real width of a text field (no stretching)
bool FieldWidth(uint8_t* menu, const char* path, double width) {
    double before = 0;
    return swf_number::Access(Swf(menu), path, "width", &before, &width);
}

// The game's percentage column sits right of the middle. Only the text inside it is moved: the clips around it are dimmed and
// hidden by the menu's own animation, which would stop for a clip we touch. Put back for the game's own rows.
void MoveIcons(uint8_t* menu, bool centre) {
    if (!centre && !g_iconsMoved) return;
    g_iconsMoved = centre;
    for (int row = 1; row <= 17; ++row) {
        char clip[120]; snprintf(clip, sizeof clip, "_root.MainMenu_mc.Menu_mc.Row_%02d_mc.Percent_mc.DT_PERCENT_mc.DT_PERCENT", row);
        const bool wide = FieldWidth(menu, clip, centre ? 200.0 : 84.0) && centre;             // three icons do not fit in 84
        Fn<void(__fastcall*)(void*, const char*, double)>(RVA_CLIP_X)(Swf(menu), clip, centre ? kIconX - 61.0 - (wide ? 58.0 : 0.0) : kIconX);
    }
}

// Section lines of the binds page: one text in the middle of the row. The value text field (504 wide, middle at 403) is made
// wider and moved so that its middle is the middle of the row. (Font tags do nothing here: the menu sets its own text format.)
void CentreLines(uint8_t* menu, bool centre) {
    if (!centre && !g_linesMoved) return;
    g_linesMoved = centre;
    for (int row : { BIND_INFO_SHARE, BIND_INFO_SAVE }) {
        char clip[120]; snprintf(clip, sizeof clip, "_root.MainMenu_mc.Menu_mc.Row_%02d_mc.OptionValue_mc.DT_VALUE_mc.DT_VALUE", row + 1);
        const double w = centre ? 1000.0 : 504.0;
        if (FieldWidth(menu, clip, w)) Fn<void(__fastcall*)(void*, const char*, double)>(RVA_CLIP_X)(Swf(menu), clip, (centre ? -403.0 : 0.0) - (w / 2 - 2));
    }
}

void SetValue(uint8_t* menu, int row, const char* text, bool white) {   // last column, coloured like the game's own values
    SetVar(menu, "$value%d", row + 1, text);
    char clip[80]; snprintf(clip, sizeof clip, "MainMenu_mc.Menu_mc.Row_%02d_mc.OptionValue_mc", row + 1);
    Fn<void(__fastcall*)(void*, const char*, const char*)>(RVA_SWF_GOTO)(Swf(menu), clip, white ? "White" : "Blue");
}
// Blue = the default, white = you changed it
void ShowOnOff(uint8_t* menu, int row, bool on, bool def) { SetValue(menu, row, on ? "&lt; On &gt;" : "&lt; Off &gt;", on != def); }
void ShowHudValue(uint8_t* menu, int row) {
    const int i = t7plus::kPracticeHudOrder[row - kFirstHudRow];
    ShowOnOff(menu, row, t7plus::g_cfg.practiceHud[i], t7plus::kPracticeHudDefault[i]);
}

void ShowSavePromptValue(uint8_t* menu) {
    ShowOnOff(menu, SET_ROW_SAVE_PROMPT, t7plus::g_cfg.savePrompt, false);
}

int BindOfRow(int row) {                                        // -1 = an info row or Revert
    return row >= BIND_SHARE_FIRST && row < BIND_INFO_SAVE ? row - BIND_SHARE_FIRST
         : row >= BIND_SAVE_FIRST && row < BIND_REVERT ? row - BIND_SAVE_FIRST + practice_binds::SAVE : -1;
}
// Always the "White" state: "Blue" paints pictures solid blue
void ShowBinds(uint8_t* menu) {
    namespace pb = practice_binds;
    for (int row = 0; row < BIND_ROW_COUNT; ++row) {
        const int bind = BindOfRow(row);
        if (bind < 0) continue;
        const std::string v = pb::Waiting() == bind ? pb::WaitingText() : pb::IsConflict(bind) ? pb::ConflictText(bind) : pb::MenuIcon(pb::Mask(bind));
        SetValue(menu, row, v.empty() ? "Unbound" : v.c_str(), true);
    }
}

void AskNext(Ask ask) {
    g_ask = ask; g_askTries = 0;
    if (ask == ASK_CONFLICTS) save_prompt::Open("Conflicts will be\nleft Unbound.", false, true);
    else if (ask == ASK_UNBOUND) save_prompt::Open("Some inputs have not been bound.\nContinue binding?");
}

// One frame while a box of the binds page is up (it runs by itself, the menu loop waits here). true = leave the page now.
bool AskStep() {
    using save_prompt::Answer;
    if (g_ask != ASK_REVERT && !save_prompt::IsOpen()) {        // could not open yet: a few more tries, never stuck on the page
        const int tries = g_askTries + 1;
        if (tries <= 30) { AskNext(g_ask); g_askTries = tries; return false; }
        g_ask = ASK_NONE;
        t7plus::Log("[Binds] leaving box not possible, page left without it");
        return true;
    }
    const Answer a = save_prompt::Frame();
    if (a == Answer::Waiting) return false;
    const Ask ask = g_ask; g_ask = ASK_NONE;
    const bool yes = a == Answer::Yes;
    save_prompt::Close(ask == ASK_CONFLICTS ? "binds: conflicts" : ask == ASK_UNBOUND ? (yes ? "keep binding" : "leave unbound") : yes ? "revert binds: Yes" : "revert binds: No");
    if (ask == ASK_REVERT) {
        if (yes) { practice_binds::ResetAll(); ShowBinds(g_pageMenu); }
        return false;
    }
    if (ask == ASK_CONFLICTS) {
        practice_binds::ConflictsTold();
        if (practice_binds::AnyUnbound()) { AskNext(ASK_UNBOUND); return false; }
        return true;
    }
    return !yes;
}

// One frame of "Waiting for button" (from the menu loop's own button read, so it only runs while the menu is up)
void BindStep(bool cancel) {
    using practice_binds::Event;
    const Event e = practice_binds::Step(cancel);
    if (e == Event::None) return;
    if (e == Event::Bound || e == Event::Unbound) Se(0x110);
    else if (e == Event::Cancelled || e == Event::Conflict) Se(0xEF);
    ShowBinds(g_pageMenu);
    if (e != Event::Redraw) Fn<void(__fastcall*)(uint8_t*)>(RVA_SHOW_DESC)(g_pageMenu);
}

#define T7P_SHARE "<img src='$VIEW' width='30' height='30' vspace='-6'>"
void DrawPage(uint8_t* menu) {                                  // after the game drew our rows: title + the other columns
    for (int n = 1; n <= 4; ++n) {
        char var[16]; snprintf(var, sizeof var, "$navi%d", n);
        Fn<SetLoc_t>(RVA_SET_LOC_VAR)(Swf(menu), var, n > 1 ? "t7p_blank" : g_page == PAGE_HUD ? "t7p_hud_title" : g_page == PAGE_BINDS ? "t7p_binds_title" : "t7p_ps_title", 0, 0, 0x400);
    }
    MoveIcons(menu, g_page == PAGE_HUD);
    CentreLines(menu, g_page == PAGE_BINDS);
    if (g_page == PAGE_SETTINGS) {
        for (int row = 0; row < SET_ROW_COUNT; ++row) SetIcon(menu, row, "");
        SetVar(menu, "$value%d", SET_ROW_HUD + 1, "");
        SetVar(menu, "$value%d", SET_ROW_BINDS + 1, "");
        ShowSavePromptValue(menu);
        return;
    }
    if (g_page == PAGE_BINDS) {
        for (int row = 0; row < BIND_ROW_COUNT; ++row) SetIcon(menu, row, "");
        const std::string fixed = practice_binds::MenuIcon(0x1020) + "      " + practice_binds::MenuIcon(0x2020);
        SetValue(menu, BIND_HEAD, "Bind", true);
        SetValue(menu, BIND_INFO_FIXED, fixed.c_str(), true);
        SetValue(menu, BIND_INFO_SHARE, T7P_SHARE " binds   (" T7P_SHARE " not needed when binding)", true);
        SetValue(menu, BIND_INFO_SAVE, "Save State binds   (Any Unbound button, or " T7P_SHARE " + combination)", true);
        SetValue(menu, BIND_REVERT, "", true);
        ShowBinds(menu);
        return;
    }
    SetIcon(menu, 0, "Icon");
    SetValue(menu, 0, "Visibility On/Off", true);
    for (int n = 0; n < t7plus::kPracticeHudCount; ++n) {
        const std::string icon = HudIcons(t7plus::kPracticeHudOrder[n]);
        SetIcon(menu, kFirstHudRow + n, icon.empty() ? "Unbound" : icon.c_str());
        ShowHudValue(menu, kFirstHudRow + n);
    }
}

void ToggleHud(uint8_t* menu, int row) {
    if (row < kFirstHudRow || row >= kFirstHudRow + t7plus::kPracticeHudCount) return;
    const int i = t7plus::kPracticeHudOrder[row - kFirstHudRow];
    bool& on = t7plus::g_cfg.practiceHud[i];
    on = !on;
    t7plus::SaveIniInt(L"PracticeHud", t7plus::kPracticeHudKeys[i], on ? 1 : 0);
    t7plus::Log("[PracticeSettings] HUD prompt '%s' %s", kHudName[i], on ? "shown" : "hidden");
    ShowHudValue(menu, row);
}

void ToggleRow(uint8_t* menu, int row) {                        // Cross or Left/Right on a page row
    if (g_page == PAGE_HUD) { ToggleHud(menu, row); return; }
    if (g_page != PAGE_SETTINGS || row != SET_ROW_SAVE_PROMPT) return;
    bool& on = t7plus::g_cfg.savePrompt;
    on = !on;
    t7plus::SaveIniInt(L"PracticeSavestate", L"SavePrompt", on ? 1 : 0);
    t7plus::Log("[PracticeSettings] Save State Prompt %s", on ? "on" : "off");
    ShowSavePromptValue(menu);
}

// Opens / leaves the page: the menu loop rebuilds rows, panel size, cursor and description right after the confirm.
void ShowPage(uint8_t* menu, int page) {
    int32_t& row = *reinterpret_cast<int32_t*>(menu + 0x4C);
    if (g_page == PAGE_NONE) g_pageReturnRow = row;
    row = page == PAGE_HUD ? kFirstHudRow : page == PAGE_BINDS ? BIND_SHARE_FIRST
        : page == PAGE_SETTINGS ? (g_page == PAGE_BINDS ? SET_ROW_BINDS : SET_ROW_HUD) : g_pageReturnRow;
    g_page = page; g_pageMenu = menu;
    if (page == PAGE_BINDS) practice_binds::CheckSetup();
    if (page == PAGE_NONE) Fn<void(__fastcall*)(uint8_t*)>(RVA_TAB_TITLES)(menu);
}

// true = the confirm was ours
bool PageConfirm(uint8_t* menu, int tab, int row) {
    if (!g_ok || tab != 0) return false;
    if (!g_page) {
        if (!OurTableActive() || RowId(tab, row) != ID_T7P_SETTINGS) return false;
        ShowPage(menu, PAGE_SETTINGS);
    }
    else if (g_pageBack) { g_pageBack = false; ShowPage(menu, g_page == PAGE_SETTINGS ? PAGE_NONE : PAGE_SETTINGS); }
    else if (g_page == PAGE_SETTINGS && row == SET_ROW_HUD) ShowPage(menu, PAGE_HUD);
    else if (g_page == PAGE_SETTINGS && row == SET_ROW_BINDS) ShowPage(menu, PAGE_BINDS);
    else if (g_page == PAGE_BINDS) {
        if (BindOfRow(row) >= 0) practice_binds::StartCapture(BindOfRow(row));
        else if (row == BIND_REVERT) {
            punish_game::CloseMessage();                        // the box shares its artwork with that message
            if (save_prompt::Open("Are you sure?", true)) g_ask = ASK_REVERT;
        }
    }
    else ToggleRow(menu, row);
    return true;
}

// Up/Down: the rows the cursor may stop on, for the game's own cursor code (0 = skipped); null = every row
const uint8_t* SelectableRows() {
    static const uint8_t hud[kFirstHudRow + t7plus::kPracticeHudCount] = { 0, 1, 1, 1, 1, 1, 1, 1 };
    static const uint8_t binds[BIND_ROW_COUNT] = { 0, 0, 0, 1, 1, 1, 1, 1, 1, 0, 1, 1, 1 };
    return g_page == PAGE_HUD ? hud : g_page == PAGE_BINDS ? binds : nullptr;
}

// LB/RB: a T7+ page has no other tabs
int __fastcall Hook_TabStep(uint32_t* held, int* idx, int count, const uint8_t* enabled, uint32_t* pressed) {
    if (g_page && g_pageMenu && reinterpret_cast<uint8_t*>(idx) == g_pageMenu + 0x48) return 0;
    return g_origTabStep(held, idx, count, enabled, pressed);
}

void __fastcall Hook_Refresh(uint8_t* menu, int tab) {
    __try { punish_game::EnforceUserAction1("menu draw"); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    g_origRefresh(menu, tab);
    __try {                                                     // no value text on the Punish Options row
        if (!(g_ok && tab == 0 && g_page)) { MoveIcons(menu, false); CentreLines(menu, false); }
        if (g_ok && tab == 0 && g_page) DrawPage(menu);
        else if (g_ok && tab == 0 && OurTableActive()) {
            Row* r = RowsOf(0);
            for (int i = 0; r[i].label; ++i) {
                int8_t id = static_cast<int8_t>(r[i].id);
                if (id == ID_PUNISH_OPTIONS || id == ID_T7P_SETTINGS) SetVar(menu, "$value%d", i + 1, "");
                if (id == ID_HITS) ShowHitsRow(menu, i + 1);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

using LeftRight_t = void(__fastcall*)(uint8_t* menu, uint32_t buttons);
LeftRight_t g_origLR = nullptr;
void __fastcall Hook_LeftRight(uint8_t* menu, uint32_t buttons) {
    if (g_page && (g_ask || practice_binds::Capturing())) return;      // the button being picked does nothing in the menu
    int32_t a1 = Act1();
    g_origLR(menu, buttons);
    if (Act1() != a1) punish_game::NoteUserAction1();       // you changed Action 1 with Left/Right
    __try {
        int tab = *reinterpret_cast<int32_t*>(menu + 0x48), row = *reinterpret_cast<int32_t*>(menu + 0x4C);
        if (g_ok && tab == 0 && g_page) {
            if ((buttons & 0xC) && (g_page == PAGE_HUD || (g_page == PAGE_SETTINGS && row == SET_ROW_SAVE_PROMPT))) { Se(SE_CURSOR); ToggleRow(menu, row); }
        } else if (g_ok && tab == 0 && OurTableActive() && RowId(tab, row) == ID_HITS) {
            int v = punish_game::HitsBeforePunish() - 1;
            if (Fn<Step_t>(RVA_STEP_VALUE)(&buttons, &v, 9, 0, 0)) {
                Se(SE_CURSOR); punish_game::SetHitsBeforePunish(v + 1); ShowHitsRow(menu, row + 1);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// Punish Options: the game's own popup list over the menu. Cross = record that slot (menu closes), Circle = close
// the popup, Left/Right = frequency of the highlighted slot (Hook_UpDown).
uint8_t RunPopup(uint8_t* menu, void* ctx, int tab, int row) {
    for (;;) {
        int idx = g_lastRow;
        g_popupMenu = menu;
        uint8_t picked = 0;
        __try { picked = Fn<Popup_t>(RVA_POPUP)(menu, ctx, g_near->slots, row, kPopupRows, &idx, tab); }
        __finally { g_popupMenu = nullptr; }
        if (idx >= 0 && idx < kPopupRows) g_lastRow = idx;
        if (!picked || menu[0x74]) return 0;               // Circle (or Options): back to the menu
        if (idx == 0) {                                    // Cross on a setting row: next value, popup stays
            punish_game::SetCountdownSeconds(punish_game::CountdownSeconds() % 3 + 1);
            continue;
        }
        if (idx >= kFirstSlotRow && idx < kPopupRows) {
            punish_game::RequestRecord(idx - kFirstSlotRow);
            t7plus::Log("[PunishMenu] record slot %d requested from the menu", idx - kFirstSlotRow);
            return 1;                                      // close the menu -> countdown starts in the fight
        }
        return 0;
    }
}

uint8_t __fastcall Hook_Confirm(uint8_t* menu, void* ctx, int tab, int row) {
    bool page = false;
    __try { page = PageConfirm(menu, tab, row); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (page) return 0;                                    // the menu stays open and redraws itself
    bool ours = false;
    __try { ours = g_ok && tab == 0 && OurTableActive() && RowId(tab, row) == ID_PUNISH_OPTIONS; }
    __except (EXCEPTION_EXECUTE_HANDLER) { ours = false; }
    if (ours) return RunPopup(menu, ctx, tab, row);
    bool hits = false;
    __try { hits = g_ok && tab == 0 && OurTableActive() && RowId(tab, row) == ID_HITS; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (hits) return 0;                                    // Cross does nothing here (Left/Right / L1/R1 change it)
    int32_t a1 = Act1();
    wall_reset::SnapshotRepeatSlots();                     // before a Record popup can mark a slot "Not Set"
    uint8_t r = g_origConfirm(menu, ctx, tab, row);
    if (Act1() != a1) punish_game::NoteUserAction1();       // you picked a new Action 1 from its list
    if (wall_reset::ConsumeCloseMenu()) r = 1;              // Repeat Action Keep/Cancel: straight back to the fight
    return r;
}

void RefreshPopupRow(int idx, const char* key) {
    char var[16]; snprintf(var, sizeof var, "$sub%d", idx + 1);
    Fn<SetLoc_t>(RVA_SET_LOC_VAR)(*reinterpret_cast<void**>(g_popupMenu + 0x20), var, key, 0, 0, 0x400);
}

void PopupLeftRight(uint32_t* repeat, int idx) {
    // Left/Right (bits 2/3) and L1/R1 (bits 8/9) both step the value, like the Repeat Action rows
    uint32_t lr = *repeat & 0xC;
    if (*repeat & 0x100) lr |= 0x4;
    if (*repeat & 0x200) lr |= 0x8;
    if (!lr) return;
    if (idx == 0) {
        int v = punish_game::CountdownSeconds() - 1;
        if (!Fn<Step_t>(RVA_STEP_VALUE)(&lr, &v, 3, 0, 0)) return;
        Se(SE_CURSOR); punish_game::SetCountdownSeconds(v + 1); RefreshPopupRow(0, kCountdownKey);
        return;
    }
    int s = idx - kFirstSlotRow;
    if (s < 0 || s >= kSlots || !punish_game::SlotRecorded(s)) return;
    int f = punish_game::SlotFrequency(s);
    if (!Fn<Step_t>(RVA_STEP_VALUE)(&lr, &f, punish_game::kMaxWeight + 1, 0, 0)) return;
    Se(SE_CURSOR);
    punish_game::SetSlotFrequency(s, f);
    RefreshPopupRow(idx, kSlotKey[s]);
}

int __fastcall Hook_UpDown(uint32_t* repeat, int* idx, int count, const uint8_t* enabled, uint32_t* pressed) {
    const bool page = g_page && g_pageMenu && reinterpret_cast<uint8_t*>(idx) == g_pageMenu + 0x4C;
    if (page && (g_ask || practice_binds::Capturing())) return 0;
    if (page) enabled = SelectableRows();
    int r = g_origUpDown(repeat, idx, count, enabled, pressed);
    if (page) return r;
    if (g_popupMenu && count == kPopupRows && idx && repeat) {
        __try { PopupLeftRight(repeat, *idx); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return r;
}

// Leaving the binds page through a box: the box made the sound already, the menu's own confirm / close sound stays quiet
constexpr uintptr_t RET_SE_CONFIRM = 0x53627D, RET_SE_CLOSE = 0x5363CF;
bool     g_quietLeave = false;
SePlay_t g_origSePlay = nullptr;
void __fastcall Hook_SePlay(void* mgr, uint32_t id) {
    if (g_quietLeave) {
        const uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base;
        if (ret == RET_SE_CONFIRM || ret == RET_SE_CLOSE) { g_quietLeave = false; return; }
    }
    g_origSePlay(mgr, id);
}

// ---- patching ----
void* AllocNear(size_t size) {
    SYSTEM_INFO si; GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity, base = t7plus::g_base & ~(gran - 1);
    for (uintptr_t d = gran * 16; d < 0x70000000; d += gran) {
        for (int sgn = -1; sgn <= 1; sgn += 2) {
            uintptr_t a = sgn < 0 ? base - d : base + 0x4000000 + d;   // exe image is ~62 MB
            if (void* p = VirtualAlloc(reinterpret_cast<void*>(a), size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) return p;
        }
    }
    return nullptr;
}

struct Lea { uintptr_t rva; uint8_t b0, b1, b2; uintptr_t expect; uintptr_t* newTarget; };

bool CheckLea(uintptr_t rva, const uint8_t* op3, uintptr_t expectRva) {
    uint8_t* p = Base() + rva;
    if (memcmp(p, op3, 3) != 0) return false;
    int32_t disp; memcpy(&disp, p + 3, 4);
    return reinterpret_cast<uintptr_t>(p + 7 + disp) == t7plus::g_base + expectRva;
}
bool PatchDisp(uintptr_t rva, const void* target) {
    uint8_t* p = Base() + rva;
    intptr_t d = reinterpret_cast<intptr_t>(target) - reinterpret_cast<intptr_t>(p + 7);
    if (d < INT32_MIN || d > INT32_MAX) return false;
    int32_t disp = static_cast<int32_t>(d);
    DWORD old; if (!VirtualProtect(p + 3, 4, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(p + 3, &disp, 4); VirtualProtect(p + 3, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 7);
    return true;
}

// The CPU's own logic switches on Action 2 (values 1..16, 0 = none). Punish (0x20) is unknown to it and lands in the
// default branch, which skips the normal Action 1 / Stand Up behaviour (dummy stayed on the ground after a knockdown).
// Its 7 readers are repointed at aiAction2, which mirrors Action 2 but says 0 while Punish is selected.
struct RipSite { uintptr_t rva; uint8_t dispOff, len; };
const RipSite kAiAction2Readers[] = {
    { 0x75BE8C, 2, 6 }, { 0x75BEC3, 2, 6 }, { 0x75BF24, 2, 6 }, { 0x75C0BB, 2, 6 }, { 0x75CBB3, 2, 6 },
    { 0x7569F0, 2, 7 }, { 0x75C114, 2, 7 },
};
uintptr_t RipTarget(const RipSite& s) {
    uint8_t* p = Base() + s.rva; int32_t d; memcpy(&d, p + s.dispOff, 4);
    return reinterpret_cast<uintptr_t>(p + s.len + d);
}
bool RepointRip(const RipSite& s, const void* target) {
    uint8_t* p = Base() + s.rva;
    intptr_t d = reinterpret_cast<intptr_t>(target) - reinterpret_cast<intptr_t>(p + s.len);
    if (d < INT32_MIN || d > INT32_MAX) return false;
    int32_t disp = static_cast<int32_t>(d);
    DWORD old; if (!VirtualProtect(p + s.dispOff, 4, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(p + s.dispOff, &disp, 4); VirtualProtect(p + s.dispOff, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, s.len);
    return true;
}
void SyncAiAction2() {
    if (!g_near) return;
    int32_t a = Action2();
    g_near->aiAction2 = a == 0x20 ? 0 : a;
}

bool Hook(uintptr_t rva, const void* expect, size_t n, LPVOID detour, LPVOID* orig, const char* name) {
    if (memcmp(Base() + rva, expect, n) != 0) { t7plus::Log("[PunishMenu] ABORT: %s bytes mismatch", name); return false; }
    if (MH_CreateHook(Base() + rva, detour, orig) != MH_OK) { t7plus::Log("[PunishMenu] hook %s failed", name); return false; }
    return true;
}

} // namespace

bool PunishSelected() { return g_ok && Action2() == kPunishValue; }

bool Initialize() {
    static const uint8_t L_R14[3] = { 0x4C, 0x8D, 0x35 }, L_R9[3] = { 0x4C, 0x8D, 0x0D }, L_R8[3] = { 0x4C, 0x8D, 0x05 },
                         L_RDX[3] = { 0x48, 0x8D, 0x15 }, L_RAX[3] = { 0x48, 0x8D, 0x05 };
    static const uint8_t kCount[8] = { 0xC7, 0x44, 0x24, 0x20, 0x11, 0x00, 0x00, 0x00 };
    const uintptr_t listEnd = RVA_ACTION2_LIST + kAction2Count * sizeof(Opt);
    bool sites = CheckLea(0x5380C6, L_R14, RVA_ACTION2_LIST) && CheckLea(0x5380CF, L_R9, listEnd)
              && CheckLea(0x53A132, L_R8, RVA_ACTION2_LIST) && CheckLea(0x53A13C, L_RDX, listEnd)
              && CheckLea(0x53A190, L_RAX, RVA_ACTION2_LIST) && CheckLea(0x536A42, L_RAX, RVA_DEFAULT_ROWS)
              && memcmp(Base() + 0x53811B, kCount, 8) == 0;
    for (const AltSet& a : kAltSets) sites = sites && CheckLea(a.lea, L_RAX, a.rows);
    if (!sites) { t7plus::Log("[PunishMenu] ABORT: menu code differs (different exe?)"); return false; }
    static const char punishKey[] = "prc_05";          // the game's own "Punish" text (lookup is by string)

    g_near = static_cast<NearBlock*>(AllocNear(sizeof(NearBlock)));
    if (!g_near) { t7plus::Log("[PunishMenu] ABORT: no memory near the exe"); return false; }

    // Action 2 list: the popup has exactly 17 row clips (it breaks with 18 entries), so Punish takes Jump's
    // place: 15 game actions, Punish, Not Set (keeps its "last" flag).
    const Opt* src = reinterpret_cast<const Opt*>(Base() + RVA_ACTION2_LIST);
    int n = 0;
    for (int i = 0; i < kAction2Count - 1; ++i) if (src[i].value != kJumpValue) g_near->opts[n++] = src[i];
    if (n != kAction2Count - 2) { t7plus::Log("[PunishMenu] ABORT: Jump not in the Action 2 list"); return false; }
    g_near->opts[n++] = { kPunishValue, 0, punishKey, "t7p_punish_desc", 0 };
    g_near->opts[n] = src[kAction2Count - 1];
    g_near->slots[0] = { 0, 0, kCountdownKey, "t7p_cd_desc", 0 };
    for (int s = 0; s < kSlots; ++s)
        g_near->slots[s + kFirstSlotRow] = { s + kFirstSlotRow, 0, kSlotKey[s], s < 5 ? "t7p_sn_desc" : "t7p_sw_desc", s == kSlots - 1 ? 1ull : 0ull };
    g_hudRows[0] = { "t7p_hud_head", "t7p_blank", ID_HUD_HEADING };
    for (int i = 0; i < t7plus::kPracticeHudCount; ++i)
        g_hudRows[kFirstHudRow + i] = { kHudKey[t7plus::kPracticeHudOrder[i]], "t7p_hv_desc", ID_HUD_FIRST + i };   // the entry after the last stays 0 = end
    g_setRows[SET_ROW_HUD]         = { "t7p_hud", "t7p_hud_desc", ID_HUD_SETTINGS };
    g_setRows[SET_ROW_BINDS]       = { "t7p_binds", "t7p_binds_desc", ID_BINDS };
    for (int row = 0; row < BIND_ROW_COUNT; ++row) {
        const int b = BindOfRow(row);
        g_bindRows[row] = { b >= 0 ? kBindKey[b] : row == BIND_HEAD ? "t7p_bhead" : row == BIND_INFO_FIXED ? "t7p_bi0" : row == BIND_REVERT ? "t7p_brev" : "t7p_blank",
                            b < 0 ? (row == BIND_REVERT ? "t7p_brev_desc" : "t7p_blank") : b < practice_binds::SAVE ? "t7p_bs_desc" : "t7p_bl_desc", ID_BIND_FIRST + row };
    }
    g_setRows[SET_ROW_SAVE_PROMPT] = { "t7p_sp", "t7p_sp_desc", ID_SAVE_PROMPT };
    BuildAltRows();
    BuildRows();

    static const uint8_t pBuilder[8] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C };
    static const uint8_t pConfirm[8] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74 };
    static const uint8_t pRefresh[8] = { 0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57 };
    static const uint8_t pLR[8]      = { 0x89, 0x54, 0x24, 0x10, 0x55, 0x56, 0x57, 0x48 };
    static const uint8_t pUD[8]      = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83 };
    static const uint8_t pPopup[8]   = { 0x40, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55 };
    if (memcmp(Base() + RVA_POPUP, pPopup, 8) != 0) { t7plus::Log("[PunishMenu] ABORT: popup bytes mismatch"); return false; }
    static const uint8_t pTab[8]     = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83 };
    bool ok = Hook(RVA_ROW_BUILDER, pBuilder, 8, reinterpret_cast<LPVOID>(&Hook_Builder), reinterpret_cast<LPVOID*>(&g_origBuilder), "RowBuilder")
           && Hook(RVA_ROW_CONFIRM, pConfirm, 8, reinterpret_cast<LPVOID>(&Hook_Confirm), reinterpret_cast<LPVOID*>(&g_origConfirm), "RowConfirm")
           && Hook(RVA_ROW_REFRESH, pRefresh, 8, reinterpret_cast<LPVOID>(&Hook_Refresh), reinterpret_cast<LPVOID*>(&g_origRefresh), "RowRefresh")
           && Hook(RVA_ROW_LEFTRIGHT, pLR, 8, reinterpret_cast<LPVOID>(&Hook_LeftRight), reinterpret_cast<LPVOID*>(&g_origLR), "RowLeftRight")
           && Hook(RVA_CURSOR_UPDOWN, pUD, 8, reinterpret_cast<LPVOID>(&Hook_UpDown), reinterpret_cast<LPVOID*>(&g_origUpDown), "CursorUpDown")
           && Hook(RVA_TAB_STEP, pTab, 8, reinterpret_cast<LPVOID>(&Hook_TabStep), reinterpret_cast<LPVOID*>(&g_origTabStep), "TabStep");
    if (!ok) return false;
    static const uint8_t pSe[8] = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83 };
    Hook(RVA_SE_PLAY, pSe, 8, reinterpret_cast<LPVOID>(&Hook_SePlay), reinterpret_cast<LPVOID*>(&g_origSePlay), "SePlay");   // without it: just one sound too many
    t7plus::RegisterLocProvider(&OurText);

    // repoint the Action 2 list users + the default Action Settings row set at our copies
    const Opt* myEnd = g_near->opts + kAction2Count;
    bool p = PatchDisp(0x5380C6, g_near->opts) && PatchDisp(0x5380CF, myEnd) && PatchDisp(0x53A132, g_near->opts)
          && PatchDisp(0x53A13C, myEnd) && PatchDisp(0x53A190, g_near->opts) && PatchDisp(0x536A42, g_near->rows);
    for (int t = 0; t < 3; ++t) p = p && PatchDisp(kAltSets[t].lea, g_near->altRows[t]);
    if (!p) { t7plus::Log("[PunishMenu] ABORT: patching failed"); return false; }
    bool aiOk = true;
    for (const RipSite& s : kAiAction2Readers) aiOk = aiOk && RipTarget(s) == t7plus::g_base + RVA_SETTINGS + 8;
    if (aiOk) {
        SyncAiAction2();
        for (const RipSite& s : kAiAction2Readers) aiOk = RepointRip(s, &g_near->aiAction2) && aiOk;
    }
    t7plus::Log("[PunishMenu] CPU Action 2 readers %s", aiOk ? "repointed (Punish = none for the CPU: normal get-up)" : "NOT patched (bytes differ)");
    g_ok = true;
    t7plus::Log("[PunishMenu] on: Action 2 'Punish' + Punish Options popup (near block %p)", g_near);
    return true;
}

// Circle on the T7+ page goes back to the menu list instead of closing the menu: it is handed to the menu loop as a confirm,
// because the loop only redraws rows and panel after one. (Not filtered with FastBootSkip=0: Circle then just closes.)
void FilterUiInput(uint32_t* mask, uint32_t* res, uintptr_t retRva) {
    if (!g_page || !mask || (retRva != RET_MENU_POLL_A && retRva != RET_MENU_POLL_B)) return;
    __try {
        using Test_t = uint8_t(__fastcall*)(uint32_t*);
        g_pageBack = false; g_quietLeave = false;
        practice_binds::NotePad();
        const auto give = [&](uint32_t buttons) { *mask = buttons; if (res) *res = buttons; };
        uint32_t confirm = 0x1000;
        if (!Fn<Test_t>(RVA_IS_CONFIRM)(&confirm)) confirm = 0x2000;
        if (g_ask) {
            const bool leave = AskStep();
            g_pageBack = leave && !g_leaveMenu;
            g_quietLeave = leave;
            give(!leave ? 0u : g_leaveMenu ? 0x10u : confirm);
            return;
        }
        if (practice_binds::Capturing() || practice_binds::Waiting() >= 0) {                       // everything goes to the bind, Options too
            uint32_t pressed = *mask;
            BindStep(Fn<Test_t>(RVA_IS_CANCEL)(&pressed) != 0);
            *mask = 0;
            if (res && res != mask) *res = 0;
            return;
        }
        const bool options = (*mask & 0x10) != 0;
        if (!options && !Fn<Test_t>(RVA_IS_CANCEL)(mask)) return;
        if (g_page == PAGE_BINDS && (practice_binds::NewConflicts() || practice_binds::AnyUnbound())) {
            g_leaveMenu = options;
            punish_game::CloseMessage();
            AskNext(practice_binds::NewConflicts() ? ASK_CONFLICTS : ASK_UNBOUND);
            give(0);
            return;
        }
        if (options) return;                                    // Options still leaves the whole menu
        g_pageBack = true;
        *mask = (*mask & ~0x3000u) | confirm;
        if (res && res != mask) *res = (*res & ~0x3000u) | confirm;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void SyncCpuAction2() { SyncAiAction2(); }

} // namespace punish_menu
