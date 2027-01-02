// T7PlusUpdater.exe, everything except the window (updater_ui.cpp): reading the manifest, downloading, checking, installing.
//
// An update is downloaded to a temporary folder and its SHA-256 is checked before anything in the game folder is touched. Then
// the current files are backed up and swapped. If one file fails, all of them are put back. Only the files in
// kAllowedCoreFiles can ever be written: never the settings, saves or Tekken's own files.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <tlhelp32.h>

#include "t7plus_version.h"
#include "updater_build.h"
#include "updater_config.h"
#include "updater_core.h"
#include "update_state.h"
#include <miniz.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")

namespace fs = std::filesystem;
using updater::CoreManifest;

namespace {

// Allowed core files that the updater may ever write into the Tekken 7+ directory.
// User config (t7plus.ini), logs, saves, ExtraStages, and vanilla TekkenGame binaries are never touched.
const wchar_t* kAllowedCoreFiles[] = {
    L"t7plus.dll",
    L"T7PlusLauncher.exe",
    L"T7PlusUpdater.exe",
    L"t7plus_version.txt",
};

bool EqualsIgnoreCaseW(const std::wstring& a, const std::wstring& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    }
    return true;
}

bool EqualsIgnoreCaseA(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool IsAllowedCoreFile(const std::wstring& filename) {
    for (const wchar_t* allowed : kAllowedCoreFiles) {
        if (EqualsIgnoreCaseW(filename, allowed)) return true;
    }
    return false;
}

} // namespace
namespace updater {
std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}
}
using updater::Utf8ToWide;
namespace {

} // namespace
namespace updater {
std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}
}
using updater::WideToUtf8;
namespace {

std::string Trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::wstring TrimW(const std::wstring& s) {
    size_t a = 0;
    while (a < s.size() && std::iswspace(s[a])) ++a;
    size_t b = s.size();
    while (b > a && std::iswspace(s[b - 1])) --b;
    return s.substr(a, b - a);
}

// Returns -1 if a < b, 0 if a == b, +1 if a > b
} // namespace
int updater::CompareVersions(const std::string& a, const std::string& b) { return update_state::Compare(a, b); }
namespace {

// The updater's own number, readable from the file itself: a download can be checked before it replaces anything.
const char kBuildTag[] = "T7PLUS_UPDATER_BUILD=" T7PLUS_UPDATER_BUILD ";";
int BuildIn(const std::string& bytes) {
    const std::string tag = "T7PLUS_UPDATER_BUILD=";
    for (size_t i = bytes.find(tag); i != std::string::npos; i = bytes.find(tag, i + 1)) {
        size_t j = i + tag.size();
        int n = 0;
        while (j < bytes.size() && bytes[j] >= '0' && bytes[j] <= '9' && n < 100000) n = n * 10 + (bytes[j++] - '0');
        if (n > 0 && j < bytes.size() && bytes[j] == ';') return n;
    }
    return 1;      // from before the updater had a number
}
int UpdaterBuildOf(const fs::path& exe) {
    std::ifstream f(exe, std::ios::binary);
    if (!f.is_open()) return BuildIn(kBuildTag);     // no T7PlusUpdater.exe there: this one counts
    return BuildIn(std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()));
}

