# UnifiedMemory.asi

An ASI plugin for [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader) with four runtime toggles:

| Toggle | Default key | What it does |
|---|---|---|
| FPS / latency overlay | `F9` | FPS, average frame time, 1% low, worst frame time, detected graphics API |
| Unified Memory | `F10` | Keeps the game's memory resident and warm (see below) |
| Unified Memory Latency | `F11` | Removes OS timer / scheduling latency for the game process (see below) |
| CPU Cache (large L3 / 3D V-Cache) | `F8` | Keeps the game on the CPU cores that have the biggest L3 cache (see below) |

Hotkeys only fire while the game window is focused. A short on-screen message confirms each toggle, even when the overlay is off. Everything is configurable in `UnifiedMemory.ini`.

## What "unified memory" means here

A user-mode plugin cannot make a discrete GPU share RAM with the CPU; that is a hardware/driver property (APUs, consoles, CUDA managed memory). So this plugin does not pretend to. It applies the parts that *can* be done from inside a game process:

**Unified Memory (F10)**
- Hard minimum working set: Windows won't trim the game's resident pages under memory pressure. **On machines with 8 GB of RAM or less, keep `WorkingSetMinMB` at 0 (auto) or lower it:** the cap is half of physical RAM, and locking that much leaves less for everything else. The log line shows physical and free RAM next to the lock size. By default the size is automatic (what the game is using right now, at least 512 MB), capped at 50% of RAM / 8 GB. Original limits are restored when toggled off.
- Warms the game's heap: re-reads committed private memory that Windows paged or trimmed back into RAM (`WarmPrivateMemoryMB`, bounded by a byte cap, a quarter of free RAM, and a 1.5 s time budget).
- Prefetches the game's own EXE/DLL images into RAM (`PrefetchVirtualMemory`).
- Raises process memory priority to normal if it was lowered.
- The overlay shows `MEM <working set> | faults <n>/s | locked >= <MB>` so you can see it working. The fault counter includes soft faults: compare it with F10 on and off rather than reading it in absolute terms.

**Unified Memory Latency (F11)**
- Requests a 0.5 ms system timer resolution.
- Opts the process out of power/EcoQoS throttling.
- Raises the process priority class to Above Normal (never lowers it).
- Optional, off by default: restricts the game to the fastest core class on hybrid CPUs.

Everything applied is reverted when its toggle is switched off.

**Realistic expectations.** These changes reduce stutter from paging, timer granularity and background throttling. They do not make a game's own CPU-bound code run faster, so a game limited by one saturated render/game thread will see little or no FPS gain. Use the overlay to A/B it: toggle F10/F11 and watch the 1% low and max frame time, not just average FPS.

## CPU cache steering (F8)

No software can enlarge or "enable" a CPU's cache. What a plugin can do is keep the game's threads on the cores with the best cache. The plugin reads every L3 domain and the CPU's core classes and picks a target by CPU shape:

| CPU shape | Example | What F8 does |
|---|---|---|
| Unequal L3 domains | AMD 7900X3D / 7950X3D / 9950X3D (96 MB V-Cache CCD + 32 MB CCD) | Pins the game to the largest L3 (the V-Cache CCD) |
| Several equal L3 domains | AMD Ryzen 3700X, 5900X, 5950X; multi-domain Xeons | Pins the game to one domain (`PinEqualL3Domains`) |
| One L3, hybrid cores | Intel 12th gen and newer with P-cores + E-cores (e.g. i5-12600K, i9-13900K, Core Ultra) | Pins the game to the performance cores (`PinPerformanceCoresOnHybrid`) |
| One L3, uniform cores | i3-12100, most non-hybrid Intel, single-CCD AMD incl. 7800X3D / 9800X3D | Nothing to steer. The toggle says so on screen and changes nothing |

A group is never chosen if it has fewer than `MinLogicalCpus` (default 8) logical CPUs, so a game is never squeezed onto a handful of threads (this keeps 6-thread CCXs and small hybrid laptop chips untouched).

### What this means on Intel

- **3D V-Cache is AMD technology.** Intel has no equivalent, and Intel desktop CPUs have one L3 shared by all cores, so there is no "bigger cache" to move a game to. This is a property of the chip; nothing in software can change it.
- **Hybrid Intel (12th gen and newer):** P-cores have private L2 (1.25 to 2 MB each) and faster access to L3; E-cores share a small L2 per 4-core cluster. Keeping a game on the P-cores is the only cache-related placement that exists on these chips. Windows 11's scheduler already prefers P-cores for foreground games; this makes it explicit, which matters most on Windows 10.
- **Non-hybrid Intel (such as a 4-core/8-thread i3):** all 8 logical CPUs share the same L3, so every placement is equivalent. The log line will read `cache plan: single L3 domain, nothing to steer`. That is the correct result, not a fault.

The result is a soft preference (`SetProcessDefaultCpuSets`) that is removed when the toggle goes off. If the game defines its own default CPU sets, the plugin leaves them alone. If both this and `PreferPerformanceCores` apply, cache steering takes precedence.

`UnifiedMemory.log` shows what was found, e.g. `CPU: GenuineIntel  Intel(R) Core(TM) ...`, `CPU: 8 logical CPUs, 1 L3 domain(s), largest 12 MB` and `CPU: cache plan: ...`. A game using more threads than the chosen group has can lose a little; toggle F8 and compare.

## Graphics API support

