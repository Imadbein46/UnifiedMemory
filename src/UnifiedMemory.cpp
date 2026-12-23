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
#include <cwctype>
#include <string>
#include <vector>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#define UMASI_HAVE_CPUID 1
#elif defined(__GNUC__) && (defined(__x86_64__) || defined(__i386__))
#include <cpuid.h>
#define UMASI_HAVE_CPUID 1
#endif

#include "MinHook.h"
#include "portable_util.h"

namespace {

// ===========================================================================
// Globals & configuration
// ===========================================================================

enum Source : int { SRC_NONE = 0, SRC_D3D9 = 1, SRC_DXGI = 2, SRC_GL = 3, SRC_VK = 4 };

int DxgiApiVersion(); // 10 / 11 / 12 when known, else 0 (defined with the DXGI hooks)

const wchar_t* SourceName(int s) {
    switch (s) {
        case SRC_D3D9: return L"Direct3D 9";
        case SRC_DXGI:
            switch (DxgiApiVersion()) {
                case 12: return L"Direct3D 12 (DXGI)";
                case 11: return L"Direct3D 11 (DXGI)";
                case 10: return L"Direct3D 10 (DXGI)";
                default: return L"Direct3D 10/11/12 (DXGI)";
            }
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
    bool pinEqualL3 = true;
    bool pinFastCores = true; // hybrid Intel: keep the game on the performance cores
    int  minLogicalCpus = 8;
    // overlay
    int overlayMode = 0; // 0 = overlay window, 1 = game window title
    int overlayX    = 10;
    int overlayY    = 10;
    // unified memory
    bool lockWorkingSet = true;
    int  wsMinMB    = 0;     // 0 = auto: lock what the game is using right now
    bool prefetch   = true;
    bool memPrio    = true;
    int  warmPrivateMB = 1024; // 0 = off
    // unified memory latency
    int  timerRes100ns = 5000; // 0.5 ms; 0 = leave timer alone
    bool noThrottle    = true;
    int  priorityClass = 1;    // 0 = leave, 1 = above normal, 2 = high
    bool perfCores     = false;
    // misc
    bool log = true;
    int  logFpsSeconds = 10; // 0 = off
    int  dummyMode = 1;      // 0 never, 1 late fallback without wrappers, 2 late fallback always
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
    g_cfg.pinEqualL3    = IniInt(L"CpuCache", L"PinEqualL3Domains", 1) != 0;
    g_cfg.pinFastCores  = IniInt(L"CpuCache", L"PinPerformanceCoresOnHybrid", 1) != 0;
    g_cfg.minLogicalCpus = um::ClampInt(IniInt(L"CpuCache", L"MinLogicalCpus", 8), 1, 256);
    g_cfg.log      = IniInt(L"General", L"Log", 1) != 0;
    g_cfg.logFpsSeconds = um::ClampInt(IniInt(L"General", L"LogFpsSeconds", 10), 0, 3600);
    g_cfg.dummyMode     = um::ClampInt(IniInt(L"Compatibility", L"DummySwapChain", 1), 0, 2);

    g_cfg.overlayMode = um::ClampInt(IniInt(L"Overlay", L"Mode", 0), 0, 1);
    g_cfg.overlayX    = um::ClampInt(IniInt(L"Overlay", L"X", 10), 0, 10000);
    g_cfg.overlayY    = um::ClampInt(IniInt(L"Overlay", L"Y", 10), 0, 10000);

    g_cfg.lockWorkingSet = IniInt(L"UnifiedMemory", L"LockWorkingSet", 1) != 0;
    g_cfg.wsMinMB  = um::ClampInt(IniInt(L"UnifiedMemory", L"WorkingSetMinMB", 0), 0, 65536);
    g_cfg.warmPrivateMB = um::ClampInt(IniInt(L"UnifiedMemory", L"WarmPrivateMemoryMB", 1024), 0, 16384);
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

std::atomic<int> g_srcPublished{0}; // source adopted by OnFrame, logged by the worker

um::PresenterSelector g_presenter;
std::atomic<bool>     g_extraPresenter{false}; // another swap chain / layer is presenting too

void ResetStats() {
    AcquireSRWLockExclusive(&g_statLock);
    g_ring.clear();
    g_presenter.Reset();
    g_srcActive = SRC_NONE;
    g_havePrev  = false;
    ReleaseSRWLockExclusive(&g_statLock);
}

// Window area behind a presenter, 0 if unknown. Called outside g_statLock, and only
// for objects that are not the counted presenter.
unsigned long long AreaOf(int src, void* presenter) {
    HWND hw = nullptr;
    if (src == SRC_DXGI) {
        DXGI_SWAP_CHAIN_DESC d = {};
        if (SUCCEEDED(static_cast<IDXGISwapChain*>(presenter)->GetDesc(&d))) hw = d.OutputWindow;
    } else if (src == SRC_GL) {
        hw = WindowFromDC(static_cast<HDC>(presenter));
    } else if (src == SRC_D3D9) {
        D3DDEVICE_CREATION_PARAMETERS cp = {};
        if (SUCCEEDED(static_cast<IDirect3DDevice9*>(presenter)->GetCreationParameters(&cp))) hw = cp.hFocusWindow;
    }
    RECT rc;
    if (!hw || !GetClientRect(hw, &rc)) return 0;
    return static_cast<unsigned long long>(rc.right - rc.left) * static_cast<unsigned long long>(rc.bottom - rc.top);
}

// Application-facing APIs outrank the layers they may be translated onto.
int RankOf(int src) { return (src == SRC_DXGI || src == SRC_D3D9) ? 2 : (src == SRC_VK ? 1 : 0); }

// Called once per present call (outermost on its thread). Exactly one presenter
// is counted; see um::PresenterSelector for the rules.
void OnFrame(int src, void* presenter) {
    if (!g_fpsOn.load(std::memory_order_relaxed)) return;
    const unsigned long long key = reinterpret_cast<uintptr_t>(presenter);
    double t = NowSec();

    AcquireSRWLockExclusive(&g_statLock);
    const bool current = g_presenter.Touch(key, t);
    if (!current) ReleaseSRWLockExclusive(&g_statLock);

    if (!current) {
        const unsigned long long area = AreaOf(src, presenter);
        AcquireSRWLockExclusive(&g_statLock);
        t = NowSec();
        const um::PresenterSelector::Verdict v = g_presenter.Offer(key, RankOf(src), area, t);
        if (v == um::PresenterSelector::Verdict::Ignore) {
            g_extraPresenter.store(true);
            ReleaseSRWLockExclusive(&g_statLock);
            return;
        }
        if (v == um::PresenterSelector::Verdict::Adopted) {
            g_srcActive = src;
            g_srcPublished.store(src);
            g_ring.clear();
            g_havePrev = false;
        }
    }
    if (g_havePrev) g_ring.push(t, static_cast<float>((t - g_lastFrameT) * 1000.0));
    g_lastFrameT = t;
    g_havePrev   = true;
    ReleaseSRWLockExclusive(&g_statLock);
}

thread_local int t_depth = 0;

struct PresentScope {
    PresentScope(int src, void* presenter) {
        if (t_depth++ == 0) OnFrame(src, presenter);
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
// IDirect3D9 / IDirect3D9Ex are lightweight factory objects: each has exactly one
// implementation class per d3d9.dll, so every instance in the process shares the
// same vtable. Hooking CreateDevice / CreateDeviceEx on OUR OWN small instance
// therefore also catches the game's own calls -- unlike IDirect3DDevice9 itself,
// whose Present can differ by device type (software vs. hardware), which is why
// the device hooked for Present is the game's REAL one, captured here, rather
// than a NULLREF dummy (the same class of assumption that broke D3D12 detection
// under DXGI; see the DXGI section below for that bug and its fix).
//
// Vtable slots below IUnknown's 0-2 (confirmed independently, e.g. Mumble's
// overlay/d3d9.cpp): IDirect3D9::CreateDevice = 16; IDirect3D9Ex inherits that and
// adds GetAdapterModeCountEx(17), EnumAdapterModesEx(18), GetAdapterDisplayModeEx(19),
// CreateDeviceEx(20). IDirect3DDevice9::Present = 17; IDirect3DDevice9Ex::PresentEx = 121.

constexpr int kD3D9Slots = 4;

using D3D9PresentFn   = HRESULT(WINAPI*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using D3D9PresentExFn = HRESULT(WINAPI*)(IDirect3DDevice9Ex*, const RECT*, const RECT*, HWND, const RGNDATA*, DWORD);

struct D3D9PresentSlot   { void* target = nullptr; D3D9PresentFn   orig = nullptr; };
struct D3D9PresentExSlot { void* target = nullptr; D3D9PresentExFn orig = nullptr; };
D3D9PresentSlot   g_d3d9PresentSlots[kD3D9Slots];
D3D9PresentExSlot g_d3d9PresentExSlots[kD3D9Slots];

template <int N>
HRESULT WINAPI h_D3D9Present(IDirect3DDevice9* self, const RECT* a, const RECT* b, HWND c, const RGNDATA* d) {
    const D3D9PresentFn orig = g_d3d9PresentSlots[N].orig;
    PresentScope scope(SRC_D3D9, self);
    return orig(self, a, b, c, d);
}

template <int N>
HRESULT WINAPI h_D3D9PresentEx(IDirect3DDevice9Ex* self, const RECT* a, const RECT* b, HWND c, const RGNDATA* d, DWORD flags) {
    const D3D9PresentExFn orig = g_d3d9PresentExSlots[N].orig;
    PresentScope scope(SRC_D3D9, self);
    return orig(self, a, b, c, d, flags);
}

const D3D9PresentFn kD3D9PresentDetours[kD3D9Slots] = {
    h_D3D9Present<0>, h_D3D9Present<1>, h_D3D9Present<2>, h_D3D9Present<3>};
const D3D9PresentExFn kD3D9PresentExDetours[kD3D9Slots] = {
    h_D3D9PresentEx<0>, h_D3D9PresentEx<1>, h_D3D9PresentEx<2>, h_D3D9PresentEx<3>};

bool HookD3D9Present(void* target) {
    if (!target) return false;
    for (const D3D9PresentSlot& s : g_d3d9PresentSlots)
        if (s.target == target) return true; // already hooked
    for (int i = 0; i < kD3D9Slots; ++i) {
        if (g_d3d9PresentSlots[i].target) continue;
        g_d3d9PresentSlots[i].target = target;
        if (InstallHook("IDirect3DDevice9::Present", target, reinterpret_cast<void*>(kD3D9PresentDetours[i]),
                        reinterpret_cast<void**>(&g_d3d9PresentSlots[i].orig)))
            return true;
        g_d3d9PresentSlots[i] = D3D9PresentSlot();
        return false;
    }
    Log("D3D9: no free Present slot for %p", target);
    return false;
}

bool HookD3D9PresentEx(void* target) {
    if (!target) return false;
    for (const D3D9PresentExSlot& s : g_d3d9PresentExSlots)
        if (s.target == target) return true;
    for (int i = 0; i < kD3D9Slots; ++i) {
        if (g_d3d9PresentExSlots[i].target) continue;
        g_d3d9PresentExSlots[i].target = target;
        if (InstallHook("IDirect3DDevice9Ex::PresentEx", target, reinterpret_cast<void*>(kD3D9PresentExDetours[i]),
                        reinterpret_cast<void**>(&g_d3d9PresentExSlots[i].orig)))
            return true;
        g_d3d9PresentExSlots[i] = D3D9PresentExSlot();
        return false;
    }
    Log("D3D9: no free PresentEx slot for %p", target);
    return false;
}

void HookD3D9DeviceObject(IDirect3DDevice9* dev) {
    void** vt = *reinterpret_cast<void***>(dev);
    HookD3D9Present(vt[17]);
}

using D3D9CreateDeviceFn = HRESULT(WINAPI*)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD,
                                            D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);
D3D9CreateDeviceFn o_D3D9CreateDevice = nullptr;
HRESULT WINAPI h_D3D9CreateDevice(IDirect3D9* self, UINT adapter, D3DDEVTYPE type, HWND hfw, DWORD flags,
                                  D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out) {
    const HRESULT hr = o_D3D9CreateDevice(self, adapter, type, hfw, flags, pp, out);
    if (SUCCEEDED(hr) && out && *out) {
        HookD3D9DeviceObject(*out);
        Log("D3D9: game created a device (type %d), its Present was hooked", static_cast<int>(type));
    }
    return hr;
}

using D3D9CreateDeviceExFn = HRESULT(WINAPI*)(IDirect3D9Ex*, UINT, D3DDEVTYPE, HWND, DWORD,
                                              D3DPRESENT_PARAMETERS*, D3DDISPLAYMODEEX*, IDirect3DDevice9Ex**);
D3D9CreateDeviceExFn o_D3D9CreateDeviceEx = nullptr;
HRESULT WINAPI h_D3D9CreateDeviceEx(IDirect3D9Ex* self, UINT adapter, D3DDEVTYPE type, HWND hfw, DWORD flags,
                                    D3DPRESENT_PARAMETERS* pp, D3DDISPLAYMODEEX* fsMode, IDirect3DDevice9Ex** out) {
    const HRESULT hr = o_D3D9CreateDeviceEx(self, adapter, type, hfw, flags, pp, fsMode, out);
    if (SUCCEEDED(hr) && out && *out) {
        HookD3D9DeviceObject(*out); // IDirect3DDevice9Ex inherits Present at the same slot 17
        void** vt = *reinterpret_cast<void***>(*out);
        HookD3D9PresentEx(vt[121]);
        Log("D3D9: game created a device (Ex, type %d), its Present/PresentEx were hooked", static_cast<int>(type));
    }
    return hr;
}

bool InstallD3D9() {
    HMODULE m = GetModuleHandleW(L"d3d9.dll");
    if (!m) return false;
    bool ok = false;

    using PFN_Create9   = IDirect3D9* (WINAPI*)(UINT);
    using PFN_Create9Ex = HRESULT(WINAPI*)(UINT, IDirect3D9Ex**);

    if (auto create9 = reinterpret_cast<PFN_Create9>(ExportOf(m, "Direct3DCreate9"))) {
        if (IDirect3D9* d3d = create9(D3D_SDK_VERSION)) {
            void** vt = *reinterpret_cast<void***>(d3d);
            ok |= InstallHook("IDirect3D9::CreateDevice", vt[16],
                              reinterpret_cast<void*>(&h_D3D9CreateDevice),
                              reinterpret_cast<void**>(&o_D3D9CreateDevice));
            d3d->Release();
        }
    }

    if (auto create9ex = reinterpret_cast<PFN_Create9Ex>(ExportOf(m, "Direct3DCreate9Ex"))) {
        IDirect3D9Ex* d3dex = nullptr;
        if (SUCCEEDED(create9ex(D3D_SDK_VERSION, &d3dex)) && d3dex) {
            void** vt = *reinterpret_cast<void***>(d3dex);
            ok |= InstallHook("IDirect3D9Ex::CreateDeviceEx", vt[20],
                              reinterpret_cast<void*>(&h_D3D9CreateDeviceEx),
                              reinterpret_cast<void**>(&o_D3D9CreateDeviceEx));
            d3dex->Release();
        }
    }
    return ok;
}

// ---- DXGI (Direct3D 10 / 11 / 12) ------------------------------------------
// A hook on a dummy swap chain only works if the game's real swap chain runs the
// same code, which is not guaranteed (D3D12 in particular). So there are two routes
// feeding the same present hooks:
//   1. factory hooks capture every swap chain the game creates, together with its
//      device (which tells us exactly whether it is D3D10, D3D11 or D3D12), and
//      hook that real object's own Present / Present1;
//   2. a dummy swap chain provides the shared code for swap chains created before
//      the factory hooks were in place.
// Every distinct Present address gets its own detour "slot" with its own trampoline.

constexpr int kSlots = 6;

using PresentFn  = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(WINAPI*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);

struct PresentSlot  { void* target = nullptr; PresentFn  orig = nullptr; };
struct Present1Slot { void* target = nullptr; Present1Fn orig = nullptr; };
PresentSlot  g_presentSlots[kSlots];
Present1Slot g_present1Slots[kSlots];

template <int N>
HRESULT WINAPI h_DxgiPresent(IDXGISwapChain* self, UINT sync, UINT flags) {
    const PresentFn orig = g_presentSlots[N].orig;
    if (flags & DXGI_PRESENT_TEST) return orig(self, sync, flags); // not a real frame
    PresentScope scope(SRC_DXGI, self);
    return orig(self, sync, flags);
}

template <int N>
HRESULT WINAPI h_DxgiPresent1(IDXGISwapChain1* self, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p) {
    const Present1Fn orig = g_present1Slots[N].orig;
    if (flags & DXGI_PRESENT_TEST) return orig(self, sync, flags, p);
    PresentScope scope(SRC_DXGI, self);
    return orig(self, sync, flags, p);
}

const PresentFn kPresentDetours[kSlots] = {
    h_DxgiPresent<0>, h_DxgiPresent<1>, h_DxgiPresent<2>,
    h_DxgiPresent<3>, h_DxgiPresent<4>, h_DxgiPresent<5>};
const Present1Fn kPresent1Detours[kSlots] = {
    h_DxgiPresent1<0>, h_DxgiPresent1<1>, h_DxgiPresent1<2>,
    h_DxgiPresent1<3>, h_DxgiPresent1<4>, h_DxgiPresent1<5>};

bool HookDxgiPresent(void* target) {
    if (!target) return false;
    for (const PresentSlot& s : g_presentSlots)
        if (s.target == target) return true; // already hooked
    for (int i = 0; i < kSlots; ++i) {
        if (g_presentSlots[i].target) continue;
        g_presentSlots[i].target = target;
        if (InstallHook("IDXGISwapChain::Present", target, reinterpret_cast<void*>(kPresentDetours[i]),
                        reinterpret_cast<void**>(&g_presentSlots[i].orig)))
            return true;
        g_presentSlots[i] = PresentSlot();
        return false;
    }
    Log("DXGI: no free Present slot for %p", target);
    return false;
}

bool HookDxgiPresent1(void* target) {
    if (!target) return false;
    for (const Present1Slot& s : g_present1Slots)
        if (s.target == target) return true;
    for (int i = 0; i < kSlots; ++i) {
        if (g_present1Slots[i].target) continue;
        g_present1Slots[i].target = target;
        if (InstallHook("IDXGISwapChain1::Present1", target, reinterpret_cast<void*>(kPresent1Detours[i]),
                        reinterpret_cast<void**>(&g_present1Slots[i].orig)))
            return true;
        g_present1Slots[i] = Present1Slot();
        return false;
    }
    Log("DXGI: no free Present1 slot for %p", target);
    return false;
}

void HookSwapChainObject(IDXGISwapChain* sc) {
    void** vt = *reinterpret_cast<void***>(sc);
    HookDxgiPresent(vt[8]);
    IDXGISwapChain1* sc1 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&sc1))) && sc1) {
        void** vt1 = *reinterpret_cast<void***>(sc1);
        HookDxgiPresent1(vt1[22]);
        sc1->Release();
    }
}

// ---- real swap chains, captured at creation ----

std::atomic<int> g_dxgiApi{0}; // 10 / 11 / 12 once a real swap chain has been seen
int DxgiApiVersion() { return g_dxgiApi.load(); }
thread_local bool t_creatingDummy = false;
bool g_realSwapChain = false; // a swap chain created by the game was captured (worker thread only)

struct PendingSwapChain { IDXGISwapChain* sc; IUnknown* dev; };
constexpr int kPendingMax = 16;
PendingSwapChain g_pending[kPendingMax];
int              g_pendingCount = 0;
SRWLOCK          g_pendingLock  = SRWLOCK_INIT;

// Runs on the game's thread inside CreateSwapChain*: no allocation, no logging,
// no hooking. The worker thread does the real work.
void QueueSwapChain(IUnknown* created, IUnknown* device) {
    if (!created || t_creatingDummy) return;
    IDXGISwapChain* real = nullptr;
    if (FAILED(created->QueryInterface(__uuidof(IDXGISwapChain), reinterpret_cast<void**>(&real))) || !real) return;
    if (device) device->AddRef();
    bool queued = false;
    AcquireSRWLockExclusive(&g_pendingLock);
    if (g_pendingCount < kPendingMax) {
        g_pending[g_pendingCount].sc  = real;
        g_pending[g_pendingCount].dev = device;
        ++g_pendingCount;
        queued = true;
    }
    ReleaseSRWLockExclusive(&g_pendingLock);
    if (!queued) {
        real->Release();
        if (device) device->Release();
    }
}

// IIDs spelled out so no D3D12 header is needed.
const GUID kIID_D3D12CommandQueue = {0x0ec870a6, 0x5d7e, 0x4c22, {0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed}};
const GUID kIID_D3D11Device       = {0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}};
const GUID kIID_D3D10Device       = {0x9b7e4c0f, 0x342c, 0x4106, {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}};

