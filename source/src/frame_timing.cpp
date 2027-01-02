// Frame timing log for developers. Off unless [Settings] FrameTimingLog=1. See frame_timing.h.
#include "frame_timing.h"
#include "t7plus_common.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <MinHook.h>
#include <cstdio>
#include <string>

namespace frame_timing {
namespace {
constexpr uintptr_t RVA_BATTLE_BRIDGE_PTR = 0x034CE030; // BattleBridge* (+0x4F4 offline delay setting, +0x4D0 delay in use)

FILE*         g_file     = nullptr;
bool          g_failed   = false;
LARGE_INTEGER g_freq{}, g_t0{}, g_prev{};
uint64_t      g_rows     = 0;
std::wstring  g_dir, g_stamp;

// Display side: IDXGISwapChain::Present (render thread), its own CSV with the same clock.
using Present_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
Present_t     g_origPresent = nullptr;
FILE*         g_pfile       = nullptr;
LARGE_INTEGER g_pprev{};
uint64_t      g_prows       = 0;

void MakePaths() {
    if (!g_dir.empty()) return;
    wchar_t mod[MAX_PATH]{};
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&MakePaths), &self);
    GetModuleFileNameW(self, mod, MAX_PATH);
    if (!t7plus::g_cfg.frameTimingDir.empty()) {
        g_dir = t7plus::g_cfg.frameTimingDir;      // dev folder outside the game install
    } else {
        g_dir = std::wstring(mod);
        g_dir = g_dir.substr(0, g_dir.find_last_of(L"\\/")) + L"\\frametiming";
    }
    CreateDirectoryW(g_dir.c_str(), nullptr);
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t name[32];
    swprintf_s(name, L"%04u%02u%02u_%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    g_stamp = name;
    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceCounter(&g_t0);
    g_prev = g_pprev = g_t0;
    t7plus::Log("[FrameTiming] clock t0: QPC=%lld freq=%lld (t_ms in the CSVs = (QPC - t0) * 1000 / freq)",
                g_t0.QuadPart, g_freq.QuadPart);
}

HRESULT STDMETHODCALLTYPE Hook_Present(IDXGISwapChain* sc, UINT sync, UINT flags) {
    LARGE_INTEGER a; QueryPerformanceCounter(&a);
    HRESULT hr = g_origPresent(sc, sync, flags);
    LARGE_INTEGER b; QueryPerformanceCounter(&b);
    if (g_pfile) {
        const double f = 1000.0 / double(g_freq.QuadPart);
        fprintf(g_pfile, "%.3f,%.3f,%.3f,%u,%u\n", double(a.QuadPart - g_t0.QuadPart) * f,
                double(a.QuadPart - g_pprev.QuadPart) * f, double(b.QuadPart - a.QuadPart) * f, sync, flags);
        g_pprev = a;
        if ((++g_prows % 600) == 0) fflush(g_pfile);
    }
    return hr;
}

void InstallPresentHook();   // defined below Init()

// For A/B tests: flag files in the frametiming folder set Offline Delay Reduction for this
// session (not saved to the ini), so ON/OFF stretches can be recorded without the menu. Checked every 30 frames.
//   set_on.flag -> ON, set_off.flag -> OFF (the file is deleted once applied)
void CheckFlagFiles() {
    for (int on = 0; on < 2; ++on) {
        const std::wstring f = g_dir + (on ? L"\\set_on.flag" : L"\\set_off.flag");
        if (GetFileAttributesW(f.c_str()) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileW(f.c_str());
            t7plus::g_cfg.localLatencyReduction = on != 0;
            t7plus::Log("[FrameTiming] flag file: Offline Delay Reduction -> %s (test toggle, not saved)", on ? "ON" : "OFF");
        }
    }
}

bool Open() {
    if (g_file) return true;
    if (g_failed) return false;
    MakePaths();
    const std::wstring dir = g_dir;
    const std::wstring name = L"\\ft_" + g_stamp + L".csv";
    g_file = _wfsopen((dir + name).c_str(), L"w", _SH_DENYWR);
    if (!g_file) { g_failed = true; t7plus::Log("[FrameTiming] could not create the CSV in %ls", dir.c_str()); return false; }
    setvbuf(g_file, nullptr, _IOFBF, 1 << 16);
    fprintf(g_file, "t_ms,dt_ms,adv,sim_dt_ms,mode,stage,offline_setting,delay_4f4,delay_4d0\n");
    t7plus::Log("[FrameTiming] Logging every battle frame to %ls%ls", dir.c_str(), name.c_str());
    return true;
}
} // namespace

