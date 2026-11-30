// UnifiedMemory.asi - for Ultimate ASI Loader (https://github.com/ThirteenAG/Ultimate-ASI-Loader)
//
// Three runtime toggles (hotkeys + INI):
//   * FPS / latency overlay      - frame rate, frame time, 1% low, max frame time
//   * Unified Memory             - keep the game's memory resident and warmed up
//   * Unified Memory Latency     - cut OS scheduling / timer latency for the process
//
// Frame measurement hooks the present call of whichever graphics API the game
// uses (Direct3D 9 / 10 / 11 / 12 via DXGI, OpenGL, Vulkan).
//
// Entry point: the loader calls the exported InitializeASI() outside the
// loader lock. DllMain intentionally does nothing.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <psapi.h>

#include <d3d9.h>
#include <dxgi1_2.h>
#include <d3d11.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#include "MinHook.h"
#include "portable_util.h"

namespace {

// ===========================================================================
// Globals & configuration
// ===========================================================================

enum Source : int { SRC_NONE = 0, SRC_D3D9 = 1, SRC_DXGI = 2, SRC_GL = 3, SRC_VK = 4 };

const wchar_t* SourceName(int s) {
    switch (s) {
        case SRC_D3D9: return L"Direct3D 9";
        case SRC_DXGI: return L"Direct3D 10/11/12 (DXGI)";
        case SRC_GL:   return L"OpenGL";
        case SRC_VK:   return L"Vulkan";
        default:       return L"detecting...";
    }
}

struct Config {
    // hotkeys (virtual-key codes, 0 = disabled)
    int vkFps = 0x78; // F9
    int vkUm  = 0x79; // F10
    int vkLat = 0x7A; // F11
    int vkCache = 0x77; // F8
    // start-up state
    bool startFps = true;
    bool startUm  = true;
    bool startLat = true;
    bool startCache = true;
    // CPU cache (large L3 / 3D V-Cache)
    int  minL3AdvantagePct = 25;
    // overlay
    int overlayMode = 0; // 0 = overlay window, 1 = game window title
    int overlayX    = 10;
    int overlayY    = 10;
    // unified memory
    int  wsMinMB    = 1024;
    bool prefetch   = true;
    bool memPrio    = true;
    // unified memory latency
    int  timerRes100ns = 5000; // 0.5 ms; 0 = leave timer alone
    bool noThrottle    = true;
    int  priorityClass = 1;    // 0 = leave, 1 = above normal, 2 = high
    bool perfCores     = false;
    // misc
    bool log = true;
};

Config g_cfg;

HMODULE      g_self = nullptr;
std::wstring g_basePath; // full path of the .asi without extension
std::wstring g_iniPath;
std::wstring g_logPath;
SRWLOCK      g_logLock = SRWLOCK_INIT;

std::atomic<bool> g_fpsOn{false};
std::atomic<bool> g_umOn{false};
std::atomic<bool> g_latOn{false};
std::atomic<bool> g_cacheOn{false};

void Log(const char* fmt, ...) {
    if (!g_cfg.log || g_logPath.empty()) return;
    char msg[600];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    AcquireSRWLockExclusive(&g_logLock);
    if (FILE* f = _wfopen(g_logPath.c_str(), L"a")) {
        std::fprintf(f, "[%llu ms] %s\n", static_cast<unsigned long long>(GetTickCount64()), msg);
        std::fclose(f);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

std::wstring Fmt(const wchar_t* f, ...) {
    wchar_t b[256];
    va_list ap;
    va_start(ap, f);
    _vsnwprintf(b, 255, f, ap);
    va_end(ap);
    b[255] = 0;
    return b;
}

// ---- INI helpers ----------------------------------------------------------

std::string IniString(const wchar_t* section, const wchar_t* key) {
    wchar_t w[128];
    GetPrivateProfileStringW(section, key, L"", w, 128, g_iniPath.c_str());
    std::string s;
    for (wchar_t* p = w; *p; ++p) s.push_back(*p < 128 ? static_cast<char>(*p) : '?');
    return s;
}

int IniInt(const wchar_t* section, const wchar_t* key, int def) {
    wchar_t w[64];
    GetPrivateProfileStringW(section, key, L"", w, 64, g_iniPath.c_str());
    if (!w[0]) return def;
    wchar_t* end = nullptr;
    const long v = std::wcstol(w, &end, 0);
    return end == w ? def : static_cast<int>(v);
}

int IniKey(const wchar_t* section, const wchar_t* key, int def) {
    return um::ParseHotkey(IniString(section, key), def);
}

void LoadConfig() {
    g_cfg.vkFps = IniKey(L"Hotkeys", L"FpsLatency", 0x78);
    g_cfg.vkUm  = IniKey(L"Hotkeys", L"UnifiedMemory", 0x79);
    g_cfg.vkLat = IniKey(L"Hotkeys", L"UnifiedMemoryLatency", 0x7A);
    g_cfg.vkCache = IniKey(L"Hotkeys", L"CpuCache", 0x77);

    g_cfg.startFps = IniInt(L"General", L"FpsLatencyOnAtStart", 1) != 0;
    g_cfg.startUm  = IniInt(L"General", L"UnifiedMemoryOnAtStart", 1) != 0;
    g_cfg.startLat = IniInt(L"General", L"UnifiedMemoryLatencyOnAtStart", 1) != 0;
    g_cfg.startCache = IniInt(L"General", L"CpuCacheOnAtStart", 1) != 0;
    g_cfg.minL3AdvantagePct = um::ClampInt(IniInt(L"CpuCache", L"MinL3AdvantagePercent", 25), 0, 1000);
    g_cfg.log      = IniInt(L"General", L"Log", 1) != 0;

    g_cfg.overlayMode = um::ClampInt(IniInt(L"Overlay", L"Mode", 0), 0, 1);
    g_cfg.overlayX    = um::ClampInt(IniInt(L"Overlay", L"X", 10), 0, 10000);
    g_cfg.overlayY    = um::ClampInt(IniInt(L"Overlay", L"Y", 10), 0, 10000);

    g_cfg.wsMinMB  = um::ClampInt(IniInt(L"UnifiedMemory", L"WorkingSetMinMB", 1024), 0, 65536);
    g_cfg.prefetch = IniInt(L"UnifiedMemory", L"PrefetchGameModules", 1) != 0;
    g_cfg.memPrio  = IniInt(L"UnifiedMemory", L"NormalMemoryPriority", 1) != 0;

    g_cfg.timerRes100ns = um::ClampInt(IniInt(L"UnifiedMemoryLatency", L"TimerResolution100ns", 5000), 0, 156250);
    g_cfg.noThrottle    = IniInt(L"UnifiedMemoryLatency", L"DisablePowerThrottling", 1) != 0;
    g_cfg.priorityClass = um::ClampInt(IniInt(L"UnifiedMemoryLatency", L"PriorityClass", 1), 0, 2);
    g_cfg.perfCores     = IniInt(L"UnifiedMemoryLatency", L"PreferPerformanceCores", 0) != 0;
}

// ===========================================================================
// Frame measurement
// ===========================================================================

um::FrameRing g_ring(8192);
SRWLOCK       g_statLock   = SRWLOCK_INIT;
double        g_qpf        = 1.0;
int           g_srcActive  = SRC_NONE;
double        g_lastFrameT = 0.0;
bool          g_havePrev   = false;

double NowSec() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / g_qpf;
}

void ResetStats() {
    AcquireSRWLockExclusive(&g_statLock);
    g_ring.clear();
    g_srcActive = SRC_NONE;
    g_havePrev  = false;
    ReleaseSRWLockExclusive(&g_statLock);
}

// Called once per presented frame (outermost present call only).
// Only the first API that reports frames is counted, so layered calls
// (e.g. SwapBuffers -> wglSwapBuffers) never double-count. The lock is
// released if that API goes silent for 2 s.
void OnFrame(int src) {
    if (!g_fpsOn.load(std::memory_order_relaxed)) return;
    const double t = NowSec();
    AcquireSRWLockExclusive(&g_statLock);
    if (g_srcActive != src) {
        if (g_srcActive == SRC_NONE || t - g_lastFrameT > 2.0) {
            g_srcActive = src;
            g_ring.clear();
            g_havePrev = false;
        } else {
            ReleaseSRWLockExclusive(&g_statLock);
            return;
        }
    }
    if (g_havePrev) g_ring.push(t, static_cast<float>((t - g_lastFrameT) * 1000.0));
    g_lastFrameT = t;
    g_havePrev   = true;
    ReleaseSRWLockExclusive(&g_statLock);
}

thread_local int t_depth = 0;

struct PresentScope {
    explicit PresentScope(int src) {
        if (t_depth++ == 0) OnFrame(src);
    }
    ~PresentScope() { --t_depth; }
    PresentScope(const PresentScope&)            = delete;
    PresentScope& operator=(const PresentScope&) = delete;
};

void ReadStats(um::FrameStats& out, int& src) {
    const double now = NowSec();
    AcquireSRWLockExclusive(&g_statLock);
    out = g_ring.compute(now, 1.0);
    src = g_srcActive;
    ReleaseSRWLockExclusive(&g_statLock);
}

// ===========================================================================
// Hooks
// ===========================================================================

bool InstallHook(const char* name, void* target, void* detour, void** orig) {
    if (!target) {
        Log("hook %s: target not found", name);
        return false;
    }
    MH_STATUS s = MH_CreateHook(target, detour, orig);
    if (s == MH_ERROR_ALREADY_CREATED) {
        // Same code address already hooked by one of our other detours.
        Log("hook %s: target shared with an existing hook, skipped", name);
        return true;
    }
    if (s != MH_OK) {
        Log("hook %s: MH_CreateHook failed (%s)", name, MH_StatusToString(s));
        return false;
    }
    s = MH_EnableHook(target);
    if (s != MH_OK) {
        Log("hook %s: MH_EnableHook failed (%s)", name, MH_StatusToString(s));
        return false;
    }
    Log("hook %s: installed", name);
    return true;
}

void* ExportOf(HMODULE m, const char* name) {
    return m ? reinterpret_cast<void*>(GetProcAddress(m, name)) : nullptr;
}

HWND CreateDummyWindow() {
    static const wchar_t* kClass = L"UMASI_DummyWindow";
    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = DefWindowProcW;
    wc.hInstance     = g_self;
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc); // fails harmlessly if already registered
    return CreateWindowExW(0, kClass, L"", WS_OVERLAPPEDWINDOW, 0, 0, 16, 16,
                           nullptr, nullptr, g_self, nullptr);
}

// ---- Direct3D 9 -----------------------------------------------------------
// Each detour has its own trampoline pointer. If two of them end up with the
// same target address MinHook only patches it once and the unused detour is
// simply never reached.

HRESULT(WINAPI* o_D3D9_Present)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*) = nullptr;
HRESULT WINAPI h_D3D9_Present(IDirect3DDevice9* self, const RECT* a, const RECT* b, HWND c, const RGNDATA* d) {
    PresentScope scope(SRC_D3D9);
    return o_D3D9_Present(self, a, b, c, d);
}