int ClassifyDevice(IUnknown* dev) {
    if (!dev) return 0;
    void* p = nullptr;
    if (SUCCEEDED(dev->QueryInterface(kIID_D3D12CommandQueue, &p)) && p) { static_cast<IUnknown*>(p)->Release(); return 12; }
    if (SUCCEEDED(dev->QueryInterface(kIID_D3D11Device, &p)) && p)       { static_cast<IUnknown*>(p)->Release(); return 11; }
    if (SUCCEEDED(dev->QueryInterface(kIID_D3D10Device, &p)) && p)       { static_cast<IUnknown*>(p)->Release(); return 10; }
    return 0;
}

void ProcessPendingSwapChains() {
    PendingSwapChain local[kPendingMax];
    int n = 0;
    AcquireSRWLockExclusive(&g_pendingLock);
    n = g_pendingCount;
    for (int i = 0; i < n; ++i) local[i] = g_pending[i];
    g_pendingCount = 0;
    ReleaseSRWLockExclusive(&g_pendingLock);

    for (int i = 0; i < n; ++i) {
        const int api = ClassifyDevice(local[i].dev);
        if (api) g_dxgiApi = api;
        HookSwapChainObject(local[i].sc);
        g_realSwapChain = true;
        Log("DXGI: game created a swap chain (device: %s), its Present was hooked",
            api == 12 ? "Direct3D 12" : api == 11 ? "Direct3D 11" : api == 10 ? "Direct3D 10" : "unknown");
        local[i].sc->Release();
        if (local[i].dev) local[i].dev->Release();
    }
}

