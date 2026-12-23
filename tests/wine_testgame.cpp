// Regression test "game" used under Wine (see README, "Testing").
// Build: x86_64-w64-mingw32-g++ -O2 -static wine_testgame.cpp -o game2.exe -ld3d11 -ld3d12 -ldxgi -lopengl32 -lgdi32 -luser32
// Run with UnifiedMemory.asi in the same folder: wine game2.exe <d3d12|d3d9|d3d9ex|gl|two11|fg11|overlay11|late11>
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <GL/gl.h>
#include <cstdio>
#include <cstring>
static LRESULT CALLBACK Wp(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }
static HWND Win(const wchar_t* n) { return CreateWindowW(L"Game", n, WS_OVERLAPPEDWINDOW | WS_VISIBLE, 50, 50, 640, 480, 0, 0, GetModuleHandleW(0), 0); }
static void Pump() { MSG m; while (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageW(&m); }
template <class F> static void Loop(F present) {
    int n = 0; DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < 7000) { Pump(); present(); ++n; Sleep(20); }
    printf("GAME: rendered %.1f frames/s\n", n * 1000.0 / (GetTickCount() - t0)); fflush(stdout); ExitProcess(0);
}
#define DIE(msg, hr) do { printf("GAME: %s failed 0x%08lx\n", msg, (long)(hr)); fflush(stdout); ExitProcess(2); } while (0)
static IDXGISwapChain* Make11(HWND hw) {
    DXGI_SWAP_CHAIN_DESC sd = {}; sd.BufferCount = 2; sd.BufferDesc.Width = 640; sd.BufferDesc.Height = 480;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hw; sd.SampleDesc.Count = 1; sd.Windowed = TRUE;
    IDXGISwapChain* sc = 0; ID3D11Device* d = 0; ID3D11DeviceContext* c = 0;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(0, D3D_DRIVER_TYPE_HARDWARE, 0, 0, 0, 0, D3D11_SDK_VERSION, &sd, &sc, &d, 0, &c);
    if (FAILED(hr)) DIE("d3d11", hr); return sc;
}
int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "";
    WNDCLASSW wc = {}; wc.lpfnWndProc = Wp; wc.hInstance = GetModuleHandleW(0); wc.lpszClassName = L"Game"; wc.style = CS_OWNDC; RegisterClassW(&wc);
    HWND hw = Win(L"Game");
    if (!strcmp(mode, "late11")) { // swap chain exists BEFORE the plugin is loaded
        IDXGISwapChain* a = Make11(hw);
        HMODULE p = LoadLibraryW(L"UnifiedMemory.asi"); ((void (*)())(void*)GetProcAddress(p, "InitializeASI"))();
        DWORD t0 = GetTickCount(); int n = 0;
        while (GetTickCount() - t0 < 24000) { Pump(); a->Present(0, 0); ++n; Sleep(20); }
        printf("GAME: rendered %.1f frames/s\n", n * 1000.0 / (GetTickCount() - t0)); fflush(stdout); ExitProcess(0);
    }
    HMODULE asi = LoadLibraryW(L"UnifiedMemory.asi");
    if (asi) ((void (*)())(void*)GetProcAddress(asi, "InitializeASI"))(); else printf("GAME: running without the plugin\n");
    if (!strcmp(mode, "d3d9") || !strcmp(mode, "d3d9ex")) {
        D3DPRESENT_PARAMETERS pp = {}; pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.hDeviceWindow = hw;
        pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
        HMODULE m = LoadLibraryW(L"d3d9.dll"); Sleep(1500);
        if (!strcmp(mode, "d3d9")) {
            auto create = (IDirect3D9* (WINAPI*)(UINT))(void*)GetProcAddress(m, "Direct3DCreate9");
            IDirect3D9* d3d = create(D3D_SDK_VERSION); IDirect3DDevice9* dev = 0;
            HRESULT hr = d3d->CreateDevice(0, D3DDEVTYPE_HAL, hw, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
            if (FAILED(hr)) DIE("d3d9 device", hr);
            Loop([&] { dev->Present(0, 0, 0, 0); });
        } else {
            auto create = (HRESULT(WINAPI*)(UINT, IDirect3D9Ex**))(void*)GetProcAddress(m, "Direct3DCreate9Ex");
            IDirect3D9Ex* d3d = 0; create(D3D_SDK_VERSION, &d3d); IDirect3DDevice9Ex* dev = 0;
            HRESULT hr = d3d->CreateDeviceEx(0, D3DDEVTYPE_HAL, hw, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, 0, &dev);
            if (FAILED(hr)) DIE("d3d9ex device", hr);
            Loop([&] { dev->PresentEx(0, 0, 0, 0, 0); });
        }
    }
    if (!strcmp(mode, "gl")) {
        HDC dc = GetDC(hw); PIXELFORMATDESCRIPTOR pf = {sizeof(pf), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32};
        SetPixelFormat(dc, ChoosePixelFormat(dc, &pf), &pf); wglMakeCurrent(dc, wglCreateContext(dc)); Sleep(1500);
        Loop([&] { glClear(GL_COLOR_BUFFER_BIT); SwapBuffers(dc); });
    }
    Sleep(1500);
    if (!strcmp(mode, "two11")) { // second window + swap chain presented each frame (overlay / FG style)
        IDXGISwapChain* a = Make11(hw); IDXGISwapChain* b = Make11(Win(L"Second"));
        Loop([&] { a->Present(0, 0); b->Present(0, 0); });
    }
    if (!strcmp(mode, "fg11") || !strcmp(mode, "overlay11")) { // second swap chain presented from another thread
        static IDXGISwapChain* b; static int delayMs; IDXGISwapChain* a = Make11(hw); HWND w2 = Win(L"Second");
        const bool small = !strcmp(mode, "overlay11"); // overlay: smaller window, starts first; fg: same size, starts after frame 1
        if (small) SetWindowPos(w2, 0, 700, 50, 320, 240, SWP_NOZORDER);
        b = Make11(w2); delayMs = small ? 0 : 200;
        CreateThread(0, 0, [](void*) -> DWORD { Sleep(delayMs); for (;;) { b->Present(0, 0); Sleep(10); } }, 0, 0, 0);
        if (small) Sleep(200);
        Loop([&] { a->Present(0, 0); });
    }
    if (!strcmp(mode, "d3d12")) {
        ID3D12Device* dev = 0; HRESULT hr = D3D12CreateDevice(0, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void**)&dev);
        if (FAILED(hr)) DIE("d3d12 device", hr);
        D3D12_COMMAND_QUEUE_DESC qd = {}; ID3D12CommandQueue* q = 0; dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void**)&q);
        IDXGIFactory4* f = 0; CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void**)&f);
        DXGI_SWAP_CHAIN_DESC1 sd = {}; sd.Width = 640; sd.Height = 480; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        IDXGISwapChain1* sc = 0; hr = f->CreateSwapChainForHwnd((IUnknown*)q, hw, &sd, 0, 0, &sc);
        if (FAILED(hr)) DIE("d3d12 swapchain", hr);
        Loop([&] { sc->Present(0, 0); });
    }
    printf("GAME: unknown mode\n"); return 1;
}