void OnBattleTick(uint8_t bAdvanceSim, float deltaTime, int mode, int stageId) {
    if (!t7plus::g_cfg.frameTimingLog || !Open()) return;
    static bool presentTried = false;
    if (!presentTried) { presentTried = true; InstallPresentHook(); }
    if ((g_rows % 30) == 0) CheckFlagFiles();
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    const double tMs  = double(now.QuadPart - g_t0.QuadPart)   * 1000.0 / double(g_freq.QuadPart);
    const double dtMs = double(now.QuadPart - g_prev.QuadPart) * 1000.0 / double(g_freq.QuadPart);
    g_prev = now;
    int d4f4 = -1, d4d0 = -1;
    __try {
        uint8_t* bb = *reinterpret_cast<uint8_t**>(t7plus::g_base + RVA_BATTLE_BRIDGE_PTR);
        if (bb) { d4f4 = *reinterpret_cast<int32_t*>(bb + 0x4F4); d4d0 = *reinterpret_cast<int32_t*>(bb + 0x4D0); }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    fprintf(g_file, "%.3f,%.3f,%u,%.3f,%d,%d,%d,%d,%d\n", tMs, dtMs, unsigned(bAdvanceSim), double(deltaTime) * 1000.0,
            mode, stageId, t7plus::g_cfg.localLatencyReduction ? 1 : 0, d4f4, d4d0);
    if ((++g_rows % 600) == 0) fflush(g_file);   // ~every 10 s at 60 fps
}

void Init() {
    // Only the clock and paths here. The Present hook is made on the first battle frame: a second D3D11 device during dll start,
    // before the engine has made its own, can hang the boot.
    if (t7plus::g_cfg.frameTimingLog) MakePaths();
}

namespace {
void InstallPresentHook() {
    // Find IDXGISwapChain::Present (vtable slot 8) from a throwaway device + swapchain on a hidden window.
    HMODULE d3d = LoadLibraryW(L"d3d11.dll");
    auto create = d3d ? reinterpret_cast<PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN>(
                            GetProcAddress(d3d, "D3D11CreateDeviceAndSwapChain")) : nullptr;
    if (!create) { t7plus::Log("[FrameTiming] d3d11 not available; display timing off."); return; }
    WNDCLASSEXW wc{ sizeof(wc) }; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"T7PlusFrameTimingDummy";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPED, 0, 0, 8, 8, nullptr, nullptr, wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1; sd.BufferDesc.Width = 8; sd.BufferDesc.Height = 8;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd; sd.SampleDesc.Count = 1; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    IDXGISwapChain* sc = nullptr; ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
    HRESULT hr = create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, &ctx);
    void* present = nullptr;
    if (SUCCEEDED(hr) && sc) present = (*reinterpret_cast<void***>(sc))[8];
    if (ctx) ctx->Release();
    if (dev) dev->Release();
    if (sc) sc->Release();
    if (hwnd) DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    if (!present) { t7plus::Log("[FrameTiming] dummy swapchain failed (hr=0x%08X); display timing off.", unsigned(hr)); return; }
    const std::wstring path = g_dir + L"\\pt_" + g_stamp + L".csv";
    g_pfile = _wfsopen(path.c_str(), L"w", _SH_DENYWR);
    if (!g_pfile) return;
    setvbuf(g_pfile, nullptr, _IOFBF, 1 << 16);
    fprintf(g_pfile, "t_ms,dt_ms,call_ms,sync,flags\n");
    const bool ok = MH_CreateHook(present, reinterpret_cast<LPVOID>(&Hook_Present), reinterpret_cast<LPVOID*>(&g_origPresent)) == MH_OK
                 && MH_EnableHook(present) == MH_OK;
    t7plus::Log("[FrameTiming] Present hook %s -> %ls", ok ? "installed" : "FAILED", path.c_str());
    if (!ok) { fclose(g_pfile); g_pfile = nullptr; }
}
} // namespace

void Shutdown() {
    if (g_file) { fflush(g_file); fclose(g_file); g_file = nullptr; }
    if (g_pfile) { FILE* f = g_pfile; g_pfile = nullptr; fflush(f); fclose(f); }
}
} // namespace frame_timing