// ---- factory hooks ----

HRESULT(WINAPI* o_CreateSwapChain)(void*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**) = nullptr;
HRESULT WINAPI h_CreateSwapChain(void* self, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out) {
    const HRESULT hr = o_CreateSwapChain(self, dev, desc, out);
    if (SUCCEEDED(hr) && out && *out) QueueSwapChain(*out, dev);
    return hr;
}

HRESULT(WINAPI* o_CreateSwapChainForHwnd)(void*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                          const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**) = nullptr;
HRESULT WINAPI h_CreateSwapChainForHwnd(void* self, IUnknown* dev, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* d,
                                        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* output,
                                        IDXGISwapChain1** out) {
    const HRESULT hr = o_CreateSwapChainForHwnd(self, dev, hwnd, d, fs, output, out);
    if (SUCCEEDED(hr) && out && *out) QueueSwapChain(*out, dev);
    return hr;
}

HRESULT(WINAPI* o_CreateSwapChainForCoreWindow)(void*, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*,
                                                IDXGIOutput*, IDXGISwapChain1**) = nullptr;
HRESULT WINAPI h_CreateSwapChainForCoreWindow(void* self, IUnknown* dev, IUnknown* window,
                                              const DXGI_SWAP_CHAIN_DESC1* d, IDXGIOutput* output,
                                              IDXGISwapChain1** out) {
    const HRESULT hr = o_CreateSwapChainForCoreWindow(self, dev, window, d, output, out);
    if (SUCCEEDED(hr) && out && *out) QueueSwapChain(*out, dev);
    return hr;
}

