// Controller Setup in an online lobby: with Start / Options, or from the lobby's settings list.
#include "lobby_controls.h"
#include "savestate.h"
#include "t7plus_common.h"

#include <windows.h>
#include <MinHook.h>
#include <intrin.h>
#include <cstdio>
#include <cstring>

// How it fits together (exe 0x63EB1C19):
//  * 0x50FDE0 SwfPlayerMatchSessionRoom::exec(self, ctx) = the room screen, a coroutine that loops once per frame and
//    waits at 0x51098B (return address 0x510990). We open and tidy up the panel there, on the game's own coroutine.
//  * 0x512270 = the room's button handling (list, back, room settings). Skipped while the panel is open. The
//    confirm / skip buttons and the other lobby pollers go through PollUiInput, which reads as "nothing pressed".
//    The panel reads the pads another way, so it still works.
//  * Panel: same calls as the pause menu (0x535EE9): create 0x30B560(owner), +0x28 = 0, +0x2C = 0, +0xD3A = 1 (dark
//    background). It runs by itself, +0xCE8 = 1 when finished (after saving), then 0x556440(owner, panel) deletes it.
//    We don't wait for it like the pause menu does: the room has to keep running so the lobby stays in step.
//  * 0x38EB70(msg, kind) = "This is the next match's opponent..." / waiting message. The room calls it every frame, and it
//    is drawn over the panel, so it is taken away while the panel is open. The room brings it back by itself after.
//  * Row in the lobby settings list (Triangle), second from the top. The list's movie has 9 rows ("Panel0..8"), the game uses
//    up to 6 (host: invite, kick, disband, profile, auto-skip, password; guest: leave, profile, auto-skip). The game reaches
//    a row only through its path tables (+0xB8 row, +0x100 value), indexed by its own item number. So the game keeps its
//    numbers, our item gets the next free one, and the tables are reordered to put it on the second line. Left to us: the texts
//    ("$PanelName<line>"), moving the cursor in screen order, and the pick. The tables go back when the list shows room info.
//  * When the room loop ends (match starts, room closed, error) it calls 0x38CFD0 with return address 0x5109BB:
//    the panel is closed there, so it can never be left on screen over a match or an error message.
namespace lobby_controls {
namespace {

constexpr uintptr_t RVA_ROOM_EXEC      = 0x0050FDE0;
constexpr uintptr_t RVA_ROOM_INPUT     = 0x00512270;
constexpr uintptr_t RVA_MSG_SHOW       = 0x0038EB70;
constexpr uintptr_t RVA_MSG_CLOSE      = 0x0038CFD0;
constexpr uintptr_t RET_ROOM_LOOP_WAIT = 0x00510990;
constexpr uintptr_t RET_ROOM_LOOP_END  = 0x005109BB;
constexpr uintptr_t RET_GUIDE_ROOM_A   = 0x0045CDAB;   // button bar preset 0x0F (guest)
constexpr uintptr_t RET_GUIDE_ROOM_B   = 0x0045CE4C;   // button bar preset 0x10 (host)
constexpr uintptr_t RVA_PANEL_CREATE   = 0x0030B560;
constexpr uintptr_t RVA_CHILD_DELETE   = 0x00556440;
constexpr uintptr_t RVA_WAIT_FRAMES    = 0x005463D0;
constexpr uintptr_t RVA_POLL_UI_INPUT  = 0x003ED5F0;
constexpr uintptr_t RVA_UI_INPUT_PTR   = 0x034D5B78;
constexpr uintptr_t RVA_GUIDE_SET      = 0x0045C470;
constexpr uintptr_t RVA_GUIDE_SHOW     = 0x0045C310;
constexpr uintptr_t RVA_GUIDE_PTR      = 0x034D5D38;
constexpr uintptr_t RVA_NET_MANAGER    = 0x034D0B80;
constexpr uintptr_t RVA_CHAT_PTR       = 0x034D65C8;

constexpr uintptr_t RVA_LIST_REFRESH   = 0x0050E660;   // (room) fills the list: room info or settings (+0x44C)
constexpr uintptr_t RVA_LIST_MOVED     = 0x00513260;   // (room, dir) after the cursor moved: +0x3F0 -> +0x3F8, row highlight
constexpr uintptr_t RVA_LIST_HIGHLIGHT = 0x0050F030;   // (room, item) highlights one of items 0..5
constexpr uintptr_t RVA_LIST_PICK      = 0x0050ED00;   // (room) -> bool: Cross on a settings row
constexpr uintptr_t RVA_MOVIE_TEXTID   = 0x004570E0;   // (movie, "$Var", textId, 0, 0, 0x400)
constexpr uintptr_t RVA_CLIP_PLAY      = 0x00453950;   // (movie, clipPath, label)
constexpr uintptr_t RVA_CLIP_SET       = 0x00453E70;   // (movie, clipPath, label), used by the refresh
constexpr uintptr_t RVA_MOVIE_INVOKE   = 0x00450EB0;   // (movie, "_root.Func", value*, count)
constexpr uintptr_t RVA_NET_MATCH_NEAR = 0x0037D820;   // (net, 1) -> bool: kick / disband greyed out
constexpr uintptr_t RVA_NET_IS_GUEST   = 0x0037CC20;   // (net) -> bool: picks button bar 0x0F over 0x10
constexpr uintptr_t RVA_AUTOSKIP       = 0x034D68A8;   // int: auto-skip option
constexpr uintptr_t RVA_AUTOSKIP_ORDER = 0x0343DE48;
constexpr uintptr_t RVA_AUTOSKIP_TEXTS = 0x0343DE38;

constexpr uint32_t  UI_BTN_OPEN        = 0x0010;       // Start / Options (same layout as XInput). Nothing else in the lobby reads it.
constexpr int       SAVE_WAIT_FRAMES   = 600;
constexpr uint64_t  ROOM_ALIVE_MS      = 1000;

using RoomExec_t    = void(__fastcall*)(uint8_t* self, void* ctx);
using RoomInput_t   = void(__fastcall*)(uint8_t* self);
using MsgShow_t     = void(__fastcall*)(void* msg, int kind);
using MsgClose_t    = void(__fastcall*)(void* msg);
using PanelCreate_t = uint8_t*(__fastcall*)(void* owner);
using ChildDelete_t = void(__fastcall*)(void* owner, void* child);
using WaitFrames_t  = void(__fastcall*)(void* ctx, int frames);
using PollUi_t      = uint32_t*(__fastcall*)(void* mgr, uint32_t* out, int mode);
using GuideSet_t    = void(__fastcall*)(void* guide, int preset, int a3, int a4, int a5);
using ListFn_t      = void(__fastcall*)(uint8_t* room);
using ListMoved_t   = void(__fastcall*)(uint8_t* room, int dir);
using ListPick_t    = uint8_t(__fastcall*)(uint8_t* room);
using TextId_t      = uint8_t(__fastcall*)(void* movie, const char* var, const char* id, uint8_t a4, uint8_t a5, int a6);
using Clip_t        = void(__fastcall*)(void* movie, const char* clip, const char* label);
using Invoke_t      = uint8_t(__fastcall*)(void* movie, const char* func, void* value, int count);
using NetFlag_t     = uint8_t(__fastcall*)(void* net, uint8_t a2);
using GuideShow_t   = void(__fastcall*)(void* guide, uint8_t on);

RoomExec_t  g_origExec  = nullptr;
RoomInput_t g_origInput = nullptr;
ListFn_t    g_origRefresh  = nullptr;
ListMoved_t g_origMoved    = nullptr;
ListPick_t  g_origPick     = nullptr;
MsgShow_t   g_origMsgShow  = nullptr;
MsgClose_t  g_origMsgClose = nullptr;

// all of this is only touched on the game thread (the room's coroutine and the UI code it runs with)
bool     g_ready = false;
uint8_t* g_room  = nullptr;    // the room screen while it is running
void*    g_ctx   = nullptr;
uint8_t* g_panel = nullptr;    // our panel while it is open
int      g_guidePreset = -1;
bool     g_ownPoll = false;
bool     g_prevOpen = false;
uint8_t  g_chatAllowed = 0;
bool     g_fromList = false;   // panel asked for / opened from the settings list
bool     g_wantOpen = false;
int      g_listItems = 0;      // the game's own settings items while our row is in the list (= our item number), else 0
int      g_lastItems = 0;
int      g_autoSkipShown = -1;
bool     g_havePaths = false;
const char* g_rowPath[9];      // the tables as the game made them
const char* g_valuePath[9];
bool     g_item6Lit = false;   // the game only keeps highlight flags for items 0..5
uint64_t g_lastBeat = 0;       // last frame of the room loop. If the game drops the room without ending it, input comes back.

template <class T> T Fn(uintptr_t rva) { return reinterpret_cast<T>(t7plus::g_base + rva); }
template <class T = uint8_t*> T Ptr(uintptr_t rva) { return *reinterpret_cast<T*>(t7plus::g_base + rva); }

bool PlayerListOpen() {
    uint8_t* net  = Ptr(RVA_NET_MANAGER);
    uint8_t* list = net ? *reinterpret_cast<uint8_t**>(net + 0x840) : nullptr;
    return list && list[0x24];
}

// Text chat box: always on screen in a lobby (+0x2BF = shown, NOT "in use"). +0x2BD = typing allowed (Enter / Square).
// The room turns it off for its own settings page; we do the same while the panel is open, Enter isn't a pad button.
void AllowChatTyping(bool on) {
    uint8_t* chat = Ptr(RVA_CHAT_PTR);
    if (!chat) return;
    if (!on) { g_chatAllowed = chat[0x2BD]; chat[0x2BD] = 0; }
    else if (g_chatAllowed) chat[0x2BD] = g_chatAllowed;
}

// ---- row in the settings list ----
const char** RowPaths(uint8_t* r)   { return reinterpret_cast<const char**>(r + 0xB8); }
const char** ValuePaths(uint8_t* r) { return reinterpret_cast<const char**>(r + 0x100); }
int&  Int(uint8_t* r, size_t off)   { return *reinterpret_cast<int*>(r + off); }
void* Movie(uint8_t* r)             { return *reinterpret_cast<void**>(r + 0x20); }

int LineOfItem(int item) { return item == 0 ? 0 : item == g_listItems ? 1 : item + 1; }
int ItemOfLine(int line) { return line == 0 ? 0 : line == 1 ? g_listItems : line - 1; }

void SetRowText(uint8_t* r, const char* var, int line, const char* textId) {
    char name[32];
    std::snprintf(name, sizeof name, "%s%d", var, line);
    Fn<TextId_t>(RVA_MOVIE_TEXTID)(Movie(r), name, textId, 0, 0, 0x400);
}

void ShowAutoSkip(uint8_t* r) {
    const int v = *Fn<int*>(RVA_AUTOSKIP);
    if (v < 0 || v > 1) return;
    g_autoSkipShown = v;
    const int t = Fn<int*>(RVA_AUTOSKIP_ORDER)[v];
    SetRowText(r, "$PanelValue", LineOfItem(r[0x3BB] ? 4 : 2), Fn<const char**>(RVA_AUTOSKIP_TEXTS)[t]);
}

void __fastcall Hook_ListRefresh(uint8_t* r) {
    if (r != g_room) { g_origRefresh(r); return; }
    if (!g_havePaths) {
        std::memcpy(g_rowPath, RowPaths(r), sizeof g_rowPath);
        std::memcpy(g_valuePath, ValuePaths(r), sizeof g_valuePath);
        g_havePaths = true;
    }
    const bool host = r[0x3BB] != 0;
    g_listItems = !r[0x44C] ? 0 : !host ? 3 : Int(r, 0x518) ? 6 : 5;
    for (int i = 0; i < 9; ++i) {
        const int line = (g_listItems && i <= g_listItems) ? LineOfItem(i) : i;
        RowPaths(r)[i] = g_rowPath[line];
        ValuePaths(r)[i] = g_valuePath[line];
    }
    if (g_listItems && g_listItems != g_lastItems) {        // host changed or password added / removed: cursor back to the top
        g_lastItems = g_listItems;
        Int(r, 0x3F0) = Int(r, 0x3F4) = Int(r, 0x3F8) = Int(r, 0x3FC) = 0;
        std::memset(r + 0x4B0, 0, 6);
        r[0x4B0] = 1;
        g_item6Lit = false;
    }
    g_origRefresh(r);
    if (!g_listItems) return;

    static const char* const kHost[]  = { "session_msg_150", "session_msg_152", "session_msg_153", "session_msg_155", "session_msg_156", "session_msg_159" };
    static const char* const kGuest[] = { "session_msg_160", "session_msg_155", "session_msg_156" };
    const int ours = g_listItems;
    void* m = Movie(r);
    for (int i = 0; i < ours; ++i) SetRowText(r, "$PanelName", LineOfItem(i), host ? kHost[i] : kGuest[i]);
    SetRowText(r, "$PanelName", 1, "opt_menu_26");           // "Controller Setup" in the player's language
    ShowAutoSkip(r);
    Fn<Clip_t>(RVA_CLIP_SET)(m, ValuePaths(r)[ours], "Off");
    if (Int(r, 0x3F8) != ours) Fn<Clip_t>(RVA_CLIP_SET)(m, RowPaths(r)[ours], "Normal");

    Int(r, 0x3EC) = ours + 1;
    alignas(16) uint8_t value[0x30] = {};                    // a plain number, built like 0x50E843 does
    std::memcpy(value, Fn<const void*>(0x0277A000), 16);
    *reinterpret_cast<int*>(value + 0x18) = 3;
    *reinterpret_cast<int*>(value + 0x20) = ours + 1;
    Fn<Invoke_t>(RVA_MOVIE_INVOKE)(m, "_root.SetWindowHeight", value, 1);
}

// The game has just moved the cursor one step in ITS item order (+0x3F0; +0x3F8 is still the old item): redo the step in
// screen order. (Not done in the shared cursor function 0x2C42D0: punish_menu already hooks that one, and a
// function can only be hooked once.)
void __fastcall Hook_ListMoved(uint8_t* r, int dir) {
    if (r != g_room || !g_listItems) { g_origMoved(r, dir); return; }
    const int count = g_listItems + 1, old = Int(r, 0x3F8), now = Int(r, 0x3F0);
    int item = now;
    if (old >= 0 && old < count && now != old) {
        const bool down = now == (old + 1) % count;
        int line = (LineOfItem(old) + (down ? 1 : count - 1)) % count;
        void* net = Ptr<void*>(RVA_NET_MANAGER);
        if (r[0x3BB] && (line == 2 || line == 3) && net && Fn<NetFlag_t>(RVA_NET_MATCH_NEAR)(net, 1))
            line = down ? 4 : 1;                             // step over Kick and Disband while they are greyed out
        item = ItemOfLine(line);
    }
    Int(r, 0x3F0) = Int(r, 0x3F8) = item;
    Int(r, 0x3FC) = 0;                                       // all rows fit on screen: no scrolling (the game would from item 6)
    // left / right and the button bar belong to the auto-skip row (0x512306 did this for the game's own step)
    const bool autoSkip = item == (r[0x3BB] ? 4 : 2);
    Int(r, 0x3E0) = autoSkip ? 2 : 0;
    Int(r, 0x3E4) = Int(r, 0x3E8) = autoSkip ? *Fn<int*>(RVA_AUTOSKIP) : 0;
    if (uint8_t* guide = Ptr(RVA_GUIDE_PTR)) Fn<GuideSet_t>(RVA_GUIDE_SET)(guide, autoSkip ? 0x12 : 0x11, 0, 0, 0);
    Fn<ListMoved_t>(RVA_LIST_HIGHLIGHT)(r, item);
    if ((item == 6) != g_item6Lit) {
        g_item6Lit = item == 6;
        Fn<Clip_t>(RVA_CLIP_PLAY)(Movie(r), RowPaths(r)[6], g_item6Lit ? "Select" : "Normal");
    }
}

uint8_t __fastcall Hook_ListPick(uint8_t* r) {
    if (r != g_room || !g_listItems || Int(r, 0x3F8) != g_listItems) return g_origPick(r);
    Fn<Clip_t>(RVA_CLIP_PLAY)(Movie(r), RowPaths(r)[g_listItems], "Decide");
    Fn<Clip_t>(RVA_CLIP_PLAY)(Movie(r), *reinterpret_cast<const char**>(r + 0x38), "Decide");
    g_wantOpen = true;                                       // opened from the room loop, same place as the Start button
    return 1;
}

// Only while nothing else is going on in the room: not confirmed, not in the room settings, not leaving.
const char* WhyNotNow(bool fromList) {
    const uint8_t* r = g_room;
    if (r[0x498]) return "already confirmed";
    if ((r[0x44C] != 0) != fromList) return fromList ? "room settings closed" : "room settings open";
    for (size_t off : { 0x3BC, 0x3BD, 0x3BE, 0x3BF, 0x3C0, 0x46C, 0x46D, 0x46E, 0x46F, 0x484, 0x49A })
        if (r[off]) return "room is closing or showing a message";
    if (r[0x4A0]) return "typing in the chat";
    if (PlayerListOpen()) return "player list open";
    return nullptr;
}

bool OpenPressed() {
    void* mgr = Ptr(RVA_UI_INPUT_PTR);
    if (!mgr) return false;
    uint32_t pressed = 0;
    g_ownPoll = true;
    Fn<PollUi_t>(RVA_POLL_UI_INPUT)(mgr, &pressed, 2);
    g_ownPoll = false;
    // also the way the practice save state reads the pad (same bits, held state), in case a pad only shows up there
    const bool held = (savestate::QueryPadButtons() & UI_BTN_OPEN) != 0;
    const bool edge = held && !g_prevOpen;
    g_prevOpen = held;
    return edge || (pressed & UI_BTN_OPEN) != 0;
}

void OpenPanel(bool fromList) {
    uint8_t* guide = Ptr(RVA_GUIDE_PTR);
    g_guidePreset = guide ? *reinterpret_cast<int*>(guide + 0x48) : -1;
    uint8_t* p = Fn<PanelCreate_t>(RVA_PANEL_CREATE)(g_room);
    if (!p) { t7plus::Log("[LobbyControls] the game could not create the panel."); return; }
    *reinterpret_cast<int*>(p + 0x28) = 0;
    p[0x2C]  = 0;
    p[0xD3A] = 1;
    g_panel = p;
    g_fromList = fromList;
    AllowChatTyping(false);
    t7plus::Log("[LobbyControls] Controller Setup opened from %s (bar preset 0x%X).", fromList ? "the settings list" : "Start", g_guidePreset);
}

void ClosePanel(const char* why, bool restoreBar) {
    uint8_t* p = g_panel;
    if (!p) return;
    // Player finished editing and the game is saving: let that end first.
    int waited = 0;
    while (!p[0xCE8] && p[0xD68 + 0x185] && waited < SAVE_WAIT_FRAMES) { Fn<WaitFrames_t>(RVA_WAIT_FRAMES)(g_ctx, 1); ++waited; }
    const bool finished = p[0xCE8] != 0;
    Fn<ChildDelete_t>(RVA_CHILD_DELETE)(g_room, p);
    g_panel = nullptr;
    AllowChatTyping(true);
    if (g_fromList && restoreBar) {
        if (g_room[0x44C] && g_listItems) {                  // still in the list: light our row again
            Fn<Clip_t>(RVA_CLIP_PLAY)(Movie(g_room), RowPaths(g_room)[Int(g_room, 0x3F8)], "Select");
            Fn<Clip_t>(RVA_CLIP_PLAY)(Movie(g_room), *reinterpret_cast<const char**>(g_room + 0x38), "Select");
        } else if (void* net = Ptr<void*>(RVA_NET_MANAGER)) { // the game closed the list meanwhile: room info buttons
            g_guidePreset = Fn<NetFlag_t>(RVA_NET_IS_GUEST)(net, 0) ? 0x0F : 0x10;
        }
    }
    g_fromList = false;
    if (uint8_t* guide = Ptr(RVA_GUIDE_PTR); guide && restoreBar && g_guidePreset >= 0) {
        Fn<GuideSet_t>(RVA_GUIDE_SET)(guide, g_guidePreset, 0, 0, 0);
        Fn<GuideShow_t>(RVA_GUIDE_SHOW)(guide, 1);
    }
    t7plus::Log("[LobbyControls] closed: %s (%s, waited %d).", why, finished ? "finished, saved by the game" : "changes dropped", waited);
}

void __fastcall Hook_RoomExec(uint8_t* self, void* ctx) {
    g_room = self; g_ctx = ctx; g_panel = nullptr; g_prevOpen = true;
    g_fromList = g_wantOpen = g_havePaths = g_item6Lit = false; g_listItems = g_lastItems = 0;
    t7plus::Log("[LobbyControls] lobby screen started.");
    g_origExec(self, ctx);
    g_room = nullptr; g_ctx = nullptr; g_panel = nullptr; g_listItems = 0;
}

void __fastcall Hook_RoomInput(uint8_t* self) {
    if (g_panel && self == g_room) return;
    g_origInput(self);
    if (self == g_room && g_listItems && self[0x44C] && g_autoSkipShown != *Fn<int*>(RVA_AUTOSKIP)) ShowAutoSkip(self);
}

void __fastcall Hook_MsgShow(void* msg, int kind) {
    if (g_panel) { g_origMsgClose(msg); return; }           // does nothing when there is no message
    g_origMsgShow(msg, kind);
}

void __fastcall Hook_MsgClose(void* msg) {
    const uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress()) - t7plus::g_base;
    if (g_panel && ret == RET_ROOM_LOOP_END) ClosePanel("the lobby screen moved on", false);
    g_origMsgClose(msg);
}

} // namespace

