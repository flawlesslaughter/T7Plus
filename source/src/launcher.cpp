// T7PlusLauncher.exe: starts Tekken 7 with the mod.
//
// It creates the game process suspended, loads t7plus.dll (and any add-ons) into it, and then lets it run. No game file is
// changed, so the normal game can still be started from Steam. It also asks about a T7Plus update if an earlier check found one.
#include <windows.h>
#include <tlhelp32.h>
#include <algorithm>
#include <string>
#include <vector>

#include "update_state.h"

// Three kinds of launcher from this file: official (asks about official updates), pre-release (asks about newer
// pre-releases), and dev, the default (no update code at all).
#if defined(T7PLUS_OFFICIAL_BUILD) || defined(T7PLUS_PRERELEASE_BUILD)
#define T7PLUS_CHECKS_FOR_UPDATES
#endif

namespace {

void ShowErr(const std::wstring& msg) {
    MessageBoxW(nullptr, msg.c_str(), L"Tekken 7+ Launcher", MB_OK | MB_ICONERROR);
}

void ShowWarn(const std::wstring& msg) {
    MessageBoxW(nullptr, msg.c_str(), L"Tekken 7+ Launcher", MB_OK | MB_ICONWARNING);
}

bool AddonExportsReadyContract(const std::wstring& dllPath) {
    HMODULE hMod = LoadLibraryExW(dllPath.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!hMod) return false;
    bool hasExport = (GetProcAddress(hMod, "T7PlusAddon_GetApiVersion") != nullptr);
    FreeLibrary(hMod);
    return hasExport;
}

std::vector<std::wstring> DiscoverOptionalAddons(const std::wstring& baseDir) {
    std::vector<std::wstring> addons;
    std::wstring extraStages = baseDir + L"\\t7plus_extrastages.dll";
    DWORD attr = GetFileAttributesW(extraStages.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        addons.push_back(extraStages);
    }

    std::wstring addonsDir = baseDir + L"\\Addons";
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((addonsDir + L"\\*.dll").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        std::vector<std::wstring> folderDlls;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            folderDlls.push_back(addonsDir + L"\\" + fd.cFileName);
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
        std::sort(folderDlls.begin(), folderDlls.end());
        addons.insert(addons.end(), folderDlls.begin(), folderDlls.end());
    }
    return addons;
}

bool FileExists(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool IsProcessRunning(const wchar_t* exeName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exeName) == 0) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

bool EnsureSteamAppIdFile(const std::wstring& win64Dir) {
    std::wstring path = win64Dir + L"\\steam_appid.txt";
    if (FileExists(path)) return true;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const char appId[] = "389730";
    DWORD written = 0;
    BOOL ok = WriteFile(h, appId, sizeof(appId) - 1, &written, nullptr);
    CloseHandle(h);
    return ok && written == sizeof(appId) - 1;
}

bool InjectDll(HANDLE hProcess, const std::wstring& dllPath, std::wstring& errOut) {
    size_t bytes = (dllPath.size() + 1) * sizeof(wchar_t);
    LPVOID remoteMem = VirtualAllocEx(hProcess, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remoteMem) {
        errOut = L"VirtualAllocEx failed (error " + std::to_wstring(GetLastError()) + L").";
        return false;
    }

    if (!WriteProcessMemory(hProcess, remoteMem, dllPath.c_str(), bytes, nullptr)) {
        errOut = L"WriteProcessMemory failed (error " + std::to_wstring(GetLastError()) + L").";
        VirtualFreeEx(hProcess, remoteMem, 0, MEM_RELEASE);
        return false;
    }

    HMODULE hKernel32 = GetModuleHandleW(L"kernel32.dll");
    auto pLoadLibraryW = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(hKernel32, "LoadLibraryW"));
    if (!pLoadLibraryW) {
        errOut = L"Could not resolve kernel32!LoadLibraryW.";
        VirtualFreeEx(hProcess, remoteMem, 0, MEM_RELEASE);
        return false;
    }

    HANDLE hThread = CreateRemoteThread(hProcess, nullptr, 0, pLoadLibraryW, remoteMem, 0, nullptr);
    if (!hThread) {
        errOut = L"CreateRemoteThread failed (error " + std::to_wstring(GetLastError()) + L").";
        VirtualFreeEx(hProcess, remoteMem, 0, MEM_RELEASE);
        return false;
    }

    DWORD waitRes = WaitForSingleObject(hThread, 15000);
    DWORD exitCode = 0;
    GetExitCodeThread(hThread, &exitCode);
    CloseHandle(hThread);
    VirtualFreeEx(hProcess, remoteMem, 0, MEM_RELEASE);

    if (waitRes != WAIT_OBJECT_0) {
        errOut = L"Timed out waiting for t7plus.dll to initialize.";
        return false;
    }
    if (exitCode == 0) {
        errOut = L"LoadLibraryW returned NULL for:\n" + dllPath;
        return false;
    }
    return true;
}