HRESULT(WINAPI* o_CreateSwapChainForComposition)(void*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*,
                                                 IDXGIOutput*, IDXGISwapChain1**) = nullptr;
HRESULT WINAPI h_CreateSwapChainForComposition(void* self, IUnknown* dev, const DXGI_SWAP_CHAIN_DESC1* d,
                                               IDXGIOutput* output, IDXGISwapChain1** out) {
    const HRESULT hr = o_CreateSwapChainForComposition(self, dev, d, output, out);
    if (SUCCEEDED(hr) && out && *out) QueueSwapChain(*out, dev);
    return hr;
}

bool InstallDXGIFactoryHooks(HMODULE dxgi) {
    using PFN_CreateFactory1 = HRESULT(WINAPI*)(REFIID, void**);
    auto create = reinterpret_cast<PFN_CreateFactory1>(ExportOf(dxgi, "CreateDXGIFactory1"));
    if (!create) {
        Log("DXGI: CreateDXGIFactory1 not found");
        return false;
    }
    IDXGIFactory1* f1 = nullptr;
    if (FAILED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&f1))) || !f1) {
        Log("DXGI: CreateDXGIFactory1 failed");
        return false;
    }
    bool ok = false;
    void** vt = *reinterpret_cast<void***>(f1);
    ok |= InstallHook("IDXGIFactory::CreateSwapChain", vt[10],
                      reinterpret_cast<void*>(&h_CreateSwapChain), reinterpret_cast<void**>(&o_CreateSwapChain));

    IDXGIFactory2* f2 = nullptr;
    if (SUCCEEDED(f1->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&f2))) && f2) {
        void** vt2 = *reinterpret_cast<void***>(f2);
        ok |= InstallHook("IDXGIFactory2::CreateSwapChainForHwnd", vt2[15],
                          reinterpret_cast<void*>(&h_CreateSwapChainForHwnd),
                          reinterpret_cast<void**>(&o_CreateSwapChainForHwnd));
        ok |= InstallHook("IDXGIFactory2::CreateSwapChainForCoreWindow", vt2[16],
                          reinterpret_cast<void*>(&h_CreateSwapChainForCoreWindow),
                          reinterpret_cast<void**>(&o_CreateSwapChainForCoreWindow));
        ok |= InstallHook("IDXGIFactory2::CreateSwapChainForComposition", vt2[24],
                          reinterpret_cast<void*>(&h_CreateSwapChainForComposition),
                          reinterpret_cast<void**>(&o_CreateSwapChainForComposition));
        f2->Release();
    }
    f1->Release();
    return ok;
}

