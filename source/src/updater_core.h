#pragma once
// Updater work (network, checksum, backup, install) kept apart from the window (updater_ui.cpp).
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace updater {

struct HistoryEntry {          // one published version, newest first
    std::string version;
    std::string date;          // 2026-12-29
    std::string notes;
};

struct UpdaterInfo {           // a newer updater on its own, without a new T7Plus
    int build = 0;             // 0 = none offered
    std::string notes;
    std::string url;
    std::string sha256;
};

struct CoreManifest {
    std::string version;
    std::string date;
    std::string notes;
    std::string url;
    std::string sha256;
    std::vector<HistoryEntry> history;   // optional "history" list next to "core"; older updaters skip it
    UpdaterInfo updater;                 // optional "updater" section; older updaters skip it
};

struct Context {
    std::filesystem::path selfExe;
    std::filesystem::path installDir;
    std::wstring manifestUrl;
    std::wstring preManifestUrl; // pre-releases
    std::string  localVersion;   // empty = unknown / not installed
    std::string  lastOfficial;   // the official version this folder has, or had before a pre-release. Empty = never had one
    bool testBuild = false;      // a T7Plus test build: never offered updates, only a way back to the official release
    bool preRelease = false;     // a published pre-release: checks for newer pre-releases
    bool playTest1 = false;      // PlayTest 1 came without any marker: recognised by its dll
    int  updaterBuild = 1;       // the updater in this folder
    std::wstring restartArgs;    // for starting the new updater after it replaced this one
    bool prompt = false;         // opened by the launcher: closing the window starts the game
    std::wstring launchArgs;     // what the launcher was started with
};

struct Error {
    std::wstring message;        // plain language
    std::wstring detail;         // technical, shown small
    bool cancelled = false;
    bool notFound = false;       // the server answered, but there is nothing there
};

enum class Stage { Download, Verify, Backup, Install };
// Return false to cancel (only honoured before Stage::Install).
using ProgressFn = std::function<bool(Stage stage, uint64_t done, uint64_t total)>;

std::wstring Utf8ToWide(const std::string& s);
std::string  WideToUtf8(const std::wstring& w);
std::wstring DisplayVersion(const std::string& v);
int  CompareVersions(const std::string& a, const std::string& b);

void RefreshLocalVersion(Context& ctx);
std::wstring ResolveManifestUrl(const std::filesystem::path& installDir, const std::wstring& cliUrl);
bool IsGameFolder(const std::filesystem::path& installDir);
bool IsGameRunning();
bool FetchManifest(const std::wstring& url, const std::function<bool()>& keepGoing, CoreManifest& out, Error& err);
// preRelease = which kind the caller asked for; a download of the other kind is refused.
bool ApplyUpdate(const Context& ctx, const CoreManifest& manifest, bool preRelease, const ProgressFn& progress, Error& err);

// Replaces only T7PlusUpdater.exe. T7Plus itself is not touched.
bool ApplyUpdaterUpdate(const Context& ctx, const UpdaterInfo& info, const ProgressFn& progress, Error& err);

// The window. startNow = begin updating without waiting for a click.
int RunWindow(Context ctx, bool startNow, const std::wstring& preview);

} // namespace updater