void OnWaitFrames(uintptr_t retRva, void* ctx) {
    if (retRva != RET_ROOM_LOOP_WAIT || !g_room || ctx != g_ctx) return;
    g_lastBeat = GetTickCount64();
    if (g_panel) {
        g_prevOpen = true;                                   // Start has to be let go before it opens again
        if (g_panel[0xCE8]) ClosePanel("done", true);
        return;
    }
    const bool start = OpenPressed(), fromList = g_wantOpen;
    g_wantOpen = false;
    if (!start && !fromList) return;
    if (const char* why = WhyNotNow(fromList)) {
        t7plus::Log("[LobbyControls] %s ignored: %s.", fromList ? "List row" : "Start", why);
        if (fromList && g_room[0x44C] && g_listItems) Fn<Clip_t>(RVA_CLIP_PLAY)(Movie(g_room), RowPaths(g_room)[Int(g_room, 0x3F8)], "Select");
        return;
    }
    OpenPanel(fromList);
}

void FilterUiInput(uint32_t* mask, uint32_t* res) {
    if (!g_panel || g_ownPoll || GetTickCount64() - g_lastBeat > ROOM_ALIVE_MS) return;
    if (mask) *mask = 0;
    if (res)  *res  = 0;
}

void AppendGuide(char* buf, uint32_t size, uintptr_t retRva) {
    if (!g_ready || !g_room || (retRva != RET_GUIDE_ROOM_A && retRva != RET_GUIDE_ROOM_B)) return;
    const size_t n = std::strlen(buf);
    if (n < size) std::snprintf(buf + n, size - n, "   <#menu> Controller Setup");
}