HRESULT(WINAPI* o_D3D9Ex_Present)(IDirect3DDevice9Ex*, const RECT*, const RECT*, HWND, const RGNDATA*) = nullptr;
HRESULT WINAPI h_D3D9Ex_Present(IDirect3DDevice9Ex* self, const RECT* a, const RECT* b, HWND c, const RGNDATA* d) {
    PresentScope scope(SRC_D3D9);
    return o_D3D9Ex_Present(self, a, b, c, d);
}

HRESULT(WINAPI* o_D3D9Ex_PresentEx)(IDirect3DDevice9Ex*, const RECT*, const RECT*, HWND, const RGNDATA*, DWORD) = nullptr;
HRESULT WINAPI h_D3D9Ex_PresentEx(IDirect3DDevice9Ex* self, const RECT* a, const RECT* b, HWND c, const RGNDATA* d, DWORD flags) {
    PresentScope scope(SRC_D3D9);
    return o_D3D9Ex_PresentEx(self, a, b, c, d, flags);
}

bool InstallD3D9() {
    HMODULE m = GetModuleHandleW(L"d3d9.dll");
    if (!m) return false;
    HWND hw = CreateDummyWindow();
    if (!hw) {
        Log("D3D9: dummy window creation failed (%lu)", GetLastError());
        return false;
    }

    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed         = TRUE;
    pp.SwapEffect       = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_UNKNOWN;
    pp.hDeviceWindow    = hw;

    const DWORD flags = D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_DISABLE_DRIVER_MANAGEMENT;
    bool ok = false;

    using PFN_Create9   = IDirect3D9* (WINAPI*)(UINT);
    using PFN_Create9Ex = HRESULT(WINAPI*)(UINT, IDirect3D9Ex**);

    if (auto create9 = reinterpret_cast<PFN_Create9>(ExportOf(m, "Direct3DCreate9"))) {
        if (IDirect3D9* d3d = create9(D3D_SDK_VERSION)) {
            IDirect3DDevice9* dev = nullptr;
            const HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_NULLREF, hw, flags, &pp, &dev);
            if (SUCCEEDED(hr) && dev) {
                void** vt = *reinterpret_cast<void***>(dev);
                ok |= InstallHook("IDirect3DDevice9::Present", vt[17],
                                  reinterpret_cast<void*>(&h_D3D9_Present),
                                  reinterpret_cast<void**>(&o_D3D9_Present));
                dev->Release();
            } else {
                Log("D3D9: CreateDevice(NULLREF) failed 0x%08lX", static_cast<unsigned long>(hr));
            }
            d3d->Release();
        }
    }

    if (auto create9ex = reinterpret_cast<PFN_Create9Ex>(ExportOf(m, "Direct3DCreate9Ex"))) {
        IDirect3D9Ex* d3dex = nullptr;
        if (SUCCEEDED(create9ex(D3D_SDK_VERSION, &d3dex)) && d3dex) {
            IDirect3DDevice9Ex* dev = nullptr;
            const HRESULT hr = d3dex->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_NULLREF, hw, flags, &pp, nullptr, &dev);
            if (SUCCEEDED(hr) && dev) {
                void** vt = *reinterpret_cast<void***>(dev);
                ok |= InstallHook("IDirect3DDevice9Ex::Present", vt[17],
                                  reinterpret_cast<void*>(&h_D3D9Ex_Present),
                                  reinterpret_cast<void**>(&o_D3D9Ex_Present));
                ok |= InstallHook("IDirect3DDevice9Ex::PresentEx", vt[121],
                                  reinterpret_cast<void*>(&h_D3D9Ex_PresentEx),
                                  reinterpret_cast<void**>(&o_D3D9Ex_PresentEx));
                dev->Release();
            } else {
                Log("D3D9Ex: CreateDeviceEx(NULLREF) failed 0x%08lX", static_cast<unsigned long>(hr));
            }
            d3dex->Release();
        }
    }

    DestroyWindow(hw);
    return ok;
}