bool IsProcessRunning(const wchar_t* exeName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (EqualsIgnoreCaseW(pe.szExeFile, exeName)) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

std::wstring GetSelfExePath() {
    wchar_t buf[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::wstring(buf, len);
}

std::wstring ReadIniUrl(const fs::path& installDir, const wchar_t* key) {
    fs::path iniPath = installDir / L"t7plus.ini";
    if (!fs::exists(iniPath)) return {};
    wchar_t buf[1024] = {};
    GetPrivateProfileStringW(L"Updater", key, L"", buf, static_cast<DWORD>(_countof(buf)), iniPath.c_str());
    return TrimW(buf);
}

// ---------------------------------------------------------------------------
// Minimal safe JSON helpers for manifest.json
// ---------------------------------------------------------------------------

size_t SkipJsonWhitespace(const std::string& s, size_t i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    return i;
}

bool ReadJsonString(const std::string& s, size_t& i, std::string& out) {
    i = SkipJsonWhitespace(s, i);
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    out.clear();
    while (i < s.size()) {
        char c = s[i++];
        if (c == '"') return true;
        if (c == '\\') {
            if (i >= s.size()) return false;
            char esc = s[i++];
            switch (esc) {
                case '"':  out.push_back('"');  break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/');  break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                default:   out.push_back(esc);  break;
            }
        } else {
            out.push_back(c);
        }
    }
    return false;
}

// Skips any JSON value starting at index i; returns false on syntax error.
bool SkipJsonValue(const std::string& s, size_t& i) {
    i = SkipJsonWhitespace(s, i);
    if (i >= s.size()) return false;
    char c = s[i];
    if (c == '"') {
        std::string dummy;
        return ReadJsonString(s, i, dummy);
    }
    if (c == '{' || c == '[') {
        char open = c;
        char close = (c == '{') ? '}' : ']';
        int depth = 0;
        while (i < s.size()) {
            if (s[i] == '"') {
                std::string dummy;
                if (!ReadJsonString(s, i, dummy)) return false;
                continue;
            }
            if (s[i] == open) ++depth;
            else if (s[i] == close) {
                --depth;
                ++i;
                if (depth == 0) return true;
                continue;
            }
            ++i;
        }
        return false;
    }
    while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']' &&
           !std::isspace(static_cast<unsigned char>(s[i]))) {
        ++i;
    }
    return true;
}

// Extract a named JSON object substring (including outer braces) from a parent object.
bool ExtractJsonObject(const std::string& obj, const std::string& targetKey, std::string& outObj) {
    size_t i = SkipJsonWhitespace(obj, 0);
    if (i >= obj.size() || obj[i] != '{') return false;
    ++i;
    while (i < obj.size()) {
        i = SkipJsonWhitespace(obj, i);
        if (i >= obj.size() || obj[i] == '}') return false;
        std::string key;
        if (!ReadJsonString(obj, i, key)) return false;
        i = SkipJsonWhitespace(obj, i);
        if (i >= obj.size() || obj[i] != ':') return false;
        ++i;
        i = SkipJsonWhitespace(obj, i);
        size_t valStart = i;
        if (!SkipJsonValue(obj, i)) return false;
        if (key == targetKey && valStart < i && obj[valStart] == '{') {
            outObj = obj.substr(valStart, i - valStart);
            return true;
        }
        i = SkipJsonWhitespace(obj, i);
        if (i < obj.size() && obj[i] == ',') ++i;
    }
    return false;
}

bool ExtractJsonStringField(const std::string& obj, const std::string& targetKey, std::string& outVal) {
    size_t i = SkipJsonWhitespace(obj, 0);
    if (i >= obj.size() || obj[i] != '{') return false;
    ++i;
    while (i < obj.size()) {
        i = SkipJsonWhitespace(obj, i);
        if (i >= obj.size() || obj[i] == '}') return false;
        std::string key;
        if (!ReadJsonString(obj, i, key)) return false;
        i = SkipJsonWhitespace(obj, i);
        if (i >= obj.size() || obj[i] != ':') return false;
        ++i;
        i = SkipJsonWhitespace(obj, i);
        if (key == targetKey) {
            return ReadJsonString(obj, i, outVal);
        }
        if (!SkipJsonValue(obj, i)) return false;
        i = SkipJsonWhitespace(obj, i);
        if (i < obj.size() && obj[i] == ',') ++i;
    }
    return false;
}

// "history": [ {"version", "date", "notes"}, ... ]. Optional: anything unreadable just means no history.
std::vector<updater::HistoryEntry> ParseHistory(const std::string& json) {
    std::vector<updater::HistoryEntry> out;
    size_t i = SkipJsonWhitespace(json, 0);
    if (i >= json.size() || json[i] != '{') return out;
    ++i;
    while (i < json.size()) {
        std::string key;
        if (!ReadJsonString(json, i, key)) return out;
        i = SkipJsonWhitespace(json, i);
        if (i >= json.size() || json[i] != ':') return out;
        i = SkipJsonWhitespace(json, i + 1);
        if (key == "history" && i < json.size() && json[i] == '[') { ++i; break; }
        if (!SkipJsonValue(json, i)) return out;
        i = SkipJsonWhitespace(json, i);
        if (i >= json.size() || json[i] != ',') return out;
        ++i;
    }
    while (out.size() < 200) {
        i = SkipJsonWhitespace(json, i);
        if (i >= json.size() || json[i] != '{') break;
        const size_t start = i;
        if (!SkipJsonValue(json, i)) break;
        const std::string obj = json.substr(start, i - start);
        updater::HistoryEntry e;
        ExtractJsonStringField(obj, "version", e.version);
        ExtractJsonStringField(obj, "date", e.date);
        ExtractJsonStringField(obj, "notes", e.notes);
        if (!e.version.empty()) out.push_back(std::move(e));
        i = SkipJsonWhitespace(json, i);
        if (i >= json.size() || json[i] != ',') break;
        ++i;
    }
    return out;
}

bool IsValidSha256Hex(const std::string& s) {
    if (s.size() != 64) return false;
    for (char c : s) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
    }
    return true;
}

bool ParseManifest(const std::string& json, CoreManifest& out, std::string& err) {
    std::string coreObj;
    if (!ExtractJsonObject(json, "core", coreObj)) {
        err = "manifest.json is missing the \"core\" section.";
        return false;
    }
    if (!ExtractJsonStringField(coreObj, "version", out.version) || out.version.empty()) {
        err = "manifest.json is missing core.version.";
        return false;
    }
    ExtractJsonStringField(coreObj, "date", out.date);
    ExtractJsonStringField(coreObj, "notes", out.notes);
    if (!ExtractJsonStringField(coreObj, "url", out.url) || out.url.empty()) {
        err = "manifest.json is missing core.url.";
        return false;
    }
    if (!ExtractJsonStringField(coreObj, "sha256", out.sha256) || !IsValidSha256Hex(out.sha256)) {
        err = "manifest.json has missing or invalid core.sha256 (expected 64 hex chars).";
        return false;
    }
    out.history = ParseHistory(json);
    // Optional: a newer updater on its own. Only used when it is complete.
    std::string u, v;
    updater::UpdaterInfo info;
    if (ExtractJsonObject(json, "updater", u) && ExtractJsonStringField(u, "version", v) && ExtractJsonStringField(u, "url", info.url) &&
        ExtractJsonStringField(u, "sha256", info.sha256) && !info.url.empty() && IsValidSha256Hex(info.sha256)) {
        ExtractJsonStringField(u, "notes", info.notes);
        info.build = std::atoi(v.c_str());
        if (info.build > 0) out.updater = info;
    }
    return true;
}

