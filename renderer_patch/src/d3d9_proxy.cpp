// Experimental v64-only renderer shim. Install before texture loading, never by late injection.
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include "../include/texture_metadata.hpp"
#include "../include/trace_crc.hpp"
#include "../include/borderless_window.hpp"
#include "../include/archive_cache_patch.hpp"
#include "../include/archive_io_hooks.hpp"
#include "../include/archive_io_guards.hpp"
#ifdef ACV_SCOPED_CACHE_TEST
#include "../include/patch_boundary_host.hpp"
static constexpr bool scoped_cache_test = true;
#else
static constexpr bool scoped_cache_test = false;
#endif

static_assert(sizeof(void*) == 4, "Build for x86 Windows");
static HMODULE self_module;
static HMODULE volatile real_d3d9;
static HANDLE log_file = INVALID_HANDLE_VALUE;
static const GUID tag_guid = {0xa873069e,0x6206,0x43ef,{0x88,0x48,0x54,0x29,0x43,0x56,0x32,0x58}};
struct ImageInfo { UINT Width, Height, Depth, MipLevels; D3DFORMAT Format; D3DRESOURCETYPE ResourceType; int ImageFileFormat; };
using CreateTexture = HRESULT (WINAPI*)(IDirect3DDevice9*,const void*,UINT,UINT,UINT,UINT,DWORD,
    D3DFORMAT,D3DPOOL,DWORD,DWORD,D3DCOLOR,ImageInfo*,PALETTEENTRY*,IDirect3DTexture9**);
using SaveSurface = HRESULT (WINAPI*)(LPCSTR,UINT,IDirect3DSurface9*,const PALETTEENTRY*,const RECT*);
using AlphaQuery = unsigned char (__attribute__((thiscall)) *)(void*,int,int,D3DLOCKED_RECT*);
static CreateTexture original_create;
static SaveSurface original_save_surface;
static AlphaQuery original_alpha;
static uintptr_t active_create_ret;
static uintptr_t active_reload_ret;
static uintptr_t active_iat_hint;
static bool trace_textures;
static bool borderless_enabled;
static HWND volatile borderless_focus_window;
static HWND volatile borderless_subclassed_hwnd;
static WNDPROC volatile borderless_orig_wndproc;
static volatile LONG borderless_wndproc_unicode;
using D3D9CreateDevice = HRESULT (WINAPI*)(IDirect3D9*,UINT,D3DDEVTYPE,HWND,DWORD,D3DPRESENT_PARAMETERS*,IDirect3DDevice9**);
using D3D9DeviceReset = HRESULT (WINAPI*)(IDirect3DDevice9*,D3DPRESENT_PARAMETERS*);
using D3D9DevicePresent = HRESULT (WINAPI*)(IDirect3DDevice9*,const RECT*,const RECT*,HWND,const RGNDATA*);
using DwmFlushFn = HRESULT (WINAPI*)();
using DI8CreateFn = HRESULT (WINAPI*)(HINSTANCE,DWORD,REFIID,LPVOID*,LPUNKNOWN);
using DI8CreateDeviceFn = HRESULT (WINAPI*)(void*,REFGUID,void**,LPUNKNOWN);
using DI8SetCoopFn = HRESULT (WINAPI*)(void*,HWND,DWORD);
using SleepFn = VOID (WINAPI*)(DWORD);
static D3D9CreateDevice original_create_device;
static D3D9DeviceReset original_device_reset;
static D3D9DevicePresent original_device_present;
static DI8CreateFn original_di8_create;
static DI8CreateDeviceFn original_di8_create_device;
static DI8SetCoopFn original_di8_set_coop;
static SleepFn original_sleep;
static SRWLOCK hook_lock = SRWLOCK_INIT;
static bool hooks_configured;
static bool d3d9_create_device_hooked;
static bool di8_iat_hooked;
static bool sleep_iat_hooked;
static bool focus_sleep_fix_enabled;
static acv::BorderlessSyncMode borderless_sync_mode = acv::BorderlessSyncMode::Off;
static DwmFlushFn dwm_flush_fn;
static acv::FpsConfig fps_config;
static volatile LONG fps_timer_period_set;
static LONGLONG qpc_freq_ticks;
static LONGLONG next_frame_qpc;
static int last_paced_fps;
static uintptr_t exe_image_start;
static uintptr_t exe_image_end;
static volatile LONG focus_sleep_logged;
static volatile LONG frame_cap_logged;
static void* volatile cached_focus_sleep_ret;
static void* volatile cached_frame_cap_ret;
static void* volatile last_non_focus_sleep_ret;
static void* volatile last_non_frame_cap_ret;
static volatile LONG upload_sequence;
static SRWLOCK log_lock = SRWLOCK_INIT;

