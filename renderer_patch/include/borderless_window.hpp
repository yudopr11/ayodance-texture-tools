#pragma once
#include <windows.h>
#include <d3d9.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace acv {

// IDirect3D9::CreateDevice and IDirect3DDevice9::Reset are both vtable slot 16
// (after IUnknown[0..2] and 13 interface methods).
inline constexpr size_t d3d9_create_device_slot = 16;
inline constexpr size_t d3d9_device_reset_slot = 16;

// IDirectInput8::CreateDevice is vtable slot 3 (offset 0x0C);
// IDirectInputDevice8::SetCooperativeLevel is vtable slot 13 (offset 0x34).
inline constexpr size_t dinput8_create_device_slot = 3;
inline constexpr size_t dinput8_device_set_coop_slot = 13;
inline constexpr DWORD acv_discl_nowinkey = 0x10u;

inline DWORD strip_nowinkey(DWORD flags) {
    return flags & ~acv_discl_nowinkey;
}

inline void** find_pointer_slot_near(uintptr_t center, uintptr_t radius, void* target_proc) {
    if (!center || !radius || !target_proc) return nullptr;
    uintptr_t start = center > radius ? (center - radius) & ~uintptr_t(sizeof(void*) - 1) : sizeof(void*);
    uintptr_t end = center + radius;
    if (end < center) return nullptr;
    for (uintptr_t addr = start; addr < end;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof mbi)) break;
        uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (region_end <= addr) break;
        bool readable = mbi.State == MEM_COMMIT &&
            !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
            (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                            PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
        if (readable) {
            uintptr_t scan_end = region_end < end ? region_end : end;
            for (uintptr_t p = addr; p + sizeof(void*) <= scan_end; p += sizeof(void*)) {
                auto** slot = reinterpret_cast<void**>(p);
                if (*slot == target_proc) return slot;
            }
        }
        addr = region_end;
    }
    return nullptr;
}

inline void** find_iat_slot_by_proc(void* module_base, const char* dll_name, void* target_proc) {
    if (!module_base || !dll_name || !target_proc) return nullptr;
    auto* base = static_cast<uint8_t*>(module_base);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return nullptr;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
    auto dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return nullptr;
    auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    for (; desc->Name; ++desc) {
        const char* name = reinterpret_cast<const char*>(base + desc->Name);
        if (_stricmp(name, dll_name) != 0) continue;
        if (!desc->FirstThunk) continue;
        auto* thunk = reinterpret_cast<void**>(base + desc->FirstThunk);
        for (; *thunk; ++thunk) {
            if (*thunk == target_proc) return thunk;
        }
    }
    return nullptr;
}

inline bool replace_pointer_slot(void** slot, void* replacement, void** original_out) {
    if (!slot || !replacement || !original_out) return false;
    // Plain read first: slot may live in PAGE_READONLY (.rdata/vtable), where LOCK CMPXCHG faults.
    if (*slot == replacement) return true;
    DWORD old_protect = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_protect)) return false;
    void* current = *slot;
    if (current != replacement) {
        // Publish original BEFORE installing replacement so concurrent callers never see null.
        InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(original_out), current, nullptr);
        InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot), replacement);
    }
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), old_protect, &ignored);
    return true;
}