// ---------------------------------------------------------------------------
// WinHTTP GET (supports HTTPS + HTTP + GitHub 302 redirects across hosts)
// ---------------------------------------------------------------------------

struct HttpHandles {
    HINTERNET session = nullptr;
    HINTERNET connect = nullptr;
    HINTERNET request = nullptr;
    ~HttpHandles() {
        if (request) WinHttpCloseHandle(request);
        if (connect) WinHttpCloseHandle(connect);
        if (session) WinHttpCloseHandle(session);
    }
};

bool HttpGetInternal(const std::wstring& url,
                     std::string* outMemory,
                     const fs::path* outFilePath,
                     const std::function<bool(uint64_t, uint64_t)>& progress,   // return false = cancel
                     std::string& err) {
    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {};
    wchar_t path[2048] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = static_cast<DWORD>(_countof(host));
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = static_cast<DWORD>(_countof(path));

    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc)) {
        err = "Invalid URL: " + WideToUtf8(url);
        return false;
    }
    if (uc.nScheme != INTERNET_SCHEME_HTTPS && uc.nScheme != INTERNET_SCHEME_HTTP) {
        err = "Unsupported URL scheme (expected http:// or https://).";
        return false;
    }

    HttpHandles h;
    h.session = WinHttpOpen(L"Tekken7PlusUpdater/" T7PLUS_VERSION_WSTR,
                            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                            WINHTTP_NO_PROXY_NAME,
                            WINHTTP_NO_PROXY_BYPASS,
                            0);
    if (!h.session) {
        h.session = WinHttpOpen(L"Tekken7PlusUpdater/" T7PLUS_VERSION_WSTR,
                                WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                WINHTTP_NO_PROXY_NAME,
                                WINHTTP_NO_PROXY_BYPASS,
                                0);
    }
    if (!h.session) {
        err = "WinHttpOpen failed (error " + std::to_string(GetLastError()) + ").";
        return false;
    }

    // Ensure TLS 1.2+ is enabled on Windows 10/11
    DWORD secProto = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    if (!WinHttpSetOption(h.session, WINHTTP_OPTION_SECURE_PROTOCOLS, &secProto, sizeof(secProto))) {
        secProto = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(h.session, WINHTTP_OPTION_SECURE_PROTOCOLS, &secProto, sizeof(secProto));
    }

    WinHttpSetTimeouts(h.session, 15000, 15000, 30000, 60000);

    h.connect = WinHttpConnect(h.session, host, uc.nPort, 0);
    if (!h.connect) {
        err = "Could not connect to " + WideToUtf8(host) + " (error " + std::to_string(GetLastError()) + ").";
        return false;
    }

    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    h.request = WinHttpOpenRequest(h.connect, L"GET", path, nullptr,
                                   WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!h.request) {
        err = "WinHttpOpenRequest failed (error " + std::to_string(GetLastError()) + ").";
        return false;
    }

    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(h.request, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

    // Avoid stale cached manifests
    const wchar_t* headers = L"Cache-Control: no-cache\r\n";
    if (!WinHttpSendRequest(h.request, headers, static_cast<DWORD>(-1),
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(h.request, nullptr)) {
        DWORD le = GetLastError();
        err = "Network request failed (WinHTTP error " + std::to_string(le) + "). Check your internet connection.";
        return false;
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    WinHttpQueryHeaders(h.request,
                        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX,
                        &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);
    if (statusCode != 200) {
        err = "Server returned HTTP " + std::to_string(statusCode) + " for " + WideToUtf8(url);
        return false;
    }

    uint64_t contentLength = 0;
    {
        wchar_t clBuf[64] = {};
        DWORD clSize = sizeof(clBuf);
        if (WinHttpQueryHeaders(h.request, WINHTTP_QUERY_CONTENT_LENGTH,
                                WINHTTP_HEADER_NAME_BY_INDEX, clBuf, &clSize, WINHTTP_NO_HEADER_INDEX)) {
            contentLength = _wcstoui64(clBuf, nullptr, 10);
        }
    }

    std::ofstream outFile;
    if (outFilePath) {
        outFile.open(*outFilePath, std::ios::binary | std::ios::trunc);
        if (!outFile.is_open()) {
            err = "Could not create temp file: " + WideToUtf8(outFilePath->wstring());
            return false;
        }
    }
    if (outMemory) outMemory->clear();

    uint64_t totalRead = 0;
    std::vector<char> buf(65536);

    while (true) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(h.request, &avail)) {
            err = "WinHttpQueryDataAvailable failed (error " + std::to_string(GetLastError()) + ").";
            return false;
        }
        if (avail == 0) break;

        DWORD toRead = std::min<DWORD>(avail, static_cast<DWORD>(buf.size()));
        DWORD got = 0;
        if (!WinHttpReadData(h.request, buf.data(), toRead, &got)) {
            err = "WinHttpReadData failed (error " + std::to_string(GetLastError()) + ").";
            return false;
        }
        if (got == 0) break;

        if (outMemory) {
            outMemory->append(buf.data(), got);
            if (outMemory->size() > 4 * 1024 * 1024) {
                err = "Manifest response unexpectedly large (>4 MB).";
                return false;
            }
        }
        if (outFilePath) {
            outFile.write(buf.data(), static_cast<std::streamsize>(got));
            if (!outFile.good()) {
                err = "Disk write failed while downloading update.";
                return false;
            }
        }

        totalRead += got;
        if (progress && !progress(totalRead, contentLength)) {
            err = "Cancelled.";
            return false;
        }
    }

    if (outFilePath) outFile.close();
    return true;
}