static void log_message(const char* message) {
    AcquireSRWLockExclusive(&log_lock);
    if (log_file == INVALID_HANDLE_VALUE) {
        char path[MAX_PATH];
        DWORD size = GetModuleFileNameA(self_module, path, MAX_PATH);
        if (!size || size >= MAX_PATH) { ReleaseSRWLockExclusive(&log_lock); return; }
        char* slash = strrchr(path, '\\');
        if (!slash || size_t(slash-path)+sizeof("\\renderer-patch.log") > sizeof path) {
            ReleaseSRWLockExclusive(&log_lock); return;
        }
        strcpy(slash, "\\renderer-patch.log");
        log_file = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (log_file != INVALID_HANDLE_VALUE) {
        SYSTEMTIME now{};
        GetSystemTime(&now);
        char line[2048];
        int count = snprintf(line,sizeof line,"%04u-%02u-%02uT%02u:%02u:%02u.%03uZ pid=%lu tid=%lu %s\r\n",
            now.wYear,now.wMonth,now.wDay,now.wHour,now.wMinute,now.wSecond,now.wMilliseconds,
            GetCurrentProcessId(),GetCurrentThreadId(),message);
        if (count > 0 && size_t(count) < sizeof line) {
            DWORD written;
            OVERLAPPED end{};
            end.Offset = end.OffsetHigh = MAXDWORD; // Atomic append even with GENERIC_WRITE for flushing.
            if (WriteFile(log_file,line,DWORD(count),&written,&end) && written == DWORD(count) && trace_textures &&
                !FlushFileBuffers(log_file)) OutputDebugStringA("ACV renderer trace flush failed\n");
        }
    }
    ReleaseSRWLockExclusive(&log_lock);
}
[[maybe_unused]] static void log_bytes_mismatch(const char* name, const void* addr, const void* exp, size_t size) {
    char buf[256];
    snprintf(buf, sizeof(buf), "INACTIVE: %s mismatch at %p", name, addr);
    log_message(buf);
    char act_hex[64]{}, exp_hex[64]{};
    const uint8_t* actual = reinterpret_cast<const uint8_t*>(addr);
    const uint8_t* expected = reinterpret_cast<const uint8_t*>(exp);
    size_t n = size < 16 ? size : 16;
    for (size_t i = 0; i < n; ++i) {
        snprintf(act_hex + i * 3, sizeof(act_hex) - i * 3, "%02x ", actual[i]);
        snprintf(exp_hex + i * 3, sizeof(exp_hex) - i * 3, "%02x ", expected[i]);
    }
    snprintf(buf, sizeof(buf), "  actual:   %s", act_hex);
    log_message(buf);
    snprintf(buf, sizeof(buf), "  expected: %s", exp_hex);
    log_message(buf);
}
[[maybe_unused]] static void dump_live_image(uint8_t* base, size_t total_size) {
    char path[MAX_PATH];
    DWORD mod_size = GetModuleFileNameA(self_module, path, MAX_PATH);
    if (!mod_size || mod_size >= MAX_PATH) return;
    char* slash = strrchr(path, '\\');
    if (!slash || size_t(slash - path) + sizeof("\\diagnostics\\live_image.bin") > sizeof path) return;
    strcpy(slash, "\\diagnostics\\live_image.bin");
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        char err[128];
        snprintf(err, sizeof(err), "DIAGNOSTIC: CreateFile failed for %s (error %lu)", path, GetLastError());
        log_message(err);
        return;
    }
    uint8_t zero_page[4096]{};
    DWORD written;
    for (size_t offset = 0; offset < total_size; offset += 4096) {
        MEMORY_BASIC_INFORMATION mbi{};
        void* addr = base + offset;
        if (VirtualQuery(addr, &mbi, sizeof(mbi)) &&
            (mbi.State == MEM_COMMIT) &&
            !(mbi.Protect & PAGE_GUARD) &&
            !(mbi.Protect & PAGE_NOACCESS)) {
            WriteFile(f, addr, 4096, &written, nullptr);
        } else {
            WriteFile(f, zero_page, 4096, &written, nullptr);
        }
    }
    CloseHandle(f);
    log_message("DIAGNOSTIC: successfully dumped live memory image to diagnostics\\live_image.bin");
}
static FARPROC real_export(const char* name) {
    HMODULE mod = static_cast<HMODULE>(
        InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(&real_d3d9), nullptr, nullptr));
    if (!mod) {
        wchar_t path[MAX_PATH];
        UINT size = GetSystemDirectoryW(path, MAX_PATH);
        if (!size || size + 11 >= MAX_PATH) return nullptr;
        wcscat(path, L"\\d3d9.dll");
        HMODULE loaded = LoadLibraryW(path);
        if (!loaded) return nullptr;
        void* prev = InterlockedCompareExchangePointer(
            reinterpret_cast<void* volatile*>(&real_d3d9), loaded, nullptr);
        if (prev) {
            FreeLibrary(loaded);
            mod = static_cast<HMODULE>(prev);
        } else {
            mod = loaded;
        }
    }
    return mod ? GetProcAddress(mod, name) : nullptr;
}
static HRESULT create_tagged(IDirect3DDevice9* device,const void* data,UINT size,
    UINT width,UINT height,UINT mips,DWORD usage,D3DFORMAT format,D3DPOOL pool,
    DWORD filter,DWORD mip_filter,D3DCOLOR color_key,ImageInfo* info,PALETTEENTRY* palette,
    IDirect3DTexture9** texture,bool ordinary_ui,uintptr_t caller=0) {
    acv::Tag tag{};
    if (!acv::parse_tag(data,size,tag))
        return original_create(device,data,size,width,height,mips,usage,format,pool,
                               filter,mip_filter,color_key,info,palette,texture);
    const void* input = data;
    UINT input_size = size;
    D3DFORMAT requested_format = format;
    UINT upload_mips = mips, actual_mips = 0;
    UINT sample_size = size < 4096 ? size : 4096;
    LONG sequence = InterlockedIncrement(&upload_sequence);
    D3DCAPS9 caps{};
    HRESULT caps_hr = E_PENDING;
    D3DSURFACE_DESC desc{};
    bool crc_ready = false;
    uint32_t crc_value = 0;
    auto report = [&](const char* stage,HRESULT hr) {
        if (!trace_textures && SUCCEEDED(hr)) return;
        if (!crc_ready) {
            crc_value = acv::trace_crc32(input,sample_size);
            crc_ready = true;
        }
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof memory;
        BOOL memory_ok = GlobalMemoryStatusEx(&memory);
        char message[1400];
        auto* header = static_cast<const uint8_t*>(input);
        snprintf(message,sizeof message,
            "UPLOAD id=%ld stage=%s hr=0x%08lx caller=0x%08lx handled=%u "
            "bytes=%u crc_bytes=%u crc32=%08x tag=%u logical=%ux%u physical=%ux%u "
            "pf=%08x fourcc=%08x bits=%u stored_mips=%u request=%ux%u mips=%u "
            "format=%u pool=%u usage=%08lx filter=%08lx mip_filter=%08lx key=%08lx "
            "upload_bytes=%u upload_format=%u upload_mips=%u caps_hr=0x%08lx max=%ux%u "
            "actual=%ux%u actual_format=%u actual_pool=%u actual_mips=%u mem_ok=%u avail_virtual=%llu avail_phys=%llu",
            sequence,stage,static_cast<unsigned long>(hr),static_cast<unsigned long>(caller),unsigned(ordinary_ui),
            input_size,sample_size,crc_value,tag.version,
            tag.logical_width,tag.logical_height,tag.physical_width,tag.physical_height,
            acv::u32(header+80),acv::u32(header+84),acv::u32(header+88),acv::u32(header+28),
            width,height,mips,unsigned(requested_format),unsigned(pool),usage,filter,mip_filter,color_key,
            size,unsigned(format),upload_mips,static_cast<unsigned long>(caps_hr),unsigned(caps.MaxTextureWidth),unsigned(caps.MaxTextureHeight),
            desc.Width,desc.Height,unsigned(desc.Format),unsigned(desc.Pool),actual_mips,unsigned(memory_ok),
            static_cast<unsigned long long>(memory.ullAvailVirtual),static_cast<unsigned long long>(memory.ullAvailPhys));
        log_message(message);
    };
    if (!ordinary_ui) {
        report("FORWARD_BEGIN",S_OK);
        HRESULT result = original_create(device,data,size,width,height,mips,usage,format,pool,
                                        filter,mip_filter,color_key,info,palette,texture);
        report("FORWARD_END",result);
        return result;
    }
    // These native loaders ignore HRESULT and copy dimensions even after a failed upload.
    if (info) { *info = {}; info->Width = tag.logical_width; info->Height = tag.logical_height; }
    if (texture) *texture = nullptr;
    if (!device || !texture || size > 64u*1024*1024) {
        report("INVALID_ARGUMENT",D3DERR_INVALIDCALL); return D3DERR_INVALIDCALL;
    }
    // Zero asks D3DX to generate a full chain; do not invent mips for single-level UI.
    if (!mips && !usage && pool == D3DPOOL_MANAGED && !color_key &&
        !(mip_filter & 0x7c000000u) && acv::u32(static_cast<const uint8_t*>(data)+28) <= 1) upload_mips = 1;
    report("CAPS_BEGIN",S_OK);
    caps_hr = device->GetDeviceCaps(&caps);
    report("CAPS_END",caps_hr);
    if (FAILED(caps_hr)) return D3DERR_NOTAVAILABLE;
    if (tag.physical_width > caps.MaxTextureWidth || tag.physical_height > caps.MaxTextureHeight) {
        report("DIMENSION_LIMIT",D3DERR_NOTAVAILABLE);
        return D3DERR_NOTAVAILABLE;
    }
    ImageInfo temporary{};
    ImageInfo* output_info = &temporary;
    uint8_t* upload = nullptr;
    if (tag.version == 2) {
        const auto* raw_bytes = static_cast<const uint8_t*>(data);
        size_t needed = acv::upload_size_parsed(raw_bytes,size,tag);
        if (!needed) { report("UPLOAD_SIZE",D3DERR_INVALIDCALL); return D3DERR_INVALIDCALL; }
        upload = static_cast<uint8_t*>(HeapAlloc(GetProcessHeap(),0,needed));
        if (!upload) { report("UPLOAD_ALLOC",E_OUTOFMEMORY); return E_OUTOFMEMORY; }
        if (!acv::prepare_upload_parsed(raw_bytes,size,tag,upload,needed)) {
            HeapFree(GetProcessHeap(),0,upload);
            report("UPLOAD_PREPARE",D3DERR_INVALIDCALL);
            return D3DERR_INVALIDCALL;
        }
        if (acv::u32(raw_bytes+80) == 0x20) format = D3DFMT_A8R8G8B8;
        data = upload;
        size = UINT(needed);
    }
    report("CREATE_BEGIN",S_OK);
    HRESULT result = original_create(device,data,size,tag.physical_width,tag.physical_height,
        upload_mips,usage,format,pool,filter,mip_filter,color_key,output_info,palette,texture);
    report("CREATE_END",result);
    if (upload) HeapFree(GetProcessHeap(),0,upload);
    if (FAILED(result)) {
        if (*texture) { (*texture)->Release(); *texture = nullptr; }
        return result;
    }
    HRESULT verify = D3DERR_NOTAVAILABLE;
    if (*texture) {
        report("DESC_BEGIN",S_OK);
        verify = (*texture)->GetLevelDesc(0,&desc);
        if (SUCCEEDED(verify)) actual_mips = (*texture)->GetLevelCount();
        report("DESC_END",verify);
        if (SUCCEEDED(verify)) {
            if (desc.Width != tag.physical_width || desc.Height != tag.physical_height ||
                !acv::minimum_pitch(desc.Width,desc.Format) ||
                (upload_mips != mips && actual_mips != upload_mips)) verify = D3DERR_NOTAVAILABLE;
            else {
                report("METADATA_BEGIN",S_OK);
                verify = (*texture)->SetPrivateData(tag_guid,&tag,sizeof tag,0);
                report("METADATA_END",verify);
            }
        }
    }
    if (FAILED(verify)) {
        report("VERIFY_FAILED",verify);
        if (*texture) (*texture)->Release();
        *texture = nullptr;
        return D3DERR_NOTAVAILABLE;
    }
    if (info) { *info = temporary; info->Width = tag.logical_width; info->Height = tag.logical_height; }
    report("UPLOAD_OK",result);
    static LONG first;
    if (InterlockedCompareExchange(&first,1,0) == 0)
        log_message("TAGGED_TEXTURE_OK: native layout metadata with verified high-resolution GPU storage");
    return result;
}
static HRESULT WINAPI hooked_create(IDirect3DDevice9* device,const void* data,UINT size,
    UINT width,UINT height,UINT mips,DWORD usage,D3DFORMAT format,D3DPOOL pool,
    DWORD filter,DWORD mip_filter,D3DCOLOR key,ImageInfo* info,PALETTEENTRY* palette,
    IDirect3DTexture9** texture) {
    auto caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    bool ordinary_ui = (caller != 0 && (caller == active_create_ret || caller == active_reload_ret));
    return create_tagged(device,data,size,width,height,mips,usage,format,pool,filter,
        mip_filter,key,info,palette,texture,ordinary_ui,caller);
}
static void tag_saved_loveparty_dds(const char* path,IDirect3DSurface9* src_surface) {
    if (!path || !src_surface || !acv::is_loveparty_photo_dds(path)) return;
    IDirect3DDevice9* device = nullptr;
    if (FAILED(src_surface->GetDevice(&device)) || !device) return;
    D3DCAPS9 caps{};
    HRESULT caps_hr = device->GetDeviceCaps(&caps);
    IDirect3DSurface9* backbuffer = nullptr;
    D3DSURFACE_DESC screen_desc{};
    HRESULT bb_hr = device->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,&backbuffer);
    if (SUCCEEDED(bb_hr) && backbuffer) {
        bb_hr = backbuffer->GetDesc(&screen_desc);
        backbuffer->Release();
    }
    device->Release();
    if (FAILED(caps_hr) || FAILED(bb_hr)) return;
    if (screen_desc.Width < 1024 || screen_desc.Height <= 768) return;
    HANDLE file = CreateFileA(path,GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ,
                              nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    uint8_t header[128]{};
    DWORD read_bytes = 0;
    bool ok = ReadFile(file,header,sizeof header,&read_bytes,nullptr) && read_bytes == sizeof header;
    acv::Tag tag{};
    if (ok && acv::tag_dds_header_v1(header,sizeof header,screen_desc.Width,screen_desc.Height,&tag)) {
        bool pow2_ok = (acv::is_power_of_two(tag.physical_width) && acv::is_power_of_two(tag.physical_height)) ||
            !(caps.TextureCaps & D3DPTEXTURECAPS_POW2) ||
            (caps.TextureCaps & D3DPTEXTURECAPS_NONPOW2CONDITIONAL);
        bool size_ok = tag.physical_width <= caps.MaxTextureWidth && tag.physical_height <= caps.MaxTextureHeight;
        if (pow2_ok && size_ok) {
            DWORD written = 0;
            if (SetFilePointer(file,32,nullptr,FILE_BEGIN) == 32 &&
                WriteFile(file,header+32,sizeof tag,&written,nullptr) && written == sizeof tag) {
                static LONG first_capture_tag;
                if (trace_textures || InterlockedCompareExchange(&first_capture_tag,1,0) == 0) {
                    char msg[256];
                    snprintf(msg,sizeof msg,
                        "CAPTURE_TAG_OK: screen=%ux%u logical=%ux%u physical=%ux%u",
                        unsigned(screen_desc.Width),unsigned(screen_desc.Height),
                        tag.logical_width,tag.logical_height,tag.physical_width,tag.physical_height);
                    log_message(msg);
                }
            }
        }
    }
    CloseHandle(file);
}
[[maybe_unused]] static HRESULT WINAPI hooked_save_surface(LPCSTR dest_file,UINT format,
    IDirect3DSurface9* src_surface,const PALETTEENTRY* palette,const RECT* src_rect) {
    HRESULT result = original_save_surface(dest_file,format,src_surface,palette,src_rect);
    if (SUCCEEDED(result) && format == 4 && src_rect) tag_saved_loveparty_dds(dest_file,src_surface);
    return result;
}
static unsigned char __attribute__((fastcall)) hooked_alpha(void* object,void*,int x,int y,
                                                            D3DLOCKED_RECT* locked) {
    auto* bytes = static_cast<uint8_t*>(object);
    auto* texture = *reinterpret_cast<IDirect3DTexture9**>(bytes+4);
    acv::Tag tag{};
    DWORD size = sizeof tag;
    if (!texture || FAILED(texture->GetPrivateData(tag_guid,&tag,&size)) || size != sizeof tag)
        return original_alpha(object,x,y,locked);
    if (x < 0 || y < 0 || uint32_t(x) >= tag.logical_width || uint32_t(y) >= tag.logical_height ||
        acv::u32(bytes+8) != tag.logical_width || acv::u32(bytes+12) != tag.logical_height) return 0;
    auto** cached = reinterpret_cast<uint8_t**>(bytes+0x42c);
    if (!*cached) {
        D3DSURFACE_DESC desc{};
        if (!locked || !locked->pBits || locked->Pitch <= 0 || FAILED(texture->GetLevelDesc(0,&desc)) ||
            desc.Width != tag.physical_width || desc.Height != tag.physical_height ||
            !acv::minimum_pitch(desc.Width,desc.Format) ||
            size_t(locked->Pitch) < acv::minimum_pitch(desc.Width,desc.Format)) {
            log_message("ERROR: unsupported tagged alpha-query format, dimensions or lock"); return 0;
        }
        size_t count = size_t(tag.logical_width)*tag.logical_height;
        if (count > 64u*1024*1024 || !client_allocate || !client_release) {
            log_message("ERROR: logical alpha cache size or allocator rejected"); return 0;
        }
        // Client malloc, not throwing operator new; native cleanup uses this same heap.
        auto* mask = static_cast<uint8_t*>(client_allocate(count));
        if (!mask) { log_message("ERROR: logical alpha cache allocation failed"); return 0; }
        if (!acv::build_alpha(mask,tag,static_cast<const uint8_t*>(locked->pBits),
                             locked->Pitch,desc.Format,desc.Width,desc.Height)) {
            client_release(mask);
            log_message("ERROR: tagged alpha cache dimensions or pitch rejected");
            return 0;
        }
        *cached = mask;
    }
    return (*cached)[size_t(y)*tag.logical_width+x];
}
[[maybe_unused]] static bool write_memory(void* destination,const void* bytes,size_t size) {
    DWORD protection;
    if (!VirtualProtect(destination,size,PAGE_EXECUTE_READWRITE,&protection)) return false;
    memcpy(destination,bytes,size);
    FlushInstructionCache(GetCurrentProcess(),destination,size);
    DWORD ignored;
    if (!VirtualProtect(destination,size,protection,&ignored)) log_message("ERROR: could not restore memory protection");
    return true;
}
using MemoryWrite = bool (*)(void*,const void*,size_t);
// The writer must return false only BEFORE modifying its destination.
struct MemoryChange { void* target; const void* before; const void* after; size_t size; };
[[maybe_unused]] static LONG install_v64_writes(MemoryWrite write,const MemoryChange* changes,size_t count) {
    for (size_t i=0;i<count;++i) if (!write(changes[i].target,changes[i].after,changes[i].size)) {
        bool restored = true;
        while (i) { --i; if (!write(changes[i].target,changes[i].before,changes[i].size)) restored = false; }
        return restored ? -1 : -2;
    }
    return 2;
}
static bool trace_requested(const char* module_path) {
    char trace[2]{};
    if (GetEnvironmentVariableA("ACV_RENDER_TRACE",trace,sizeof trace) == 1 && trace[0] == '1') return true;
    char marker[MAX_PATH];
    if (!module_path || strlen(module_path) >= sizeof marker) return false;
    strcpy(marker,module_path);
    char* slash = strrchr(marker,'\\');
    if (!slash || size_t(slash-marker)+sizeof("\\renderer-trace.enabled") > sizeof marker) return false;
    strcpy(slash,"\\renderer-trace.enabled");
    DWORD attributes = GetFileAttributesA(marker);
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}
struct ClientLayout {
    uint32_t e_lfanew;
    uint32_t size_of_image;
    uint32_t entry_point;
    bool needs_archive_cache_patch;
    bool has_save_surface_hook;
    uintptr_t alpha_addr;
    uintptr_t loader_addr;
    uintptr_t draw_addr;
    uintptr_t allocate_addr;
    uintptr_t allocate_body_addr;
    uintptr_t release_addr;
    uintptr_t create_call_addr;
    uintptr_t reload_call_addr;
    uintptr_t thunk_addr;
    uintptr_t erase_entry_addr;
    uintptr_t erase_exit_addr;
    uintptr_t sized_release_addr;
    uintptr_t slot_addr;
    uintptr_t save_thunk_addr;
    uintptr_t save_slot_addr;
    uintptr_t cache_count_addr;
    uint8_t loader[16];
    uint8_t draw[16];
    uint8_t alpha[16];
    uint8_t thunk[6];
    uint8_t save_thunk[6];
    uint8_t release[5];
    uint8_t create_call[5];
    uint8_t reload_call[5];
    uint8_t sized_release[14];
};
static constexpr ClientLayout client_layouts[] = {
    {
        0x158u, 0x03fa3000u, 0x03d8a058u, true, false,
        0x00ca2940u, 0x00ca2aa0u, 0x005377f0u, 0x00ccb6f0u, 0x00ce48e0u, 0x00cbfb76u,
        0x00ca5aa9u, 0x00ca5d0bu, 0x00cbfa8au, 0x00430ca0u, 0x00430f24u, 0x00cbfb68u,
        0x00d44534u, 0u, 0u, 0x03c2a064u,
        {0x55,0x8b,0xec,0x81,0xec,0x0c,0x01,0,0,0xa1,0xa4,0x10,0xc2,0x03,0x33,0xc5},
        {0x55,0x8b,0xec,0x81,0xec,0x84,0,0,0,0xa1,0xa4,0x10,0xc2,0x03,0x33,0xc5},
        {0x55,0x8b,0xec,0x83,0xec,0x2c,0xa1,0xa4,0x10,0xc2,0x03,0x33,0xc5,0x89,0x45,0xfc},
        {0xff,0x25,0x34,0x45,0xd4,0x00},
        {0,0,0,0,0,0},
        {0xe9,0x63,0x00,0x00,0x00},
        {0xe8,0xdc,0x9f,0x01,0x00},
        {0xe8,0x7a,0x9d,0x01,0x00},
        {0x55,0x8b,0xec,0xff,0x75,0x08,0xe8,0x6b,0,0,0,0x59,0x5d,0xc3}
    },
    {
        0x150u, 0x03fd3000u, 0x03da6058u, false, true,
        0x00cb7b50u, 0x00cb7cb0u, 0x00538040u, 0x00ce0de0u, 0x00cf9fd0u, 0x00cd520cu,
        0x00cbaec7u, 0x00cbb1d7u, 0x00cd5120u, 0x004312a0u, 0x00431524u, 0x00cd51feu,
        0x00d5b53cu, 0x00cd50deu, 0x00d5b59cu, 0x03c460ccu,
        {0x55,0x8b,0xec,0x81,0xec,0x0c,0x01,0,0,0xa1,0x74,0xd0,0xc3,0x03,0x33,0xc5},
        {0x55,0x8b,0xec,0x81,0xec,0x84,0,0,0,0xa1,0x74,0xd0,0xc3,0x03,0x33,0xc5},
        {0x55,0x8b,0xec,0x83,0xec,0x2c,0xa1,0x74,0xd0,0xc3,0x03,0x33,0xc5,0x89,0x45,0xfc},
        {0xff,0x25,0x3c,0xb5,0xd5,0x00},
        {0xff,0x25,0x9c,0xb5,0xd5,0x00},
        {0xe9,0x5d,0x00,0x00,0x00},
        {0xe8,0x54,0xa2,0x01,0x00},
        {0xe8,0x44,0x9f,0x01,0x00},
        {0x55,0x8b,0xec,0xff,0x75,0x08,0xe8,0x65,0,0,0,0x59,0x5d,0xc3}
    },
    {
        0x150u, 0x03fb3000u, 0x03d96058u, false, true,
        0x00ca84b0u, 0x00ca8610u, 0x00537fe0u, 0x00cd1820u, 0x00ceaa10u, 0x00cc5c4cu,
        0x00cab817u, 0x00cabb27u, 0x00cc5b60u, 0x00431200u, 0x00431484u, 0x00cc5c3eu,
        0x00d4b538u, 0x00cc5b1eu, 0x00d4b598u, 0x03c360b4u,
        {0x55,0x8b,0xec,0x81,0xec,0x0c,0x01,0,0,0xa1,0x04,0xd1,0xc2,0x03,0x33,0xc5},
        {0x55,0x8b,0xec,0x81,0xec,0x84,0,0,0,0xa1,0x04,0xd1,0xc2,0x03,0x33,0xc5},
        {0x55,0x8b,0xec,0x83,0xec,0x2c,0xa1,0x04,0xd1,0xc2,0x03,0x33,0xc5,0x89,0x45,0xfc},
        {0xff,0x25,0x38,0xb5,0xd4,0x00},
        {0xff,0x25,0x98,0xb5,0xd4,0x00},
        {0xe9,0x5d,0x00,0x00,0x00},
        {0xe8,0x44,0xa3,0x01,0x00},
        {0xe8,0x34,0xa0,0x01,0x00},
        {0x55,0x8b,0xec,0xff,0x75,0x08,0xe8,0x65,0,0,0,0x59,0x5d,0xc3}
    }
};
static const ClientLayout* find_client_layout(uint32_t e_lfanew, uint32_t size_of_image, uint32_t entry_point) {
    for (const auto& layout : client_layouts) {
        if (layout.e_lfanew == e_lfanew &&
            layout.size_of_image == size_of_image &&
            layout.entry_point == entry_point) {
            return &layout;
        }
    }
    return nullptr;
}
// D3D initialization follows archive setup; no exclusion-and-drain boundary is established.
static constexpr bool native_patch_startup_verified = false;
extern "C" __declspec(dllexport) BOOL WINAPI AcvInstallV64() {
    if (InterlockedCompareExchange(&install_state,1,0) != 0) return install_state == 2;
    char module_path[MAX_PATH]{};
    DWORD module_size = GetModuleFileNameA(self_module,module_path,MAX_PATH);
    trace_textures = trace_requested(module_size && module_size < MAX_PATH ? module_path : nullptr);
    log_message(trace_textures ? "SESSION: renderer diagnostics v1 trace=1" : "SESSION: renderer diagnostics v1 trace=0");
    archive_log_message = log_message;
    if (!native_patch_startup_verified && !scoped_cache_test) {
        InterlockedExchange(&install_state,-1);
        log_message("INACTIVE: candidate native patches withheld; archive-loader quiescence is not established");
        return FALSE;
    }
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (reinterpret_cast<uintptr_t>(base) != 0x00400000) {
        log_message("INACTIVE: base != 0x00400000");
        goto unsupported;
    }
    {
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || (dos->e_lfanew != 0x158 && dos->e_lfanew != 0x150)) {
            log_message("INACTIVE: e_magic or e_lfanew mismatch");
            goto unsupported;
        }
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base+dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_I386 ||
            nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
            log_message("INACTIVE: PE signature, machine, or optional magic mismatch");
            goto unsupported;
        }
        const ClientLayout* layout = find_client_layout(
            static_cast<uint32_t>(dos->e_lfanew),
            nt->OptionalHeader.SizeOfImage,
            nt->OptionalHeader.AddressOfEntryPoint);
        if (!layout) {
            char msg[128];
            snprintf(msg, sizeof msg, "INACTIVE: unsupported client layout (lfanew=0x%lx image=0x%lx entry=0x%lx)",
                static_cast<unsigned long>(dos->e_lfanew),
                static_cast<unsigned long>(nt->OptionalHeader.SizeOfImage),
                static_cast<unsigned long>(nt->OptionalHeader.AddressOfEntryPoint));
            log_message(msg);
            goto unsupported;
        }

        void* alpha_addr = reinterpret_cast<void*>(layout->alpha_addr);
        void* loader_addr = reinterpret_cast<void*>(layout->loader_addr);
        void* draw_addr = reinterpret_cast<void*>(layout->draw_addr);
        void* allocate_addr = reinterpret_cast<void*>(layout->allocate_addr);
        void* allocate_body_addr = reinterpret_cast<void*>(layout->allocate_body_addr);
        void* release_addr = reinterpret_cast<void*>(layout->release_addr);
        void* create_call_addr = reinterpret_cast<void*>(layout->create_call_addr);
        void* reload_call_addr = reinterpret_cast<void*>(layout->reload_call_addr);
        void* thunk_addr = reinterpret_cast<void*>(layout->thunk_addr);
        void* erase_entry_addr = reinterpret_cast<void*>(layout->erase_entry_addr);
        void* erase_exit_addr = reinterpret_cast<void*>(layout->erase_exit_addr);
        void* sized_release_addr = reinterpret_cast<void*>(layout->sized_release_addr);
        auto* slot = reinterpret_cast<CreateTexture*>(layout->slot_addr);
        void* save_thunk_addr = reinterpret_cast<void*>(layout->save_thunk_addr);
        auto* save_slot = reinterpret_cast<SaveSurface*>(layout->save_slot_addr);
        const uint32_t* cache_count_ptr = reinterpret_cast<const uint32_t*>(layout->cache_count_addr);

        const uint8_t allocate[] = {0x8b,0xff,0x55,0x8b,0xec,0x5d,0xe9,0xe5,0x91,0x01,0x00};
        const uint8_t allocate_body[] = {0x8b,0xff,0x55,0x8b,0xec,0x56,0x8b,0x75,0x08,0x83,0xfe,0xe0,0x77,0x33,0x33,0xc0};
        const uint8_t erase_entry[] = {0x55,0x8b,0xec,0x83,0xec,0x08,0x8b,0x45,0x08,0x53,0x56,0x8b,0xd9,0x89,0x45,0xfc};
        const uint8_t erase_exit[] = {0x5e,0x5b,0x8b,0xe5,0x5d,0xc2,0x04,0x00};

        auto* cache_patch = reinterpret_cast<void*>(acv::archive_cache_patch_address);
        // The scoped experiment excludes execution during publication; existing nodes retain their ABI.
        uint32_t cache_count = scoped_cache_test ? 0 : *cache_count_ptr;
        if (cache_count != 0) {
            log_message("INACTIVE: cache_count != 0");
            goto unsupported;
        }
        if (layout->needs_archive_cache_patch) {
            if (memcmp(cache_patch, acv::archive_cache_before, sizeof acv::archive_cache_before)) {
                log_bytes_mismatch("archive_cache_patch (site)", cache_patch, acv::archive_cache_before, sizeof acv::archive_cache_before);
                goto unsupported;
            }
        }
        if (memcmp(erase_entry_addr, erase_entry, sizeof erase_entry)) {
            log_bytes_mismatch("archive_erase_entry", erase_entry_addr, erase_entry, sizeof erase_entry);
            goto unsupported;
        }
        if (memcmp(erase_exit_addr, erase_exit, sizeof erase_exit)) {
            log_bytes_mismatch("archive_erase_exit", erase_exit_addr, erase_exit, sizeof erase_exit);
            goto unsupported;
        }
        if (memcmp(sized_release_addr, layout->sized_release, sizeof layout->sized_release)) {
            log_bytes_mismatch("archive_sized_release", sized_release_addr, layout->sized_release, sizeof layout->sized_release);
            goto unsupported;
        }
        if (memcmp(allocate_addr, allocate, sizeof allocate)) {
            log_bytes_mismatch("allocate", allocate_addr, allocate, sizeof allocate);
            goto unsupported;
        }
        if (memcmp(allocate_body_addr, allocate_body, sizeof allocate_body)) {
            log_bytes_mismatch("allocate_body", allocate_body_addr, allocate_body, sizeof allocate_body);
            goto unsupported;
        }
        if (memcmp(create_call_addr, layout->create_call, sizeof layout->create_call)) {
            log_bytes_mismatch("create_call", create_call_addr, layout->create_call, sizeof layout->create_call);
            goto unsupported;
        }
        if (memcmp(reload_call_addr, layout->reload_call, sizeof layout->reload_call)) {
            log_bytes_mismatch("reload_call", reload_call_addr, layout->reload_call, sizeof layout->reload_call);
            goto unsupported;
        }
        if (memcmp(release_addr, layout->release, sizeof layout->release)) {
            log_bytes_mismatch("release", release_addr, layout->release, sizeof layout->release);
            goto unsupported;
        }
        if (memcmp(loader_addr, layout->loader, sizeof layout->loader)) {
            log_bytes_mismatch("loader", loader_addr, layout->loader, sizeof layout->loader);
            goto unsupported;
        }
        if (memcmp(draw_addr, layout->draw, sizeof layout->draw)) {
            log_bytes_mismatch("draw", draw_addr, layout->draw, sizeof layout->draw);
            goto unsupported;
        }
        if (memcmp(alpha_addr, layout->alpha, sizeof layout->alpha)) {
            log_bytes_mismatch("alpha", alpha_addr, layout->alpha, sizeof layout->alpha);
            goto unsupported;
        }
        if (memcmp(thunk_addr, layout->thunk, sizeof layout->thunk)) {
            log_bytes_mismatch("thunk", thunk_addr, layout->thunk, sizeof layout->thunk);
            goto unsupported;
        }
        if (layout->has_save_surface_hook && memcmp(save_thunk_addr, layout->save_thunk, sizeof layout->save_thunk)) {
            log_bytes_mismatch("save_thunk", save_thunk_addr, layout->save_thunk, sizeof layout->save_thunk);
            goto unsupported;
        }
        auto* map_slot = reinterpret_cast<ArchiveMap*>(0x00d4414c);
        auto* unmap_slot = reinterpret_cast<ArchiveUnmap*>(0x00d44150);
        auto* read_slot = reinterpret_cast<ArchiveRead*>(0x00d4413c);
        if (!scoped_cache_test) {
            if (!acv::archive_io_ready(base,0x00400000) || archive_views.charged) {
                log_message("INACTIVE: archive_io_ready mismatch or archive_views charged");
                goto unsupported;
            }
            for (unsigned i=0;i<500;++i)
                if (reinterpret_cast<void**>(0x03c2b020)[i]) {
                    log_message("INACTIVE: unreleased view detected");
                    goto unsupported;
                }
            HMODULE kernel = GetModuleHandleA("kernel32.dll");
            original_archive_map = kernel ? reinterpret_cast<ArchiveMap>(GetProcAddress(kernel,"MapViewOfFile")) : nullptr;
            original_archive_unmap = kernel ? reinterpret_cast<ArchiveUnmap>(GetProcAddress(kernel,"UnmapViewOfFile")) : nullptr;
            original_archive_read = kernel ? reinterpret_cast<ArchiveRead>(GetProcAddress(kernel,"ReadFile")) : nullptr;
            if (!original_archive_map || !original_archive_unmap || !original_archive_read ||
                *map_slot != original_archive_map || *unmap_slot != original_archive_unmap ||
                *read_slot != original_archive_read) {
                log_message("INACTIVE: archive I/O import slot mismatch");
                goto unsupported;
            }
        }
        HMODULE d3dx = GetModuleHandleA("d3dx9_43.dll");
        original_create = d3dx ? reinterpret_cast<CreateTexture>(GetProcAddress(d3dx,"D3DXCreateTextureFromFileInMemoryEx")) : nullptr;
        if (!original_create || *slot != original_create) {
            log_message("INACTIVE: d3dx9_43 or CreateTexture slot mismatch");
            goto unsupported;
        }
        if (layout->has_save_surface_hook) {
            original_save_surface = d3dx ? reinterpret_cast<SaveSurface>(GetProcAddress(d3dx,"D3DXSaveSurfaceToFileA")) : nullptr;
            if (!original_save_surface || *save_slot != original_save_surface) {
                log_message("INACTIVE: d3dx9_43 or SaveSurface slot mismatch");
                goto unsupported;
            }
        }
        HMODULE pinned;
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCSTR>(&AcvInstallV64),&pinned)) goto unsupported;
        auto* trampoline = static_cast<uint8_t*>(VirtualAlloc(nullptr,11,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE));
        if (!trampoline) goto unsupported;
        memcpy(trampoline,layout->alpha,6);
        trampoline[6] = 0xe9;
        uint32_t back = (reinterpret_cast<uintptr_t>(alpha_addr) + 6) - (reinterpret_cast<uintptr_t>(trampoline)+11);
        memcpy(trampoline+7,&back,4);
        DWORD ignored;
        if (!VirtualProtect(trampoline,11,PAGE_EXECUTE_READ,&ignored)) {
            VirtualFree(trampoline,0,MEM_RELEASE); goto unsupported;
        }
        if (!FlushInstructionCache(GetCurrentProcess(),trampoline,11)) {
            VirtualFree(trampoline,0,MEM_RELEASE); goto unsupported;
        }
        original_alpha = reinterpret_cast<AlphaQuery>(trampoline);
        active_create_ret = layout->create_call_addr + 5;
        active_reload_ret = layout->reload_call_addr + 5;
        active_iat_hint = layout->slot_addr;
        client_allocate = reinterpret_cast<ClientAllocate>(allocate_addr);
        client_release = reinterpret_cast<ClientRelease>(release_addr);
        uint8_t jump[6] = {0xe9,0,0,0,0,0x90};
        uint32_t target = reinterpret_cast<uintptr_t>(&hooked_alpha)-(reinterpret_cast<uintptr_t>(alpha_addr)+5);
        memcpy(jump+1,&target,4);
        // Retain the trampoline after any write attempt: rollback must never leave a dangling code target.
        CreateTexture create_replacement = hooked_create;
        [[maybe_unused]] SaveSurface save_replacement = hooked_save_surface;
        ArchiveMap map_replacement = hooked_archive_map;
        ArchiveUnmap unmap_replacement = hooked_archive_unmap;
        ArchiveRead read_replacement = hooked_archive_read;
        const uint8_t scratch_before[] = {0xe8,0xe6,0xd1,0xe8,0xff};
        uint8_t scratch_after[5] = {0xe8,0,0,0,0};
        uint32_t scratch_target = uintptr_t(&hooked_archive_scratch)-0x005ab70a;
        memcpy(scratch_after+1,&scratch_target,4);
        [[maybe_unused]] const MemoryChange changes[] = {
            {alpha_addr,layout->alpha,jump,6},
            {slot,&original_create,&create_replacement,sizeof create_replacement},
            {cache_patch,acv::archive_cache_before,acv::archive_cache_after,sizeof acv::archive_cache_before},
            {read_slot,&original_archive_read,&read_replacement,sizeof read_replacement},
            {map_slot,&original_archive_map,&map_replacement,sizeof map_replacement},
            {unmap_slot,&original_archive_unmap,&unmap_replacement,sizeof unmap_replacement},
            {reinterpret_cast<void*>(0x005ab705),scratch_before,scratch_after,sizeof scratch_after}};