void Initialize() {
    if (!t7plus::g_cfg.lobbyControllerSetup) { t7plus::Log("[LobbyControls] off in t7plus.ini."); return; }
    struct H { uintptr_t rva; uint8_t want[12]; void* detour; void** orig; };
    const H hooks[] = {
        { RVA_ROOM_EXEC,  { 0x48,0x89,0x5C,0x24,0x18,0x55,0x56,0x57,0x41,0x54,0x41,0x55 }, reinterpret_cast<void*>(&Hook_RoomExec),  reinterpret_cast<void**>(&g_origExec) },
        { RVA_ROOM_INPUT, { 0x40,0x53,0x48,0x83,0xEC,0x40,0x48,0x8B,0xD9,0x48,0x8D,0x54 }, reinterpret_cast<void*>(&Hook_RoomInput), reinterpret_cast<void**>(&g_origInput) },
        { RVA_LIST_REFRESH, { 0x4C,0x8B,0xDC,0x55,0x53,0x49,0x8D,0x6B,0xB8,0x48,0x81,0xEC }, reinterpret_cast<void*>(&Hook_ListRefresh), reinterpret_cast<void**>(&g_origRefresh) },
        { RVA_LIST_MOVED, { 0x40,0x53,0x48,0x83,0xEC,0x20,0x48,0x8B,0xD9,0x8B,0x89,0xF0 }, reinterpret_cast<void*>(&Hook_ListMoved), reinterpret_cast<void**>(&g_origMoved) },
        { RVA_LIST_PICK, { 0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20,0x80,0xB9 }, reinterpret_cast<void*>(&Hook_ListPick), reinterpret_cast<void**>(&g_origPick) },
        { RVA_MSG_SHOW,   { 0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20,0x8B,0xFA }, reinterpret_cast<void*>(&Hook_MsgShow),   reinterpret_cast<void**>(&g_origMsgShow) },
        { RVA_MSG_CLOSE,  { 0x40,0x53,0x48,0x83,0xEC,0x20,0x48,0x8B,0x51,0x48,0x48,0x8B }, reinterpret_cast<void*>(&Hook_MsgClose),  reinterpret_cast<void**>(&g_origMsgClose) },
    };
    for (const H& h : hooks)
        if (std::memcmp(Fn<const void*>(h.rva), h.want, sizeof h.want) != 0) {
            t7plus::Log("[LobbyControls] game code at 0x%llX is different: feature off.", static_cast<unsigned long long>(h.rva));
            return;
        }
    // The room hook goes last: without it the others do nothing, so a failure leaves the lobby as it was.
    for (int i = static_cast<int>(sizeof hooks / sizeof hooks[0]) - 1; i >= 0; --i)
        if (MH_CreateHook(Fn<void*>(hooks[i].rva), hooks[i].detour, hooks[i].orig) != MH_OK) {
            t7plus::Log("[LobbyControls] hook 0x%llX failed: feature off.", static_cast<unsigned long long>(hooks[i].rva));
            return;
        }
    g_ready = true;
    t7plus::Log("[LobbyControls] on: Start / Options or the lobby settings list opens Controller Setup.");
}

} // namespace lobby_controls