// ---------------------------------------------------------------------------
// SHA-256 via Windows CNG (BCrypt)
// ---------------------------------------------------------------------------

bool ComputeFileSha256(const fs::path& filePath, std::string& outHex, std::string& err) {
    std::ifstream f(filePath, std::ios::binary);
    if (!f.is_open()) {
        err = "Could not open file for SHA-256 verification.";
        return false;
    }

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
        err = "BCryptOpenAlgorithmProvider(SHA256) failed.";
        return false;
    }

    DWORD hashObjSize = 0, cbData = 0;
    if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&hashObjSize),
                          sizeof(hashObjSize), &cbData, 0) != 0) {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        err = "BCryptGetProperty(OBJECT_LENGTH) failed.";
        return false;
    }

    std::vector<UCHAR> hashObj(hashObjSize);
    if (BCryptCreateHash(hAlg, &hHash, hashObj.data(), hashObjSize, nullptr, 0, 0) != 0) {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        err = "BCryptCreateHash failed.";
        return false;
    }

    std::vector<char> chunk(65536);
    while (f.good()) {
        f.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        std::streamsize got = f.gcount();
        if (got > 0) {
            if (BCryptHashData(hHash, reinterpret_cast<PUCHAR>(chunk.data()),
                               static_cast<ULONG>(got), 0) != 0) {
                BCryptDestroyHash(hHash);
                BCryptCloseAlgorithmProvider(hAlg, 0);
                err = "BCryptHashData failed.";
                return false;
            }
        }
    }

    UCHAR digest[32] = {};
    NTSTATUS st = BCryptFinishHash(hHash, digest, sizeof(digest), 0);
    BCryptDestroyHash(hHash);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    if (st != 0) {
        err = "BCryptFinishHash failed.";
        return false;
    }

    static const char* kHex = "0123456789abcdef";
    outHex.clear();
    outHex.reserve(64);
    for (UCHAR b : digest) {
        outHex.push_back(kHex[(b >> 4) & 0xF]);
        outHex.push_back(kHex[b & 0xF]);
    }
    return true;
}

// ---------------------------------------------------------------------------
// Pure in-process zip extraction via miniz (zero child processes / zero shell)
// ---------------------------------------------------------------------------

bool ExtractZipArchive(const fs::path& zipPath, const fs::path& destDir, std::string& err) {
    std::error_code ec;
    fs::create_directories(destDir, ec);
    if (ec) {
        err = "Failed to create temp extraction folder.";
        return false;
    }

    // Read verified zip into memory (Unicode-safe path via std::ifstream)
    std::ifstream zf(zipPath, std::ios::binary | std::ios::ate);
    if (!zf.is_open()) {
        err = "Could not open downloaded zip archive.";
        return false;
    }
    const auto sz = zf.tellg();
    if (sz <= 0 || sz > 256 * 1024 * 1024) {
        err = "Downloaded zip archive size is invalid.";
        return false;
    }
    std::vector<uint8_t> zipBytes(static_cast<size_t>(sz));
    zf.seekg(0, std::ios::beg);
    zf.read(reinterpret_cast<char*>(zipBytes.data()), sz);
    if (!zf.good()) {
        err = "Failed reading downloaded zip archive.";
        return false;
    }
    zf.close();

    mz_zip_archive zip{};
    if (!mz_zip_reader_init_mem(&zip, zipBytes.data(), zipBytes.size(), 0)) {
        err = "Invalid or corrupted zip archive.";
        return false;
    }

    const mz_uint numFiles = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < numFiles; ++i) {
        mz_zip_archive_file_stat st{};
        if (!mz_zip_reader_file_stat(&zip, i, &st)) continue;
        if (st.m_is_directory) continue;

        std::string entryName = st.m_filename;
        // Reject subdirectories or path traversal; only extract flat allowlisted core files
        if (entryName.find('/') != std::string::npos ||
            entryName.find('\\') != std::string::npos ||
            entryName.find("..") != std::string::npos) {
            continue;
        }
        std::wstring wideName = Utf8ToWide(entryName);
        if (!IsAllowedCoreFile(wideName)) {
            continue;
        }

        size_t outSize = 0;
        void* extracted = mz_zip_reader_extract_to_heap(&zip, i, &outSize, 0);
        if (!extracted) {
            mz_zip_reader_end(&zip);
            err = "Failed to decompress entry: " + entryName;
            return false;
        }

        std::ofstream out(destDir / wideName, std::ios::binary | std::ios::trunc);
        bool writeOk = out.is_open();
        if (writeOk && outSize > 0) {
            out.write(static_cast<const char*>(extracted), static_cast<std::streamsize>(outSize));
            writeOk = out.good();
        }
        out.close();
        mz_free(extracted);

        if (!writeOk) {
            mz_zip_reader_end(&zip);
            err = "Failed writing extracted file: " + entryName;
            return false;
        }
    }

    mz_zip_reader_end(&zip);
    return true;
}

