// On-screen text in its own window. See punish_overlay.h.
#include "punish_overlay.h"
#include "t7plus_common.h"
#include <windows.h>
#include <string>
#include <mutex>
#include <atomic>
#include <vector>
#include <objbase.h>
#include <shobjidl.h>
#include <gdiplus.h>

namespace punish_overlay {
std::atomic<unsigned long long> g_heartbeat{0};
namespace {

constexpr COLORREF kKey = RGB(1, 1, 1);          // transparent colour; anti-aliased edges fade to near-black = outline
std::mutex       g_mx;
std::wstring     g_big, g_small;
ULONGLONG        g_until = 0;                     // 0 = stays until changed
std::atomic<bool> g_dirty{ false }, g_quit{ false }, g_pinned{ false };   // pinned: shown even without fight frames
HANDLE           g_thread = nullptr;
HWND             g_wnd = nullptr, g_game = nullptr;

BOOL CALLBACK FindGame(HWND w, LPARAM) {
    DWORD pid = 0; GetWindowThreadProcessId(w, &pid);
    if (pid != GetCurrentProcessId() || w == g_wnd || !IsWindowVisible(w) || GetWindow(w, GW_OWNER)) return TRUE;
    RECT r; GetClientRect(w, &r);
    if (r.right - r.left >= 640) { g_game = w; return FALSE; }
    return TRUE;
}

// Text with a thin dark outline, drawn as a GDI+ path (smooth, like the stopwatch number). The size, weight and
// face come from the HFONT selected in dc.
void DrawOutlined(HDC dc, const std::wstring& s, RECT r, UINT fmt, COLORREF col) {
    TEXTMETRICW tm; GetTextMetricsW(dc, &tm);
    wchar_t face[LF_FACESIZE] = L"Segoe UI"; GetTextFaceW(dc, LF_FACESIZE, face);
    Gdiplus::Graphics g(dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    Gdiplus::FontFamily ff(face);
    const Gdiplus::FontFamily* fam = ff.IsAvailable() ? &ff : Gdiplus::FontFamily::GenericSansSerif();
    float em = static_cast<float>(tm.tmHeight - tm.tmInternalLeading);
    Gdiplus::StringFormat sf;
    sf.SetAlignment(fmt & DT_CENTER ? Gdiplus::StringAlignmentCenter : Gdiplus::StringAlignmentNear);
    sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    sf.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap | Gdiplus::StringFormatFlagsNoClip);
    sf.SetTrimming(Gdiplus::StringTrimmingNone);   // the default trimming cuts off the last letters
    Gdiplus::GraphicsPath path;
    path.AddString(s.c_str(), -1, fam, tm.tmWeight >= FW_SEMIBOLD ? Gdiplus::FontStyleBold : Gdiplus::FontStyleRegular, em,
                   Gdiplus::RectF(static_cast<float>(r.left), static_cast<float>(r.top),
                                  static_cast<float>(r.right - r.left), static_cast<float>(r.bottom - r.top)), &sf);
    Gdiplus::Pen pen(Gdiplus::Color(255, 10, 10, 10), em * 0.16f); pen.SetLineJoin(Gdiplus::LineJoinRound);
    g.DrawPath(&pen, &path);
    Gdiplus::SolidBrush br(Gdiplus::Color(255, GetRValue(col), GetGValue(col), GetBValue(col)));
    g.FillPath(&br, &path);
}

// Pad button icon (PlayStation style): dark disc + coloured symbol. c = 'X' cross, 'O' circle, 'S' square, 'T' triangle.
void DrawIcon(HDC dc, int cx, int cy, int d, wchar_t c) {
    int r = d / 2;
    HBRUSH disc = CreateSolidBrush(RGB(20, 20, 24)); HPEN rim = CreatePen(PS_SOLID, 1, RGB(150, 150, 160));   // thin rim
    HGDIOBJ ob = SelectObject(dc, disc), op = SelectObject(dc, rim);
    Ellipse(dc, cx - r, cy - r, cx + r, cy + r);
    COLORREF col = c == 'X' ? RGB(124, 178, 232) : c == 'O' ? RGB(255, 102, 102) : c == 'S' ? RGB(214, 145, 206) : RGB(64, 226, 160);
    HPEN sym = CreatePen(PS_SOLID, (d / 24) + 1, col);       // thin strokes
    SelectObject(dc, sym); SelectObject(dc, GetStockObject(NULL_BRUSH));
    int k = d * 24 / 100;
    if (c == 'X') { MoveToEx(dc, cx - k, cy - k, nullptr); LineTo(dc, cx + k, cy + k); MoveToEx(dc, cx + k, cy - k, nullptr); LineTo(dc, cx - k, cy + k); }
    else if (c == 'O') Ellipse(dc, cx - k, cy - k, cx + k, cy + k);
    else if (c == 'S') Rectangle(dc, cx - k, cy - k, cx + k, cy + k);
    else { POINT t[3] = { { cx, cy - k - k / 4 }, { cx + k + k / 6, cy + k * 3 / 4 }, { cx - k - k / 6, cy + k * 3 / 4 } }; Polygon(dc, t, 3); }
    SelectObject(dc, ob); SelectObject(dc, op);
    DeleteObject(disc); DeleteObject(rim); DeleteObject(sym);
}

// One centred line where {X} {O} {S} {T} are drawn as button icons.
void DrawRich(HDC dc, const std::wstring& s, RECT r, COLORREF col) {
    struct Part { std::wstring text; wchar_t icon; int w; };
    std::vector<Part> parts; std::wstring cur;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L'{' && i + 2 < s.size() && s[i + 2] == L'}' && wcschr(L"XOST", s[i + 1])) {
            if (!cur.empty()) { parts.push_back({ cur, 0, 0 }); cur.clear(); }
            parts.push_back({ L"", s[i + 1], 0 }); i += 2;
        } else cur += s[i];
    }
    if (!cur.empty()) parts.push_back({ cur, 0, 0 });
    TEXTMETRICW tm; GetTextMetricsW(dc, &tm);
    int d = tm.tmHeight * 95 / 100, total = 0;
    for (Part& p : parts) {
        if (p.icon) p.w = d + d / 5;
        else { SIZE sz; GetTextExtentPoint32W(dc, p.text.c_str(), static_cast<int>(p.text.size()), &sz); p.w = sz.cx; }
        total += p.w;
    }
    int x = (r.left + r.right - total) / 2, cy = (r.top + r.bottom) / 2;
    for (Part& p : parts) {
        if (p.icon) DrawIcon(dc, x + p.w / 2, cy, d, p.icon);
        else { RECT pr = { x, r.top, x + p.w + 8, r.bottom }; DrawOutlined(dc, p.text, pr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP, col); }
        x += p.w;
    }
}