inline bool borderless_requested(const char* module_path) {
    char env[2]{};
    if (GetEnvironmentVariableA("ACV_BORDERLESS", env, sizeof env) == 1 && env[0] == '1') return true;
    char marker[MAX_PATH];
    if (!module_path || strlen(module_path) >= sizeof marker) return false;
    strcpy(marker, module_path);
    char* slash = strrchr(marker, '\\');
    if (!slash || size_t(slash - marker) + sizeof("\\borderless.enabled") > sizeof marker) return false;
    strcpy(slash, "\\borderless.enabled");
    DWORD attributes = GetFileAttributesA(marker);
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

inline LONG_PTR borderless_style(LONG_PTR style) {
    constexpr LONG_PTR remove =
        WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_BORDER | WS_DLGFRAME;
    return (style & ~remove) | WS_POPUP;
}

inline LONG_PTR borderless_ex_style(LONG_PTR ex_style) {
    constexpr LONG_PTR remove =
        WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE;
    return ex_style & ~remove;
}

inline HWND resolve_target_window(const D3DPRESENT_PARAMETERS* pp, HWND focus_window) {
    if (pp && pp->hDeviceWindow) return pp->hDeviceWindow;
    return focus_window;
}

enum class BorderlessSwapMode : int {
    Default = 0, // Keep game's SwapEffect and BackBufferCount
    Triple = 1,  // Keep DISCARD, bump BackBufferCount to at least 2
    Copy = 2,    // Use D3DSWAPEFFECT_COPY (BackBufferCount=1) when non-MSAA to avoid legacy DirectFlip/MPO stutter
};

inline void configure_borderless_pp(D3DPRESENT_PARAMETERS* pp,
                                    BorderlessSwapMode swap_mode = BorderlessSwapMode::Default) {
    if (!pp) return;
    pp->Windowed = TRUE;
    pp->FullScreen_RefreshRateInHz = 0;
    if (swap_mode == BorderlessSwapMode::Copy) {
        if (pp->MultiSampleType == D3DMULTISAMPLE_NONE) {
            pp->SwapEffect = D3DSWAPEFFECT_COPY;
            pp->BackBufferCount = 1;
        } else if (pp->SwapEffect == D3DSWAPEFFECT_DISCARD && pp->BackBufferCount < 2) {
            pp->BackBufferCount = 2;
        }
    } else if (swap_mode == BorderlessSwapMode::Triple) {
        if (pp->SwapEffect == D3DSWAPEFFECT_DISCARD && pp->BackBufferCount < 2) {
            pp->BackBufferCount = 2;
        }
    }
}

inline BorderlessSwapMode parse_borderless_swap_mode(const char* value) {
    if (!value || !*value) return BorderlessSwapMode::Triple;
    if (_stricmp(value, "default") == 0 || strcmp(value, "0") == 0) return BorderlessSwapMode::Default;
    if (_stricmp(value, "triple") == 0 || strcmp(value, "1") == 0) return BorderlessSwapMode::Triple;
    if (_stricmp(value, "copy") == 0 || strcmp(value, "2") == 0) return BorderlessSwapMode::Copy;
    return BorderlessSwapMode::Triple;
}

inline BorderlessSwapMode load_borderless_swap_mode(const char* module_path) {
    char env[16]{};
    DWORD n = GetEnvironmentVariableA("ACV_BORDERLESS_SWAP", env, sizeof env);
    if (n > 0 && n < sizeof env) return parse_borderless_swap_mode(env);
    char ini[MAX_PATH];
    if (!module_path || strlen(module_path) >= sizeof ini) return BorderlessSwapMode::Triple;
    strcpy(ini, module_path);
    char* slash = strrchr(ini, '\\');
    if (!slash || size_t(slash - ini) + sizeof("\\fps.ini") > sizeof ini) return BorderlessSwapMode::Triple;
    strcpy(slash, "\\fps.ini");
    DWORD attrs = GetFileAttributesA(ini);
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) return BorderlessSwapMode::Triple;
    char buf[16]{};
    GetPrivateProfileStringA("borderless", "swap", "", buf, sizeof buf, ini);
    return parse_borderless_swap_mode(buf);
}