// ---- DXGI (Direct3D 10 / 11 / 12) ------------------------------------------

HRESULT(WINAPI* o_DXGI_Present)(IDXGISwapChain*, UINT, UINT) = nullptr;
HRESULT WINAPI h_DXGI_Present(IDXGISwapChain* self, UINT sync, UINT flags) {
    if (flags & DXGI_PRESENT_TEST) return o_DXGI_Present(self, sync, flags); // not a real frame
    PresentScope scope(SRC_DXGI);
    return o_DXGI_Present(self, sync, flags);
}

HRESULT(WINAPI* o_DXGI_Present1)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*) = nullptr;
HRESULT WINAPI h_DXGI_Present1(IDXGISwapChain1* self, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p) {
    if (flags & DXGI_PRESENT_TEST) return o_DXGI_Present1(self, sync, flags, p);
    PresentScope scope(SRC_DXGI);
    return o_DXGI_Present1(self, sync, flags, p);
}

using PFN_CreateDeviceAndSwapChain = HRESULT(WINAPI*)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
    const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

bool InstallDXGI() {
    HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
    if (!d3d11) {
        Log("DXGI: d3d11.dll could not be loaded (%lu)", GetLastError());
        return false;
    }
    auto create = reinterpret_cast<PFN_CreateDeviceAndSwapChain>(
        ExportOf(d3d11, "D3D11CreateDeviceAndSwapChain"));
    if (!create) return false;

    HWND hw = CreateDummyWindow();
    if (!hw) {
        Log("DXGI: dummy window creation failed (%lu)", GetLastError());
        return false;
    }

    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount                        = 1;
    sd.BufferDesc.Width                   = 2;
    sd.BufferDesc.Height                  = 2;
    sd.BufferDesc.Format                  = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator   = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.BufferUsage                        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow                       = hw;
    sd.SampleDesc.Count                   = 1;
    sd.Windowed                           = TRUE;
    sd.SwapEffect                         = DXGI_SWAP_EFFECT_DISCARD;

    // NULL driver is the cheapest way to get a swap chain object; fall back to
    // WARP / hardware if a system refuses it.
    const D3D_DRIVER_TYPE types[] = {D3D_DRIVER_TYPE_NULL, D3D_DRIVER_TYPE_WARP, D3D_DRIVER_TYPE_HARDWARE};
    IDXGISwapChain*      sc  = nullptr;
    ID3D11Device*        dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    HRESULT              hr  = E_FAIL;
    for (D3D_DRIVER_TYPE t : types) {
        D3D_FEATURE_LEVEL fl;
        sc = nullptr; dev = nullptr; ctx = nullptr;
        hr = create(nullptr, t, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx);
        if (SUCCEEDED(hr) && sc) break;
        if (sc)  { sc->Release();  sc  = nullptr; }
        if (ctx) { ctx->Release(); ctx = nullptr; }
        if (dev) { dev->Release(); dev = nullptr; }
    }

    bool ok = false;
    if (sc) {
        void** vt = *reinterpret_cast<void***>(sc);
        ok |= InstallHook("IDXGISwapChain::Present", vt[8],
                          reinterpret_cast<void*>(&h_DXGI_Present),
                          reinterpret_cast<void**>(&o_DXGI_Present));

        IDXGISwapChain1* sc1 = nullptr;
        if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&sc1))) && sc1) {
            void** vt1 = *reinterpret_cast<void***>(sc1);
            ok |= InstallHook("IDXGISwapChain1::Present1", vt1[22],
                              reinterpret_cast<void*>(&h_DXGI_Present1),
                              reinterpret_cast<void**>(&o_DXGI_Present1));
            sc1->Release();
        }
        sc->Release();
    } else {
        Log("DXGI: dummy swap chain creation failed 0x%08lX", static_cast<unsigned long>(hr));
    }
    if (ctx) ctx->Release();
    if (dev) dev->Release();
    DestroyWindow(hw);
    return ok;
}

// ---- OpenGL -----------------------------------------------------------------

BOOL(WINAPI* o_wglSwapBuffers)(HDC) = nullptr;
BOOL WINAPI h_wglSwapBuffers(HDC dc) {
    PresentScope scope(SRC_GL);
    return o_wglSwapBuffers(dc);
}

BOOL(WINAPI* o_SwapBuffers)(HDC) = nullptr;
BOOL WINAPI h_SwapBuffers(HDC dc) {
    PresentScope scope(SRC_GL);
    return o_SwapBuffers(dc);
}

bool InstallGL() {
    bool ok = false;
    if (HMODULE gl = GetModuleHandleW(L"opengl32.dll"))
        ok |= InstallHook("wglSwapBuffers", ExportOf(gl, "wglSwapBuffers"),
                          reinterpret_cast<void*>(&h_wglSwapBuffers),
                          reinterpret_cast<void**>(&o_wglSwapBuffers));
    if (HMODULE gdi = GetModuleHandleW(L"gdi32.dll"))
        ok |= InstallHook("SwapBuffers", ExportOf(gdi, "SwapBuffers"),
                          reinterpret_cast<void*>(&h_SwapBuffers),
                          reinterpret_cast<void**>(&o_SwapBuffers));
    return ok;
}

// ---- Vulkan -----------------------------------------------------------------
// Declared by hand so no Vulkan SDK is needed. VKAPI_CALL is __stdcall on
// 32-bit Windows and the default convention on 64-bit, i.e. exactly WINAPI.

using PFN_vkVoid         = void(WINAPI*)(void);
using PFN_vkGetProc      = PFN_vkVoid(WINAPI*)(void*, const char*);
using PFN_vkQueuePresent = int32_t(WINAPI*)(void*, const void*);

PFN_vkGetProc                    o_vkGetInstanceProcAddr = nullptr;
PFN_vkGetProc                    o_vkGetDeviceProcAddr   = nullptr;
PFN_vkQueuePresent               o_vkQueuePresent_Export = nullptr;
std::atomic<PFN_vkQueuePresent>  g_vkPresentReal{nullptr};

int32_t WINAPI h_vkQueuePresent_Export(void* queue, const void* info) {
    PresentScope scope(SRC_VK);
    return o_vkQueuePresent_Export(queue, info);
}