// ---- dummy swap chain (covers swap chains created before the hooks) ----

using PFN_CreateDeviceAndSwapChain = HRESULT(WINAPI*)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
    const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

bool InstallDXGIDummy() {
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
    t_creatingDummy = true; // keep our own dummy out of the "game swap chain" queue
    for (D3D_DRIVER_TYPE t : types) {
        D3D_FEATURE_LEVEL fl;
        sc = nullptr; dev = nullptr; ctx = nullptr;
        hr = create(nullptr, t, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx);
        if (SUCCEEDED(hr) && sc) break;
        if (sc)  { sc->Release();  sc  = nullptr; }
        if (ctx) { ctx->Release(); ctx = nullptr; }
        if (dev) { dev->Release(); dev = nullptr; }
    }
    t_creatingDummy = false;

    bool ok = false;
    if (sc) {
        HookSwapChainObject(sc);
        for (const PresentSlot& slot : g_presentSlots)
            if (slot.target) ok = true;
        sc->Release();
    } else {
        Log("DXGI: dummy swap chain creation failed 0x%08lX", static_cast<unsigned long>(hr));
    }
    if (ctx) ctx->Release();
    if (dev) dev->Release();
    DestroyWindow(hw);
    return ok;
}

// ReShade, OptiScaler and similar tools sit between the game and DXGI and hook
// device creation. A throwaway device of ours is then treated as a real one; with
// OptiScaler that crashed the process on the game's first frame. So: detect them.
std::wstring DetectGraphicsWrapper() {
    wchar_t win[MAX_PATH] = {}, exe[MAX_PATH * 2] = {};
    const UINT winLen = GetWindowsDirectoryW(win, MAX_PATH);
    GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    std::wstring dir(exe);
    const size_t slash = dir.find_last_of(L"\\/");
    dir.resize(slash == std::wstring::npos ? 0 : slash + 1);

    HMODULE mods[1024];
    DWORD need = 0;
    if (winLen && EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need)) {
        const size_t count = std::min<size_t>(need / sizeof(HMODULE), 1024);
        for (size_t i = 0; i < count; ++i) {
            wchar_t path[MAX_PATH * 2];
            const DWORD len = GetModuleFileNameW(mods[i], path, MAX_PATH * 2);
            if (len == 0 || len >= MAX_PATH * 2) continue;
            const wchar_t* name = path + len;
            while (name > path && name[-1] != L'\\' && name[-1] != L'/') --name;
            std::wstring low(name);
            for (wchar_t& ch : low) ch = static_cast<wchar_t>(towlower(ch));
            if (low.find(L"reshade") != std::wstring::npos) return L"ReShade";
            if (low.find(L"optiscaler") != std::wstring::npos) return L"OptiScaler";
            const bool graphicsName = low == L"dxgi.dll" || low == L"d3d9.dll" || low == L"d3d10.dll" ||
                                      low == L"d3d11.dll" || low == L"d3d12.dll" || low == L"opengl32.dll";
            if (graphicsName && _wcsnicmp(path, win, winLen) != 0) {
                if (GetFileAttributesW((dir + L"OptiScaler.ini").c_str()) != INVALID_FILE_ATTRIBUTES) return L"OptiScaler (" + low + L")";
                if (GetFileAttributesW((dir + L"ReShade.ini").c_str()) != INVALID_FILE_ATTRIBUTES) return L"ReShade (" + low + L")";
                return L"wrapper " + low;
            }
        }
    }
    // Renamed installs (winmm.dll, version.dll, ...) still leave their config behind.
    if (GetFileAttributesW((dir + L"OptiScaler.ini").c_str()) != INVALID_FILE_ATTRIBUTES) return L"OptiScaler";
    if (GetFileAttributesW((dir + L"ReShade.ini").c_str()) != INVALID_FILE_ATTRIBUTES) return L"ReShade";
    return L"";
}