inline bool apply_borderless_window(HWND hwnd, const RECT& rect, bool allow_zorder = true, bool* out_changed = nullptr) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    LONG width = rect.right - rect.left;
    LONG height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) return false;

    LONG_PTR old_style = GetWindowLongPtrA(hwnd, GWL_STYLE);
    LONG_PTR new_style = borderless_style(old_style);
    bool style_changed = new_style != old_style;
    if (style_changed) SetWindowLongPtrA(hwnd, GWL_STYLE, new_style);

    LONG_PTR old_ex = GetWindowLongPtrA(hwnd, GWL_EXSTYLE);
    LONG_PTR new_ex = borderless_ex_style(old_ex);
    bool ex_changed = new_ex != old_ex;
    if (ex_changed) SetWindowLongPtrA(hwnd, GWL_EXSTYLE, new_ex);

    RECT current{};
    bool have_rect = GetWindowRect(hwnd, &current) != FALSE;
    bool rect_changed = !have_rect ||
        current.left != rect.left || current.top != rect.top ||
        current.right != rect.right || current.bottom != rect.bottom;

    bool changed = style_changed || ex_changed || rect_changed;
    if (out_changed) *out_changed = changed;
    if (!changed) return true;

    UINT flags = SWP_NOOWNERZORDER;
    if (style_changed || ex_changed) flags |= SWP_FRAMECHANGED;
    if (!allow_zorder) flags |= SWP_NOZORDER | SWP_NOACTIVATE;

    return SetWindowPos(hwnd, allow_zorder ? HWND_TOP : nullptr, rect.left, rect.top, width, height,
                        flags) != FALSE;
}

inline bool apply_borderless_to_monitor(HWND hwnd, RECT* out_rect, bool allow_zorder = true, bool* out_changed = nullptr) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof info;
    if (!monitor || !GetMonitorInfoA(monitor, &info)) return false;
    if (out_rect) *out_rect = info.rcMonitor;
    return apply_borderless_window(hwnd, info.rcMonitor, allow_zorder, out_changed);
}

inline bool clamp_borderless_windowpos(HWND hwnd, WINDOWPOS* wp) {
    if (!hwnd || !wp || !IsWindow(hwnd)) return false;
    if ((wp->flags & (SWP_NOMOVE | SWP_NOSIZE)) == (SWP_NOMOVE | SWP_NOSIZE)) return false;
    if ((wp->flags & SWP_HIDEWINDOW) || IsIconic(hwnd)) return false;
    if (!(wp->flags & SWP_NOMOVE) && (wp->x <= -30000 || wp->y <= -30000)) return false;
    HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof info;
    if (!monitor || !GetMonitorInfoA(monitor, &info)) return false;
    LONG width = info.rcMonitor.right - info.rcMonitor.left;
    LONG height = info.rcMonitor.bottom - info.rcMonitor.top;
    if (width <= 0 || height <= 0) return false;
    wp->x = info.rcMonitor.left;
    wp->y = info.rcMonitor.top;
    wp->cx = width;
    wp->cy = height;
    wp->flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
    return true;
}

struct FpsConfig {
    bool enabled;
    int fps;    // 0 = uncapped, >0 = target FPS cap
    int bg_fps; // 0 = same as fps, >0 = target FPS cap when unfocused
};

inline bool is_window_foreground(HWND target, HWND foreground) {
    if (!target || !foreground) return true;
    if (target == foreground) return true;
    return GetAncestor(foreground, GA_ROOTOWNER) == target ||
           GetAncestor(target, GA_ROOTOWNER) == foreground;
}

inline int clamp_fps_value(int value) {
    if (value < 0) return 0;
    if (value > 1000) return 1000;
    return value;
}

inline int effective_fps_cap(const FpsConfig& cfg, bool focused) {
    if (!cfg.enabled) return 0;
    if (!focused && cfg.bg_fps > 0) return cfg.bg_fps;
    return cfg.fps;
}

inline FpsConfig load_fps_config(const char* module_path) {
    FpsConfig cfg{false, 0, 0};
    char env[16]{};
    DWORD n = GetEnvironmentVariableA("ACV_FPS_CAP", env, sizeof env);
    if (n > 0 && n < sizeof env) {
        cfg.enabled = true;
        cfg.fps = clamp_fps_value(atoi(env));
        char bg_env[16]{};
        DWORD bn = GetEnvironmentVariableA("ACV_BG_FPS_CAP", bg_env, sizeof bg_env);
        if (bn > 0 && bn < sizeof bg_env) cfg.bg_fps = clamp_fps_value(atoi(bg_env));
        return cfg;
    }
    char ini[MAX_PATH];
    if (!module_path || strlen(module_path) >= sizeof ini) return cfg;
    strcpy(ini, module_path);
    char* slash = strrchr(ini, '\\');
    if (!slash || size_t(slash - ini) + sizeof("\\fps.ini") > sizeof ini) return cfg;
    strcpy(slash, "\\fps.ini");
    DWORD attrs = GetFileAttributesA(ini);
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) return cfg;
    cfg.enabled = true;
    cfg.fps = clamp_fps_value(static_cast<int>(GetPrivateProfileIntA("fps", "fps", 0, ini)));
    cfg.bg_fps = clamp_fps_value(static_cast<int>(GetPrivateProfileIntA("fps", "bg_fps", 0, ini)));
    return cfg;
}