// Handed out to the game when it looks the function up by name.
int32_t WINAPI h_vkQueuePresent_GPA(void* queue, const void* info) {
    PresentScope scope(SRC_VK);
    return g_vkPresentReal.load()(queue, info);
}

PFN_vkVoid WrapVkProc(PFN_vkVoid r, const char* name) {
    if (!r || !name || std::strcmp(name, "vkQueuePresentKHR") != 0) return r;
    const PFN_vkVoid ours = reinterpret_cast<PFN_vkVoid>(&h_vkQueuePresent_GPA);
    if (r == ours) return r;
    const PFN_vkQueuePresent real = reinterpret_cast<PFN_vkQueuePresent>(r);
    PFN_vkQueuePresent expected = nullptr;
    // The first pointer seen is wrapped. A different pointer (another device /
    // layer chain) is returned untouched rather than risk calling the wrong one.
    if (g_vkPresentReal.compare_exchange_strong(expected, real) || expected == real) return ours;
    return r;
}

PFN_vkVoid WINAPI h_vkGetInstanceProcAddr(void* instance, const char* name) {
    return WrapVkProc(o_vkGetInstanceProcAddr(instance, name), name);
}

PFN_vkVoid WINAPI h_vkGetDeviceProcAddr(void* device, const char* name) {
    return WrapVkProc(o_vkGetDeviceProcAddr(device, name), name);
}

bool InstallVK() {
    HMODULE vk = GetModuleHandleW(L"vulkan-1.dll");
    if (!vk) return false;
    bool ok = false;
    ok |= InstallHook("vkGetInstanceProcAddr", ExportOf(vk, "vkGetInstanceProcAddr"),
                      reinterpret_cast<void*>(&h_vkGetInstanceProcAddr),
                      reinterpret_cast<void**>(&o_vkGetInstanceProcAddr));
    ok |= InstallHook("vkGetDeviceProcAddr", ExportOf(vk, "vkGetDeviceProcAddr"),
                      reinterpret_cast<void*>(&h_vkGetDeviceProcAddr),
                      reinterpret_cast<void**>(&o_vkGetDeviceProcAddr));
    ok |= InstallHook("vkQueuePresentKHR (export)", ExportOf(vk, "vkQueuePresentKHR"),
                      reinterpret_cast<void*>(&h_vkQueuePresent_Export),
                      reinterpret_cast<void**>(&o_vkQueuePresent_Export));
    return ok;
}

// ---- install scheduling -------------------------------------------------------

struct ApiSlot {
    bool       done = false;
    int        tries = 0;
    ULONGLONG  next = 0;
};

template <class IsLoaded, class Install>
void TryInstall(ApiSlot& s, ULONGLONG now, const char* name, IsLoaded isLoaded, Install install) {
    if (s.done || now < s.next || !isLoaded()) return;
    Log("%s: module present, installing hooks", name);
    if (install()) {
        s.done = true;
    } else {
        s.next = now + 2000;
        if (++s.tries >= 3) {
            s.done = true;
            Log("%s: giving up after %d attempts", name, s.tries);
        }
    }
}

bool Loaded(const wchar_t* dll) { return GetModuleHandleW(dll) != nullptr; }

void TryInstallHooks(ULONGLONG now) {
    static ApiSlot d3d9, dxgi, gl, vk;
    TryInstall(d3d9, now, "D3D9", [] { return Loaded(L"d3d9.dll"); }, InstallD3D9);
    TryInstall(dxgi, now, "DXGI",
               [] {
                   return Loaded(L"dxgi.dll") && (Loaded(L"d3d11.dll") || Loaded(L"d3d12.dll") ||
                                                  Loaded(L"d3d10core.dll") || Loaded(L"d3d10.dll"));
               },
               InstallDXGI);
    TryInstall(gl, now, "OpenGL", [] { return Loaded(L"opengl32.dll"); }, InstallGL);
    TryInstall(vk, now, "Vulkan", [] { return Loaded(L"vulkan-1.dll"); }, InstallVK);
}

// ===========================================================================
// Unified Memory & Unified Memory Latency
// ===========================================================================
// What these really do (a user-mode plugin cannot create hardware-unified
// memory; see README): keep the game's pages resident and warm, and remove OS
// scheduling / timer latency for the game process.

using PFN_SetProcessInformation      = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);
using PFN_GetProcessInformation      = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);
struct MemRange { PVOID VirtualAddress; SIZE_T NumberOfBytes; }; // == WIN32_MEMORY_RANGE_ENTRY
using PFN_PrefetchVirtualMemory      = BOOL(WINAPI*)(HANDLE, ULONG_PTR, MemRange*, ULONG);
using PFN_GetSystemCpuSetInformation = BOOL(WINAPI*)(void*, ULONG, PULONG, HANDLE, ULONG);
using PFN_SetProcessDefaultCpuSets   = BOOL(WINAPI*)(HANDLE, const ULONG*, ULONG);
using PFN_GetProcessDefaultCpuSets   = BOOL(WINAPI*)(HANDLE, PULONG, ULONG, PULONG);
using PFN_NtSetTimerResolution       = LONG(NTAPI*)(ULONG, BOOLEAN, PULONG);
using PFN_NtQueryTimerResolution     = LONG(NTAPI*)(PULONG, PULONG, PULONG);

struct DynApi {
    PFN_SetProcessInformation      SetProcInfo = nullptr;
    PFN_GetProcessInformation      GetProcInfo = nullptr;
    PFN_PrefetchVirtualMemory      Prefetch    = nullptr;
    PFN_GetSystemCpuSetInformation GetCpuSetInfo = nullptr;
    PFN_SetProcessDefaultCpuSets   SetCpuSets  = nullptr;
    PFN_GetProcessDefaultCpuSets   GetCpuSets  = nullptr;
    PFN_NtSetTimerResolution       NtSetTimer  = nullptr;
    PFN_NtQueryTimerResolution     NtQueryTimer = nullptr;
} g_api;

// PROCESS_INFORMATION_CLASS values (processthreadsapi.h)
const int kProcessMemoryPriority = 0;
const int kProcessPowerThrottling = 4;
const ULONG kMemoryPriorityNormal = 5;

struct MemPriorityInfo { ULONG MemoryPriority; };
struct PowerThrottleState { ULONG Version; ULONG ControlMask; ULONG StateMask; };
const ULONG kThrottleExecutionSpeed = 0x1;
const ULONG kThrottleIgnoreTimerRes = 0x4;