// ---- Countdown: own stopwatch icon (white disc, black rim, knob, black dial with a white sweep showing the time
// left) with a small bold outlined number under it. Sized for 1440p like the game's HUD clock, scaled by height.
ULONG_PTR g_gdipTok = 0;
void StartGdip() { Gdiplus::GdiplusStartupInput in; Gdiplus::GdiplusStartup(&g_gdipTok, &in, nullptr); }

bool IsTimerText(const std::wstring& s) {
    if (s.empty()) return false;
    for (wchar_t c : s) if (!(c >= L'0' && c <= L'9') && c != L'.') return false;
    return true;
}

std::atomic<float> g_fraction{ 1.f };   // time left / total, set by ShowCountdown

void DrawTimer(HDC dc, const std::wstring& s, int cx, int cy, int h) {
    Gdiplus::Graphics g(dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    float k = h / 1440.f, R = 31.f * k;                       // icon ~70 px tall at 1440p
    float x0 = cx - R, y0 = cy - R;
    Gdiplus::SolidBrush black(Gdiplus::Color(255, 12, 12, 12)), white(Gdiplus::Color(255, 250, 250, 250));
    // knob + stem
    g.FillRectangle(&black, cx - 7.f * k, y0 - 9.f * k, 14.f * k, 9.f * k);
    g.FillEllipse(&black, cx - 10.f * k, y0 - 16.f * k, 20.f * k, 10.f * k);
    g.FillRectangle(&white, cx - 4.f * k, y0 - 7.f * k, 8.f * k, 7.f * k);
    g.FillEllipse(&white, cx - 7.f * k, y0 - 14.f * k, 14.f * k, 6.f * k);
    // body
    g.FillEllipse(&black, x0 - 3.f * k, y0 - 3.f * k, 2 * R + 6.f * k, 2 * R + 6.f * k);
    g.FillEllipse(&white, x0, y0, 2 * R, 2 * R);
    float r2 = R * 0.66f;
    g.FillEllipse(&black, cx - r2, cy - r2, 2 * r2, 2 * r2);
    float frac = g_fraction.load(); if (frac < 0) frac = 0; if (frac > 1) frac = 1;
    float r3 = r2 * 0.72f;
    if (frac > 0.f) g.FillPie(&white, cx - r3, cy - r3, 2 * r3, 2 * r3, -90.f, 360.f * frac);
    g.FillEllipse(&black, cx - r3 * 0.42f, cy - r3 * 0.42f, r3 * 0.84f, r3 * 0.84f);
    // number under the icon: bold, white, black outline
    Gdiplus::FontFamily ff(L"Arial Black");
    Gdiplus::GraphicsPath path;
    Gdiplus::StringFormat sf; sf.SetAlignment(Gdiplus::StringAlignmentCenter);
    float em = 38.f * k;
    path.AddString(s.c_str(), -1, ff.IsAvailable() ? &ff : Gdiplus::FontFamily::GenericSansSerif(), Gdiplus::FontStyleBold, em,
                   Gdiplus::RectF(cx - 300.f, cy + R + 4.f * k, 600.f, em * 1.6f), &sf);
    Gdiplus::Pen outline(Gdiplus::Color(255, 12, 12, 12), 6.f * k); outline.SetLineJoin(Gdiplus::LineJoinRound);
    g.DrawPath(&outline, &path);
    g.FillPath(&white, &path);
}

// small red dot + "REC"
void DrawRec(HDC dc, int cx, int cy, int h) {
    int fh = h * 32 / 1000;
    HFONT f = CreateFontW(-fh, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HGDIOBJ old = SelectObject(dc, f);
    SIZE sz; GetTextExtentPoint32W(dc, L"REC", 3, &sz);
    int r = fh * 3 / 10, gap = fh / 3, total = 2 * r + gap + sz.cx, x = cx - total / 2;
    HBRUSH red = CreateSolidBrush(RGB(230, 40, 40)); HPEN rim = CreatePen(PS_SOLID, 2, RGB(20, 20, 20));
    HGDIOBJ ob = SelectObject(dc, red), op = SelectObject(dc, rim);
    Ellipse(dc, x, cy - r, x + 2 * r, cy + r);
    SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(red); DeleteObject(rim);
    RECT tr = { x + 2 * r + gap, cy - fh, x + total + 8, cy + fh };
    DrawOutlined(dc, L"REC", tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP, RGB(255, 255, 255));
    SelectObject(dc, old); DeleteObject(f);
}

void Paint(HWND w) {
    PAINTSTRUCT ps; HDC wdc = BeginPaint(w, &ps);
    RECT rc; GetClientRect(w, &rc);
    // draw off-screen, then one blit: no clear-then-draw flash when the text changes
    HDC dc = CreateCompatibleDC(wdc);
    HBITMAP bmp = CreateCompatibleBitmap(wdc, rc.right - rc.left, rc.bottom - rc.top);
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    HBRUSH key = CreateSolidBrush(kKey); FillRect(dc, &rc, key); DeleteObject(key);
    std::wstring big, subText;
    { std::lock_guard<std::mutex> l(g_mx); big = g_big; subText = g_small; }
    int h = rc.bottom - rc.top;
    SetBkMode(dc, TRANSPARENT);
    if (big == L"REC") DrawRec(dc, (rc.left + rc.right) / 2, rc.top + h * 18 / 100, h);
    else if (IsTimerText(big)) DrawTimer(dc, big, (rc.left + rc.right) / 2, rc.top + h * 20 / 100, h);
    else if (!big.empty()) {
        HFONT f = CreateFontW(-(h * 16 / 100), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                              ANTIALIASED_QUALITY, 0, L"Segoe UI");
        HGDIOBJ old = SelectObject(dc, f);
        RECT r = { rc.left, rc.top + h * 22 / 100, rc.right, rc.top + h * 45 / 100 };
        DrawOutlined(dc, big, r, DT_CENTER | DT_VCENTER | DT_SINGLELINE, RGB(255, 255, 255));
        SelectObject(dc, old); DeleteObject(f);
    }
    if (!subText.empty()) {
        HFONT f = CreateFontW(-(h * 34 / 1440 + 4), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                              ANTIALIASED_QUALITY, 0, L"Segoe UI Semilight");
        HGDIOBJ old = SelectObject(dc, f);
        int top = big == L"REC" ? 21 : IsTimerText(big) ? 29 : 46;                  // REC / watch: just under them, up top
        RECT r = { rc.left, rc.top + h * top / 100, rc.right, rc.top + h * (top + 6) / 100 };
        DrawRich(dc, subText, r, RGB(235, 240, 255));
        SelectObject(dc, old); DeleteObject(f);
    }
    BitBlt(wdc, 0, 0, rc.right - rc.left, rc.bottom - rc.top, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBmp); DeleteObject(bmp); DeleteDC(dc);
    EndPaint(w, &ps);
}

LRESULT CALLBACK WndProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_PAINT: Paint(w); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_NCHITTEST: return HTTRANSPARENT;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    }
    return DefWindowProcW(w, m, wp, lp);
}