std::wstring g_wrapper;          // empty = none detected (worker thread only)

// Late fallback for games that made their swap chain before the factory hooks went
// in: only after 15 s with no frames, and never next to a wrapper.
void MaybeInstallDummy(ULONGLONG sinceStartMs, bool dxgiHooked) {
    static bool decided = false;
    if (decided || !dxgiHooked || sinceStartMs < 15000 || !g_fpsOn.load()) return;
    decided = true;
    // OpenGL frames alone do not count as "detected": they can come from a layer
    // underneath a D3D renderer whose own Present is still unhooked.
    const int counted = g_srcPublished.load();
    if (g_realSwapChain || (counted != SRC_NONE && counted != SRC_GL) || g_cfg.dummyMode == 0) return;
    g_wrapper = DetectGraphicsWrapper();
    if (!g_wrapper.empty() && g_cfg.dummyMode == 1) {
        Log("DXGI: no frames yet, but not creating a dummy swap chain next to %ls", g_wrapper.c_str());
        return;
    }
    Log("DXGI: no DXGI frames after 15 s, trying a dummy swap chain");
    InstallDXGIDummy();
}

bool InstallDXGI() {
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) return false;
    // Factory hooks first: they catch the game's own swap chain at creation.
    g_wrapper = DetectGraphicsWrapper();
    if (!g_wrapper.empty()) Log("COMPAT: detected %ls; no dummy device will be created", g_wrapper.c_str());
    return InstallDXGIFactoryHooks(dxgi);
}

// ---- OpenGL -----------------------------------------------------------------

BOOL(WINAPI* o_wglSwapBuffers)(HDC) = nullptr;
BOOL WINAPI h_wglSwapBuffers(HDC dc) {
    PresentScope scope(SRC_GL, dc);
    return o_wglSwapBuffers(dc);
}

BOOL(WINAPI* o_SwapBuffers)(HDC) = nullptr;
BOOL WINAPI h_SwapBuffers(HDC dc) {
    PresentScope scope(SRC_GL, dc);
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
    PresentScope scope(SRC_VK, queue);
    return o_vkQueuePresent_Export(queue, info);
}

// Handed out to the game when it looks the function up by name.
int32_t WINAPI h_vkQueuePresent_GPA(void* queue, const void* info) {
    PresentScope scope(SRC_VK, queue);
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
    const wchar_t* label = L"";
    bool       done  = false;
    bool       ok    = false; // hooks actually installed
    int        tries = 0;
    ULONGLONG  next  = 0;
};

ApiSlot g_slotD3D9{L"D3D9"}, g_slotDXGI{L"DXGI"}, g_slotGL{L"OpenGL"}, g_slotVK{L"Vulkan"};

template <class IsLoaded, class Install>
void TryInstall(ApiSlot& s, ULONGLONG now, const char* name, IsLoaded isLoaded, Install install) {
    if (s.done || now < s.next || !isLoaded()) return;
    Log("%s: module present, installing hooks", name);
    if (install()) {
        s.done = true;
        s.ok   = true;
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
    TryInstall(g_slotD3D9, now, "D3D9", [] { return Loaded(L"d3d9.dll"); }, InstallD3D9);
    TryInstall(g_slotDXGI, now, "DXGI",
               [] {
                   return Loaded(L"dxgi.dll") && (Loaded(L"d3d11.dll") || Loaded(L"d3d12.dll") ||
                                                  Loaded(L"d3d10core.dll") || Loaded(L"d3d10.dll"));
               },
               InstallDXGI);
    TryInstall(g_slotGL, now, "OpenGL", [] { return Loaded(L"opengl32.dll"); }, InstallGL);
    TryInstall(g_slotVK, now, "Vulkan", [] { return Loaded(L"vulkan-1.dll"); }, InstallVK);
}

// Which APIs have hooks in place, e.g. "DXGI, Vulkan" (shown on the overlay).
std::wstring HookedSummary() {
    std::wstring out;
    for (const ApiSlot* s : {&g_slotD3D9, &g_slotDXGI, &g_slotGL, &g_slotVK}) {
        if (!s->ok) continue;
        if (!out.empty()) out += L", ";
        out += s->label;
    }
    return out.empty() ? L"none yet" : out;
}

// Best guess from the DLLs the game has loaded; only used until real frames arrive.
const wchar_t* LoadedApiGuess() {
    if (Loaded(L"d3d12.dll"))    return L"Direct3D 12";
    if (Loaded(L"vulkan-1.dll")) return L"Vulkan";
    if (Loaded(L"d3d11.dll"))    return L"Direct3D 11";
    if (Loaded(L"d3d10core.dll") || Loaded(L"d3d10.dll")) return L"Direct3D 10";
    if (Loaded(L"d3d9.dll"))     return L"Direct3D 9";
    if (Loaded(L"opengl32.dll")) return L"OpenGL";
    return L"unknown";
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

std::atomic<unsigned long long> g_umLockedMB{0}; // shown on the overlay

// Brings the game's committed private memory (heaps, engine allocations) back into
// RAM if Windows paged or trimmed it. Bounded by a byte cap and a time budget.
void WarmPrivateMemory(ULONGLONG capBytes) {
    if (!g_api.Prefetch || capBytes == 0) return;
    SYSTEM_INFO si = {};
    GetSystemInfo(&si);
    const BYTE* addr = static_cast<const BYTE*>(si.lpMinimumApplicationAddress);
    const BYTE* last = static_cast<const BYTE*>(si.lpMaximumApplicationAddress);
    HANDLE proc = GetCurrentProcess();
    const ULONGLONG t0 = GetTickCount64();
    ULONGLONG warmed = 0;
    int regions = 0, accepted = 0;

    while (addr < last && warmed < capBytes && GetTickCount64() - t0 < 1500) {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (!VirtualQuery(addr, &mbi, sizeof(mbi))) break;
        const BYTE* next = static_cast<const BYTE*>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= addr) break;
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect != 0 &&
            !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            SIZE_T len = mbi.RegionSize;
            if (warmed + len > capBytes) len = static_cast<SIZE_T>(capBytes - warmed);
            MemRange r = {mbi.BaseAddress, len};
            ++regions;
            if (g_api.Prefetch(proc, 1, &r, 0)) {
                ++accepted;
                warmed += len;
            }
        }
        addr = next;
    }
    Log("UM: warmed %llu MB of private memory (%d of %d regions accepted, %llu ms)",
        warmed >> 20, accepted, regions, static_cast<unsigned long long>(GetTickCount64() - t0));
}

