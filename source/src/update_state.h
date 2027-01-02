#pragma once
// Shared by T7PlusLauncher.exe (official builds) and T7PlusUpdater.exe: "is an update known, and may we ask?"
// The launcher never goes online itself. It only reads what an earlier background check found.
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace update_state {

// Text inside every launcher that is NOT an official release build. The updater looks for it.
#define T7PLUS_TEST_MARKER "T7PLUS_TEST_BUILD_NEVER_AUTO_UPDATE"
// Published pre-releases carry this one as well: they check for newer pre-releases (never for official ones).
#define T7PLUS_PRERELEASE_MARKER "T7PLUS_PRE_RELEASE_CHECKS_FOR_PRE_RELEASES"

// "Beta v2.14.1" / "v2.14.1" / "2.14.1" -> {2, 14, 1}
inline std::vector<int> ParseVersion(const std::string& v) {
    std::vector<int> parts;
    size_t i = 0;
    while (i < v.size() && !std::isdigit(static_cast<unsigned char>(v[i]))) ++i;
    while (i < v.size() && std::isdigit(static_cast<unsigned char>(v[i]))) {
        int n = 0;
        for (; i < v.size() && std::isdigit(static_cast<unsigned char>(v[i])); ++i) n = std::min(n * 10 + (v[i] - '0'), 1000000);
        parts.push_back(n);
        if (i + 1 < v.size() && v[i] == '.') ++i; else break;
    }
    return parts;
}

// "Pre-release v2.15.1", or the older names "PlayTest 1" / "PlayTest 2"
inline bool IsPreReleaseName(const std::string& v) {
    return v.find("Pre-release") != std::string::npos || v.find("PlayTest") != std::string::npos;
}

// -1 if a < b, 0 if equal, 1 if a > b
inline int Compare(const std::string& a, const std::string& b) {
    auto pa = ParseVersion(a), pb = ParseVersion(b);
    pa.resize(std::max(pa.size(), pb.size()));
    pb.resize(pa.size());
    return pa < pb ? -1 : pa > pb ? 1 : 0;
}

inline std::string FirstLine(const std::wstring& path) {
    std::ifstream f(path);
    std::string s;
    std::getline(f, s);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s.substr(0, 64);
}
inline std::string InstalledVersion(const std::wstring& dir) { return FirstLine(dir + L"\\t7plus_version.txt"); }

inline std::wstring CacheDir() {
    wchar_t b[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", b, MAX_PATH);
    return n && n < MAX_PATH ? std::wstring(b) + L"\\T7Plus" : std::wstring();
}
inline const wchar_t* LatestFile(bool pre) { return pre ? L"\\latest_prerelease.txt" : L"\\latest_version.txt"; }
inline std::string KnownLatest(bool pre = false) {
    const std::wstring d = CacheDir();
    return d.empty() ? std::string() : FirstLine(d + LatestFile(pre));
}
inline void SaveLatest(const std::string& v, bool pre = false) {
    const std::wstring d = CacheDir();
    if (d.empty() || v == KnownLatest(pre)) return;
    CreateDirectoryW(d.c_str(), nullptr);
    std::ofstream(d + LatestFile(pre), std::ios::trunc) << v << "\n";
}

// The newest updater seen online (its own number, see updater_build.h). Kept so the launcher's question can start with it.
inline int KnownUpdater() {
    const std::wstring d = CacheDir();
    return d.empty() ? 0 : atoi(FirstLine(d + L"\\latest_updater.txt").c_str());
}
inline void SaveUpdater(int build) {
    const std::wstring d = CacheDir();
    if (d.empty() || build == KnownUpdater()) return;
    CreateDirectoryW(d.c_str(), nullptr);
    std::ofstream(d + L"\\latest_updater.txt", std::ios::trunc) << build << "\n";
}

// The last OFFICIAL version each game folder had, so a pre-release can say "install", "reinstall" or "reinstall + update".
// Kept in last_official.ini next to the cache, one line per folder (the key is a hash of its path).
inline std::wstring FolderKey(std::wstring dir) {
    CharLowerBuffW(dir.data(), static_cast<DWORD>(dir.size()));
    unsigned long long h = 14695981039346656037ull;
    for (wchar_t c : dir) h = (h ^ (c == L'/' ? L'\\' : c)) * 1099511628211ull;
    wchar_t b[20];
    swprintf_s(b, L"%016llx", h);
    return b;
}
inline std::string LastOfficial(const std::wstring& dir) {
    const std::wstring d = CacheDir();
    if (d.empty()) return {};
    wchar_t b[64] = {};
    GetPrivateProfileStringW(L"LastOfficial", FolderKey(dir).c_str(), L"", b, 64, (d + L"\\last_official.ini").c_str());
    std::string s;
    for (const wchar_t* p = b; *p; ++p) s += *p < 128 ? static_cast<char>(*p) : '?';
    return s;
}
inline void SaveLastOfficial(const std::wstring& dir, const std::string& v) {
    const std::wstring d = CacheDir();
    if (d.empty() || ParseVersion(v).empty() || v == LastOfficial(dir)) return;
    CreateDirectoryW(d.c_str(), nullptr);
    WritePrivateProfileStringW(L"LastOfficial", FolderKey(dir).c_str(), std::wstring(v.begin(), v.end()).c_str(), (d + L"\\last_official.ini").c_str());
}

// t7plus.ini [Updater] CheckOnLaunch / CheckPreReleasesOnLaunch (default on)
inline const wchar_t* CheckKey(bool pre) { return pre ? L"CheckPreReleasesOnLaunch" : L"CheckOnLaunch"; }
inline bool CheckOnLaunch(const std::wstring& dir, bool pre = false) {
    return GetPrivateProfileIntW(L"Updater", CheckKey(pre), 1, (dir + L"\\t7plus.ini").c_str()) != 0;
}
inline void SetCheckOnLaunch(const std::wstring& dir, bool on, bool pre = false) {
    WritePrivateProfileStringW(L"Updater", CheckKey(pre), on ? L"1" : L"0", (dir + L"\\t7plus.ini").c_str());
}

// A known update for an install of that kind. Without a version file nothing is assumed.
inline bool UpdateKnown(const std::wstring& dir, bool pre = false) {
    const std::string have = InstalledVersion(dir), latest = KnownLatest(pre);
    if (pre && !IsPreReleaseName(have)) return false;
    return !ParseVersion(have).empty() && !ParseVersion(latest).empty() && Compare(have, latest) < 0;
}

inline bool LauncherHas(const std::wstring& dir, const std::string& m) {
    std::ifstream f(dir + L"\\T7PlusLauncher.exe", std::ios::binary);
    const std::string b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return b.find(m) != std::string::npos;
}
inline bool IsTestBuild(const std::wstring& dir) { return LauncherHas(dir, T7PLUS_TEST_MARKER); }         // dev builds and pre-releases
inline bool IsPreRelease(const std::wstring& dir) { return LauncherHas(dir, T7PLUS_PRERELEASE_MARKER); }  // published pre-releases only

} // namespace update_state