std::wstring MakeTimestampSuffix() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[32] = {};
    _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%04u%02u%02u_%02u%02u%02u",
                 st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

std::wstring FileErrorText(const wchar_t* what, const std::wstring& file, DWORD le) {
    std::wstring m = std::wstring(what) + L" " + file + L". ";
    if (le == ERROR_ACCESS_DENIED)
        m += L"Close Tekken 7 and the launcher. If that doesn't help, right-click the updater and choose Run as administrator.";
    else if (le == ERROR_SHARING_VIOLATION || le == ERROR_LOCK_VIOLATION || le == ERROR_USER_MAPPED_FILE)
        m += L"Another program is using it. Close Tekken 7 and the launcher, then try again.";
    else if (le == ERROR_DISK_FULL)
        m += L"The drive is full.";
    else
        m += L"Close Tekken 7 and the launcher, then try again.";
    return m;
}

// One file already swapped in, so a failed update can be undone.
struct Swapped {
    fs::path dst;
    fs::path backup;
    bool existed = false;
};

bool UndoSwaps(const std::vector<Swapped>& done) {
    bool ok = true;
    for (auto it = done.rbegin(); it != done.rend(); ++it) {
        if (!it->existed) {
            ok &= DeleteFileW(it->dst.c_str()) != 0;
        } else {
            ok &= CopyFileW(it->backup.c_str(), it->dst.c_str(), FALSE) != 0;
        }
    }
    return ok;
}

struct TempFolder {
    fs::path path;
    ~TempFolder() { std::error_code ec; if (!path.empty()) fs::remove_all(path, ec); }
};

} // namespace