void LoadDynApi() {
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    HMODULE nt  = GetModuleHandleW(L"ntdll.dll");
    auto K = [&](const char* n) { return reinterpret_cast<void*>(GetProcAddress(k32, n)); };
    auto N = [&](const char* n) { return reinterpret_cast<void*>(GetProcAddress(nt, n)); };
    g_api.SetProcInfo   = reinterpret_cast<PFN_SetProcessInformation>(K("SetProcessInformation"));
    g_api.GetProcInfo   = reinterpret_cast<PFN_GetProcessInformation>(K("GetProcessInformation"));
    g_api.Prefetch      = reinterpret_cast<PFN_PrefetchVirtualMemory>(K("PrefetchVirtualMemory"));
    g_api.GetCpuSetInfo = reinterpret_cast<PFN_GetSystemCpuSetInformation>(K("GetSystemCpuSetInformation"));
    g_api.SetCpuSets    = reinterpret_cast<PFN_SetProcessDefaultCpuSets>(K("SetProcessDefaultCpuSets"));
    g_api.GetCpuSets    = reinterpret_cast<PFN_GetProcessDefaultCpuSets>(K("GetProcessDefaultCpuSets"));
    g_api.NtSetTimer    = reinterpret_cast<PFN_NtSetTimerResolution>(N("NtSetTimerResolution"));
    g_api.NtQueryTimer  = reinterpret_cast<PFN_NtQueryTimerResolution>(N("NtQueryTimerResolution"));
}

void EnableIncWorkingSetPrivilege() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return;
    TOKEN_PRIVILEGES tp = {};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (LookupPrivilegeValueW(nullptr, L"SeIncreaseWorkingSetPrivilege", &tp.Privileges[0].Luid))
        AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr);
    CloseHandle(tok);
}

// ---- Unified Memory ---------------------------------------------------------

struct UmSaved {
    bool   ws = false;
    SIZE_T wsMin = 0, wsMax = 0;
    DWORD  wsFlags = 0;
    bool   prio = false;
    ULONG  prioValue = 0;
} g_umSaved;

void PrefetchGameModules() {
    if (!g_api.Prefetch) {
        Log("UM: PrefetchVirtualMemory not available on this Windows version");
        return;
    }
    wchar_t exe[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    if (n == 0 || n >= MAX_PATH * 2) return;
    std::wstring dir(exe, n);
    const size_t pos = dir.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return;
    dir.resize(pos + 1);

    HANDLE proc = GetCurrentProcess();
    HMODULE mods[1024];
    DWORD need = 0;
    if (!EnumProcessModules(proc, mods, sizeof(mods), &need)) return;
    const size_t count = std::min<size_t>(need / sizeof(HMODULE), 1024);

    int total = 0, ok = 0;
    unsigned long long bytes = 0;
    for (size_t i = 0; i < count; ++i) {
        wchar_t path[MAX_PATH * 2];
        const DWORD len = GetModuleFileNameW(mods[i], path, MAX_PATH * 2);
        if (len == 0 || len >= MAX_PATH * 2) continue;
        if (_wcsnicmp(path, dir.c_str(), dir.size()) != 0) continue; // game files only
        MODULEINFO mi = {};
        if (!GetModuleInformation(proc, mods[i], &mi, sizeof(mi))) continue;
        MemRange r = {mi.lpBaseOfDll, mi.SizeOfImage};
        ++total;
        if (g_api.Prefetch(proc, 1, &r, 0)) {
            ++ok;
            bytes += mi.SizeOfImage;
        }
    }
    Log("UM: prefetched %d/%d game modules (%llu MB)", ok, total, bytes / (1024ull * 1024ull));
}

void ApplyUnifiedMemory(bool on) {
    HANDLE p = GetCurrentProcess();
    if (on) {
        if (g_cfg.wsMinMB > 0) {
            EnableIncWorkingSetPrivilege();
            if (!g_umSaved.ws)
                g_umSaved.ws = GetProcessWorkingSetSizeEx(p, &g_umSaved.wsMin, &g_umSaved.wsMax, &g_umSaved.wsFlags) != FALSE;

            MEMORYSTATUSEX ms = {};
            ms.dwLength = sizeof(ms);
            GlobalMemoryStatusEx(&ms);
            // Never reserve more than half of physical RAM, and stay inside what a 32-bit process can address.
            ULONGLONG cap = ms.ullTotalPhys / 2;
            const ULONGLONG addrCap = static_cast<ULONGLONG>(~static_cast<SIZE_T>(0)) / 4;
            if (cap > addrCap) cap = addrCap;
            ULONGLONG want = static_cast<ULONGLONG>(g_cfg.wsMinMB) * 1024ull * 1024ull;
            if (want > cap) want = cap;
            const SIZE_T maxWs = static_cast<SIZE_T>(std::min<ULONGLONG>(ms.ullTotalPhys, addrCap * 2));

            bool done = false;
            for (int attempt = 0; attempt < 4 && want >= (16ull << 20); ++attempt) {
                if (SetProcessWorkingSetSizeEx(p, static_cast<SIZE_T>(want), maxWs,
                                               QUOTA_LIMITS_HARDWS_MIN_ENABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE)) {
                    Log("UM: working set minimum locked at %llu MB", want >> 20);
                    done = true;
                    break;
                }
                Log("UM: SetProcessWorkingSetSizeEx(%llu MB) failed (%lu), retrying smaller", want >> 20, GetLastError());
                want /= 2;
            }
            if (!done) Log("UM: working-set lock not applied");
        }

        if (g_cfg.memPrio && g_api.SetProcInfo && g_api.GetProcInfo) {
            MemPriorityInfo cur = {};
            if (g_api.GetProcInfo(p, kProcessMemoryPriority, &cur, sizeof(cur))) {
                if (!g_umSaved.prio) {
                    g_umSaved.prio = true;
                    g_umSaved.prioValue = cur.MemoryPriority;
                }
                if (cur.MemoryPriority < kMemoryPriorityNormal) {
                    MemPriorityInfo want = {kMemoryPriorityNormal};
                    if (g_api.SetProcInfo(p, kProcessMemoryPriority, &want, sizeof(want)))
                        Log("UM: memory priority raised %lu -> %lu", cur.MemoryPriority, kMemoryPriorityNormal);
                    else
                        Log("UM: raising memory priority failed (%lu)", GetLastError());
                } else {
                    Log("UM: memory priority already %lu", cur.MemoryPriority);
                }
            }
        }

        if (g_cfg.prefetch) PrefetchGameModules();
        Log("UM: ON");
    } else {
        if (g_umSaved.ws) {
            if (SetProcessWorkingSetSizeEx(p, g_umSaved.wsMin, g_umSaved.wsMax, g_umSaved.wsFlags))
                Log("UM: working set limits restored");
            else
                Log("UM: restoring working set failed (%lu)", GetLastError());
        }
        if (g_umSaved.prio && g_api.SetProcInfo) {
            MemPriorityInfo old = {g_umSaved.prioValue};
            g_api.SetProcInfo(p, kProcessMemoryPriority, &old, sizeof(old));
        }
        Log("UM: OFF");
    }
}

// ---- Unified Memory Latency -------------------------------------------------

struct LatSaved {
    bool  timer = false;
    ULONG timerValue = 0;
    bool  throttle = false;
    bool  prio = false;
    DWORD prioClass = 0;
} g_latSaved;

int PriorityRank(DWORD c) {
    switch (c) {
        case IDLE_PRIORITY_CLASS:         return 0;
        case BELOW_NORMAL_PRIORITY_CLASS: return 1;
        case NORMAL_PRIORITY_CLASS:       return 2;
        case ABOVE_NORMAL_PRIORITY_CLASS: return 3;
        case HIGH_PRIORITY_CLASS:         return 4;
        case REALTIME_PRIORITY_CLASS:     return 5;
        default:                          return 2;
    }
}

// ---- Shared CPU-set management (CPU cache steering + performance cores) ------
// "CPU Cache (large L3 / 3D V-Cache)" and "PreferPerformanceCores" both work by
// setting the process's default CPU sets, so a single function decides the
// final set. Precedence: cache steering > performance cores > untouched.

struct CpuTopology {
    bool                       probed = false;
    size_t                     logicalCpus = 0;
    um::L3Selection            l3;
    std::vector<unsigned long> fastCores;
} g_topo;

bool g_cpuSetsApplied = false;

// SYSTEM_CPU_SET_INFORMATION layout (stable, documented):
//   +0 DWORD Size, +4 DWORD Type (0 = CpuSetInformation), +8 DWORD Id,
//   +12 WORD Group, +14 BYTE LogicalProcessorIndex, +18 BYTE EfficiencyClass
bool ReadCpuSets(std::vector<um::CpuEntry>& out) {
    if (!g_api.GetCpuSetInfo) return false;
    HANDLE p = GetCurrentProcess();
    ULONG len = 0;
    g_api.GetCpuSetInfo(nullptr, 0, &len, p, 0); // fails with the needed size
    if (len == 0) return false;
    std::vector<BYTE> buf(len);
    if (!g_api.GetCpuSetInfo(buf.data(), len, &len, p, 0)) return false;

    for (ULONG off = 0; off + 24 <= len;) {
        const BYTE* e = buf.data() + off;
        DWORD size = 0, type = 0;
        std::memcpy(&size, e, 4);
        std::memcpy(&type, e + 4, 4);
        if (size < 24 || off + size > len) break;
        if (type == 0) {
            DWORD id = 0;
            WORD  grp = 0;
            std::memcpy(&id, e + 8, 4);
            std::memcpy(&grp, e + 12, 2);
            um::CpuEntry c;
            c.id    = id;
            c.group = grp;
            c.lpi   = e[14];
            c.eff   = e[18];
            out.push_back(c);
        }
        off += size;
    }
    return !out.empty();
}

bool ReadL3Domains(std::vector<um::CacheEntry>& out) {
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationCache, nullptr, &len); // fails with the needed size
    if (len == 0) return false;
    std::vector<BYTE> buf(len);
    if (!GetLogicalProcessorInformationEx(RelationCache,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len))
        return false;

    for (DWORD off = 0; off < len;) {
        const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX* e =
            reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data() + off);
        if (e->Size == 0 || off + e->Size > len) break;
        if (e->Relationship == RelationCache && e->Cache.Level == 3) {
            um::CacheEntry c;
            c.sizeBytes = e->Cache.CacheSize;
            c.group     = e->Cache.GroupMask.Group;
            c.mask      = static_cast<unsigned long long>(e->Cache.GroupMask.Mask);
            out.push_back(c);
        }
        off += e->Size;
    }
    return !out.empty();
}

