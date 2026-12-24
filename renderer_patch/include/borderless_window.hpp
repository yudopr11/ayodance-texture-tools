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
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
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
    if (*slot == replacement) return true;
    DWORD old_protect = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_protect)) return false;
    if (!*original_out) *original_out = *slot;
    *slot = replacement;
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

inline void configure_borderless_pp(D3DPRESENT_PARAMETERS* pp) {
    if (!pp) return;
    pp->Windowed = TRUE;
    pp->FullScreen_RefreshRateInHz = 0;
}

inline bool apply_borderless_window(HWND hwnd, const RECT& rect) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    LONG width = rect.right - rect.left;
    LONG height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) return false;

    LONG_PTR old_style = GetWindowLongPtrA(hwnd, GWL_STYLE);
    LONG_PTR new_style = borderless_style(old_style);
    if (new_style != old_style) SetWindowLongPtrA(hwnd, GWL_STYLE, new_style);

    LONG_PTR old_ex = GetWindowLongPtrA(hwnd, GWL_EXSTYLE);
    LONG_PTR new_ex = borderless_ex_style(old_ex);
    if (new_ex != old_ex) SetWindowLongPtrA(hwnd, GWL_EXSTYLE, new_ex);

    return SetWindowPos(hwnd, HWND_TOP, rect.left, rect.top, width, height,
                        SWP_FRAMECHANGED | SWP_NOOWNERZORDER) != FALSE;
}

inline bool apply_borderless_to_monitor(HWND hwnd, RECT* out_rect) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof info;
    if (!monitor || !GetMonitorInfoA(monitor, &info)) return false;
    if (out_rect) *out_rect = info.rcMonitor;
    return apply_borderless_window(hwnd, info.rcMonitor);
}

inline bool install_vtable_hook(void* com_object, size_t slot_index, void* replacement, void** original_out) {
    if (!com_object || !replacement || !original_out) return false;
    void** vtable = *reinterpret_cast<void***>(com_object);
    if (!vtable) return false;
    void** slot = vtable + slot_index;
    if (*slot == replacement) return true;
    DWORD old_protect = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_protect)) return false;
    if (!*original_out) *original_out = *slot;
    *slot = replacement;
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), old_protect, &ignored);
    return true;
}

} // namespace acv