void Update() {
    bool has;
    {
        std::lock_guard<std::mutex> l(g_mx);
        if (g_until && GetTickCount64() >= g_until) { g_big.clear(); g_small.clear(); g_until = 0; g_dirty = true; }
        has = !g_big.empty() || !g_small.empty();
    }
    if (!g_game || !IsWindow(g_game)) { g_game = nullptr; EnumWindows(FindGame, 0); }
    bool front = g_game && GetForegroundWindow() == g_game && !IsIconic(g_game)
              && (g_pinned.load() || GetTickCount64() - g_heartbeat.load() < 150);   // paused -> fight frames stop (unless pinned)
    if (!has || !front) { if (IsWindowVisible(g_wnd)) ShowWindow(g_wnd, SW_HIDE); return; }
    RECT c; GetClientRect(g_game, &c);
    POINT tl = { 0, 0 }; ClientToScreen(g_game, &tl);
    RECT cur; GetWindowRect(g_wnd, &cur);
    int wdt = c.right - c.left, hgt = c.bottom - c.top;
    bool moved = cur.left != tl.x || cur.top != tl.y || cur.right - cur.left != wdt || cur.bottom - cur.top != hgt;
    if (moved || !IsWindowVisible(g_wnd))
        SetWindowPos(g_wnd, HWND_TOPMOST, tl.x, tl.y, wdt, hgt, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (moved || g_dirty.exchange(false)) { InvalidateRect(g_wnd, nullptr, FALSE); UpdateWindow(g_wnd); }
}

// For automated tests only: env T7P_VDESK=<virtual desktop GUID> moves the game window (and this overlay) to that virtual
// desktop as soon as it exists, so Tekken can run on another desktop. Windows only
// allows MoveWindowToDesktop for windows of the calling process - this dll is inside Tekken, so it may.
void MoveToDesktopFromEnv() {
    wchar_t v[64] = {};
    if (!GetEnvironmentVariableW(L"T7P_VDESK", v, 64) || !v[0]) { t7plus::Log("[Overlay] T7P_VDESK not set"); return; }
    GUID id; wchar_t braced[80]; swprintf(braced, 80, v[0] == L'{' ? L"%s" : L"{%s}", v);
    if (FAILED(CLSIDFromString(braced, &id))) return;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IVirtualDesktopManager* m = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_VirtualDesktopManager, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&m))) && m) {
        for (int i = 0; i < 1200 && !g_quit; ++i) {          // up to 60 s for the game window
            g_game = nullptr; EnumWindows(FindGame, 0);
            if (g_game) {
                HRESULT a = m->MoveWindowToDesktop(g_game, id);
                if (g_wnd) m->MoveWindowToDesktop(g_wnd, id);
                t7plus::Log("[Overlay] T7P_VDESK move -> hr 0x%08X (after %d ms)", static_cast<unsigned>(a), i * 50);
                break;
            }
            Sleep(50);
        }
        m->Release();
    }
}