inline bool is_readable_memory(const MEMORY_BASIC_INFORMATION& mbi) {
    return mbi.State == MEM_COMMIT &&
           !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
           (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                           PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

inline bool is_frame_cap_sleep_caller(const void* ret_addr) {
    if (!ret_addr) return false;
    auto addr = reinterpret_cast<uintptr_t>(ret_addr);
    if (addr < 21) return false;
    auto* p = reinterpret_cast<const uint8_t*>(ret_addr);
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p - 21, &mbi, sizeof mbi)) return false;
    uintptr_t start = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    uintptr_t end = start + mbi.RegionSize;
    if (end <= start || !is_readable_memory(mbi)) return false;
    if (addr - 21 < start || addr > end) return false;
    // Matches Audition's hardcoded 200 FPS limiter:
    //   movss xmm0, [g_fps]     ; f3 0f 10 05 <addr>
    //   comiss xmm0, [40.0f]    ; 0f 2f 05 <addr>
    //   jbe +4                  ; 76 04
    //   push 5                  ; 6a 05
    //   call esi (Sleep)        ; ff d6   <-- ret_addr is right after call
    return p[-21] == 0xf3 && p[-20] == 0x0f && p[-19] == 0x10 && p[-18] == 0x05 &&
           p[-13] == 0x0f && p[-12] == 0x2f && p[-11] == 0x05 &&
           p[-6] == 0x76 && p[-5] == 0x04 &&
           p[-4] == 0x6a && p[-3] == 0x05 &&
           p[-2] == 0xff && p[-1] == 0xd6;
}

inline bool is_focus_loop_sleep_caller(const void* ret_addr) {
    if (!ret_addr) return false;
    auto addr = reinterpret_cast<uintptr_t>(ret_addr);
    if (addr < 17 || addr > UINTPTR_MAX - 7) return false;
    auto* p = reinterpret_cast<const uint8_t*>(ret_addr);
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p - 17, &mbi, sizeof mbi)) return false;
    uintptr_t start = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    uintptr_t end = start + mbi.RegionSize;
    if (end <= start || !is_readable_memory(mbi)) return false;
    if (addr - 17 < start || addr + 7 > end) return false;
    // Matches Audition's unfocused PeekMessageA loop:
    //   cmp dword [g_app_active], 0  ; 83 3d <addr> 00
    //   jne skip                     ; 0f 85 <rel32>
    //   push 100                     ; 6a 64
    //   call edi (Sleep)             ; ff d7
    //   cmp dword [g_app_active], 0  ; 83 3d <addr> 00   <-- ret_addr
    return p[-17] == 0x83 && p[-16] == 0x3d && p[-11] == 0x00 &&
           p[-10] == 0x0f && p[-9] == 0x85 &&
           p[-4] == 0x6a && p[-3] == 0x64 &&
           p[-2] == 0xff && p[-1] == 0xd7 &&
           p[0] == 0x83 && p[1] == 0x3d && p[6] == 0x00 &&
           memcmp(p - 15, p + 2, 4) == 0;
}

inline bool install_vtable_hook(void* com_object, size_t slot_index, void* replacement, void** original_out) {
    if (!com_object || !replacement || !original_out) return false;
    void** vtable = *reinterpret_cast<void***>(com_object);
    if (!vtable) return false;
    return replace_pointer_slot(vtable + slot_index, replacement, original_out);
}

} // namespace acv