void ProbeTopology() {
    if (g_topo.probed) return;
    g_topo.probed = true;

    std::vector<um::CpuEntry> cpus;
    if (!ReadCpuSets(cpus)) {
        Log("CPU: CPU-set information unavailable (needs Windows 10 or newer)");
        return;
    }
    g_topo.logicalCpus = cpus.size();
    g_topo.fastCores   = um::SelectFastestCores(cpus);

    std::vector<um::CacheEntry> caches;
    if (ReadL3Domains(caches)) {
        g_topo.l3 = um::SelectLargeL3(caches, cpus, g_cfg.minL3AdvantagePct);
        Log("CPU: %llu logical CPUs, %llu L3 domain(s), largest %llu MB, smallest %llu MB",
            static_cast<unsigned long long>(cpus.size()),
            static_cast<unsigned long long>(g_topo.l3.domains),
            g_topo.l3.maxBytes / (1024ull * 1024ull), g_topo.l3.minBytes / (1024ull * 1024ull));
        if (g_topo.l3.asymmetric)
            Log("CPU: large-L3 domain (3D V-Cache style) found: %llu logical CPUs",
                static_cast<unsigned long long>(g_topo.l3.ids.size()));
        else
            Log("CPU: L3 domains are symmetric, nothing to steer (single-CCD X3D parts need nothing)");
    } else {
        Log("CPU: L3 topology unavailable");
    }
    if (!g_topo.fastCores.empty())
        Log("CPU: hybrid CPU, %llu fast-class logical CPUs",
            static_cast<unsigned long long>(g_topo.fastCores.size()));
}

// Called whenever the cache toggle or the latency toggle changes.
void RecomputeCpuSets() {
    if (!g_api.SetCpuSets || !g_api.GetCpuSets || !g_api.GetCpuSetInfo) return;
    ProbeTopology();

    const std::vector<unsigned long>* want = nullptr;
    const char* why = "";
    if (g_cacheOn.load() && g_topo.l3.asymmetric && !g_topo.l3.ids.empty()) {
        want = &g_topo.l3.ids;
        why  = "large L3 / 3D V-Cache domain";
    } else if (g_latOn.load() && g_cfg.perfCores && !g_topo.fastCores.empty()) {
        want = &g_topo.fastCores;
        why  = "performance cores";
    }

    HANDLE p = GetCurrentProcess();
    if (!want) {
        if (g_cpuSetsApplied) {
            if (g_api.SetCpuSets(p, nullptr, 0)) Log("CPU: default CPU sets restored");
            else Log("CPU: restoring CPU sets failed (%lu)", GetLastError());
            g_cpuSetsApplied = false;
        }
        return;
    }

    if (!g_cpuSetsApplied) {
        // If the game already defines its own default CPU sets, leave them alone.
        ULONG required = 0;
        const BOOL okQuery = g_api.GetCpuSets(p, nullptr, 0, &required);
        if (!(okQuery && required == 0)) {
            Log("CPU: process already has default CPU sets, leaving them alone");
            return;
        }
    }
    if (g_api.SetCpuSets(p, want->data(), static_cast<ULONG>(want->size()))) {
        g_cpuSetsApplied = true;
        Log("CPU: game pinned to %llu of %llu logical CPUs (%s)",
            static_cast<unsigned long long>(want->size()),
            static_cast<unsigned long long>(g_topo.logicalCpus), why);
    } else {
        Log("CPU: SetProcessDefaultCpuSets failed (%lu)", GetLastError());
    }
}

