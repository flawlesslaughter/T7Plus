#pragma once
#include "t7plus_common.h"
#include <windows.h>
#include <cstdint>

// Reads and optionally writes a number ("width", "y", ...) of something on screen in one of the game's menu movies,
// the way the game's own clip functions do it (e.g. 0x4590F0). exe 0x63EB1C19.
namespace swf_number {
constexpr uintptr_t RVA_GFX_MOVIE   = 0x00F42E80;     // (player = swf +0x50) -> the menu engine's movie
constexpr uintptr_t RVA_GFX_GET_VAR = 0x01DBEE10;     // (movie, value*, path): any object by its full path

// Type & 0x8F: 0xA = something on screen; 0x40 = to be released
struct GfxValue { uint64_t link[2] = { ~0ull, ~0ull }; void* iface = nullptr; uint32_t type = 0, pad = 0; union { double num; void* obj; } v = {}; uint64_t spare[2] = {}; };

// write = null: only read. Object interface: [2] release, [4] get member, [5] set member.
inline bool Access(void* swf, const char* path, const char* member, double* now, const double* write = nullptr) {
    using Get_t = bool(__fastcall*)(void*, void*, const char*, GfxValue*, bool);
    using Set_t = bool(__fastcall*)(void*, void*, const char*, const GfxValue*, bool);
    __try {
        void* player = *reinterpret_cast<void**>(static_cast<uint8_t*>(swf) + 0x50);
        void* movie = player ? reinterpret_cast<void*(__fastcall*)(void*)>(t7plus::g_base + RVA_GFX_MOVIE)(player) : nullptr;
        if (!movie) return false;
        GfxValue f, w;
        reinterpret_cast<void(__fastcall*)(void*, GfxValue*, const char*)>(t7plus::g_base + RVA_GFX_GET_VAR)(movie, &f, path);
        bool ok = false;
        if ((f.type & 0x8F) == 0xA && f.iface) {
            void** vt = *reinterpret_cast<void***>(f.iface);
            // only when a sane number comes back; a new one is written in the same form
            if (reinterpret_cast<Get_t>(vt[4])(f.iface, f.v.obj, member, &w, true) && !(w.type & 0x40) && w.v.num > -5000.0 && w.v.num < 5000.0) {
                *now = w.v.num;
                ok = true;
                if (write) { w.v.num = *write; ok = reinterpret_cast<Set_t>(vt[5])(f.iface, f.v.obj, member, &w, true); }
            }
        }
        if ((f.type & 0x40) && f.iface)
            reinterpret_cast<void(__fastcall*)(void*, GfxValue*, void*)>((*reinterpret_cast<void***>(f.iface))[2])(f.iface, &f, f.v.obj);
        return ok;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
} // namespace swf_number
