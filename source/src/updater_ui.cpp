// The updater window. Drawn with Direct2D / DirectWrite (both part of Windows), so nothing extra ships with it.
// All real work runs on one worker thread (updater_core.h); the window only shows its state.
#include <windows.h>
#include <windowsx.h>
#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <shellapi.h>

#include "updater_core.h"
#include "update_state.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <thread>
#include <vector>

namespace updater {
namespace {

constexpr float kW = 720.f, kH = 470.f;      // window size in DIPs
constexpr float kPad = 40.f;
constexpr float kSlant = 12.f;               // lean of the buttons / bar, after the 7 in the logo
constexpr float kNotesTop = 226.f, kNotesBottom = 322.f;
constexpr float kBtnTop = 344.f, kBtnH = 46.f;
constexpr float kHistTop = 162.f, kHistBottom = 384.f, kHistBtnTop = 398.f;   // version history page
constexpr float kTabTop = 82.f, kTabH = 32.f, kTabSpace = 42.f;
constexpr uint32_t kRed = 0xC4161C, kAmber = 0xE9A313, kInk = 0x17130A;   // official / pre-release / text on amber
constexpr UINT  WM_APP_CHANGED = WM_APP + 1;
constexpr UINT_PTR kAnimTimer = 1, kGameTimer = 2;
const wchar_t* kClass = L"T7PlusUpdaterWindow";
const wchar_t* kReleasePage = L"https://github.com/flawlesslaughter/T7Plus/releases/latest";
const wchar_t* kPreReleasePage = L"https://github.com/flawlesslaughter/T7Plus-PlayTest/releases/latest";

enum class Screen { Checking, Available, UpToDate, OnPreRelease, NoPreRelease, GameRunning, Working, Done, Failed, WrongFolder, History, Updater };
enum class Act { None, Update, Official, Close, StartGame, Retry, Cancel, OpenPage, ToggleCheck, Minimize, X, History, Back, UpdateUpdater, SkipUpdater };

struct Button {
    Act act = Act::None;
    std::wstring text;
    bool primary = false;
    bool tiny = false;
    D2D1_RECT_F rc{};
    float hover = 0.f;     // 0..1, eased
};

template <class T> void Release(T*& p) { if (p) { p->Release(); p = nullptr; } }
D2D1_COLOR_F Rgb(uint32_t c, float a = 1.f) { return D2D1::ColorF(c, a); }
bool Inside(const D2D1_RECT_F& r, float x, float y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }

class Window {
public:
    Window(Context c, bool start) : ctx_(std::move(c)), startNow_(start) {}

    int Run(const std::wstring& preview) {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        if (preview.empty()) {
            HANDLE lock = CreateMutexW(nullptr, FALSE, L"Local\\T7PlusUpdaterWindow");
            if (GetLastError() == ERROR_ALREADY_EXISTS) {
                if (HWND other = FindWindowW(kClass, nullptr)) {
                    ShowWindow(other, SW_RESTORE);
                    SetForegroundWindow(other);
                    return 0;
                }
            }
            lock_ = lock;
        }
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2d_)) ||
            FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(&dw_)))) {
            MessageBoxW(nullptr, L"The updater couldn't open its window. Download the latest version from the T7Plus GitHub page instead.",
                        L"T7Plus Updater", MB_OK);
            return 1;
        }
        MakeFonts();

        HINSTANCE inst = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_DROPSHADOW;
        wc.lpfnWndProc = Proc;
        wc.hInstance = inst;
        wc.lpszClassName = kClass;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
        wc.hIconSm = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                                   GetSystemMetrics(SM_CYSMICON), 0));
        RegisterClassExW(&wc);

        POINT cur{};
        GetCursorPos(&cur);
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromPoint(cur, MONITOR_DEFAULTTOPRIMARY), &mi);
        hwnd_ = CreateWindowExW(WS_EX_APPWINDOW, kClass, L"T7Plus Updater", WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX,
                                mi.rcWork.left, mi.rcWork.top, 100, 100, nullptr, nullptr, inst, this);
        if (!hwnd_) return 1;
        scale_ = GetDpiForWindow(hwnd_) / 96.f;
        const int w = Px(kW), h = Px(kH + top_);
        SetWindowPos(hwnd_, nullptr, (mi.rcWork.left + mi.rcWork.right - w) / 2, (mi.rcWork.top + mi.rcWork.bottom - h) / 2, w, h,
                     SWP_NOZORDER);
        const int round = 2;   // Windows 11: rounded corners (ignored on 10)
        DwmSetWindowAttribute(hwnd_, 33, &round, sizeof(round));

        if (!preview.empty()) LoadPreview(preview);
        else if (!IsGameFolder(ctx_.installDir)) Show(Screen::WrongFolder);
        else if (ctx_.prompt) {
            // The launcher already knows about the update: show the question at once, fill in the notes when they arrive.
            tab_ = askTab_ = ctx_.preRelease ? 1 : 0;
            M().version = update_state::KnownLatest(Pre());
            if ((ctx_.testBuild && !ctx_.preRelease) || !update_state::UpdateKnown(ctx_.installDir.wstring(), Pre())) { LaunchGame(); return 0; }
            // A newer updater comes before the T7Plus question
            upd_.build = update_state::KnownUpdater();
            Show(UpdaterNewer() ? Screen::Updater : Screen::Available);
            Fetch();
        }
        else StartCheck();
        ShowWindow(hwnd_, SW_SHOW);

        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        cancel_ = true;
        if (worker_.joinable()) {
            // A blocked network call can take a while to return: do not keep the process around for it.
            if (!next_.hProcess && WaitForSingleObject(worker_.native_handle(), 3000) != WAIT_OBJECT_0) TerminateProcess(GetCurrentProcess(), 0);
            worker_.join();
        }
        if (next_.hProcess) {      // the new updater is waiting: free the "only one window" lock, then let it open
            if (lock_) CloseHandle(lock_);
            AllowSetForegroundWindow(next_.dwProcessId);
            ResumeThread(next_.hThread);
            CloseHandle(next_.hThread);
            CloseHandle(next_.hProcess);
        }
        return 0;
    }