#ifdef T7PLUS_CHECKS_FOR_UPDATES
// Local answer from Windows, no traffic: is there any network connection right now?
bool HasConnection() {
#ifdef T7PLUS_TEST_OFFLINE
    return false;
#else
    HMODULE m = LoadLibraryExW(L"wininet.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) return false;
    auto fn = reinterpret_cast<BOOL(WINAPI*)(LPDWORD, DWORD)>(GetProcAddress(m, "InternetGetConnectedState"));
    DWORD flags = 0;
    return fn && fn(&flags, 0);
#endif
}

bool StartUpdater(const std::wstring& baseDir, const wchar_t* args) {
    const std::wstring exe = baseDir + L"\\T7PlusUpdater.exe";
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, baseDir.c_str(), &si, &pi)) return false;
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}
#endif
#ifdef T7PLUS_PRERELEASE_BUILD
constexpr bool kPreRelease = true;
extern "C" __declspec(dllexport) const char T7PlusPreRelease[] = T7PLUS_PRERELEASE_MARKER;
#elif defined(T7PLUS_OFFICIAL_BUILD)
constexpr bool kPreRelease = false;
#endif
#ifndef T7PLUS_OFFICIAL_BUILD
// Not an official release: T7PlusUpdater.exe never offers it official updates by itself.
extern "C" __declspec(dllexport) const char T7PlusTestBuild[] = T7PLUS_TEST_MARKER;
#endif

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR lpCmdLine, int) {
    wchar_t selfPath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
    std::wstring baseDir(selfPath);
    size_t slash = baseDir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) baseDir.resize(slash);

    std::wstring win64Dir = baseDir + L"\\TekkenGame\\Binaries\\Win64";
    std::wstring gameExe  = win64Dir + L"\\TekkenGame-Win64-Shipping.exe";
    std::wstring modDll   = baseDir + L"\\t7plus.dll";

    if (!FileExists(gameExe)) {
        ShowErr(L"Could not find Tekken 7 executable:\n" + gameExe);
        return 1;
    }
    if (!FileExists(modDll)) {
        ShowErr(L"Could not find Tekken 7+ mod DLL:\n" + modDll);
        return 1;
    }

    std::wstring gameArgs = lpCmdLine ? lpCmdLine : L"";
    const std::wstring kNoPrompt = L"--no-update-prompt";   // the updater hands back to us with this
    const bool noPrompt = gameArgs.compare(0, kNoPrompt.size(), kNoPrompt) == 0;
    if (noPrompt) gameArgs.erase(0, std::min(gameArgs.size(), kNoPrompt.size() + 1));

#ifdef T7PLUS_CHECKS_FOR_UPDATES
    const bool mayCheck = FileExists(baseDir + L"\\T7PlusUpdater.exe") && update_state::CheckOnLaunch(baseDir, kPreRelease) && HasConnection();
    // An earlier check found an update: ask before the game starts. We exit so that this exe can be replaced;
    // the updater starts us again, with the same arguments, whatever the answer is.
    if (mayCheck && !noPrompt && update_state::UpdateKnown(baseDir, kPreRelease) && !IsProcessRunning(L"TekkenGame-Win64-Shipping.exe")) {
        SetEnvironmentVariableW(L"T7PLUS_LAUNCH_ARGS", gameArgs.c_str());
        if (StartUpdater(baseDir, L"--prompt")) return 0;
    }
#endif

    if (!IsProcessRunning(L"steam.exe")) {
        int res = MessageBoxW(
            nullptr,
            L"Steam does not appear to be running.\n\n"
            L"Tekken 7+ needs Steam running for Ranked, Quickmatch, Lobbies, and Steam Input.\n"
            L"Continue launching anyway?",
            L"Tekken 7+ Launcher",
            MB_YESNO | MB_ICONWARNING
        );
        if (res != IDYES) return 0;
    }

    // Ensure Steamworks connects directly to AppID 389730 without restarting into the vanilla Steam folder
    EnsureSteamAppIdFile(win64Dir);
    SetEnvironmentVariableW(L"SteamAppId", L"389730");
    SetEnvironmentVariableW(L"SteamGameId", L"389730");

    std::wstring cmdLine = L"\"" + gameExe + L"\"";
    if (!gameArgs.empty()) {
        cmdLine += L" ";
        cmdLine += gameArgs;
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    BOOL ok = CreateProcessW(
        gameExe.c_str(),
        cmdLine.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_SUSPENDED,
        nullptr,
        win64Dir.c_str(),
        &si,
        &pi
    );
    if (!ok) {
        ShowErr(L"Failed to start TekkenGame-Win64-Shipping.exe (error " + std::to_wstring(GetLastError()) + L").");
        return 1;
    }

    std::wstring injectErr;
    if (!InjectDll(pi.hProcess, modDll, injectErr)) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        ShowErr(L"Failed to load t7plus.dll:\n" + injectErr);
        return 1;
    }

    // Inject optional add-on DLLs (e.g. t7plus_extrastages.dll, Addons\*.dll) while the game
    // is still suspended, so hooks that are needed early (pak mounting, etc.) are in place before main().
    const auto optionalAddons = DiscoverOptionalAddons(baseDir);
    if (!optionalAddons.empty()) {
        std::wstring readyEventName = L"Local\\T7PlusAddonReady_" + std::to_wstring(pi.dwProcessId);
        HANDLE hReadyEvent = CreateEventW(nullptr, FALSE, FALSE, readyEventName.c_str());

        for (const auto& addonPath : optionalAddons) {
            bool waitReady = (hReadyEvent != nullptr) && AddonExportsReadyContract(addonPath);
            if (waitReady) ResetEvent(hReadyEvent);

            std::wstring addonErr;
            if (!InjectDll(pi.hProcess, addonPath, addonErr)) {
                ShowWarn(L"Optional Tekken 7+ add-on failed to load:\n" + addonPath + L"\n\n" + addonErr +
                         L"\n\nTekken 7+ will continue launching without this add-on.");
                continue;
            }

            if (waitReady) {
                WaitForSingleObject(hReadyEvent, 3000);
            }
        }

        if (hReadyEvent) CloseHandle(hReadyEvent);
    }

    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

#ifdef T7PLUS_CHECKS_FOR_UPDATES
    // The game is already running: look for an update in the background, for the next start.
    if (mayCheck) StartUpdater(baseDir, L"--check-only --no-pause --background");
#endif
    return 0;
}