Frames are counted by hooking the present call (via [MinHook](https://github.com/TsudaKageyu/minhook)):

- Direct3D 9 / 9Ex: `Present`, `PresentEx`. The game's *real* device is captured by hooking `IDirect3D9::CreateDevice` / `IDirect3D9Ex::CreateDeviceEx` (those factory classes share one vtable process-wide), and that device's own `Present` is hooked, rather than trusting a dummy device's.
- Direct3D 10 / 11 / 12: `IDXGISwapChain::Present`, `Present1`. Detection works two ways: DXGI factory hooks capture the game's *real* swap chain at creation (and its device, so the overlay can say exactly D3D10, D3D11 or D3D12). A dummy swap chain is used only as a delayed fallback (see "Running with ReShade or OptiScaler").
- OpenGL: `wglSwapBuffers`, `SwapBuffers`
- Vulkan: `vkQueuePresentKHR` (export and via `vkGet*ProcAddr`)

Hooks are installed first thing at start-up and the plugin polls every 50 ms for the first 30 s for graphics DLLs to appear.

If no frames are counted, the overlay says so and shows `Hooked: ... | Loaded: ...` (which APIs have hooks, and a guess from the loaded DLLs). `UnifiedMemory.log` records every hook, every swap chain the game creates, and the first source of frames (`FPS: frames are now counted from ...`).

## Running with ReShade or OptiScaler

Put them in place as their own instructions say; this plugin needs no extra setup. It detects them (or any graphics DLL loaded from outside the Windows folder), logs `COMPAT: detected ...`, and shows the name on the overlay.

- **No throwaway device.** Earlier versions created a temporary D3D11 device to find `Present`. OptiScaler intercepted it, and in testing the game then crashed on its first frame. The plugin now relies on capturing the game's own swap chain.
- **One swap chain is counted.** A wrapper, frame-generation thread or overlay adds more `Present` calls. Only the game's main one is counted (first seen; a clearly larger window or a higher-level API takes over), so FPS is the game's rendered rate. It does **not** include generated frames.
- If frames are never counted next to a wrapper, the game probably created its swap chain before the plugin loaded. Make this plugin load earlier if your loader allows it, or try `[Compatibility] DummySwapChain=2`.

## Build

Needs CMake 3.18+ and either Visual Studio 2019/2022 or MinGW-w64. MinHook v1.3.4 is downloaded automatically.

```bat
:: 64-bit games
cmake -S . -B build64 -A x64
cmake --build build64 --config Release

:: 32-bit games
cmake -S . -B build32 -A Win32
cmake --build build32 --config Release
```

Output: `UnifiedMemory.asi` (+ `UnifiedMemory.ini`) in `build64/Release` or `build32/Release`. Use the build whose bitness matches the game.

## Install

1. Install Ultimate ASI Loader as usual (e.g. as `dinput8.dll` in the game folder).
2. Copy `UnifiedMemory.asi` and `UnifiedMemory.ini` to the game folder, or its `scripts` / `plugins` folder.
3. Start the game. `UnifiedMemory.log` (next to the `.asi`) lists what was hooked and applied.

The plugin implements the loader's `InitializeASI()` entry point. `DllMain` does no work. It is written for Ultimate ASI Loader; other ASI loaders that only call `LoadLibrary` will not start it.

## Notes and limitations

- **Online games with anti-cheat (EAC, BattlEye, Vanguard, VAC...)** may treat any hooking DLL as tampering. Use in single-player / offline games only.
- **Overlay mode 0** is a topmost transparent window. In exclusive-fullscreen / Independent Flip scenarios it can force desktop composition and add a little latency. Use `[Overlay] Mode=1` (title-bar text) in that case.
- **Frame generation** (DLSS-FG, FSR-FG) changes how many frames are presented versus rendered; the overlay reports presented frames.
- Vulkan applications that create several devices through differently-layered loaders are only measured for the first present function pointer seen.
- Windows 10+ is assumed for CPU-set and power-throttling features; on older versions those steps are skipped and logged.

## Tests

`tests/test_portable.cpp` covers the platform-independent logic (frame statistics, 1% low maths, hotkey parsing, and the large-L3 / fast-core selection against synthetic dual-CCD, single-CCD, multi-group and hybrid topologies):

```sh
cd tests
g++ -std=c++17 -Wall -Wextra -I../src test_portable.cpp -o test_portable && ./test_portable
```

## Testing

`tests/test_portable.cpp` runs anywhere. `tests/wine_testgame.cpp` is a small renderer that loads the `.asi` as the loader would; it was run with MinGW-w64 builds under Wine 9.0 and compared the plugin's FPS with the game's own count.

## What has and has not been verified

**Builds:** x64 and x86 with MinGW-w64 against real Windows headers and MinHook v1.3.4, no warnings.

**Run under Wine (not real Windows), plugin FPS matching the game's ~47-48 FPS:** D3D9, D3D9Ex, D3D11, D3D12, OpenGL, two swap chains, a frame-generation-style thread, an overlay window, a swap chain created before the plugin, and OptiScaler 0.9.5 (as `dxgi.dll`, overlay menu and GPU spoofing off) with D3D11 and D3D12. OptiScaler + D3D11 crashed 3 of 3 runs before the fix and passed 5 of 5 after.

**Confirmed on real Windows (user logs, earlier versions):** plugin loading, the memory and latency features, and D3D12 detection.

**Not verified:**
- ReShade (no build was available to the test environment). It hooks the same calls, but that is inference, not a test.
- OptiScaler on real Windows, with its overlay menu, spoofing, upscaling or frame generation active. Its menu crashed under Wine even without this plugin.
- MSVC build of this revision, Vulkan games, and cache steering on hardware that has something to steer.