#ifdef ACV_SCOPED_CACHE_TEST
        acv::PatchBytes scoped[4] = {
            {alpha_addr,layout->alpha,jump,6,0},
            {slot,&original_create,&create_replacement,sizeof create_replacement,0}};
        size_t scoped_count = 2;
        if (layout->needs_archive_cache_patch) {
            scoped[scoped_count++] = {cache_patch,acv::archive_cache_before,acv::archive_cache_after,sizeof acv::archive_cache_before,0};
        }
        if (layout->has_save_surface_hook) {
            scoped[scoped_count++] = {save_slot,&original_save_surface,&save_replacement,sizeof save_replacement,0};
        }
        acv::CodeRange patch_ranges[2]{};
        size_t patch_range_count = 0;
        if (layout->needs_archive_cache_patch) {
            patch_ranges[patch_range_count++] = {acv::archive_cache_patch_address,acv::archive_cache_patch_address+sizeof acv::archive_cache_before};
        }
        patch_ranges[patch_range_count++] = {reinterpret_cast<uintptr_t>(alpha_addr),reinterpret_cast<uintptr_t>(alpha_addr)+6};

        acv::PatchCheck dependencies[13] = {
            {allocate_addr,allocate,sizeof allocate},
            {allocate_body_addr,allocate_body,sizeof allocate_body},
            {release_addr,layout->release,sizeof layout->release},
            {create_call_addr,layout->create_call,sizeof layout->create_call},
            {reload_call_addr,layout->reload_call,sizeof layout->reload_call},
            {loader_addr,layout->loader,sizeof layout->loader},
            {draw_addr,layout->draw,sizeof layout->draw},
            {alpha_addr,layout->alpha,sizeof layout->alpha},
            {thunk_addr,layout->thunk,sizeof layout->thunk},
            {erase_entry_addr,erase_entry,sizeof erase_entry},
            {erase_exit_addr,erase_exit,sizeof erase_exit},
            {sized_release_addr,layout->sized_release,sizeof layout->sized_release}};
        size_t dependency_count = 12;
        if (layout->has_save_surface_hook) dependencies[dependency_count++] = {save_thunk_addr,layout->save_thunk,sizeof layout->save_thunk};
        uintptr_t caller_stack = uintptr_t(__builtin_frame_address(0))+sizeof(void*);
        LONG written = install_scoped_at_boundary(self_module,install_state,scoped,scoped_count,
            dependencies,dependency_count,caller_stack,
            patch_ranges,patch_range_count,cache_count_ptr);