namespace updater {

std::wstring DisplayVersion(const std::string& v) {
    std::string t = Trim(v);
    if (t.empty()) return L"unknown";
    if (std::isdigit(static_cast<unsigned char>(t[0]))) t = "v" + t;   // "2.14" -> "v2.14"
    return Utf8ToWide(t);
}

void RefreshLocalVersion(Context& ctx) {
    ctx.localVersion = update_state::InstalledVersion(ctx.installDir.wstring());
    ctx.testBuild = update_state::IsTestBuild(ctx.installDir.wstring());
    ctx.preRelease = update_state::IsPreRelease(ctx.installDir.wstring());
    std::string dll, ignored;
    ctx.playTest1 = !ctx.testBuild && ComputeFileSha256(ctx.installDir / L"t7plus.dll", dll, ignored) &&
                    EqualsIgnoreCaseA(dll, "deb0cfeb28d397970cf66e2b1ab88b7833f43e1131d99daa7dfd4e66303f1d97");
    if (ctx.playTest1) ctx.testBuild = true;
    // A pre-release unpacked by hand can leave the official version file behind: that still says what was there before
    if (!update_state::IsPreReleaseName(ctx.localVersion)) update_state::SaveLastOfficial(ctx.installDir.wstring(), ctx.localVersion);
    ctx.updaterBuild = UpdaterBuildOf(ctx.installDir / L"T7PlusUpdater.exe");
    ctx.lastOfficial = update_state::LastOfficial(ctx.installDir.wstring());
}

std::wstring ResolveManifestUrl(const fs::path& installDir, const std::wstring& cliUrl) {
    if (!cliUrl.empty()) return cliUrl;
    std::wstring ini = ReadIniUrl(installDir, L"ManifestUrl");
    return ini.empty() ? std::wstring(T7PLUS_DEFAULT_MANIFEST_URL) : ini;
}

bool IsGameFolder(const fs::path& installDir) {
    std::error_code ec;
    return fs::exists(installDir / L"TekkenGame" / L"Binaries" / L"Win64" / L"TekkenGame-Win64-Shipping.exe", ec);
}

bool IsGameRunning() {
    return IsProcessRunning(L"TekkenGame-Win64-Shipping.exe");
}

bool FetchManifest(const std::wstring& url, const std::function<bool()>& keepGoing, CoreManifest& out, Error& err) {
    std::string json, e;
    auto cb = [&](uint64_t, uint64_t) { return !keepGoing || keepGoing(); };
    if (!HttpGetInternal(url, &json, nullptr, cb, e)) {
        err.cancelled = keepGoing && !keepGoing();
        err.notFound = e.find("HTTP 404") != std::string::npos;
        err.message = L"Couldn't reach GitHub to check for updates. Check your internet connection and try again.";
        err.detail = Utf8ToWide(e);
        return false;
    }
    if (!ParseManifest(json, out, e)) {
        err.message = L"The update information online couldn't be read. Try again later.";
        err.detail = Utf8ToWide(e);
        return false;
    }
    return true;
}

// Download, check and unpack into a temporary folder. Nothing in the game folder is touched.
static bool GetPackage(const std::string& url, const std::string& sha256, const ProgressFn& progress, TempFolder& work, fs::path& extractDir, Error& err) {
    std::string e;
    auto step = [&](Stage s, uint64_t a, uint64_t b) { return !progress || progress(s, a, b); };
    auto fail = [&](const std::wstring& msg, const std::wstring& detail = L"") {
        err.message = msg;
        err.detail = detail;
        return false;
    };
    auto cancelled = [&]() { err.cancelled = true; return fail(L"Update cancelled. Nothing was changed."); };

    // 1. Download to a temp folder (removed again on every way out)
    wchar_t tempBase[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempBase);
    work.path = fs::path(tempBase) / (L"T7PlusUpdate_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                                      std::to_wstring(GetTickCount64()));
    const fs::path zipPath = work.path / L"update.zip";
    extractDir = work.path / L"extract";
    std::error_code ec;
    fs::create_directories(work.path, ec);
    if (ec) return fail(L"Couldn't create a temporary folder for the download.", Utf8ToWide(ec.message()));

    if (!step(Stage::Download, 0, 0)) return cancelled();
    bool stop = false;
    auto cb = [&](uint64_t a, uint64_t b) { stop = !step(Stage::Download, a, b); return !stop; };
    if (!HttpGetInternal(Utf8ToWide(url), nullptr, &zipPath, cb, e)) {
        if (stop) return cancelled();
        return fail(L"The download didn't finish. Nothing was changed. Check your internet connection and try again.", Utf8ToWide(e));
    }

    // 2. Checksum before anything in the game folder is touched
    if (!step(Stage::Verify, 0, 0)) return cancelled();
    std::string actual;
    if (!ComputeFileSha256(zipPath, actual, e)) return fail(L"Couldn't check the download. Nothing was changed.", Utf8ToWide(e));
    if (!EqualsIgnoreCaseA(actual, sha256))
        return fail(L"The download was damaged, so it wasn't installed. Nothing was changed. Try again.",
                    L"Checksum mismatch: expected " + Utf8ToWide(sha256.substr(0, 12)) + L", got " + Utf8ToWide(actual.substr(0, 12)));
    if (!ExtractZipArchive(zipPath, extractDir, e)) return fail(L"Couldn't unpack the download. Nothing was changed.", Utf8ToWide(e));
    return true;
}

bool ApplyUpdate(const Context& ctx, const CoreManifest& manifest, bool preRelease, const ProgressFn& progress, Error& err) {
    auto step = [&](Stage s, uint64_t a, uint64_t b) { return !progress || progress(s, a, b); };
    auto fail = [&](const std::wstring& msg, const std::wstring& detail = L"") {
        err.message = msg;
        err.detail = detail;
        return false;
    };
    auto cancelled = [&]() { err.cancelled = true; return fail(L"Update cancelled. Nothing was changed."); };

    TempFolder work;
    fs::path extractDir;
    if (!GetPackage(manifest.url, manifest.sha256, progress, work, extractDir, err)) return false;
    std::error_code ec;

    std::vector<fs::path> staged;
    bool hasDll = false, hasLauncher = false, hasVersion = false;
    for (const auto& entry : fs::directory_iterator(extractDir, ec)) {
        if (!entry.is_regular_file()) continue;
        const std::wstring f = entry.path().filename().wstring();
        if (!IsAllowedCoreFile(f)) continue;
        // An official or pre-release package can carry an older updater than the one here: keep the newer one
        if (EqualsIgnoreCaseW(f, L"T7PlusUpdater.exe") && fs::exists(ctx.installDir / f, ec) &&
            UpdaterBuildOf(entry.path()) < UpdaterBuildOf(ctx.installDir / f)) continue;
        hasDll      |= EqualsIgnoreCaseW(f, L"t7plus.dll");
        hasLauncher |= EqualsIgnoreCaseW(f, L"T7PlusLauncher.exe");
        hasVersion  |= EqualsIgnoreCaseW(f, L"t7plus_version.txt");
        staged.push_back(entry.path());
    }
    if (!hasDll || !hasLauncher) return fail(L"The download is missing files, so it wasn't installed. Nothing was changed.");
    if (update_state::IsTestBuild(extractDir.wstring()) != preRelease)   // published in the wrong place: never mix them up
        return fail(preRelease ? L"That download isn't a pre-release, so it wasn't installed. Nothing was changed."
                               : L"That download isn't an official release, so it wasn't installed. Nothing was changed.");
    if (!hasVersion) {   // the installed version must always match what was installed
        std::ofstream vf(extractDir / L"t7plus_version.txt", std::ios::binary | std::ios::trunc);
        vf << manifest.version << "\n";
        vf.close();
        staged.push_back(extractDir / L"t7plus_version.txt");
    }
    // Version file last: it must not claim the new version before the rest is in place.
    std::stable_partition(staged.begin(), staged.end(), [](const fs::path& p) {
        return !EqualsIgnoreCaseW(p.filename().wstring(), L"t7plus_version.txt");
    });

    // 3. Back up what is there now
    if (!step(Stage::Backup, 0, 0)) return cancelled();
    std::wstring tag = ctx.localVersion.empty() ? L"unknown" : Utf8ToWide(ctx.localVersion);
    for (wchar_t& ch : tag) {
        if (ch < 32 || wcschr(L" /\\:*?\"<>|", ch)) ch = L'_';
    }
    const fs::path backupDir = ctx.installDir / L"backup" / (L"pre_update_" + tag + L"_" + MakeTimestampSuffix());
    fs::create_directories(backupDir, ec);
    if (ec) return fail(FileErrorText(L"Couldn't create the", L"backup folder", static_cast<DWORD>(ec.value())), Utf8ToWide(ec.message()));
    for (const auto& src : staged) {
        const fs::path existing = ctx.installDir / src.filename();
        if (fs::exists(existing, ec) && !CopyFileW(existing.c_str(), (backupDir / src.filename()).c_str(), FALSE)) {
            const DWORD le = GetLastError();
            return fail(FileErrorText(L"Couldn't back up", src.filename().wstring(), le) + L" Nothing was changed.",
                        L"Windows error " + std::to_wstring(le));
        }
    }

    // 4. Swap the files in. If one fails, put every earlier one back.
    if (!step(Stage::Install, 0, staged.size())) return cancelled();
    std::vector<Swapped> done;
    for (const auto& src : staged) {
        const std::wstring f = src.filename().wstring();
        const fs::path dst = ctx.installDir / f;
        const fs::path bak = backupDir / f;
        const bool existed = fs::exists(dst, ec);
        const bool isSelf = existed && EqualsIgnoreCaseW(fs::weakly_canonical(dst, ec).wstring(), ctx.selfExe.wstring());
        DWORD le = 0;

        if (isSelf) {
            std::string a, b, se;
            if (ComputeFileSha256(src, a, se) && ComputeFileSha256(dst, b, se) && a == b) continue;   // same updater
            // A running exe can be renamed but not overwritten: move it to the backup folder (same drive).
            if (!MoveFileExW(dst.c_str(), bak.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                le = GetLastError();
            } else if (!CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
                le = GetLastError();
                MoveFileExW(bak.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING);
            }
        } else {
            const fs::path tmp = ctx.installDir / (f + L".new");
            if (!CopyFileW(src.c_str(), tmp.c_str(), FALSE) ||
                !MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                le = GetLastError();
                DeleteFileW(tmp.c_str());
            }
        }
        if (le) {
            const bool restored = UndoSwaps(done);
            return fail(FileErrorText(L"Couldn't replace", f, le) +
                            (restored ? L" Your old version was put back."
                                      : L" Some files could not be put back. Copy them from:\n" + backupDir.wstring()),
                        L"Windows error " + std::to_wstring(le));
        }
        done.push_back({dst, bak, existed});
        step(Stage::Install, done.size(), staged.size());
    }
    return true;
}

bool ApplyUpdaterUpdate(const Context& ctx, const UpdaterInfo& info, const ProgressFn& progress, Error& err) {
    auto step = [&](Stage s, uint64_t a, uint64_t b) { return !progress || progress(s, a, b); };
    auto fail = [&](const std::wstring& msg, const std::wstring& detail = L"") {
        err.message = msg;
        err.detail = detail;
        return false;
    };
    const std::wstring name = L"T7PlusUpdater.exe";
    TempFolder work;
    fs::path extractDir;
    if (!GetPackage(info.url, info.sha256, progress, work, extractDir, err)) return false;
    std::error_code ec;
    const fs::path src = extractDir / name, dst = ctx.installDir / name;
    if (!fs::exists(src, ec) || UpdaterBuildOf(src) != info.build)
        return fail(L"That download isn't the right updater, so it wasn't installed. Nothing was changed.");

    if (!step(Stage::Backup, 0, 0)) { err.cancelled = true; return fail(L"Update cancelled. Nothing was changed."); }
    const fs::path backupDir = ctx.installDir / L"backup" / (L"pre_update_updater_" + std::to_wstring(ctx.updaterBuild) + L"_" + MakeTimestampSuffix());
    fs::create_directories(backupDir, ec);
    if (ec) return fail(FileErrorText(L"Couldn't create the", L"backup folder", static_cast<DWORD>(ec.value())), Utf8ToWide(ec.message()));

    // The new file goes next to the old one first. A running exe can be renamed but not overwritten: move it to the backup folder.
    if (!step(Stage::Install, 0, 1)) { err.cancelled = true; return fail(L"Update cancelled. Nothing was changed."); }
    const fs::path tmp = ctx.installDir / (name + L".new"), bak = backupDir / name;
    const bool existed = fs::exists(dst, ec);
    DWORD le = 0;
    bool restored = true;
    if (!CopyFileW(src.c_str(), tmp.c_str(), FALSE)) {
        le = GetLastError();
    } else if (existed && !MoveFileExW(dst.c_str(), bak.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        le = GetLastError();
    } else if (!MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        le = GetLastError();
        if (existed) restored = MoveFileExW(bak.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
    }
    if (le) {
        DeleteFileW(tmp.c_str());
        return fail(FileErrorText(L"Couldn't replace", name, le) +
                        (restored ? L" Nothing was changed." : L" Copy the old one back from:\n" + backupDir.wstring()),
                    L"Windows error " + std::to_wstring(le));
    }
    step(Stage::Install, 1, 1);
    return true;
}

} // namespace updater

namespace {

// For scripts: --check-only and --yes print to the calling console and open no window.
int RunHeadless(updater::Context& ctx, bool checkOnly, bool force, bool background) {
    updater::Error err;
    CoreManifest m;
    auto say = [](const std::wstring& s) { std::printf("%s\n", WideToUtf8(s).c_str()); std::fflush(stdout); };
    const bool pre = ctx.preRelease && checkOnly;   // installing without the window stays official-only
    if (ctx.testBuild && !pre && (background || !force)) { say(L"This is a test build. Test builds are never updated automatically."); return 0; }
    if (!updater::FetchManifest(pre ? ctx.preManifestUrl : ctx.manifestUrl, nullptr, m, err)) {
        if (pre && err.notFound) update_state::SaveLatest("", true);   // taken down: stop asking about it
        say(L"[Error] " + err.message + L"\n  " + err.detail); return 1; }
    if (background || (!pre && ctx.manifestUrl == T7PLUS_DEFAULT_MANIFEST_URL)) { update_state::SaveLatest(m.version, pre); update_state::SaveUpdater(m.updater.build); }
    if (background) return 0;
    say(L"Installed: " + updater::DisplayVersion(ctx.localVersion) + L"\nLatest:    " + updater::DisplayVersion(m.version));
    const bool newer = ctx.localVersion.empty() || (pre && !update_state::IsPreReleaseName(ctx.localVersion)) || updater::CompareVersions(ctx.localVersion, m.version) < 0;
    if (checkOnly) { say(newer ? L"Update available." : L"Up to date."); return newer ? 10 : 0; }
    if (!newer && !force) { say(L"Up to date."); return 0; }
    if (updater::IsGameRunning()) { say(L"Close Tekken 7 and run the updater again."); return 2; }
    if (!updater::ApplyUpdate(ctx, m, false, nullptr, err)) { say(L"[Error] " + err.message + L"\n  " + err.detail); return 1; }
    say(L"Updated to " + updater::DisplayVersion(m.version) + L".");
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    std::wstring url, dir, preview;
    bool checkOnly = false, yes = false, force = false, start = false, background = false, prompt = false;
    for (int i = 1; i < __argc; ++i) {
        const std::wstring a = __wargv[i];
        if      (a == L"--manifest" && i + 1 < __argc) url = __wargv[++i];
        else if (a == L"--dir" && i + 1 < __argc)      dir = __wargv[++i];
        else if (a == L"--preview" && i + 1 < __argc)  preview = __wargv[++i];   // dev: show one screen, do nothing
        else if (a == L"--check-only")                 checkOnly = true;
        else if (a == L"--yes" || a == L"-y")          yes = true;
        else if (a == L"--force")                      force = true;
        else if (a == L"--background")                 checkOnly = background = true;   // from the launcher: silent, result is kept for the next start
        else if (a == L"--prompt")                     prompt = true;                   // from the launcher: ask, then start the game
        else if (a == L"--start")                      start = true;
    }

    updater::Context ctx;
    ctx.selfExe = fs::weakly_canonical(GetSelfExePath());
    ctx.installDir = dir.empty() ? ctx.selfExe.parent_path() : fs::weakly_canonical(dir);
    ctx.manifestUrl = updater::ResolveManifestUrl(ctx.installDir, url);
    ctx.preManifestUrl = ReadIniUrl(ctx.installDir, L"PreReleaseManifestUrl");
    if (ctx.preManifestUrl.empty()) ctx.preManifestUrl = T7PLUS_PRERELEASE_MANIFEST_URL;
    updater::RefreshLocalVersion(ctx);
    DeleteFileW((ctx.installDir / L"T7PlusUpdater.old.exe").c_str());   // leftover of very old versions

    if (prompt) {
        ctx.prompt = true;
        std::vector<wchar_t> b(32768);
        if (GetEnvironmentVariableW(L"T7PLUS_LAUNCH_ARGS", b.data(), static_cast<DWORD>(b.size()))) ctx.launchArgs = b.data();
    }
    // The updater that replaces this one is started the same way
    if (!url.empty()) ctx.restartArgs += L" --manifest \"" + url + L"\"";
    if (!dir.empty()) ctx.restartArgs += L" --dir \"" + ctx.installDir.wstring() + L"\"";
    if (prompt) ctx.restartArgs += L" --prompt";
    if (background) SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    if (checkOnly || yes) {
        const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
        if (!background && (!out || out == INVALID_HANDLE_VALUE) && AttachConsole(ATTACH_PARENT_PROCESS)) {
            FILE* f = nullptr;
            freopen_s(&f, "CONOUT$", "w", stdout);
        }
        return RunHeadless(ctx, checkOnly, force, background);
    }
    return updater::RunWindow(std::move(ctx), start, preview);
}
