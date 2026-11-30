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
- Hard minimum working set (`WorkingSetMinMB`): Windows won't trim the game's resident pages under memory pressure. Capped at 50% of RAM; original limits are restored when toggled off.
- Prefetches the game's own EXE/DLL images into RAM (`PrefetchVirtualMemory`).
- Raises process memory priority to normal if it was lowered.

**Unified Memory Latency (F11)**
- Requests a 0.5 ms system timer resolution.
- Opts the process out of power/EcoQoS throttling.
- Raises the process priority class to Above Normal (never lowers it).
- Optional, off by default: restricts the game to the fastest core class on hybrid CPUs.

Everything applied is reverted when its toggle is switched off.

**Realistic expectations.** These changes reduce stutter from paging, timer granularity and background throttling. They do not make a game's own CPU-bound code run faster, so a game limited by one saturated render/game thread will see little or no FPS gain. Use the overlay to A/B it: toggle F10/F11 and watch the 1% low and max frame time, not just average FPS.

## CPU cache: large L3 / 3D V-Cache (F8)

No software can enlarge or "enable" a CPU's cache. What a plugin *can* do is make sure the game's threads run on the cores that own the big cache. On dual-CCD X3D chips (7950X3D, 9950X3D and similar) only one CCD has the 3D V-Cache (e.g. 96 MB L3 vs 32 MB on the other), and a game that lands on the wrong CCD loses most of the benefit.

When the toggle is on, the plugin:
1. Reads every L3 cache domain and the logical CPUs that share it (`GetLogicalProcessorInformationEx`).
2. If the domains differ in size by at least `MinL3AdvantagePercent`, selects all logical CPUs of the largest one.
3. Sets the game's default CPU sets to that group (`SetProcessDefaultCpuSets`), a soft preference the scheduler honours. Toggling off restores the previous state.

Detection is by L3 size, not by CPU model name, so it also works for any future CPU with unequal L3 domains. On a CPU with a single L3 (7800X3D, 9800X3D, ordinary CPUs) there is nothing to steer: the toggle reports this and changes nothing.

Notes:
- The game keeps access to the V-Cache CCD's cores only. Games using more threads than that CCD has cores (rare) can lose a little; switch the toggle off to compare.
- If the game defines its own default CPU sets, the plugin leaves them alone and logs it.
- If both this and `PreferPerformanceCores` apply, cache steering takes precedence.
- AMD's own chipset driver / Windows Game Mode already does this for games it recognises; this plugin covers games it does not, and lets you A/B it with the overlay.

## Graphics API support

Frames are counted by hooking the present call (via [MinHook](https://github.com/TsudaKageyu/minhook)):

- Direct3D 9 / 9Ex: `Present`, `PresentEx`
- Direct3D 10 / 11 / 12: `IDXGISwapChain::Present`, `Present1`
- OpenGL: `wglSwapBuffers`, `SwapBuffers`
- Vulkan: `vkQueuePresentKHR` (export and via `vkGet*ProcAddr`)

Only the first API that reports frames is counted, so layered calls are never double-counted. Hooks are installed once the corresponding DLL is loaded by the game.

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

## What has and has not been verified

Verified: the portable logic passes its unit tests (including the V-Cache CCD selection on synthetic 7950X3D-style topologies); the plugin source passes a `-Wall -Wextra` syntax/type check against stub headers.

**Not yet verified, because it needs a Windows machine with a GPU:** a real compile against the Windows SDK / MinGW headers, and in-game behaviour for each graphics API. The V-Cache steering has not been run on a real X3D CPU (it relies on Windows reporting the larger L3 for the V-Cache CCD, which `UnifiedMemory.log` will show on the `CPU:` lines). The least certain graphics parts are the Direct3D 12 path (it relies on D3D12 swap chains sharing the DXGI vtable with the dummy D3D11 one, which is the usual assumption but should be confirmed) and Vulkan function-pointer wrapping. If a hook doesn't fire, `UnifiedMemory.log` will say which one was installed or why not.