#else
        LONG written = install_v64_writes(write_memory,changes,sizeof changes/sizeof changes[0]);
#endif
        if (written == -2) {
            InterlockedExchange(&install_state,-2);
            log_message("FATAL_PARTIAL_INSTALL: native patch rollback failed; stop the pilot process");
            return FALSE;
        }
        if (written != 2) goto unsupported;
        InterlockedExchange(&install_state,2);
        log_message("ACTIVE_V64: tagged-only texture dimensions and ABI-preserving alpha query enabled");
        if (scoped_cache_test) {
            log_message("CACHE_TEST_V1: full-width eviction IDs; loader-boundary publication; archive I/O unchanged");
        } else {
            log_message("ARCHIVE_CACHE_FIX: full-width eviction IDs enabled; startup cache empty");
            log_message("ARCHIVE_IO: bounded index views, 256 MiB page budget, exact stored-byte resource reads");
        }
        return TRUE;
    }
unsupported:
    InterlockedExchange(&install_state,-1);
    log_message("INACTIVE: recovered v64 signatures/imports not present; no renderer fix enabled");
    return FALSE;
}
static double borderless_elapsed_ms(const LARGE_INTEGER& start, const LARGE_INTEGER& end) {
    LARGE_INTEGER freq{};
    if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) return 0.0;
    return static_cast<double>(end.QuadPart - start.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}
