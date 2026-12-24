// CPU-only unit tests for borderless window helpers and vtable hook utility.
#include <windows.h>
#include "../include/borderless_window.hpp"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>

static int fake_original() { return 1; }
static int fake_hook() { return 2; }

static void test_style_helpers() {
    LONG_PTR framed = WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPSIBLINGS;
    LONG_PTR stripped = acv::borderless_style(framed);
    assert((stripped & WS_POPUP) == WS_POPUP);
    assert((stripped & WS_VISIBLE) == WS_VISIBLE);
    assert((stripped & WS_CLIPSIBLINGS) == WS_CLIPSIBLINGS);
    assert(!(stripped & (WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_BORDER | WS_DLGFRAME)));

    LONG_PTR ex = WS_EX_APPWINDOW | WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE;
    LONG_PTR ex_stripped = acv::borderless_ex_style(ex);
    assert((ex_stripped & WS_EX_APPWINDOW) == WS_EX_APPWINDOW);
    assert(!(ex_stripped & (WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE)));
}

static void test_present_params() {
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = FALSE;
    pp.FullScreen_RefreshRateInHz = 144;
    HWND focus = reinterpret_cast<HWND>(0x1234);
    HWND device_win = reinterpret_cast<HWND>(0x5678);

    assert(acv::resolve_target_window(&pp, focus) == focus);
    pp.hDeviceWindow = device_win;
    assert(acv::resolve_target_window(&pp, focus) == device_win);

    acv::configure_borderless_pp(&pp);
    assert(pp.Windowed == TRUE);
    assert(pp.FullScreen_RefreshRateInHz == 0);
    assert(acv::strip_nowinkey(0x16u) == 0x06u);
    assert(acv::strip_nowinkey(0x06u) == 0x06u);
    assert(acv::strip_nowinkey(0x05u) == 0x05u);
    assert(acv::strip_nowinkey(0x15u) == 0x05u);
}

static void test_vtable_hook() {
    void* vtable[20]{};
    vtable[acv::d3d9_create_device_slot] = reinterpret_cast<void*>(&fake_original);
    struct FakeObj { void** table; } obj{vtable};
    void* saved = nullptr;

    assert(acv::install_vtable_hook(&obj, acv::d3d9_create_device_slot, reinterpret_cast<void*>(&fake_hook), &saved));
    assert(saved == reinterpret_cast<void*>(&fake_original));
    assert(vtable[acv::d3d9_create_device_slot] == reinterpret_cast<void*>(&fake_hook));

    // Idempotent second call must preserve the saved original pointer.
    assert(acv::install_vtable_hook(&obj, acv::d3d9_create_device_slot, reinterpret_cast<void*>(&fake_hook), &saved));
    assert(saved == reinterpret_cast<void*>(&fake_original));

    void* slot = reinterpret_cast<void*>(&fake_original);
    void* saved_slot = nullptr;
    assert(acv::replace_pointer_slot(&slot, reinterpret_cast<void*>(&fake_hook), &saved_slot));
    assert(saved_slot == reinterpret_cast<void*>(&fake_original));
    assert(slot == reinterpret_cast<void*>(&fake_hook));
    assert(acv::replace_pointer_slot(&slot, reinterpret_cast<void*>(&fake_hook), &saved_slot));
    assert(saved_slot == reinterpret_cast<void*>(&fake_original));

    void* table[8]{};
    table[3] = reinterpret_cast<void*>(&fake_original);
    void** found = acv::find_pointer_slot_near(reinterpret_cast<uintptr_t>(&table[5]), 64,
                                               reinterpret_cast<void*>(&fake_original));
    assert(found == &table[3]);
    assert(acv::find_pointer_slot_near(reinterpret_cast<uintptr_t>(&table[5]), 64,
                                       reinterpret_cast<void*>(&fake_hook)) == nullptr);
}

static void test_apply_borderless_window() {
    HWND hwnd = CreateWindowExA(
        WS_EX_CLIENTEDGE | WS_EX_WINDOWEDGE,
        "STATIC", "borderless test",
        WS_OVERLAPPEDWINDOW,
        50, 50, 320, 240,
        nullptr, nullptr, GetModuleHandleA(nullptr), nullptr);
    assert(hwnd != nullptr);

    RECT target{10, 20, 410, 320};
    assert(acv::apply_borderless_window(hwnd, target));

    LONG_PTR style = GetWindowLongPtrA(hwnd, GWL_STYLE);
    LONG_PTR ex_style = GetWindowLongPtrA(hwnd, GWL_EXSTYLE);
    assert((style & WS_POPUP) == WS_POPUP);
    assert(!(style & (WS_CAPTION | WS_THICKFRAME | WS_SYSMENU)));
    assert(!(ex_style & (WS_EX_CLIENTEDGE | WS_EX_WINDOWEDGE)));

    RECT actual{};
    assert(GetWindowRect(hwnd, &actual));
    assert(actual.left == target.left && actual.top == target.top &&
           actual.right == target.right && actual.bottom == target.bottom);
    DestroyWindow(hwnd);
}

static void test_requested_flag() {
    SetEnvironmentVariableA("ACV_BORDERLESS", nullptr);
    assert(!acv::borderless_requested(nullptr));
    assert(!acv::borderless_requested("C:\\nonexistent_dir_acv_test\\d3d9.dll"));

    SetEnvironmentVariableA("ACV_BORDERLESS", "1");
    assert(acv::borderless_requested(nullptr));
    SetEnvironmentVariableA("ACV_BORDERLESS", "0");
    assert(!acv::borderless_requested(nullptr));
    SetEnvironmentVariableA("ACV_BORDERLESS", nullptr);

    char temp_dir[MAX_PATH]{};
    DWORD n = GetTempPathA(sizeof temp_dir, temp_dir);
    assert(n > 0 && n < sizeof temp_dir);
    char marker[MAX_PATH]{};
    char fake_dll[MAX_PATH]{};
    snprintf(marker, sizeof marker, "%sborderless.enabled", temp_dir);
    snprintf(fake_dll, sizeof fake_dll, "%sd3d9.dll", temp_dir);
    HANDLE f = CreateFileA(marker, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    assert(f != INVALID_HANDLE_VALUE);
    CloseHandle(f);
    assert(acv::borderless_requested(fake_dll));
    DeleteFileA(marker);
    assert(!acv::borderless_requested(fake_dll));
}

int main() {
    test_style_helpers();
    test_present_params();
    test_vtable_hook();
    test_apply_borderless_window();
    test_requested_flag();
    puts("Borderless window helpers: PASS");
    return 0;
}