void ApplyLatency(bool on) {
    HANDLE p = GetCurrentProcess();
    if (on) {
        if (g_cfg.timerRes100ns > 0 && g_api.NtSetTimer && g_api.NtQueryTimer && !g_latSaved.timer) {
            ULONG minR = 0, maxR = 0, curR = 0;
            if (g_api.NtQueryTimer(&minR, &maxR, &curR) >= 0) {
                // minR is the coarsest resolution, maxR the finest (smallest number).
                ULONG want = static_cast<ULONG>(g_cfg.timerRes100ns);
                if (want < maxR) want = maxR;
                if (want > minR) want = minR;
                ULONG now = 0;
                if (g_api.NtSetTimer(want, TRUE, &now) >= 0) {
                    g_latSaved.timer = true;
                    g_latSaved.timerValue = want;
                    Log("LAT: timer resolution requested %.3f ms (system now %.3f ms)", want / 10000.0, now / 10000.0);
                }
            }
        }

        if (g_cfg.noThrottle && g_api.SetProcInfo && !g_latSaved.throttle) {
            PowerThrottleState st = {1, kThrottleExecutionSpeed | kThrottleIgnoreTimerRes, 0};
            bool ok = g_api.SetProcInfo(p, kProcessPowerThrottling, &st, sizeof(st)) != FALSE;
            if (!ok) { // older Windows: no IGNORE_TIMER_RESOLUTION bit
                st.ControlMask = kThrottleExecutionSpeed;
                ok = g_api.SetProcInfo(p, kProcessPowerThrottling, &st, sizeof(st)) != FALSE;
            }
            g_latSaved.throttle = ok;
            if (ok) Log("LAT: power throttling disabled");
            else    Log("LAT: disabling power throttling failed (%lu)", GetLastError());
        }

        if (g_cfg.priorityClass > 0 && !g_latSaved.prio) {
            const DWORD orig = GetPriorityClass(p);
            const DWORD want = g_cfg.priorityClass == 2 ? HIGH_PRIORITY_CLASS : ABOVE_NORMAL_PRIORITY_CLASS;
            if (orig && PriorityRank(want) > PriorityRank(orig) && SetPriorityClass(p, want)) {
                g_latSaved.prio = true;
                g_latSaved.prioClass = orig;
                Log("LAT: priority class raised");
            }
        }

        Log("LAT: ON");
    } else {
        if (g_latSaved.timer && g_api.NtSetTimer) {
            ULONG now = 0;
            g_api.NtSetTimer(g_latSaved.timerValue, FALSE, &now);
            g_latSaved.timer = false;
        }
        if (g_latSaved.throttle && g_api.SetProcInfo) {
            PowerThrottleState st = {1, 0, 0}; // ControlMask 0 = back to system-managed
            g_api.SetProcInfo(p, kProcessPowerThrottling, &st, sizeof(st));
            g_latSaved.throttle = false;
        }
        if (g_latSaved.prio) {
            SetPriorityClass(p, g_latSaved.prioClass);
            g_latSaved.prio = false;
        }
        Log("LAT: OFF");
    }
}

// Only the worker thread calls these.
void SetUm(bool on)  { if (g_umOn.exchange(on) != on) ApplyUnifiedMemory(on); }
void SetLat(bool on) {
    if (g_latOn.exchange(on) == on) return;
    ApplyLatency(on);
    RecomputeCpuSets(); // PreferPerformanceCores depends on this toggle
}
void SetCache(bool on) {
    if (g_cacheOn.exchange(on) == on) return;
    ProbeTopology();
    Log("CACHE: %s", on ? "ON" : "OFF");
    RecomputeCpuSets();
}

// True when the machine has a distinct large-L3 domain to steer to.
bool HasLargeL3() { return g_topo.l3.asymmetric && !g_topo.l3.ids.empty(); }

// ===========================================================================
// Overlay (runs entirely on the worker thread)
// ===========================================================================

HWND         g_ovl = nullptr;
HFONT        g_font = nullptr;
std::wstring g_ovlText;
std::wstring g_toast;
ULONGLONG    g_toastUntil = 0;
bool         g_uiDirty = true;

HWND         g_titleHwnd = nullptr;
std::wstring g_titleOrig;
bool         g_titleChanged = false;

LRESULT CALLBACK OverlayProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_NCHITTEST:   return HTTRANSPARENT;
        case WM_ERASEBKGND:  return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            RECT rc;
            GetClientRect(h, &rc);
            FillRect(dc, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH))); // black = colour key = transparent
            HGDIOBJ old = SelectObject(dc, g_font ? static_cast<HGDIOBJ>(g_font) : GetStockObject(SYSTEM_FIXED_FONT));
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(0, 255, 0));
            DrawTextW(dc, g_ovlText.c_str(), -1, &rc, DT_LEFT | DT_TOP | DT_NOPREFIX);
            SelectObject(dc, old);
            EndPaint(h, &ps);
            return 0;
        }
        default: break;
    }
    return DefWindowProcW(h, m, w, l);
}

bool CreateOverlayWindow() {
    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = OverlayProc;
    wc.hInstance     = g_self;
    wc.lpszClassName = L"UMASI_Overlay";
    RegisterClassExW(&wc);
    g_ovl = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                            L"UMASI_Overlay", L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, g_self, nullptr);
    if (!g_ovl) {
        Log("overlay: CreateWindowEx failed (%lu)", GetLastError());
        return false;
    }
    SetLayeredWindowAttributes(g_ovl, RGB(0, 0, 0), 0, LWA_COLORKEY);
    g_font = CreateFontW(-16, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                         CLIP_DEFAULT_PRECIS, NONANTIALIASED_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
    return true;
}

struct FindCtx { DWORD pid; HWND best; long long area; };

BOOL CALLBACK EnumWindowsProc(HWND h, LPARAM lp) {
    FindCtx* c = reinterpret_cast<FindCtx*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != c->pid || h == g_ovl) return TRUE;
    if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER) != nullptr) return TRUE;
    if (GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return TRUE;
    RECT rc;
    if (!GetClientRect(h, &rc)) return TRUE;
    const long long a = static_cast<long long>(rc.right - rc.left) * (rc.bottom - rc.top);
    if (a > c->area) { c->area = a; c->best = h; }
    return TRUE;
}

HWND FindGameWindow() {
    FindCtx c = {GetCurrentProcessId(), nullptr, 0};
    EnumWindows(EnumWindowsProc, reinterpret_cast<LPARAM>(&c));
    return c.best;
}