DWORD WINAPI Thread(LPVOID) {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSW wc = {}; wc.lpfnWndProc = WndProc; wc.hInstance = inst; wc.lpszClassName = L"T7PlusPunishOverlay";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    g_wnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                            wc.lpszClassName, L"", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, inst, nullptr);
    if (!g_wnd) return 0;
    StartGdip();
    SetLayeredWindowAttributes(g_wnd, kKey, 0, LWA_COLORKEY);
    MoveToDesktopFromEnv();
    SetTimer(g_wnd, 1, 16, nullptr);                         // ~60 updates/s (smooth countdown)
    MSG msg;
    while (!g_quit && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_TIMER) { Update(); continue; }
        DispatchMessageW(&msg);
    }
    DestroyWindow(g_wnd); g_wnd = nullptr;
    return 0;
}

} // namespace

void Start() {
    if (g_thread) return;
    g_quit = false;
    g_thread = CreateThread(nullptr, 0, Thread, nullptr, 0, nullptr);
}

void Stop() {
    if (!g_thread) return;
    g_quit = true;
    if (g_wnd) PostMessageW(g_wnd, WM_NULL, 0, 0);
    WaitForSingleObject(g_thread, 500);
    CloseHandle(g_thread); g_thread = nullptr;
}

void Heartbeat() { g_heartbeat = GetTickCount64(); }

void Show(const wchar_t* big, const wchar_t* subText, int holdMs) {
    std::lock_guard<std::mutex> l(g_mx);
    std::wstring b = big ? big : L"", s = subText ? subText : L"";
    if (b == g_big && s == g_small && !holdMs && !g_until) return;
    g_big = b; g_small = s;
    g_until = holdMs > 0 ? GetTickCount64() + holdMs : 0;
    g_dirty = true;
}

void Clear() { Show(L"", L"", 0); }
void SetCountdownFraction(float f) { g_fraction = f; }
void SetPinned(bool on) { g_pinned = on; g_dirty = true; }

} // namespace punish_overlay
