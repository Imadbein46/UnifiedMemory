// Build & run on any OS:
//   g++ -std=c++17 -Wall -Wextra -I../src test_portable.cpp -o test_portable && ./test_portable
#include "portable_util.h"

#include <cmath>
#include <cstdio>

static int g_fail = 0;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            std::printf("FAIL line %d: %s\n", __LINE__, #cond);             \
            ++g_fail;                                                       \
        }                                                                   \
    } while (0)

static bool Near(double a, double b, double eps = 1e-6) { return std::fabs(a - b) <= eps; }

int main() {
    using namespace um;

    // --- empty ring is invalid -------------------------------------------
    {
        FrameRing r(16);
        CHECK(!r.compute(10.0).valid);
    }

    // --- steady 100 FPS ---------------------------------------------------
    {
        FrameRing r(8192);
        for (int i = 1; i <= 100; ++i) r.push(i * 0.01, 10.0f);
        FrameStats s = r.compute(1.0);
        CHECK(s.valid);
        CHECK(s.frames == 100);
        CHECK(Near(s.fps, 100.0, 1e-3));
        CHECK(Near(s.avgMs, 10.0, 1e-3));
        CHECK(Near(s.maxMs, 10.0, 1e-3));
        CHECK(Near(s.low1PctFps, 100.0, 1e-3));
    }

    // --- one 50 ms hitch among 99 x 10 ms ---------------------------------
    {
        FrameRing r(8192);
        for (int i = 1; i <= 99; ++i) r.push(i * 0.01, 10.0f);
        r.push(0.99 + 0.05, 50.0f);
        FrameStats s = r.compute(1.04, 5.0);
        CHECK(s.valid);
        CHECK(s.frames == 100);
        CHECK(Near(s.fps, 1000.0 * 100.0 / 1040.0, 1e-3));
        CHECK(Near(s.maxMs, 50.0, 1e-3));
        CHECK(Near(s.low1PctMs, 50.0, 1e-3)); // k = 1 -> the single worst frame
        CHECK(Near(s.low1PctFps, 20.0, 1e-3));
    }

    // --- 1% low averages the worst k frames when n >= 200 ------------------
    {
        FrameRing r(8192);
        double t = 0.0;
        for (int i = 0; i < 198; ++i) { t += 0.004; r.push(t, 4.0f); }
        t += 0.020; r.push(t, 20.0f);
        t += 0.040; r.push(t, 40.0f);
        FrameStats s = r.compute(t, 5.0); // n = 200 -> k = 2 -> avg(40, 20) = 30
        CHECK(s.frames == 200);
        CHECK(Near(s.low1PctMs, 30.0, 1e-3));
    }

    // --- samples outside the window are ignored ----------------------------
    {
        FrameRing r(8192);
        r.push(1.0, 10.0f);
        r.push(1.01, 10.0f);
        r.push(5.0, 20.0f);
        FrameStats s = r.compute(5.0, 1.0);
        CHECK(s.valid);
        CHECK(s.frames == 1);
        CHECK(Near(s.fps, 50.0, 1e-3));
        CHECK(!r.compute(7.0, 1.0).valid); // everything is stale
    }

    // --- ring wraps without reading stale slots ----------------------------
    {
        FrameRing r(8);
        for (int i = 1; i <= 20; ++i) r.push(i * 0.01, 10.0f);
        FrameStats s = r.compute(0.20, 10.0);
        CHECK(s.valid);
        CHECK(s.frames == 8);
        r.clear();
        CHECK(!r.compute(0.20, 10.0).valid);
    }

    // --- hotkey parsing ----------------------------------------------------
    CHECK(ParseHotkey("F9", -1) == 0x78);
    CHECK(ParseHotkey("f10", -1) == 0x79);
    CHECK(ParseHotkey("  F11 ", -1) == 0x7A);
    CHECK(ParseHotkey("F1", -1) == 0x70);
    CHECK(ParseHotkey("F24", -1) == 0x87);
    CHECK(ParseHotkey("F25", 7) == 7);
    CHECK(ParseHotkey("F0", 7) == 7);
    CHECK(ParseHotkey("a", -1) == 'A');
    CHECK(ParseHotkey("7", -1) == '7');
    CHECK(ParseHotkey("Insert", -1) == 0x2D);
    CHECK(ParseHotkey("pagedown", -1) == 0x22);
    CHECK(ParseHotkey("0x78", -1) == 0x78);
    CHECK(ParseHotkey("0xFF", 9) == 9);   // out of range
    CHECK(ParseHotkey("0x", 9) == 9);
    CHECK(ParseHotkey("none", 9) == 0);
    CHECK(ParseHotkey("Off", 9) == 0);
    CHECK(ParseHotkey("", 9) == 9);
    CHECK(ParseHotkey("banana", 9) == 9);
    CHECK(ParseHotkey("Fx", 9) == 9);

    // --- ClampInt / Trim ----------------------------------------------------
    CHECK(ClampInt(-5, 0, 10) == 0);
    CHECK(ClampInt(50, 0, 10) == 10);
    CHECK(ClampInt(5, 0, 10) == 5);
    CHECK(Trim("  hi \t") == "hi");
    CHECK(Trim("   ").empty());

    if (g_fail == 0) std::printf("All portable tests passed.\n");
    return g_fail == 0 ? 0 : 1;
}