bool GameHasFocus() {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

std::wstring GetTitleOf(HWND h) {
    wchar_t buf[512];
    buf[0] = 0;
    DWORD_PTR res = 0;
    if (!SendMessageTimeoutW(h, WM_GETTEXT, 512, reinterpret_cast<LPARAM>(buf), SMTO_ABORTIFHUNG, 100, &res)) return L"";
    buf[511] = 0;
    return buf;
}

bool SetTitleOf(HWND h, const std::wstring& t) {
    DWORD_PTR res = 0;
    return SendMessageTimeoutW(h, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(t.c_str()), SMTO_ABORTIFHUNG, 100, &res) != 0;
}

void RestoreTitle() {
    if (!g_titleChanged) return;
    if (g_titleHwnd && IsWindow(g_titleHwnd)) SetTitleOf(g_titleHwnd, g_titleOrig);
    g_titleChanged = false;
}

std::wstring BuildStatusLine() {
    return Fmt(L"UM %ls | LAT %ls | CACHE %ls", g_umOn ? L"ON" : L"OFF", g_latOn ? L"ON" : L"OFF",
               !g_cacheOn ? L"OFF" : (HasLargeL3() ? L"ON" : L"ON (no big L3)"));
}

std::wstring BuildText(bool toast, bool oneLine) {
    std::wstring out;
    const wchar_t* sep = oneLine ? L"  |  " : L"\n";
    if (toast && !oneLine) out += L"> " + g_toast + L"\n";

    if (g_fpsOn) {
        um::FrameStats r;
        int src = SRC_NONE;
        ReadStats(r, src);
        if (r.valid) {
            out += Fmt(L"FPS %.1f  (%.2f ms)", r.fps, r.avgMs);
            out += sep;
            out += Fmt(L"1%% low %.1f FPS  max %.2f ms", r.low1PctFps, r.maxMs);
            if (!oneLine) { out += L"\n"; out += Fmt(L"API: %ls", SourceName(src)); }
        } else {
            out += Fmt(L"FPS --  (waiting for frames, API: %ls)", SourceName(src));
        }
        out += sep;
    }
    out += BuildStatusLine();
    if (toast && oneLine) { out += sep; out += g_toast; }
    return out;
}

void UpdateOverlay(ULONGLONG now) {
    const bool toast = now < g_toastUntil;
    const bool want  = g_fpsOn.load() || toast;
    HWND game = FindGameWindow();

    if (g_cfg.overlayMode == 1) { // window-title mode
        if (!want || !game) { RestoreTitle(); return; }
        if (g_titleChanged && g_titleHwnd != game) RestoreTitle();
        if (!g_titleChanged) {
            g_titleHwnd = game;
            g_titleOrig = GetTitleOf(game);
            g_titleChanged = true;
        }
        SetTitleOf(game, g_titleOrig + L"   [" + BuildText(toast, true) + L"]");
        return;
    }

    if (!g_ovl) return;
    if (!want || !game || !GameHasFocus()) {
        ShowWindow(g_ovl, SW_HIDE);
        return;
    }
    g_ovlText = BuildText(toast, false);
    int lines = 1;
    for (wchar_t ch : g_ovlText) if (ch == L'\n') ++lines;

    POINT pt = {0, 0};
    ClientToScreen(game, &pt);
    SetWindowPos(g_ovl, HWND_TOPMOST, pt.x + g_cfg.overlayX, pt.y + g_cfg.overlayY, 520, lines * 20 + 8,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(g_ovl, nullptr, TRUE);
}

void Toast(const std::wstring& msg) {
    g_toast = msg;
    g_toastUntil = GetTickCount64() + 2500;
    g_uiDirty = true;
}

// ===========================================================================
// Hotkeys & worker thread
// ===========================================================================

void PollHotkeys() {
    const int keys[4] = {g_cfg.vkFps, g_cfg.vkUm, g_cfg.vkLat, g_cfg.vkCache};
    static bool prev[4] = {false, false, false, false};
    const bool focus = GameHasFocus();

    for (int i = 0; i < 4; ++i) {
        const bool down = focus && keys[i] != 0 && (GetAsyncKeyState(keys[i]) & 0x8000) != 0;
        const bool edge = down && !prev[i];
        prev[i] = down;
        if (!edge) continue;

        if (i == 0) {
            const bool on = !g_fpsOn.load();
            if (on) ResetStats();
            g_fpsOn = on;
            Log("FPS/latency overlay: %s", on ? "ON" : "OFF");
            Toast(Fmt(L"FPS / latency overlay: %ls", on ? L"ON" : L"OFF"));
        } else if (i == 1) {
            const bool on = !g_umOn.load();
            SetUm(on);
            Toast(Fmt(L"Unified Memory: %ls", on ? L"ON" : L"OFF"));
        } else if (i == 2) {
            const bool on = !g_latOn.load();
            SetLat(on);
            Toast(Fmt(L"Unified Memory Latency: %ls", on ? L"ON" : L"OFF"));
        } else {
            const bool on = !g_cacheOn.load();
            SetCache(on);
            if (on && !HasLargeL3())
                Toast(L"CPU Cache: ON (no big-L3 domain, nothing to steer)");
            else
                Toast(Fmt(L"CPU Cache (large L3 / V-Cache): %ls", on ? L"ON" : L"OFF"));
        }
    }
}

void PumpMessages() {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

DWORD WINAPI WorkerThread(LPVOID) {
    // fresh log per session
    if (FILE* f = _wfopen(g_logPath.c_str(), L"w")) std::fclose(f);

    LoadConfig();
    Log("UnifiedMemory.asi started (pid %lu, %s)", GetCurrentProcessId(), sizeof(void*) == 8 ? "x64" : "x86");
    Log("config: keys fps=%d um=%d lat=%d cache=%d | startup fps=%d um=%d lat=%d cache=%d | overlayMode=%d",
        g_cfg.vkFps, g_cfg.vkUm, g_cfg.vkLat, g_cfg.vkCache,
        g_cfg.startFps, g_cfg.startUm, g_cfg.startLat, g_cfg.startCache, g_cfg.overlayMode);

    LoadDynApi();

    if (g_cfg.overlayMode == 0 && !CreateOverlayWindow())
        Log("overlay window unavailable; consider [Overlay] Mode=1");

    bool hooksReady = false;
    const MH_STATUS ms = MH_Initialize();
    if (ms == MH_OK || ms == MH_ERROR_ALREADY_INITIALIZED) {
        hooksReady = true;
    } else {
        Log("MH_Initialize failed (%s): FPS measurement disabled", MH_StatusToString(ms));
    }

    g_fpsOn = g_cfg.startFps;
    SetUm(g_cfg.startUm);
    SetCache(g_cfg.startCache); // before SetLat: cache steering takes precedence over PreferPerformanceCores
    SetLat(g_cfg.startLat);

    ULONGLONG nextHook = 0, nextUi = 0;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        PumpMessages();
        PollHotkeys();
        if (hooksReady && now >= nextHook) {
            TryInstallHooks(now);
            nextHook = now + 250;
        }
        if (g_uiDirty || now >= nextUi) {
            UpdateOverlay(now);
            nextUi = now + 500;
            g_uiDirty = false;
        }
        Sleep(15);
    }
}

void ResolvePaths() {
    wchar_t buf[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(g_self, buf, MAX_PATH * 2);
    std::wstring p(buf, (n > 0 && n < MAX_PATH * 2) ? n : 0);
    const size_t slash = p.find_last_of(L"\\/");
    const size_t dot   = p.find_last_of(L'.');
    if (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash)) p.resize(dot);
    g_basePath = p;
    g_iniPath  = p + L".ini";
    g_logPath  = p + L".log";
}

} // namespace

// ===========================================================================
// Entry points
// ===========================================================================

extern "C" __declspec(dllexport) void InitializeASI() {
    static std::atomic<bool> once{false};
    if (once.exchange(true)) return;

    // Never let this DLL be unloaded: hooks point into it.
    HMODULE pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&InitializeASI), &pinned);

    if (!g_self) g_self = pinned; // normally set by DllMain

    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_qpf = f.QuadPart > 0 ? static_cast<double>(f.QuadPart) : 1.0;

    ResolvePaths();
    if (HANDLE th = CreateThread(nullptr, 0, WorkerThread, nullptr, 0, nullptr)) CloseHandle(th);
}

extern "C" BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = inst;
        DisableThreadLibraryCalls(inst);
    }
    return TRUE;
}