static void log_borderless_applied(const char* stage, HWND hwnd, const RECT& rect, bool ok,
                                   bool changed, double elapsed_ms, const D3DPRESENT_PARAMETERS* raw_pp,
                                   const D3DPRESENT_PARAMETERS* effective_pp = nullptr) {
    char msg[384];
    if (raw_pp) {
        const D3DPRESENT_PARAMETERS* eff = effective_pp ? effective_pp : raw_pp;
        snprintf(msg, sizeof msg,
            "BORDERLESS_%s: stage=%s hwnd=%p rect=%ld,%ld,%ldx%ld changed=%d ms=%.1f orig_win=%d bb=%ux%u swap=%u->%u count=%u->%u msaa=%u interval=0x%08lx",
            ok ? "APPLIED" : "FAILED", stage, static_cast<void*>(hwnd),
            rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
            changed ? 1 : 0, elapsed_ms,
            raw_pp->Windowed ? 1 : 0,
            static_cast<unsigned int>(raw_pp->BackBufferWidth),
            static_cast<unsigned int>(raw_pp->BackBufferHeight),
            static_cast<unsigned int>(raw_pp->SwapEffect),
            static_cast<unsigned int>(eff->SwapEffect),
            static_cast<unsigned int>(raw_pp->BackBufferCount),
            static_cast<unsigned int>(eff->BackBufferCount),
            static_cast<unsigned int>(raw_pp->MultiSampleType),
            static_cast<unsigned long>(eff->PresentationInterval));
    } else {
        snprintf(msg, sizeof msg,
            "BORDERLESS_%s: stage=%s hwnd=%p rect=%ld,%ld,%ldx%ld changed=%d ms=%.1f",
            ok ? "APPLIED" : "FAILED", stage, static_cast<void*>(hwnd),
            rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
            changed ? 1 : 0, elapsed_ms);
    }
    log_message(msg);
}
static bool install_vtable_hook_locked(void* com_object, size_t slot_index, void* replacement, void** original_out) {
    AcquireSRWLockExclusive(&hook_lock);
    bool ok = acv::install_vtable_hook(com_object, slot_index, replacement, original_out);
    ReleaseSRWLockExclusive(&hook_lock);
    return ok;
}
static void set_focus_window(HWND hwnd) {
    if (hwnd) {
        InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&borderless_focus_window), hwnd);
    }
}
static HWND get_focus_window() {
    return static_cast<HWND>(
        InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(&borderless_focus_window), nullptr, nullptr));
}
static void init_exe_image_bounds() {
    if (exe_image_end) return;
    auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) return;
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || !nt->OptionalHeader.SizeOfImage) return;
    uintptr_t start = reinterpret_cast<uintptr_t>(base);
    uintptr_t end = start + nt->OptionalHeader.SizeOfImage;
    if (end > start) {
        exe_image_start = start;
        exe_image_end = end;
    }
}
static bool is_ret_in_exe_image(const void* ret_addr) {
    if (!exe_image_end) return true;
    auto addr = reinterpret_cast<uintptr_t>(ret_addr);
    return addr >= exe_image_start && addr < exe_image_end;
}
static LRESULT CALLBACK borderless_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    WNDPROC orig = borderless_orig_wndproc;
    bool is_unicode = borderless_wndproc_unicode != 0;
    if (msg == WM_NCDESTROY && hwnd == borderless_subclassed_hwnd) {
        InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&borderless_subclassed_hwnd), nullptr);
        InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&borderless_orig_wndproc), nullptr);
    }

    if (borderless_enabled) {
        if (msg == WM_WINDOWPOSCHANGING && lparam) {
            acv::clamp_borderless_windowpos(hwnd, reinterpret_cast<WINDOWPOS*>(lparam));
        } else if (msg == WM_STYLECHANGING && lparam) {
            auto* ss = reinterpret_cast<STYLESTRUCT*>(lparam);
            if (wparam == static_cast<WPARAM>(GWL_STYLE)) {
                ss->styleNew = static_cast<DWORD>(acv::borderless_style(static_cast<LONG_PTR>(ss->styleNew)));
            } else if (wparam == static_cast<WPARAM>(GWL_EXSTYLE)) {
                ss->styleNew = static_cast<DWORD>(acv::borderless_ex_style(static_cast<LONG_PTR>(ss->styleNew)));
            }
        }
    }
    if (orig) {
        return is_unicode ? CallWindowProcW(orig, hwnd, msg, wparam, lparam)
                          : CallWindowProcA(orig, hwnd, msg, wparam, lparam);
    }
    return is_unicode ? DefWindowProcW(hwnd, msg, wparam, lparam)
                      : DefWindowProcA(hwnd, msg, wparam, lparam);
}
static void ensure_borderless_wndproc(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    if (borderless_subclassed_hwnd == hwnd) return;
    // Pin self_module so our WndProc can never be unloaded while attached to a live window.
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCSTR>(&borderless_wndproc), &pinned)) {
        return;
    }
    bool is_unicode = IsWindowUnicode(hwnd) != FALSE;
    LONG_PTR current = is_unicode
        ? GetWindowLongPtrW(hwnd, GWLP_WNDPROC)
        : GetWindowLongPtrA(hwnd, GWLP_WNDPROC);
    if (!current || current == reinterpret_cast<LONG_PTR>(&borderless_wndproc)) return;
    // Publish original WndProc BEFORE attaching our WndProc (zero locks, reentrancy-safe).
    InterlockedExchange(&borderless_wndproc_unicode, is_unicode ? 1 : 0);
    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&borderless_orig_wndproc),
                               reinterpret_cast<void*>(current));
    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&borderless_subclassed_hwnd), hwnd);
    LONG_PTR prev = is_unicode
        ? SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&borderless_wndproc))
        : SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&borderless_wndproc));
    if (!prev) {
        InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&borderless_subclassed_hwnd), nullptr);
        InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&borderless_orig_wndproc), nullptr);
    } else if (prev != current && prev != reinterpret_cast<LONG_PTR>(&borderless_wndproc)) {
        InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&borderless_orig_wndproc),
                                   reinterpret_cast<void*>(prev));
    }
}
static HRESULT WINAPI hooked_device_present(IDirect3DDevice9* device,
    const RECT* src_rect, const RECT* dst_rect, HWND dst_override, const RGNDATA* dirty) {
    HRESULT hr = original_device_present(device, src_rect, dst_rect, dst_override, dirty);
    if (SUCCEEDED(hr) && borderless_sync_mode == acv::BorderlessSyncMode::Dwm && dwm_flush_fn) {
        dwm_flush_fn();
    }
    return hr;
}
static HRESULT WINAPI hooked_device_reset(IDirect3DDevice9* device, D3DPRESENT_PARAMETERS* pp) {
    D3DPRESENT_PARAMETERS modified{};
    D3DPRESENT_PARAMETERS* effective = pp;
    if (borderless_enabled && pp) {
        modified = *pp;
        acv::configure_borderless_pp(&modified, true, borderless_sync_mode);
        effective = &modified;
    }
    LARGE_INTEGER start{};
    LARGE_INTEGER end{};
    if (borderless_enabled) QueryPerformanceCounter(&start);
    HRESULT result = original_device_reset(device, effective);
    if (borderless_enabled && FAILED(result) && pp) {
        modified = *pp;
        acv::configure_borderless_pp(&modified, false, acv::BorderlessSyncMode::Off);
        result = original_device_reset(device, &modified);
    }
    if (borderless_enabled && SUCCEEDED(result)) {
        QueryPerformanceCounter(&end);
        HWND target = acv::resolve_target_window(effective, get_focus_window());
        set_focus_window(target);
        ensure_borderless_wndproc(target);
        RECT rect{};
        bool changed = false;
        bool ok = acv::apply_borderless_to_monitor(target, &rect, false, &changed);
        log_borderless_applied("Reset", target, rect, ok, changed, borderless_elapsed_ms(start, end), pp, effective);
    }
    return result;
}
static HRESULT WINAPI hooked_create_device(IDirect3D9* d3d, UINT adapter, D3DDEVTYPE device_type,
    HWND focus_window, DWORD behavior_flags, D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out_device) {
    D3DPRESENT_PARAMETERS modified{};
    D3DPRESENT_PARAMETERS* effective = pp;
    if (borderless_enabled && pp) {
        modified = *pp;
        acv::configure_borderless_pp(&modified, true, borderless_sync_mode);
        effective = &modified;
        set_focus_window(focus_window);
    }
    LARGE_INTEGER start{};
    LARGE_INTEGER end{};
    if (borderless_enabled) QueryPerformanceCounter(&start);
    HRESULT result = original_create_device(d3d, adapter, device_type, focus_window, behavior_flags, effective, out_device);
    if (borderless_enabled && FAILED(result) && pp) {
        modified = *pp;
        acv::configure_borderless_pp(&modified, false, acv::BorderlessSyncMode::Off);
        result = original_create_device(d3d, adapter, device_type, focus_window, behavior_flags, &modified, out_device);
    }
    if (borderless_enabled && SUCCEEDED(result) && out_device && *out_device) {
        QueryPerformanceCounter(&end);
        if (!install_vtable_hook_locked(*out_device, acv::d3d9_device_reset_slot,
                reinterpret_cast<void*>(&hooked_device_reset),
                reinterpret_cast<void**>(&original_device_reset))) {
            log_message("BORDERLESS_WARN: could not hook IDirect3DDevice9::Reset");
        }
        if (borderless_sync_mode == acv::BorderlessSyncMode::Dwm && dwm_flush_fn) {
            if (!install_vtable_hook_locked(*out_device, acv::d3d9_device_present_slot,
                    reinterpret_cast<void*>(&hooked_device_present),
                    reinterpret_cast<void**>(&original_device_present))) {
                log_message("BORDERLESS_WARN: could not hook IDirect3DDevice9::Present for DwmFlush");
            }
        }
        HWND target = acv::resolve_target_window(effective, focus_window);
        set_focus_window(target);
        ensure_borderless_wndproc(target);
        RECT rect{};
        bool changed = false;
        bool ok = acv::apply_borderless_to_monitor(target, &rect, true, &changed);
        if (ok && IsWindowVisible(target)) SetForegroundWindow(target);
        log_borderless_applied("CreateDevice", target, rect, ok, changed, borderless_elapsed_ms(start, end), pp, effective);
    }
    return result;
}
static HRESULT WINAPI hooked_di8_set_coop(void* device, HWND hwnd, DWORD flags) {
    DWORD updated = acv::strip_nowinkey(flags);
    if (updated != flags) {
        char msg[128];
        snprintf(msg, sizeof msg, "DINPUT_NOWINKEY: stripped flags 0x%02lx -> 0x%02lx hwnd=%p",
                 static_cast<unsigned long>(flags), static_cast<unsigned long>(updated),
                 static_cast<void*>(hwnd));
        log_message(msg);
    }
    return original_di8_set_coop(device, hwnd, updated);
}
static HRESULT WINAPI hooked_di8_create_device(void* di8, REFGUID guid, void** out_device, LPUNKNOWN outer) {
    HRESULT result = original_di8_create_device(di8, guid, out_device, outer);
    if (SUCCEEDED(result) && out_device && *out_device) {
        install_vtable_hook_locked(*out_device, acv::dinput8_device_set_coop_slot,
            reinterpret_cast<void*>(&hooked_di8_set_coop),
            reinterpret_cast<void**>(&original_di8_set_coop));
    }
    return result;
}
static HRESULT WINAPI hooked_di8_create(HINSTANCE hinst, DWORD version, REFIID riidltf,
                                        LPVOID* ppv_out, LPUNKNOWN punk_outer) {
    HRESULT result = original_di8_create(hinst, version, riidltf, ppv_out, punk_outer);
    if (SUCCEEDED(result) && ppv_out && *ppv_out) {
        if (install_vtable_hook_locked(*ppv_out, acv::dinput8_create_device_slot,
                reinterpret_cast<void*>(&hooked_di8_create_device),
                reinterpret_cast<void**>(&original_di8_create_device))) {
            static volatile LONG di8_hook_logged;
            if (InterlockedCompareExchange(&di8_hook_logged, 1, 0) == 0) {
                log_message("DINPUT_NOWINKEY: enabled (CreateDevice/SetCooperativeLevel hook installed)");
            }
        }
    }
    return result;
}
static void maybe_enable_dinput_nowinkey() {
    AcquireSRWLockExclusive(&hook_lock);
    if (di8_iat_hooked) {
        ReleaseSRWLockExclusive(&hook_lock);
        return;
    }
    HMODULE di8 = GetModuleHandleA("dinput8.dll");
    FARPROC proc = di8 ? GetProcAddress(di8, "DirectInput8Create") : nullptr;
    if (!proc) {
        ReleaseSRWLockExclusive(&hook_lock);
        return;
    }
    void* target = reinterpret_cast<void*>(proc);
    void** slot = nullptr;
    if (active_iat_hint) {
        slot = acv::find_pointer_slot_near(active_iat_hint, 0x4000u, target);
    }
    if (!slot) {
        slot = acv::find_iat_slot_by_proc(GetModuleHandleW(nullptr), "dinput8.dll", target);
    }
    if (!slot) {
        ReleaseSRWLockExclusive(&hook_lock);
        log_message("DINPUT_NOWINKEY_SKIP: DirectInput8Create IAT slot not found");
        return;
    }
    bool ok = acv::replace_pointer_slot(slot, reinterpret_cast<void*>(&hooked_di8_create),
                                        reinterpret_cast<void**>(&original_di8_create));
    if (ok) di8_iat_hooked = true;
    ReleaseSRWLockExclusive(&hook_lock);
    if (ok) {
        char msg[128];
        snprintf(msg, sizeof msg, "DINPUT_NOWINKEY: IAT hooked slot=%p", static_cast<void*>(slot));
        log_message(msg);
    } else {
        log_message("DINPUT_NOWINKEY_FAILED: could not patch DirectInput8Create IAT slot");
    }
}
static void ensure_high_res_timer() {
    if (InterlockedCompareExchange(&fps_timer_period_set, 1, 0) != 0) return;
    HMODULE winmm = GetModuleHandleA("winmm.dll");
    if (!winmm) winmm = LoadLibraryA("winmm.dll");
    if (!winmm) {
        InterlockedExchange(&fps_timer_period_set, 0);
        return;
    }
    using TimeBeginPeriodFn = UINT (WINAPI*)(UINT);
    auto begin_period = reinterpret_cast<TimeBeginPeriodFn>(GetProcAddress(winmm, "timeBeginPeriod"));
    if (!begin_period || begin_period(1) != 0) {
        InterlockedExchange(&fps_timer_period_set, 0);
    }
}
static void release_high_res_timer() {
    if (InterlockedCompareExchange(&fps_timer_period_set, 0, 1) != 1) return;
    HMODULE winmm = GetModuleHandleA("winmm.dll");
    if (!winmm) return;
    using TimeEndPeriodFn = UINT (WINAPI*)(UINT);
    auto end_period = reinterpret_cast<TimeEndPeriodFn>(GetProcAddress(winmm, "timeEndPeriod"));
    if (end_period) end_period(1);
}
static void pace_frame_to_fps(int target_fps, bool focused) {
    if (target_fps <= 0) {
        next_frame_qpc = 0;
        last_paced_fps = 0;
        return;
    }
    if (target_fps != last_paced_fps) {
        next_frame_qpc = 0;
        last_paced_fps = target_fps;
    }
    if (qpc_freq_ticks <= 0) {
        LARGE_INTEGER freq{};
        if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) return;
        qpc_freq_ticks = freq.QuadPart;
    }
    ensure_high_res_timer();
    LONGLONG frame_ticks = qpc_freq_ticks / target_fps;
    // Spin-wait only when foreground; background cap sleeps to avoid burning CPU while unfocused.
    LONGLONG sleep_margin_ticks = focused ? (qpc_freq_ticks / 400) : 0;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (next_frame_qpc == 0 || now.QuadPart > next_frame_qpc + frame_ticks) {
        next_frame_qpc = now.QuadPart + frame_ticks;
        return;
    }
    while (now.QuadPart < next_frame_qpc) {
        LONGLONG remaining = next_frame_qpc - now.QuadPart;
        if (remaining > sleep_margin_ticks) {
            original_sleep(1);
        } else {
            YieldProcessor();
        }
        QueryPerformanceCounter(&now);
    }
    next_frame_qpc += frame_ticks;
}
static bool is_game_foreground() {
    HWND fg = GetForegroundWindow();
    if (!fg) return true;
    HWND focus_win = get_focus_window();
    if (focus_win) return acv::is_window_foreground(focus_win, fg);
    DWORD fg_pid = 0;
    GetWindowThreadProcessId(fg, &fg_pid);
    return fg_pid == GetCurrentProcessId();
}
static VOID WINAPI hooked_sleep(DWORD ms) {
    if (ms == 100 && focus_sleep_fix_enabled) {
        void* ret = __builtin_return_address(0);
        bool match = (ret == cached_focus_sleep_ret);
        if (!match && ret != last_non_focus_sleep_ret && is_ret_in_exe_image(ret)) {
            if (acv::is_focus_loop_sleep_caller(ret)) {
                InterlockedCompareExchangePointer(&cached_focus_sleep_ret, ret, nullptr);
                match = true;
            } else {
                InterlockedExchangePointer(&last_non_focus_sleep_ret, ret);
            }
        }
        if (match) {
            if (InterlockedCompareExchange(&focus_sleep_logged, 1, 0) == 0) {
                char msg[128];
                snprintf(msg, sizeof msg, "BORDERLESS_FOCUS_SLEEP: replaced 100ms->0ms at ret=%p", ret);
                log_message(msg);
            }
            original_sleep(0);
            return;
        }
    }
    if (ms == 5 && fps_config.enabled) {
        void* ret = __builtin_return_address(0);
        bool match = (ret == cached_frame_cap_ret);
        if (!match && ret != last_non_frame_cap_ret && is_ret_in_exe_image(ret)) {
            if (acv::is_frame_cap_sleep_caller(ret)) {
                InterlockedCompareExchangePointer(&cached_frame_cap_ret, ret, nullptr);
                match = true;
            } else {
                InterlockedExchangePointer(&last_non_frame_cap_ret, ret);
            }
        }
        if (match) {
            if (InterlockedCompareExchange(&frame_cap_logged, 1, 0) == 0) {
                char msg[160];
                snprintf(msg, sizeof msg,
                         "FPS_LIMIT: replaced hardcoded Sleep(5) at ret=%p (fps=%d bg_fps=%d)",
                         ret, fps_config.fps, fps_config.bg_fps);
                log_message(msg);
            }
            bool focused = is_game_foreground();
            pace_frame_to_fps(acv::effective_fps_cap(fps_config, focused), focused);
            return;
        }
    }
    original_sleep(ms);
}
static bool maybe_enable_sleep_iat_hook() {
    AcquireSRWLockExclusive(&hook_lock);
    if (sleep_iat_hooked) {
        ReleaseSRWLockExclusive(&hook_lock);
        return false;
    }
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    FARPROC proc = k32 ? GetProcAddress(k32, "Sleep") : nullptr;
    if (!proc) {
        ReleaseSRWLockExclusive(&hook_lock);
        return false;
    }
    void* target = reinterpret_cast<void*>(proc);
    void** slot = nullptr;
    if (active_iat_hint) {
        slot = acv::find_pointer_slot_near(active_iat_hint, 0x4000u, target);
    }
    if (!slot) {
        slot = acv::find_iat_slot_by_proc(GetModuleHandleW(nullptr), "kernel32.dll", target);
    }
    if (!slot) {
        ReleaseSRWLockExclusive(&hook_lock);
        log_message("SLEEP_HOOK_SKIP: Sleep IAT slot not found");
        return false;
    }
    bool ok = acv::replace_pointer_slot(slot, reinterpret_cast<void*>(&hooked_sleep),
                                        reinterpret_cast<void**>(&original_sleep));
    if (ok) sleep_iat_hooked = true;
    ReleaseSRWLockExclusive(&hook_lock);
    if (ok) {
        char msg[128];
        snprintf(msg, sizeof msg, "SLEEP_HOOK: IAT hooked slot=%p", static_cast<void*>(slot));
        log_message(msg);
        return true;
    }
    log_message("SLEEP_HOOK_FAILED: could not patch Sleep IAT slot");
    return false;
}
static void maybe_enable_borderless(IDirect3D9* d3d) {
    if (!d3d) return;
    acv::FpsConfig logged_cfg{};
    bool need_borderless_hook = false;

    AcquireSRWLockExclusive(&hook_lock);
    if (!hooks_configured) {
        hooks_configured = true;
        init_exe_image_bounds();
        LARGE_INTEGER freq{};
        if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) qpc_freq_ticks = freq.QuadPart;

        char module_path[MAX_PATH]{};
        DWORD module_size = GetModuleFileNameA(self_module, module_path, MAX_PATH);
        const char* path = module_size && module_size < MAX_PATH ? module_path : nullptr;
        fps_config = acv::load_fps_config(path);
        borderless_enabled = acv::borderless_requested(path);
        borderless_sync_mode = acv::load_borderless_sync_mode(path);
        focus_sleep_fix_enabled = borderless_enabled;
    }
    need_borderless_hook = borderless_enabled;
    logged_cfg = fps_config;
    acv::BorderlessSyncMode sync_mode = borderless_sync_mode;
    ReleaseSRWLockExclusive(&hook_lock);

    if (need_borderless_hook && sync_mode == acv::BorderlessSyncMode::Dwm && !dwm_flush_fn) {
        HMODULE dwmapi = GetModuleHandleA("dwmapi.dll");
        if (!dwmapi) dwmapi = LoadLibraryA("dwmapi.dll");
        if (dwmapi) {
            auto fn = reinterpret_cast<DwmFlushFn>(GetProcAddress(dwmapi, "DwmFlush"));
            InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(&dwm_flush_fn),
                                              reinterpret_cast<void*>(fn), nullptr);
        }
    }

    bool need_sleep_hook = logged_cfg.enabled || need_borderless_hook;
    if (need_borderless_hook) {
        bool hooked = install_vtable_hook_locked(d3d, acv::d3d9_create_device_slot,
            reinterpret_cast<void*>(&hooked_create_device),
            reinterpret_cast<void**>(&original_create_device));
        if (hooked) {
            bool first_install = false;
            AcquireSRWLockExclusive(&hook_lock);
            if (!d3d9_create_device_hooked) {
                d3d9_create_device_hooked = true;
                first_install = true;
            }
            ReleaseSRWLockExclusive(&hook_lock);
            if (first_install) {
                log_message("BORDERLESS: enabled (CreateDevice/Reset vtable hook installed)");
                maybe_enable_dinput_nowinkey();
            }
        } else {
            AcquireSRWLockExclusive(&hook_lock);
            borderless_enabled = false;
            focus_sleep_fix_enabled = false;
            ReleaseSRWLockExclusive(&hook_lock);
            need_sleep_hook = logged_cfg.enabled;
            log_message("BORDERLESS_FAILED: could not hook IDirect3D9::CreateDevice");
        }
    }
    if (need_sleep_hook && maybe_enable_sleep_iat_hook() && logged_cfg.enabled) {
        ensure_high_res_timer();
        char msg[128];
        snprintf(msg, sizeof msg, "FPS_LIMIT: enabled (fps=%d bg_fps=%d)", logged_cfg.fps, logged_cfg.bg_fps);
        log_message(msg);
    }
}
extern "C" IDirect3D9* WINAPI Direct3DCreate9(UINT version) {
    using Function = IDirect3D9* (WINAPI*)(UINT);
    auto function = reinterpret_cast<Function>(real_export("Direct3DCreate9"));
    if (!function) return nullptr;
    auto* result = function(version);
    if (result && !AcvInstallV64() && install_state == -2) {
        result->Release();
        return nullptr;
    }
    maybe_enable_borderless(result);
    return result;
}
extern "C" HRESULT WINAPI Direct3DCreate9Ex(UINT version,IDirect3D9Ex** output) {
    using Function = HRESULT (WINAPI*)(UINT,IDirect3D9Ex**);
    auto function = reinterpret_cast<Function>(real_export("Direct3DCreate9Ex"));
    if (!function) return E_NOTIMPL;
    HRESULT result = function(version,output);
    if (SUCCEEDED(result) && !AcvInstallV64() && install_state == -2) {
        if (output && *output) { (*output)->Release(); *output = nullptr; }
        return E_FAIL;
    }
    if (SUCCEEDED(result) && output && *output) maybe_enable_borderless(*output);
    return result;
}
#define FORWARD_RESULT(type,name,args,values,fallback) \
extern "C" type WINAPI name args { using Function = type (WINAPI*) args; \
    auto function = reinterpret_cast<Function>(real_export(#name)); return function ? function values : fallback; }
#define FORWARD_VOID(name,args,values) \
extern "C" void WINAPI name args { using Function = void (WINAPI*) args; \
    auto function = reinterpret_cast<Function>(real_export(#name)); if (function) function values; }
FORWARD_RESULT(int,D3DPERF_BeginEvent,(D3DCOLOR color,LPCWSTR name),(color,name),-1)
FORWARD_RESULT(int,D3DPERF_EndEvent,(),(),-1)
FORWARD_RESULT(DWORD,D3DPERF_GetStatus,(),(),0)
FORWARD_RESULT(BOOL,D3DPERF_QueryRepeatFrame,(),(),FALSE)
FORWARD_VOID(D3DPERF_SetMarker,(D3DCOLOR color,LPCWSTR name),(color,name))
FORWARD_VOID(D3DPERF_SetRegion,(D3DCOLOR color,LPCWSTR name),(color,name))
FORWARD_VOID(D3DPERF_SetOptions,(DWORD options),(options))
BOOL WINAPI DllMain(HINSTANCE instance,DWORD reason,void* reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        self_module = instance;
        DisableThreadLibraryCalls(instance);
    } else if (reason == DLL_PROCESS_DETACH && !reserved) {
        release_high_res_timer();
        AcquireSRWLockExclusive(&log_lock);
        if (log_file != INVALID_HANDLE_VALUE) {
            CloseHandle(log_file);
            log_file = INVALID_HANDLE_VALUE;
        }
        ReleaseSRWLockExclusive(&log_lock);
    }
    return TRUE;
}