void ApplyUnifiedMemory(bool on) {
    HANDLE p = GetCurrentProcess();
    if (on) {
        MEMORYSTATUSEX ms = {};
        ms.dwLength = sizeof(ms);
        GlobalMemoryStatusEx(&ms);

        if (g_cfg.lockWorkingSet) {
            EnableIncWorkingSetPrivilege();
            if (!g_umSaved.ws)
                g_umSaved.ws = GetProcessWorkingSetSizeEx(p, &g_umSaved.wsMin, &g_umSaved.wsMax, &g_umSaved.wsFlags) != FALSE;

            // Never reserve more than half of physical RAM (or 8 GB), and stay inside what a 32-bit process can address.
            const ULONGLONG addrCap = static_cast<ULONGLONG>(~static_cast<SIZE_T>(0)) / 4;
            ULONGLONG cap = ms.ullTotalPhys / 2;
            if (cap > (8ull << 30)) cap = 8ull << 30;
            if (cap > addrCap) cap = addrCap;

            ULONGLONG want = static_cast<ULONGLONG>(g_cfg.wsMinMB) << 20;
            if (g_cfg.wsMinMB == 0) { // auto: protect what the game is using right now
                PROCESS_MEMORY_COUNTERS pmc = {};
                pmc.cb = sizeof(pmc);
                if (GetProcessMemoryInfo(p, &pmc, sizeof(pmc))) want = pmc.WorkingSetSize;
                if (want < (512ull << 20)) want = 512ull << 20;
            }
            if (want > cap) want = cap;
            const SIZE_T maxWs = static_cast<SIZE_T>(std::min<ULONGLONG>(ms.ullTotalPhys, addrCap * 2));

            bool done = false;
            for (int attempt = 0; attempt < 4 && want >= (16ull << 20); ++attempt) {
                if (SetProcessWorkingSetSizeEx(p, static_cast<SIZE_T>(want), maxWs,
                                               QUOTA_LIMITS_HARDWS_MIN_ENABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE)) {
                    Log("UM: working set minimum locked at %llu MB%s (physical RAM %llu MB, %llu MB free)", want >> 20,
                        g_cfg.wsMinMB == 0 ? " (auto)" : "", ms.ullTotalPhys >> 20, ms.ullAvailPhys >> 20);
                    g_umLockedMB = want >> 20;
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

        if (g_cfg.warmPrivateMB > 0) {
            // Also never warm more than a quarter of the RAM that is free right now.
            ULONGLONG cap = static_cast<ULONGLONG>(g_cfg.warmPrivateMB) << 20;
            if (cap > ms.ullAvailPhys / 4) cap = ms.ullAvailPhys / 4;
            WarmPrivateMemory(cap);
        }
        Log("UM: ON");
    } else {
        if (g_umSaved.ws) {
            if (SetProcessWorkingSetSizeEx(p, g_umSaved.wsMin, g_umSaved.wsMax, g_umSaved.wsFlags))
                Log("UM: working set limits restored");
            else
                Log("UM: restoring working set failed (%lu)", GetLastError());
        }
        g_umLockedMB = 0;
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
    um::CachePlan              plan;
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

// "GenuineIntel  Intel(R) Core(TM) ..." for the log. Informational only.
std::string CpuDescription() {
#ifdef UMASI_HAVE_CPUID
    auto cpuid = [](unsigned leaf, unsigned r[4]) {
#if defined(_MSC_VER)
        int v[4];
        __cpuid(v, static_cast<int>(leaf));
        for (int i = 0; i < 4; ++i) r[i] = static_cast<unsigned>(v[i]);
#else
        __cpuid(leaf, r[0], r[1], r[2], r[3]);
#endif
    };
    unsigned r[4] = {};
    cpuid(0, r);
    char vendor[13];
    std::memcpy(vendor, &r[1], 4);
    std::memcpy(vendor + 4, &r[3], 4);
    std::memcpy(vendor + 8, &r[2], 4);
    vendor[12] = 0;

    char brand[49] = {};
    unsigned maxExt[4] = {};
    cpuid(0x80000000u, maxExt);
    if (maxExt[0] >= 0x80000004u) {
        for (unsigned i = 0; i < 3; ++i) {
            unsigned b[4] = {};
            cpuid(0x80000002u + i, b);
            std::memcpy(brand + i * 16, b, 16);
        }
        brand[48] = 0;
    }
    std::string out = vendor;
    out += "  ";
    const char* b = brand;
    while (*b == ' ') ++b;
    out += b;
    return out;
#else
    return "unknown";
#endif
}

void ProbeTopology() {
    if (g_topo.probed) return;
    g_topo.probed = true;

    std::vector<um::CpuEntry> cpus;
    if (!ReadCpuSets(cpus)) {
        g_topo.plan.reason = "CPU-set API needs Windows 10 or newer";
        Log("CPU: CPU-set information unavailable (needs Windows 10 or newer)");
        return;
    }
    g_topo.logicalCpus = cpus.size();
    g_topo.fastCores   = um::SelectFastestCores(cpus);
    Log("CPU: %s", CpuDescription().c_str());

    // The plan runs even without L3 data, so a hybrid CPU can still be steered.
    std::vector<um::CacheEntry> caches;
    const bool haveL3 = ReadL3Domains(caches);
    g_topo.plan = um::ChooseCachePlan(caches, cpus, g_cfg.minL3AdvantagePct,
                                      static_cast<size_t>(g_cfg.minLogicalCpus),
                                      g_cfg.pinEqualL3, g_cfg.pinFastCores);
    if (haveL3)
        Log("CPU: %llu logical CPUs, %llu L3 domain(s), largest %llu MB, smallest %llu MB",
            static_cast<unsigned long long>(cpus.size()),
            static_cast<unsigned long long>(g_topo.plan.domains),
            g_topo.plan.maxBytes / (1024ull * 1024ull), g_topo.plan.minBytes / (1024ull * 1024ull));
    else
        Log("CPU: %llu logical CPUs, L3 topology unavailable", static_cast<unsigned long long>(cpus.size()));
    Log("CPU: cache plan: %s (%llu CPUs selected)", g_topo.plan.reason,
        static_cast<unsigned long long>(g_topo.plan.ids.size()));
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
    if (g_cacheOn.load() && g_topo.plan.kind != um::CacheKind::None && !g_topo.plan.ids.empty()) {
        want = &g_topo.plan.ids;
        switch (g_topo.plan.kind) {
            case um::CacheKind::LargeL3:     why = "large L3 / 3D V-Cache domain"; break;
            case um::CacheKind::EqualDomain: why = "one L3 domain (CCX/CCD)"; break;
            default:                         why = "performance cores (hybrid CPU)"; break;
        }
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

// True when cache steering has a CPU group to steer to on this machine.
bool HasCachePlan() { return g_topo.plan.kind != um::CacheKind::None && !g_topo.plan.ids.empty(); }

std::wstring Widen(const char* a) {
    std::wstring w;
    for (; a && *a; ++a) w.push_back(static_cast<unsigned char>(*a));
    return w;
}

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
               !g_cacheOn ? L"OFF" : (HasCachePlan() ? L"ON" : L"ON (n/a)"));
}

// Working set and page-fault rate of the game, so the effect of Unified Memory can be seen.
// The fault counter includes soft faults, so only compare it with the toggle on and off.
std::wstring BuildMemLine() {
    static ULONG  lastFaults = 0;
    static double lastT = 0.0, lastRate = 0.0;
    PROCESS_MEMORY_COUNTERS pmc = {};
    pmc.cb = sizeof(pmc);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) return L"MEM unavailable";
    const double t = NowSec();
    if (lastT == 0.0) {
        lastFaults = pmc.PageFaultCount;
        lastT = t;
    } else if (t - lastT >= 0.4) {
        lastRate   = static_cast<double>(pmc.PageFaultCount - lastFaults) / (t - lastT);
        lastFaults = pmc.PageFaultCount;
        lastT      = t;
    }
    std::wstring line = Fmt(L"MEM %.0f MB | faults %.0f/s", pmc.WorkingSetSize / (1024.0 * 1024.0), lastRate);
    const unsigned long long locked = g_umLockedMB.load();
    if (locked) line += Fmt(L" | locked >= %llu MB", locked);
    return line;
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
            if (!oneLine) {
                out += L"\n";
                out += Fmt(L"API: %ls", SourceName(src));
                if (!g_wrapper.empty()) out += L" | " + g_wrapper;
            }
        } else if (oneLine) {
            out += Fmt(L"FPS --  (hooked: %ls)", HookedSummary().c_str());
        } else {
            out += L"FPS --  (no frames counted yet)\n";
            out += Fmt(L"Hooked: %ls | Loaded: %ls", HookedSummary().c_str(), LoadedApiGuess());
        }
        out += sep;
        if (!oneLine) { out += BuildMemLine(); out += L"\n"; }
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
    SetWindowPos(g_ovl, HWND_TOPMOST, pt.x + g_cfg.overlayX, pt.y + g_cfg.overlayY, 600, lines * 20 + 8,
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
            Toast(on ? L"CPU Cache: ON - " + Widen(g_topo.plan.reason) : std::wstring(L"CPU Cache: OFF"));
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

    // Hooks first: the game may create its swap chain within the first moments, and
    // the slower start-up work below (memory warming) must not delay installing them.
    const ULONGLONG startTick = GetTickCount64();
    if (hooksReady) TryInstallHooks(startTick);

    SetUm(g_cfg.startUm);
    SetCache(g_cfg.startCache); // before SetLat: cache steering takes precedence over PreferPerformanceCores
    SetLat(g_cfg.startLat);

    ULONGLONG nextHook = 0, nextUi = 0;
    int loggedSource = 0;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        PumpMessages();
        PollHotkeys();
        if (hooksReady) {
            ProcessPendingSwapChains();
            if (now >= nextHook) {
                TryInstallHooks(now);
                // poll fast while the game is starting up, relax afterwards
                nextHook = now + (now - startTick < 30000 ? 50 : 250);
            }
        }
        if (hooksReady) MaybeInstallDummy(now - startTick, g_slotDXGI.ok);
        static ULONGLONG nextFpsLog = 0;
        if (g_cfg.logFpsSeconds > 0 && g_fpsOn && now >= nextFpsLog) {
            nextFpsLog = now + static_cast<ULONGLONG>(g_cfg.logFpsSeconds) * 1000;
            um::FrameStats st;
            int src = SRC_NONE;
            ReadStats(st, src);
            if (st.valid) Log("FPS: %.1f (1%% low %.1f) from %ls%s", st.fps, st.low1PctFps, SourceName(src),
                              g_extraPresenter.load() ? "; other swap chains/layers are ignored" : "");
        }
        const int published = g_srcPublished.load();
        if (published != loggedSource) {
            loggedSource = published;
            Log("FPS: frames are now counted from %ls", SourceName(published) );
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