private:
    // ---- state ------------------------------------------------------------------------------------------------
    void Show(Screen s) {
        screen_ = s;
        buttons_.clear();
        focus_ = -1;
        scroll_ = 0.f;
        auto add = [&](Act a, std::wstring t, bool p = false) { Button b; b.act = a; b.text = std::move(t); b.primary = p; buttons_.push_back(b); };
        const wchar_t* leave = Asking() ? L"START GAME" : L"CLOSE";
        switch (s) {
        case Screen::Checking:    add(Act::Cancel, L"CANCEL"); break;
        case Screen::Available:
            if (Pre()) {
                add(Act::Update, ctx_.testBuild ? L"UPDATE" : L"INSTALL PRE-RELEASE", true);
                if (ctx_.testBuild) { add(Act::Official, L"GO TO OFFICIAL RELEASE"); if (Asking()) add(Act::Close, L"NOT NOW"); else add(Act::StartGame, L"START GAME"); }
                else add(Act::Close, L"NOT NOW");
                break;
            }
            add(Act::Update, ctx_.localVersion.empty() ? L"INSTALL" : L"UPDATE", true); add(Act::Close, L"NOT NOW"); break;
        case Screen::UpToDate:
            add(Act::StartGame, L"START GAME", true);
            if (Pre()) { add(Act::Official, L"GO TO OFFICIAL RELEASE"); if (!Asking()) add(Act::Close, L"CLOSE"); break; }
            if (CompareVersions(ctx_.localVersion, M().version) > 0) add(Act::Update, L"GO BACK TO RELEASE");
            add(Act::Close, L"CLOSE");
            break;
        case Screen::OnPreRelease:
            add(Act::Update, Back() == 0 ? L"INSTALL OFFICIAL RELEASE" : Back() == 1 ? L"REINSTALL OFFICIAL RELEASE" : L"REINSTALL + UPDATE", true);
            add(Act::StartGame, L"START GAME");
            if (!Asking()) add(Act::Close, L"CLOSE");      // here, closing starts the game too
            break;
        case Screen::NoPreRelease:
            if (ctx_.testBuild) { add(Act::StartGame, L"START GAME", true); add(Act::Official, L"GO TO OFFICIAL RELEASE"); }
            if (!ctx_.testBuild || !Asking()) add(Act::Close, leave, !ctx_.testBuild);
            break;
        case Screen::GameRunning: add(Act::Cancel, L"CANCEL"); break;
        case Screen::Working:     add(Act::Cancel, L"CANCEL"); break;
        case Screen::Done:        add(Act::StartGame, L"START GAME", true);
                                  if (Pre()) add(Act::Official, L"GO TO OFFICIAL RELEASE");
                                  add(Act::Close, L"CLOSE"); break;
        case Screen::Updater:     add(Act::UpdateUpdater, L"UPDATE UPDATER", true); add(Act::SkipUpdater, L"NOT NOW"); break;
        case Screen::Failed:      add(Act::Retry, L"TRY AGAIN", true); add(Act::OpenPage, L"DOWNLOAD PAGE");
                                  if (self_) { add(Act::SkipUpdater, L"NOT NOW"); break; }
                                  if (Pre() && ctx_.testBuild && !Asking()) add(Act::Official, L"GO TO OFFICIAL RELEASE"); else add(Act::Close, leave);
                                  break;
        case Screen::WrongFolder: add(Act::Close, L"CLOSE", true); break;
        case Screen::History:     add(Act::Back, L"BACK", true); break;
        }
        const float top = s == Screen::History ? kHistBtnTop : kBtnTop;
        float x = kPad;
        for (auto& b : buttons_) {
            const float w = std::max(150.f, TextWidth(b.text, fBtn_) + 62.f);
            b.rc = D2D1::RectF(x, top, x + w, top + kBtnH);
            x += w + 14.f;
        }
        checkOn_ = preview_ ? checkOn_ : update_state::CheckOnLaunch(ctx_.installDir.wstring(), Pre());
        if (HasCheckbox()) {
            add(Act::ToggleCheck, Pre() ? L"Check for new pre-releases every time T7Plus starts" : L"Check for updates every time T7Plus starts");
            buttons_.back().rc = D2D1::RectF(kPad, 404.f, kPad + 30.f + TextWidth(buttons_.back().text, fNotes_), 428.f);
        }
        AddHistoryButton();
        SetWindowTextW(hwnd_, (L"T7Plus Updater - " + Headline()).c_str());   // taskbar + screen readers
        if (s == Screen::GameRunning) SetTimer(hwnd_, kGameTimer, 700, nullptr); else KillTimer(hwnd_, kGameTimer);
        Animate();
    }

    // "VERSION HISTORY": right of the notes heading, or on its own under the text when there are no notes
    void AddHistoryButton() {
        if (M().history.empty()) return;
        if (screen_ != Screen::Available && screen_ != Screen::UpToDate && screen_ != Screen::Done && screen_ != Screen::OnPreRelease &&
            screen_ != Screen::NoPreRelease) return;
        for (const auto& b : buttons_) if (b.act == Act::History) return;
        Button b;
        b.act = Act::History;
        b.text = L"VERSION HISTORY";
        b.tiny = true;
        const float w = TextWidth(b.text, fTiny_) + 32.f;
        if (Notes().empty()) b.rc = D2D1::RectF(kPad, 232.f, kPad + w, 266.f);
        else b.rc = D2D1::RectF(kW - kPad - w, 189.f + NotesShift(), kW - kPad, 223.f + NotesShift());
        buttons_.push_back(b);
    }
    void OpenHistory() {
        histFrom_ = screen_;
        histTab_ = tab_;
        Show(Screen::History);
    }
    void CloseHistory() { if (tab_ == histTab_) Show(histFrom_); else GoHome(); }

    // Each tab has its own setting. The pre-release one only does something while a pre-release is installed.
    bool HasCheckbox() const {
        if (Pre()) return ctx_.preRelease && (screen_ == Screen::Available || screen_ == Screen::UpToDate || screen_ == Screen::Done || screen_ == Screen::NoPreRelease);
        return screen_ == Screen::Available || screen_ == Screen::UpToDate || screen_ == Screen::Done;
    }

    void StartCheck() {
        if (!JoinWorker()) return;
        cancel_ = false;
        RefreshLocalVersion(ctx_);
        if (firstCheck_ && ctx_.testBuild) tab_ = 1;      // open on what is installed
        firstCheck_ = false;
        Show(Screen::Checking);
        Fetch();
    }

    void Fetch() {
        pending_ = true;
        worker_ = std::thread([this, ctx = ctx_] {
            CoreManifest m[2];
            Error e[2];
            bool ok[2] = {};
            auto go = [this] { return !cancel_; };
            std::thread pre([&] { ok[1] = FetchManifest(ctx.preManifestUrl, go, m[1], e[1]); });
            ok[0] = FetchManifest(ctx.manifestUrl, go, m[0], e[0]);
            pre.join();
            {
                std::lock_guard<std::mutex> l(mx_);
                for (int i = 0; i < 2; ++i) { resMan_[i] = m[i]; resManErr_[i] = e[i]; resManOk_[i] = ok[i]; }
            }
            PostMessageW(hwnd_, WM_APP_CHANGED, 1, ok[0]);
        });
    }

    void StartUpdate() {
        self_ = false;
        skipUpdater_ = true;        // T7Plus was chosen: no question about the updater in between
        if (IsGameRunning()) { Show(Screen::GameRunning); return; }
        if (M().url.empty()) {      // prompt answered before the details arrived
            startNow_ = true;
            if (busy()) Show(Screen::Checking); else StartCheck();
            return;
        }
        if (!JoinWorker()) return;
        cancel_ = false;
        installing_ = false;
        done_ = total_ = 0;
        stage_ = Stage::Download;
        bar_ = 0.f;
        retryUpdate_ = true;
        wasPre_ = ctx_.testBuild;
        Show(Screen::Working);
        worker_ = std::thread([this, ctx = ctx_, m = M(), pre = Pre()] {
            Error e;
            const bool ok = ApplyUpdate(ctx, m, pre, [this](Stage s, uint64_t a, uint64_t b) {
                if (s == Stage::Install) {
                    installing_ = true;            // from here on it finishes, or puts everything back
                } else if (cancel_) {
                    return false;
                }
                stage_ = s; done_ = a; total_ = b;
                return true;
            }, e);
            { std::lock_guard<std::mutex> l(mx_); resError_ = e; }
            PostMessageW(hwnd_, WM_APP_CHANGED, 2, ok);
        });
    }

    // ---- the updater's own update: a question before anything about T7Plus -----------------------------------------
    bool UpdaterNewer() const { return upd_.build > ctx_.updaterBuild; }
    // These screens are about the updater itself, so they belong to neither tab
    bool SelfPage() const { return screen_ == Screen::Updater || (self_ && (screen_ == Screen::Working || screen_ == Screen::Failed)); }
    bool Amber() const { return Pre() && !SelfPage(); }

    void StartUpdaterUpdate() {
        if (upd_.url.empty()) {      // answered before the details arrived
            updNow_ = true;
            if (busy()) Show(Screen::Checking); else StartCheck();
            return;
        }
        if (!JoinWorker()) return;
        cancel_ = false;
        installing_ = false;
        done_ = total_ = 0;
        stage_ = Stage::Download;
        bar_ = 0.f;
        self_ = retryUpdate_ = true;
        Show(Screen::Working);
        worker_ = std::thread([this, ctx = ctx_, info = upd_] {
            Error e;
            const bool ok = ApplyUpdaterUpdate(ctx, info, [this](Stage s, uint64_t a, uint64_t b) {
                if (s == Stage::Install) installing_ = true;
                else if (cancel_) return false;
                stage_ = s; done_ = a; total_ = b;
                return true;
            }, e);
            { std::lock_guard<std::mutex> l(mx_); resError_ = e; }
            PostMessageW(hwnd_, WM_APP_CHANGED, 3, ok);
        });
    }
    // Start the new updater (it waits until this window is gone) and close.
    void Restart() {
        const std::wstring exe = (ctx_.installDir / L"T7PlusUpdater.exe").wstring();
        std::wstring cmd = L"\"" + exe + L"\"" + ctx_.restartArgs;
        STARTUPINFOW si{sizeof(si)};
        if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, ctx_.installDir.c_str(), &si, &next_)) {
            const DWORD le = GetLastError();
            next_ = {};
            ctx_.prompt = false;
            error_ = Error{};
            error_.message = L"The updater was updated, but the new one couldn't start. Close this window and open T7PlusUpdater.exe again.";
            error_.detail = L"Windows error " + std::to_wstring(le);
            Show(Screen::Failed);
            return;
        }
        DestroyWindow(hwnd_);
    }
    void SkipUpdater() {
        skipUpdater_ = true;
        self_ = false;
        if (!Asking()) { GoHome(); return; }
        tab_ = askTab_;              // on to the launcher's question, if it still stands
        if (!pending_ && ((Pre() && manErr_[1].notFound) || (manOk_[tab_] && !Newer()))) { Leave(); return; }
        Show(Screen::Available);
    }

    bool JoinWorker() {
        if (busy()) return false;
        if (worker_.joinable()) worker_.join();
        return true;
    }
    CoreManifest& M() { return man_[tab_]; }
    const CoreManifest& M() const { return man_[tab_]; }
    bool Pre() const { return tab_ == 1; }
    // A pre-release that was unpacked by hand over an official version may have no usable version of its own
    bool PreKnown() const { return ctx_.testBuild && update_state::IsPreReleaseName(ctx_.localVersion); }
    // On a pre-release, what the official release would be: 0 = new here, 1 = the same one again, 2 = a newer one than before
    int Back() const { return ctx_.lastOfficial.empty() ? 0 : CompareVersions(ctx_.lastOfficial, M().version) < 0 ? 2 : 1; }
    std::wstring InstalledName() const { return ctx_.playTest1 ? L"PlayTest 1" : ctx_.testBuild && !PreKnown() ? L"a pre-release" : DisplayVersion(ctx_.localVersion); }
    void SwitchTab(int t) {
        if (t == tab_ || !TabsOn()) return;
        tab_ = t;
        startNow_ = false;      // an UPDATE that was still waiting belonged to the other tab
        if (screen_ == Screen::History && !M().history.empty()) { Show(Screen::History); return; }
        GoHome();
    }
    // Opened by the launcher with "a new version is out", and nothing was installed yet: every way out starts the game
    bool Asking() const { return ctx_.prompt && !installed_; }
    bool TabsOn() const { return screen_ != Screen::Working && screen_ != Screen::GameRunning && screen_ != Screen::WrongFolder && !SelfPage(); }
    void GoHome() {
        error_ = manErr_[tab_];
        retryUpdate_ = self_ = false;
        if (pending_) { Show(Asking() && tab_ == askTab_ ? Screen::Available : Screen::Checking); return; }
        if (!skipUpdater_ && UpdaterNewer() && !upd_.url.empty()) { Show(Screen::Updater); return; }
        Show(Home());
    }
    bool Newer() const {
        if (Pre()) return !PreKnown() || CompareVersions(ctx_.localVersion, M().version) < 0;
        return OfficialNewer();
    }
    bool OfficialNewer() const { return ctx_.localVersion.empty() || CompareVersions(ctx_.localVersion, M().version) < 0; }
    Screen Home() const {
        if (!manOk_[tab_]) return Pre() && manErr_[1].notFound ? Screen::NoPreRelease : Screen::Failed;
        return !Pre() && ctx_.testBuild ? Screen::OnPreRelease : Newer() ? Screen::Available : Screen::UpToDate;
    }

    bool LaunchGame() {
        const std::wstring exe = (ctx_.installDir / L"T7PlusLauncher.exe").wstring();
        std::wstring cmd = L"\"" + exe + L"\"";
        if (ctx_.prompt) cmd += L" --no-update-prompt " + ctx_.launchArgs;
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, ctx_.installDir.c_str(), &si, &pi)) return false;
        AllowSetForegroundWindow(pi.dwProcessId);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }
    // Close the window. When the launcher asked the question, the game still has to start.
    void Leave() {
        if (Asking() && !preview_) { Do(Act::StartGame); return; }
        DestroyWindow(hwnd_);
    }

    bool busy() { return worker_.joinable() && WaitForSingleObject(worker_.native_handle(), 0) != WAIT_OBJECT_0; }

    void OnWorkerDone(int job, bool ok) {
        if (worker_.joinable()) worker_.join();
        installing_ = false;
        { std::lock_guard<std::mutex> l(mx_); 
          if (job != 1) error_ = resError_;
          else for (int i = 0; i < 2; ++i) {
              manOk_[i] = resManOk_[i]; manErr_[i] = resManErr_[i];
              if (manOk_[i]) man_[i] = resMan_[i];
          } }
        if (job == 1) {
            pending_ = false;
            ok = manOk_[tab_];
            error_ = manErr_[tab_];
            if (manOk_[0] || manOk_[1]) {      // the same updater is offered in both places: take the newest
                upd_ = man_[1].updater.build > man_[0].updater.build ? man_[1].updater : man_[0].updater;
                update_state::SaveUpdater(upd_.build);
            }
            if (manOk_[0]) update_state::SaveLatest(man_[0].version);
            if (manOk_[1]) update_state::SaveLatest(man_[1].version, true);
            else if (manErr_[1].notFound) update_state::SaveLatest("", true);
        }
        if (error_.cancelled || (!ok && cancel_)) {
            if (job == 1 || closing_) { DestroyWindow(hwnd_); return; }
            GoHome();
            return;
        }
        if (job == 1 && screen_ == Screen::Updater) {    // details arrived behind the question about the updater
            if (!UpdaterNewer()) SkipUpdater(); else InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        if (job == 3) {
            if (closing_) DestroyWindow(hwnd_); else if (ok) Restart(); else Show(Screen::Failed);
            return;
        }
        if (job == 1 && screen_ != Screen::Checking) {   // prompt: details arrived behind the question
            if (Pre() && manErr_[1].notFound && screen_ == Screen::Available) { Leave(); return; }   // taken down
            if (ok && screen_ == Screen::Available) {
                if (!Newer()) { Leave(); return; }        // that release was taken back
                AddHistoryButton();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return;
        }
        if (job == 1) {
            const bool go = startNow_ && manOk_[tab_] && Newer();
            const bool goUpdater = updNow_ && UpdaterNewer() && !upd_.url.empty();
            startNow_ = updNow_ = false;
            GoHome();
            if (go) StartUpdate(); else if (goUpdater) StartUpdaterUpdate();
        } else {
            if (ok) { RefreshLocalVersion(ctx_); installed_ = true; }
            Show(ok ? Screen::Done : Screen::Failed);
            FLASHWINFO fi{sizeof(fi), hwnd_, FLASHW_TRAY | FLASHW_TIMERNOFG, 3, 0};
            if (GetForegroundWindow() != hwnd_) FlashWindowEx(&fi);
        }
        if (closing_) DestroyWindow(hwnd_);
    }

    void Do(Act a) {
        if (a == Act::History) { OpenHistory(); return; }
        if (screen_ == Screen::History && (a == Act::Back || a == Act::X)) { CloseHistory(); return; }   // only this page closes
        if (preview_ && a == Act::ToggleCheck) checkOn_ = !checkOn_;
        if (preview_ && a != Act::X && a != Act::Close && a != Act::Minimize) return;
        switch (a) {
        case Act::Update:    StartUpdate(); break;
        case Act::Official:  SwitchTab(0); break;      // the Official tab has the reinstall button
        case Act::Retry:     self_ ? StartUpdaterUpdate() : retryUpdate_ ? StartUpdate() : StartCheck(); break;
        case Act::UpdateUpdater: StartUpdaterUpdate(); break;
        case Act::SkipUpdater:   SkipUpdater(); break;
        case Act::Minimize:  ShowWindow(hwnd_, SW_MINIMIZE); break;
        case Act::OpenPage:  ShellExecuteW(hwnd_, L"open", Pre() ? kPreReleasePage : kReleasePage, nullptr, nullptr, SW_SHOWNORMAL); break;
        case Act::StartGame: {
            if (LaunchGame()) {
                DestroyWindow(hwnd_);
            } else {
                ctx_.prompt = false;
                error_ = Error{};
                error_.message = L"Couldn't start T7PlusLauncher.exe. Check that it's still in your Tekken 7 folder.";
                retryUpdate_ = self_ = false;
                Show(Screen::Failed);
            }
            break;
        }
        case Act::Cancel:
            if (screen_ == Screen::GameRunning) {
                GoHome();
            } else if (screen_ == Screen::Checking) {
                Leave();
            } else if (!installing_) {
                cancel_ = true;
            }
            break;
        case Act::Close:
        case Act::X:
            if (screen_ == Screen::Working && !preview_) {   // finish (or undo) the current step first
                closing_ = true;
                if (!installing_) cancel_ = true;
                ShowWindow(hwnd_, SW_HIDE);
            } else {
                Leave();
            }
            break;
        case Act::ToggleCheck:
            update_state::SetCheckOnLaunch(ctx_.installDir.wstring(), !checkOn_, Pre());
            checkOn_ = update_state::CheckOnLaunch(ctx_.installDir.wstring(), Pre());   // shows what was really saved
            break;
        default: break;
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    // ---- text shown on each screen ------------------------------------------------------------------------------
    std::wstring Headline() const {
        if (screen_ == Screen::History) return Pre() ? L"Pre-release history" : L"Version history";
        if (screen_ == Screen::Updater) return L"Update the updater";
        if (self_ && screen_ == Screen::Working) return cancel_ && !installing_ ? L"Cancelling" : L"Updating the updater";
        switch (screen_) {
        case Screen::Checking:    return L"Checking for updates";
        case Screen::OnPreRelease: return L"You're on a pre-release";
        case Screen::NoPreRelease: return L"No pre-release right now";
        case Screen::Available:   if (Pre()) return Asking() && ctx_.testBuild ? L"A new pre-release is out" : ctx_.testBuild ? L"New pre-release available" : L"Try " + DisplayVersion(M().version);
                                  return ctx_.localVersion.empty() ? L"Install T7Plus" : Asking() ? L"A new version is out" : L"Update available";
        case Screen::UpToDate:    if (Pre()) return L"You have the latest pre-release";
                                  return CompareVersions(ctx_.localVersion, M().version) > 0 ? L"You have a newer version" : L"You're up to date";
        case Screen::GameRunning: return L"Close Tekken 7 to continue";
        case Screen::Working:     return cancel_ && !installing_ ? L"Cancelling" : Pre() ? L"Installing the pre-release" : wasPre_ ? L"Installing the official release" : L"Updating T7Plus";
        case Screen::Done:        return Pre() ? L"Pre-release installed" : L"Successfully installed";
        case Screen::Failed:      return L"Something went wrong";
        case Screen::WrongFolder: return L"This isn't your Tekken 7 folder";
        }
        return {};
    }
    std::wstring Line() const {
        const std::wstring now = DisplayVersion(ctx_.localVersion), latest = self_ ? std::wstring(L"the new updater") : DisplayVersion(M().version);
        if (screen_ == Screen::Updater) return L"There's a new version of the updater. This doesn't change T7Plus.";
        switch (screen_) {
        case Screen::Checking:    return L"This only takes a moment.";
        case Screen::OnPreRelease:
            if (Back() == 2) return L"You have " + InstalledName() + L" installed.\nThere's been an official update since your last one:  " +
                                    DisplayVersion(ctx_.lastOfficial) + L"  \x2192  " + latest;
            return L"You have " + InstalledName() + L" installed. The latest official release is " + latest + L".";
        case Screen::NoPreRelease: return L"There's nothing to test at the moment. New pre-releases show up here.";
        case Screen::Available:
            if (Pre() && ctx_.testBuild && Asking()) return now + L"  \x2192  " + latest;
            if (Pre() && ctx_.testBuild) return L"You have " + InstalledName() + L". The newest one is " + latest + L".";
            if (Pre()) return L"This version is for testing new functionality and finding bugs.\nRoll back to official at any time.";
            return ctx_.localVersion.empty() ? latest + L" is ready to install." : now + L"  \x2192  " + latest;
        case Screen::UpToDate:    if (Pre()) return L"You're on " + now + L", the newest one.";
                                  return CompareVersions(ctx_.localVersion, M().version) > 0
                                             ? L"You have " + now + L". The latest release is " + latest + L"."
                                             : latest + L" is the latest version.";
        case Screen::GameRunning: return L"The update starts by itself once the game is closed.";
        case Screen::Working:
            switch (stage_.load()) {
            case Stage::Download: {
                const uint64_t d = done_, t = total_;
                if (!d) return L"Starting the download...";
                return L"Downloading " + latest + L"   " + std::to_wstring((d + 1023) / 1024) +
                       (t ? L" / " + std::to_wstring((t + 1023) / 1024) : L"") + L" KB";
            }
            case Stage::Verify:  return L"Checking the download...";
            case Stage::Backup:  return L"Backing up your current version...";
            case Stage::Install: return L"Installing " + latest + L"...";
            }
            return {};
        case Screen::Done:        return L"You're now on " + now + (Pre() ? L"." : L", the latest official release.");
        case Screen::Failed:      return error_.message;
        case Screen::WrongFolder: return L"Put T7PlusUpdater.exe in your Tekken 7 folder, next to TEKKEN 7.exe, and open it again.";
        }
        return {};
    }
    std::wstring Notes() const {
        if (screen_ == Screen::Updater) return Utf8ToWide(upd_.notes);
        const bool ahead = !Pre() && screen_ == Screen::UpToDate && CompareVersions(ctx_.localVersion, M().version) > 0;
        if ((screen_ == Screen::Available || screen_ == Screen::UpToDate || screen_ == Screen::Done) && !ahead) return Utf8ToWide(M().notes);
        return {};
    }
    float NotesShift() const { return Pre() && screen_ == Screen::Available && !ctx_.testBuild ? 12.f : 0.f; }   // two lines of text above
    std::wstring Footer() const {
        if (screen_ == Screen::History) return {};
        if (screen_ == Screen::Updater || (self_ && screen_ == Screen::Working))
            return L"Updater " + std::to_wstring(ctx_.updaterBuild) + L"  \x2192  Updater " + std::to_wstring(upd_.build) + L".  The old one is kept in the backup folder.";
        if (HasCheckbox() && !checkOn_) return L"Automatic checks are off. You can still update any time by opening T7PlusUpdater.exe.";
        if (Pre() && screen_ != Screen::Failed && screen_ != Screen::Checking && screen_ != Screen::Working)
            return L"To play online with these changes, both players need the same pre-release.";
        switch (screen_) {
        case Screen::Available: case Screen::Working: case Screen::GameRunning:
            return L"Your settings and saves aren't touched. The old version is kept in the backup folder.";
        case Screen::Failed: if (!error_.detail.empty()) return error_.detail; break;
        default: break;
        }
        return ctx_.installDir.wstring();
    }

    // ---- drawing --------------------------------------------------------------------------------------------------
    int Px(float v) const { return static_cast<int>(std::lround(v * scale_)); }

    IDWriteTextFormat* Font(float size, DWRITE_FONT_WEIGHT w, bool heading) {
        IDWriteFontCollection* fc = nullptr;
        UINT32 idx = 0;
        BOOL has = FALSE;
        const wchar_t* face = L"Segoe UI";
        if (heading && SUCCEEDED(dw_->GetSystemFontCollection(&fc))) {
            if (SUCCEEDED(fc->FindFamilyName(L"Bahnschrift", &idx, &has)) && has) face = L"Bahnschrift";
            Release(fc);
        }
        IDWriteTextFormat* f = nullptr;
        dw_->CreateTextFormat(face, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"", &f);
        return f;
    }
    void MakeFonts() {
        fHead_  = Font(34.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, true);
        fBrand_ = Font(18.f, DWRITE_FONT_WEIGHT_BOLD, true);
        fBtn_   = Font(15.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, true);
        fBody_  = Font(16.f, DWRITE_FONT_WEIGHT_NORMAL, false);
        fSmall_ = Font(12.f, DWRITE_FONT_WEIGHT_NORMAL, false);
        fLabel_ = Font(12.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, true);
        fTiny_  = Font(12.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, true);
        fTiny_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        fTiny_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fTiny_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        fVer_   = Font(16.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, true);
        fNotes_ = Font(14.f, DWRITE_FONT_WEIGHT_NORMAL, false);
        fNotes_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, 21.f, 16.f);
        fBtn_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        fBtn_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fBtn_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        // Long folder paths end in "..." instead of running out of the window
        IDWriteInlineObject* dots = nullptr;
        DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        fSmall_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        if (SUCCEEDED(dw_->CreateEllipsisTrimmingSign(fSmall_, &dots))) fSmall_->SetTrimming(&tr, dots);
        Release(dots);
    }
    IDWriteTextLayout* Layout(const std::wstring& t, IDWriteTextFormat* f, float w, float h) {
        IDWriteTextLayout* l = nullptr;
        dw_->CreateTextLayout(t.c_str(), static_cast<UINT32>(t.size()), f, w, h, &l);
        return l;
    }
    float TextWidth(const std::wstring& t, IDWriteTextFormat* f) {
        DWRITE_TEXT_METRICS m{};
        if (auto* l = Layout(t, f, 2000.f, 100.f)) { l->GetMetrics(&m); l->Release(); }
        return m.width;
    }
    void Text(const std::wstring& t, IDWriteTextFormat* f, D2D1_RECT_F r, D2D1_COLOR_F c) {
        brush_->SetColor(c);
        rt_->DrawText(t.c_str(), static_cast<UINT32>(t.size()), f, r, brush_, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
    // A bar leaning like the logo's 7
    void Slanted(D2D1_RECT_F r, float lean, D2D1_COLOR_F fill, D2D1_COLOR_F line, float lineW) {
        ID2D1PathGeometry* g = nullptr;
        ID2D1GeometrySink* s = nullptr;
        if (FAILED(d2d_->CreatePathGeometry(&g))) return;
        if (SUCCEEDED(g->Open(&s))) {
            s->BeginFigure({r.left + lean, r.top}, D2D1_FIGURE_BEGIN_FILLED);
            s->AddLine({r.right, r.top});
            s->AddLine({r.right - lean, r.bottom});
            s->AddLine({r.left, r.bottom});
            s->EndFigure(D2D1_FIGURE_END_CLOSED);
            s->Close();
            s->Release();
            if (fill.a > 0) { brush_->SetColor(fill); rt_->FillGeometry(g, brush_); }
            if (lineW > 0)  { brush_->SetColor(line); rt_->DrawGeometry(g, brush_, lineW); }
        }
        g->Release();
    }

    bool EnsureTarget() {
        if (rt_) return true;
        RECT rc;
        GetClientRect(hwnd_, &rc);
        auto props = D2D1::RenderTargetProperties();
        props.dpiX = props.dpiY = 96.f * scale_;
        if (FAILED(d2d_->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(hwnd_, D2D1::SizeU(rc.right, rc.bottom)), &rt_)))
            return false;
        rt_->CreateSolidColorBrush(Rgb(0xFFFFFF), &brush_);
        for (int i = 0; i < 2; ++i) {   // red tint = official, amber tint = pre-release
            D2D1_GRADIENT_STOP st[3] = {{0.f, Rgb(i ? 0x33230A : 0x2B0B0E)}, {0.5f, Rgb(i ? 0x1A1815 : 0x15161A)}, {1.f, Rgb(0x0E0F12)}};
            ID2D1GradientStopCollection* sc = nullptr;
            if (SUCCEEDED(rt_->CreateGradientStopCollection(st, 3, &sc))) {
                rt_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({0, 0}, {kW * 0.8f, kH}), sc, &back_[i]);
                sc->Release();
            }
        }
        MakeLogo();
        return brush_ && back_[0] && back_[1];
    }
    void DropTarget() { Release(logo_); Release(back_[0]); Release(back_[1]); Release(brush_); Release(rt_); }

    void MakeLogo() {
        const int s = Px(40.f);
        HICON ic = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, s, s, 0));
        if (!ic) return;
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), s, -s, 1, 32, BI_RGB};
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (bmp) {
            HGDIOBJ old = SelectObject(dc, bmp);
            DrawIconEx(dc, 0, 0, ic, s, s, 0, nullptr, DI_NORMAL);
            GdiFlush();
            auto bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f * scale_, 96.f * scale_);
            rt_->CreateBitmap(D2D1::SizeU(s, s), bits, s * 4, bp, &logo_);
            SelectObject(dc, old);
            DeleteObject(bmp);
        }
        DeleteDC(dc);
        DestroyIcon(ic);
    }

    void Paint() {
        if (!EnsureTarget()) return;
        rt_->BeginDraw();
        rt_->FillRectangle(D2D1::RectF(0, 0, kW, kH + top_), back_[Amber() ? 1 : 0]);

        // Header
        if (logo_) rt_->DrawBitmap(logo_, D2D1::RectF(kPad, 26.f, kPad + 40.f, 66.f));
        Text(L"T7PLUS", fBrand_, D2D1::RectF(kPad + 54.f, 35.f, 300.f, 62.f), Rgb(0xF2F2F4));
        Text(L"UPDATER", fBrand_, D2D1::RectF(kPad + 54.f + TextWidth(L"T7PLUS ", fBrand_) + 9.f, 35.f, 400.f, 62.f), Rgb(0x8D9098));
        for (int i = 0; i < 2; ++i) {
            const D2D1_RECT_F r = SysRect(i);
            const bool hot = hot_ == 100 + i;
            if (hot) { brush_->SetColor(i ? Rgb(0xC4161C) : Rgb(0xFFFFFF, 0.10f)); rt_->FillRectangle(r, brush_); }
            brush_->SetColor(hot ? Rgb(0xFFFFFF) : Rgb(0xA6A9B0));
            const float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
            if (i) {
                rt_->DrawLine({cx - 5, cy - 5}, {cx + 5, cy + 5}, brush_, 1.3f);
                rt_->DrawLine({cx - 5, cy + 5}, {cx + 5, cy - 5}, brush_, 1.3f);
            } else {
                rt_->DrawLine({cx - 5, cy}, {cx + 5, cy}, brush_, 1.3f);
            }
        }

        DrawTabs();

        // Everything below the tabs moves down together
        rt_->SetTransform(D2D1::Matrix3x2F::Translation(0.f, top_));
        // Headline + line under it
        Text(Headline(), fHead_, D2D1::RectF(kPad, 108.f, kW - kPad, 154.f), Rgb(0xFFFFFF));
        Text(Line(), fBody_, D2D1::RectF(kPad, 160.f, kW - kPad, screen_ == Screen::Failed ? 330.f : 210.f), Rgb(0xC9CBD1));

        if (screen_ == Screen::Working || screen_ == Screen::Checking || screen_ == Screen::GameRunning) DrawBar();
        if (screen_ == Screen::History) DrawHistory(); else DrawNotes();

        for (size_t i = 0; i < buttons_.size(); ++i) DrawButton(buttons_[i], focus_ == static_cast<int>(i));
        Text(Footer(), fSmall_, D2D1::RectF(kPad, 438.f, kW - kPad, 458.f), Rgb(0x9A9DA5));
        rt_->SetTransform(D2D1::Matrix3x2F::Identity());

        brush_->SetColor(Rgb(0xFFFFFF, 0.10f));
        rt_->DrawRectangle(D2D1::RectF(0.5f, 0.5f, kW - 0.5f, kH + top_ - 0.5f), brush_, 1.f);
        if (rt_->EndDraw() == static_cast<HRESULT>(D2DERR_RECREATE_TARGET)) { DropTarget(); InvalidateRect(hwnd_, nullptr, FALSE); }
    }

    D2D1_RECT_F TabRect(int i) const {
        const float w[2] = {150.f, 170.f}, l = kPad + (i ? w[0] - 4.f : 0.f);
        return D2D1::RectF(l, kTabTop, l + w[i], kTabTop + kTabH);
    }
    void DrawTabs() {
        if (screen_ == Screen::WrongFolder || SelfPage()) return;
        const float dim = TabsOn() ? 1.f : 0.45f;
        for (int i = 0; i < 2; ++i) {
            const bool on = tab_ == i, hot = hot_ == 200 + i;
            D2D1_COLOR_F fill = on ? Rgb(i ? kAmber : kRed) : Rgb(0xFFFFFF, hot ? 0.13f : 0.05f);
            Slanted(TabRect(i), 8.f, fill, {}, 0);
            D2D1_RECT_F r = TabRect(i);
            r.top += 1.f;
            Text(i ? L"PRE-RELEASE" : L"OFFICIAL", fBtn_, r, on ? (i ? Rgb(kInk) : Rgb(0xFFFFFF)) : Rgb(hot ? 0xFFFFFF : 0xA6A9B0, dim));
        }
        brush_->SetColor(Rgb(Pre() ? kAmber : kRed));
        rt_->FillRectangle(D2D1::RectF(kPad, kTabTop + kTabH, kW - kPad, kTabTop + kTabH + 2.f), brush_);
    }

    void DrawBar() {
        const D2D1_RECT_F r = D2D1::RectF(kPad, 236.f, kW - kPad, 250.f);
        const float lean = 5.f, w = r.right - r.left;
        Slanted(r, lean, Rgb(0xFFFFFF, 0.09f), {}, 0);
        const bool known = screen_ == Screen::Working && (total_ > 0 || stage_ != Stage::Download);
        if (known) {
            if (bar_ > 0.004f) Slanted(D2D1::RectF(r.left, r.top, r.left + std::max(2 * lean + 2, w * bar_), r.bottom), lean, Rgb(Amber() ? kAmber : 0xD81E26), {}, 0);
            Text(std::to_wstring(static_cast<int>(bar_ * 100.f + 0.5f)) + L"%", fLabel_, D2D1::RectF(kPad, 260.f, 200.f, 280.f), Rgb(0xC9CBD1));
        } else {
            // Unknown length: a piece that sweeps across
            const float seg = w * 0.24f, p = std::fmod(time_ * 0.55f, 1.f) * (w + seg) - seg;
            const float a = std::max(r.left, r.left + p), b = std::min(r.right, r.left + p + seg);
            if (b - a > 2 * lean) Slanted(D2D1::RectF(a, r.top, b, r.bottom), lean, Rgb(Amber() ? kAmber : 0xD81E26), {}, 0);
        }
    }

    // Release notes as a list: one bullet per line of the text, wrapped lines lined up behind it, and a short "Label:" at the
    // start in bold white. Returns the height; draw = false only measures.
    float NoteList(const std::wstring& text, float x, float y, float w, bool draw) {
        constexpr float kIndent = 15.f, kGap = 6.f;
        const float y0 = y;
        for (size_t at = 0; at <= text.size();) {
            size_t end = text.find(L'\n', at);
            if (end == std::wstring::npos) end = text.size();
            std::wstring line = text.substr(at, end - at);
            at = end + 1;
            if (!line.empty() && line.back() == L'\r') line.pop_back();
            if (line.size() > 2 && (line[0] == L'\x2022' || line[0] == L'-') && line[1] == L' ') line.erase(0, 2);   // bullet typed in the text
            if (line.empty()) continue;
            auto* l = Layout(line, fNotes_, w - kIndent, 10000.f);
            if (!l) continue;
            if (y > y0) y += kGap;
            const size_t colon = line.find(L": ");
            const bool label = colon != std::wstring::npos && colon <= 30 && line.find_first_of(L".,(\"") > colon;
            if (label) l->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, {0, static_cast<UINT32>(colon + 1)});
            if (draw) {
                brush_->SetColor(Rgb(Amber() ? kAmber : 0xE8474E));
                rt_->FillEllipse(D2D1::Ellipse({x + 3.f, y + 11.f}, 2.4f, 2.4f), brush_);
                ID2D1SolidColorBrush* white = nullptr;
                if (label && SUCCEEDED(rt_->CreateSolidColorBrush(Rgb(0xFFFFFF), &white))) l->SetDrawingEffect(white, {0, static_cast<UINT32>(colon + 1)});
                brush_->SetColor(Rgb(0xC9CBD1));
                rt_->DrawTextLayout({x + kIndent, y}, l, brush_);
                Release(white);
            }
            DWRITE_TEXT_METRICS m{};
            l->GetMetrics(&m);
            y += m.height;
            l->Release();
        }
        return y - y0;
    }

    void DrawNotes() {
        const std::wstring n = Notes();
        maxScroll_ = 0.f;
        if (n.empty()) return;
        const float dy = NotesShift();
        const float top = kNotesTop + dy, bottom = kNotesBottom + dy;
        Text(Amber() ? L"IN THIS PRE-RELEASE" : L"WHAT'S NEW", fLabel_, D2D1::RectF(kPad, 206.f + dy, 300.f, 224.f + dy), Rgb(Amber() ? kAmber : 0xE8474E));
        const float textW = kW - 2 * kPad - 16.f, height = NoteList(n, kPad, 0.f, textW, false);
        const float view = bottom - top;
        maxScroll_ = std::max(0.f, height - view);
        scroll_ = std::clamp(scroll_, 0.f, maxScroll_);
        rt_->PushAxisAlignedClip(D2D1::RectF(kPad, top, kW - kPad, bottom), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        NoteList(n, kPad, top - scroll_, textW, true);
        rt_->PopAxisAlignedClip();
        if (maxScroll_ > 0) {
            const float h = std::max(20.f, view * view / height), y = top + (view - h) * (scroll_ / maxScroll_);
            brush_->SetColor(Rgb(0xFFFFFF, 0.28f));
            rt_->FillRectangle(D2D1::RectF(kW - kPad - 4.f, y, kW - kPad, y + h), brush_);
        }
    }

    static std::wstring NiceDate(const std::string& d) {      // 2026-12-29 -> 29 Dec 2026
        static const wchar_t* const kMonths[] = {L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun", L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"};
        int y = 0, m = 0, day = 0;
        if (sscanf_s(d.c_str(), "%d-%d-%d", &y, &m, &day) != 3 || m < 1 || m > 12) return Utf8ToWide(d);
        return std::to_wstring(day) + L" " + kMonths[m - 1] + L" " + std::to_wstring(y);
    }
    void DrawHistory() {
        const float view = kHistBottom - kHistTop, textW = kW - 2 * kPad - 16.f;
        float y = kHistTop - scroll_;
        rt_->PushAxisAlignedClip(D2D1::RectF(kPad, kHistTop, kW - kPad, kHistBottom), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        bool first = true;
        for (const auto& e : M().history) {
            if (!first) {
                brush_->SetColor(Rgb(0xFFFFFF, 0.10f));
                rt_->FillRectangle(D2D1::RectF(kPad, y + 12.f, kPad + textW, y + 13.f), brush_);
                y += 25.f;
            }
            first = false;
            const std::wstring name = DisplayVersion(e.version);
            const float nameW = TextWidth(name, fVer_);
            Text(name, fVer_, D2D1::RectF(kPad, y, kPad + textW, y + 24.f), Rgb(Pre() ? kAmber : 0xE8474E));
            std::wstring side = NiceDate(e.date);
            if (e.version == ctx_.localVersion) side += side.empty() ? L"Installed" : L"   \x2022   Installed";
            Text(side, fSmall_, D2D1::RectF(kPad + nameW + 12.f, y + 3.f, kPad + textW, y + 22.f), Rgb(0x9A9DA5));
            y += 25.f;
            y += NoteList(Utf8ToWide(e.notes), kPad, y, textW, true);
        }
        rt_->PopAxisAlignedClip();
        const float height = y + scroll_ - kHistTop;
        maxScroll_ = std::max(0.f, height - view);
        if (scroll_ > maxScroll_) { scroll_ = maxScroll_; InvalidateRect(hwnd_, nullptr, FALSE); }
        if (maxScroll_ > 0) {
            const float h = std::max(20.f, view * view / height), sy = kHistTop + (view - h) * (scroll_ / maxScroll_);
            brush_->SetColor(Rgb(0xFFFFFF, 0.28f));
            rt_->FillRectangle(D2D1::RectF(kW - kPad - 4.f, sy, kW - kPad, sy + h), brush_);
        }
    }

    bool Disabled(const Button& b) const {
        return screen_ == Screen::Working && b.act == Act::Cancel && (installing_ || cancel_);
    }

    void DrawCheckbox(const Button& b, bool focus) {
        const D2D1_RECT_F box = D2D1::RectF(b.rc.left + 0.5f, b.rc.top + 4.5f, b.rc.left + 16.5f, b.rc.top + 20.5f);
        brush_->SetColor(checkOn_ ? Rgb(Pre() ? kAmber : kRed) : Rgb(0xFFFFFF, 0.05f + 0.08f * b.hover));
        rt_->FillRectangle(box, brush_);
        brush_->SetColor(checkOn_ ? Rgb(Pre() ? 0xF5BC4A : 0xE5323A) : Rgb(0x8D9098));
        rt_->DrawRectangle(box, brush_, 1.2f);
        if (checkOn_) {
            brush_->SetColor(Rgb(Pre() ? kInk : 0xFFFFFF));
            rt_->DrawLine({box.left + 3.5f, box.top + 8.f}, {box.left + 6.8f, box.top + 11.5f}, brush_, 1.8f);
            rt_->DrawLine({box.left + 6.4f, box.top + 11.5f}, {box.left + 12.5f, box.top + 4.5f}, brush_, 1.8f);
        }
        Text(b.text, fNotes_, D2D1::RectF(b.rc.left + 26.f, b.rc.top + 1.f, kW - kPad, b.rc.bottom), b.hover > 0.5f ? Rgb(0xFFFFFF) : Rgb(0xC9CBD1));
        if (focus) {
            brush_->SetColor(Rgb(0xFFFFFF, 0.9f));
            rt_->DrawRectangle(D2D1::RectF(b.rc.left - 4.f, b.rc.top, b.rc.right + 6.f, b.rc.bottom + 1.f), brush_, 1.4f);
        }
    }

    void DrawButton(const Button& b, bool focus) {
        if (b.act == Act::ToggleCheck) { DrawCheckbox(b, focus); return; }
        const float h = b.hover;
        const float dim = Disabled(b) ? 0.35f : 1.f;
        auto mix = [](uint32_t a, uint32_t c, float t) {
            auto ch = [&](int s) { return (((a >> s) & 255) * (1 - t) + ((c >> s) & 255) * t) / 255.f; };
            return D2D1::ColorF(ch(16), ch(8), ch(0), 1.f);
        };
        D2D1_COLOR_F fill = b.primary ? mix(0xC4161C, 0xE5323A, h) : Rgb(0xFFFFFF, 0.04f + 0.09f * h);
        D2D1_COLOR_F line = b.primary ? mix(0xE5323A, 0xFF7A80, h) : mix(0x6B6E77, 0xD5D7DC, h);
        if (b.primary && Amber()) { fill = mix(kAmber, 0xFFC145, h); line = mix(0xF5BC4A, 0xFFDC96, h); }
        if (!b.primary && b.act == Act::Official) { fill = Rgb(kRed, 0.22f + 0.45f * h); line = mix(0xE5323A, 0xFF7A80, h); }
        fill.a *= dim;
        line.a *= dim;
        const float lean = b.tiny ? 6.f : kSlant;
        Slanted(b.rc, lean, fill, line, b.tiny ? 1.f : 1.2f);
        if (focus) {
            const D2D1_RECT_F o = D2D1::RectF(b.rc.left - 5, b.rc.top - 4, b.rc.right + 5, b.rc.bottom + 4);
            Slanted(o, lean + 2, {}, Rgb(0xFFFFFF, 0.9f), 1.4f);
        }
        D2D1_RECT_F t = b.rc;
        t.top += 1.f;
        Text(b.text, b.tiny ? fTiny_ : fBtn_, t, Rgb(b.primary && Amber() ? kInk : 0xFFFFFF, dim));
    }

    D2D1_RECT_F SysRect(int i) const { const float l = kW - 1.f - 46.f * (2 - i); return D2D1::RectF(l, 1.f, l + 46.f, 35.f); }

    // ---- animation (the timer only runs while something moves) ------------------------------------------------------
    void Animate() {
        if (!animating_) { animating_ = true; last_ = GetTickCount64(); SetTimer(hwnd_, kAnimTimer, 15, nullptr); }
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
    void Tick() {
        const uint64_t now = GetTickCount64();
        const float dt = std::min(0.05f, (now - last_) / 1000.f);
        last_ = now;
        time_ += dt;
        bool more = screen_ == Screen::Working || screen_ == Screen::Checking || screen_ == Screen::GameRunning;
        for (size_t i = 0; i < buttons_.size(); ++i) {
            const float want = hot_ == static_cast<int>(i) && !Disabled(buttons_[i]) ? 1.f : 0.f;
            float& h = buttons_[i].hover;
            h += (want - h) * std::min(1.f, dt * 16.f);
            if (std::fabs(want - h) < 0.01f) h = want; else more = true;
        }
        if (screen_ == Screen::Working) {
            float want = 0.f;
            switch (stage_.load()) {
            case Stage::Download: want = total_ ? 0.85f * done_ / total_ : 0.f; break;
            case Stage::Verify:   want = 0.88f; break;
            case Stage::Backup:   want = 0.92f; break;
            case Stage::Install:  want = 0.94f + (total_ ? 0.06f * done_ / total_ : 0.f); break;
            }
            if (!preview_) bar_ += (want - bar_) * std::min(1.f, dt * 12.f);
        }
        if (!more) { KillTimer(hwnd_, kAnimTimer); animating_ = false; }
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    // ---- input ----------------------------------------------------------------------------------------------------
    int HitTest(float x, float y) const {
        for (int i = 0; i < 2; ++i) if (Inside(SysRect(i), x, y)) return 100 + i;
        if (TabsOn()) for (int i = 0; i < 2; ++i) if (Inside(TabRect(i), x, y)) return 200 + i;
        y -= top_;
        for (size_t i = 0; i < buttons_.size(); ++i) if (Inside(buttons_[i].rc, x, y) && !Disabled(buttons_[i])) return static_cast<int>(i);
        return -1;
    }
    void SetHot(int h) { if (h != hot_) { hot_ = h; Animate(); } }
    void Click(int h) {
        if (h == 100) Do(Act::Minimize);
        else if (h == 101) Do(Act::X);
        else if (h == 200 || h == 201) SwitchTab(h - 200);
        else if (h >= 0 && h < static_cast<int>(buttons_.size()) && !Disabled(buttons_[h])) Do(buttons_[h].act);
    }

    static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
        if (m == WM_NCCREATE) {
            auto* self = static_cast<Window*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
            self->hwnd_ = h;
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        auto* self = reinterpret_cast<Window*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        return self ? self->Handle(m, w, l) : DefWindowProcW(h, m, w, l);
    }

    LRESULT Handle(UINT m, WPARAM w, LPARAM l) {
        const float mx = GET_X_LPARAM(l) / scale_, my = GET_Y_LPARAM(l) / scale_;
        switch (m) {
        case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(hwnd_, &ps); Paint(); EndPaint(hwnd_, &ps); return 0; }
        case WM_ERASEBKGND: return 1;
        case WM_SIZE: if (rt_) rt_->Resize(D2D1::SizeU(LOWORD(l), HIWORD(l))); return 0;
        case WM_DPICHANGED: {
            scale_ = HIWORD(w) / 96.f;
            DropTarget();
            const RECT* r = reinterpret_cast<RECT*>(l);
            SetWindowPos(hwnd_, nullptr, r->left, r->top, Px(kW), Px(kH + top_), SWP_NOZORDER | SWP_NOACTIVATE);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        case WM_NCHITTEST: {   // the header drags the window
            POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            ScreenToClient(hwnd_, &p);
            const float x = p.x / scale_, y = p.y / scale_;
            return y < 80.f && HitTest(x, y) < 0 ? HTCAPTION : HTCLIENT;
        }
        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, hwnd_, 0};
            TrackMouseEvent(&t);
            SetHot(HitTest(mx, my));
            return 0;
        }
        case WM_MOUSELEAVE: SetHot(-1); return 0;
        case WM_LBUTTONDOWN: down_ = HitTest(mx, my); focus_ = -1; SetCapture(hwnd_); return 0;
        case WM_LBUTTONUP: {
            ReleaseCapture();
            const int h = HitTest(mx, my);
            const int d = down_;
            down_ = -1;
            if (h >= 0 && h == d) Click(h);
            return 0;
        }
        case WM_MOUSEWHEEL:
            scroll_ = std::clamp(scroll_ - GET_WHEEL_DELTA_WPARAM(w) / 120.f * 42.f, 0.f, maxScroll_);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(l) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, (hot_ >= 0 && hot_ < 100) || hot_ >= 200 ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;
        case WM_KEYDOWN: {
            const int n = static_cast<int>(buttons_.size());
            if (w == VK_TAB && GetKeyState(VK_CONTROL) < 0) { SwitchTab(1 - tab_); return 0; }
            if (n && (w == VK_TAB || w == VK_RIGHT || w == VK_LEFT)) {
                const bool back = w == VK_LEFT || (w == VK_TAB && GetKeyState(VK_SHIFT) < 0);
                focus_ = focus_ < 0 ? 0 : (focus_ + (back ? n - 1 : 1)) % n;
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else if ((w == VK_RETURN || w == VK_SPACE) && !(l & (1 << 30))) {
                if (focus_ >= 0) Click(focus_);
                else if (w == VK_RETURN && n && buttons_[0].primary) Click(0);
            } else if (w == VK_ESCAPE) {
                Do(screen_ == Screen::Working || screen_ == Screen::GameRunning ? Act::Cancel : Act::X);
            } else if (w == VK_UP || w == VK_DOWN || w == VK_PRIOR || w == VK_NEXT) {
                const float step = w == VK_UP || w == VK_DOWN ? 21.f : 150.f;
                scroll_ = std::clamp(scroll_ + (w == VK_UP || w == VK_PRIOR ? -step : step), 0.f, maxScroll_);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        case WM_TIMER:
            if (w == kAnimTimer) Tick();
            else if (w == kGameTimer && !preview_ && !IsGameRunning()) { KillTimer(hwnd_, kGameTimer); StartUpdate(); }
            return 0;
        case WM_APP_CHANGED: OnWorkerDone(static_cast<int>(w), l != 0); return 0;
        case WM_APP + 2: return screen_ == Screen::OnPreRelease ? 1 + Back() : 0;   // for the tests
        case WM_CLOSE: if (screen_ == Screen::History) Leave(); else Do(Act::X); return 0;
        case WM_DESTROY: DropTarget(); PostQuitMessage(0); return 0;
        }
        return DefWindowProcW(hwnd_, m, w, l);
    }

    // Dev only (--preview <name>): show one screen with example text. Nothing is downloaded or changed.
    void LoadPreview(const std::wstring& p) {
        preview_ = skipUpdater_ = true;
        ctx_.testBuild = false;
        ctx_.localVersion = "Beta v2.14.1";
        M().version = "Beta v2.14.2";
        M().notes = "New updater window.\nT7Plus can tell you about updates when it starts.";
        manOk_[0] = manOk_[1] = true;
        man_[1].version = "PlayTest 2";
        man_[1].notes = "Input lag: 1 frame removed, offline and online.\nNetcode: delay and rollback retuned to match.\nSync: players no longer drift 1 frame apart.\nLobby: shorter connection check before the first game.";
        if (p.rfind(L"hist", 0) == 0) {
            const int n = p.find(L"long") != std::wstring::npos ? 12 : 2;
            for (int t = 0; t < 2; ++t)
                for (int i = n; i >= 1; --i)
                    man_[t].history.push_back({(t ? "PlayTest v2.15." : "Beta v2.14.") + std::to_string(i), "2026-12-" + std::to_string(10 + i), "Example change one.\nExample change two with a longer description that has to wrap onto the next line, because it does not fit."});
        }
        auto pre = [&](const char* have) { tab_ = 1; if (have) { ctx_.testBuild = ctx_.preRelease = true; ctx_.localVersion = have; } GoHome(); };
        upd_.build = ctx_.updaterBuild + 1;
        upd_.notes = "Example change to the updater.";
        if (p.rfind(L"self", 0) == 0) {
            skipUpdater_ = false;
            if (p == L"selfpre") tab_ = 1;
            if (p == L"selfworking") { self_ = true; done_ = 402 * 1024; total_ = 625 * 1024; bar_ = 0.55f; Show(Screen::Working); }
            else if (p == L"selffailed") { self_ = true; error_.message = L"The download didn't finish. Nothing was changed. Check your internet connection and try again."; Show(Screen::Failed); }
            else Show(Screen::Updater);
            return;
        }
        if (p == L"pre") pre(nullptr);
        else if (p == L"histpre")  pre(nullptr);
        else if (p == L"histpre2") pre("PlayTest v2.15.2");
        else if (p == L"histoff")  { ctx_.localVersion = "Beta v2.14.2"; Show(Screen::UpToDate); }
        else if (p == L"histonpre") { ctx_.testBuild = true; ctx_.localVersion = "PlayTest 2"; ctx_.lastOfficial = "Beta v2.14.1"; GoHome(); }
        else if (p == L"histpage") { ctx_.localVersion = "Beta v2.14.2"; Show(Screen::UpToDate); OpenHistory(); }
        else if (p == L"histlong") { tab_ = 1; ctx_.testBuild = ctx_.preRelease = true; ctx_.localVersion = "PlayTest v2.15.12"; GoHome(); OpenHistory(); }
        else if (p == L"preprompt") { ctx_.prompt = true; pre("PlayTest 1"); }
        else if (p == L"preoff") { checkOn_ = false; pre("PlayTest 2"); }
        else if (p == L"preinstalled") pre("PlayTest 2");
        else if (p == L"preupdate") pre("PlayTest 1");
        else if (p == L"prenone") { manOk_[1] = false; manErr_[1].notFound = true; pre(nullptr); }
        else if (p == L"preworking") { tab_ = 1; done_ = 402 * 1024; total_ = 625 * 1024; bar_ = 0.55f; Show(Screen::Working); }
        else if (p == L"notes" || p == L"noteshist") {       // example text
            man_[1].version = "PlayTest v2.15.4";
            man_[1].notes = "Lobby: you can open Controller Setup with the pause button or from the Display menu.\n"
                "Online rematch menu: post-game lobby options priority has been fixed. Return to Lobby now correctly takes the highest priority, and returns to the lobby faster than before.\n"
                "Punish: now works after moves that have higher pushback, including electric.\n"
                "Punishment fixes: If the second action was left on punish, reloading practice would prevent the practice dummy waking up correctly. This has been fixed, and punishment dialogues have been added to give context to functionality.\n"
                "Everything from PlayTest v2.15.3 is still in.";
            man_[1].history = {{"PlayTest v2.15.4", "2026-12-30", man_[1].notes.substr(0, man_[1].notes.rfind('\n'))},
                               {"PlayTest v2.15.3", "2026-12-29", "Added version history to the updater.\nThe updater can now update itself."}};
            pre("PlayTest v2.15.3");
            if (p == L"noteshist") OpenHistory();
        } else if (p == L"longnotes") {
            for (int i = 1; i <= 14; ++i) M().notes += "\nExtra change number " + std::to_string(i) + " with a longer description that needs to wrap onto the next line to fit.";
            Show(Screen::Available);
        } else if (p == L"available") Show(Screen::Available);
        else if (p == L"install")   { ctx_.localVersion.clear(); Show(Screen::Available); }
        else if (p == L"uptodate")  { ctx_.localVersion = "Beta v2.14.2"; Show(Screen::UpToDate); }
        else if (p == L"newer")     { ctx_.localVersion = "Beta v2.14.3"; Show(Screen::UpToDate); }
        else if (p == L"prompttry") { ctx_.prompt = true; pre(nullptr); }
        else if (p == L"promptoff2") { ctx_.prompt = true; ctx_.testBuild = ctx_.preRelease = true; ctx_.localVersion = "PlayTest 1"; ctx_.lastOfficial = "Beta v2.14.2"; GoHome(); }
        else if (p == L"prompt")    { ctx_.prompt = true; Show(Screen::Available); }
        else if (p == L"promptoff") { ctx_.prompt = true; checkOn_ = false; Show(Screen::Available); }
        else if (p == L"onpreupd")  { ctx_.testBuild = true; ctx_.localVersion = "PlayTest 2"; ctx_.lastOfficial = "Beta v2.14.1"; GoHome(); }
        else if (p == L"onprenew")  { ctx_.testBuild = true; ctx_.localVersion = "PlayTest 2"; ctx_.lastOfficial.clear(); GoHome(); }
        else if (p == L"onpre")     { ctx_.lastOfficial = "Beta v2.14.2"; ctx_.testBuild = true; ctx_.localVersion = "PlayTest 2"; GoHome(); }
        else if (p == L"predone")   { ctx_.testBuild = ctx_.preRelease = true; ctx_.localVersion = "PlayTest 2"; tab_ = 1; Show(Screen::Done); }
        else if (p == L"backdone")  { wasPre_ = true; ctx_.localVersion = "Beta v2.14.2"; Show(Screen::Done); }
        else if (p == L"checking")  Show(Screen::Checking);
        else if (p == L"game")      Show(Screen::GameRunning);
        else if (p == L"working")   { done_ = 402 * 1024; total_ = 625 * 1024; bar_ = 0.55f; Show(Screen::Working); }
        else if (p == L"done")      { ctx_.localVersion = "Beta v2.14.2"; Show(Screen::Done); }
        else if (p == L"folder")    Show(Screen::WrongFolder);
        else {
            error_.message = L"Couldn't replace T7PlusLauncher.exe. Another program is using it. Close Tekken 7 and the launcher, then try again. Your old version was put back.";
            error_.detail = L"Windows error 32";
            Show(Screen::Failed);
        }
    }

    Context ctx_;
    CoreManifest man_[2], resMan_[2];          // [0] official, [1] pre-release
    Error manErr_[2], resManErr_[2];
    Screen histFrom_ = Screen::Checking;       // the page the version history was opened from
    int histTab_ = 0;
    bool manOk_[2] = {}, resManOk_[2] = {};
    int tab_ = 0, askTab_ = 0;
    bool pending_ = false, installed_ = false;
    bool firstCheck_ = true, wasPre_ = false;
    UpdaterInfo upd_;                          // the newest updater online (build 0 = none)
    bool self_ = false, updNow_ = false, skipUpdater_ = false;
    HANDLE lock_ = nullptr;
    PROCESS_INFORMATION next_{};               // the new updater, suspended until this window is gone
    float top_ = kTabSpace;                          // room for the tabs
    Error error_, resError_;
    std::mutex mx_;
    std::thread worker_;
    std::atomic<bool> cancel_{false}, installing_{false};
    std::atomic<Stage> stage_{Stage::Download};
    std::atomic<uint64_t> done_{0}, total_{0};
    bool startNow_ = false, retryUpdate_ = false, closing_ = false, preview_ = false, checkOn_ = true, animating_ = false;

    HWND hwnd_ = nullptr;
    Screen screen_ = Screen::Checking;
    std::vector<Button> buttons_;
    int hot_ = -1, down_ = -1, focus_ = -1;
    float scale_ = 1.f, bar_ = 0.f, time_ = 0.f, scroll_ = 0.f, maxScroll_ = 0.f;
    uint64_t last_ = 0;

    ID2D1Factory* d2d_ = nullptr;
    IDWriteFactory* dw_ = nullptr;
    ID2D1HwndRenderTarget* rt_ = nullptr;
    ID2D1SolidColorBrush* brush_ = nullptr;
    ID2D1LinearGradientBrush* back_[2] = {};
    ID2D1Bitmap* logo_ = nullptr;
    IDWriteTextFormat *fHead_ = nullptr, *fBrand_ = nullptr, *fBtn_ = nullptr, *fBody_ = nullptr, *fSmall_ = nullptr,
                      *fLabel_ = nullptr, *fNotes_ = nullptr;
    IDWriteTextFormat *fTiny_ = nullptr, *fVer_ = nullptr;
};

} // namespace

int RunWindow(Context ctx, bool startNow, const std::wstring& preview) {
    static Window w(std::move(ctx), startNow);   // static: a worker that is still blocked at exit never sees it destroyed
    return w.Run(preview);
}

} // namespace updater
