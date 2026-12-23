// Build & run on any OS:
//   g++ -std=c++17 -Wall -Wextra -I../src test_portable.cpp -o test_portable && ./test_portable
#include "portable_util.h"

#include <cmath>
#include <cstdio>
#include <string>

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

    // --- CPU topology: dual-CCD X3D (7950X3D-like) --------------------------
    {
        const unsigned long long MB = 1024ull * 1024ull;
        std::vector<CpuEntry> cpus;
        for (unsigned i = 0; i < 32; ++i) {
            CpuEntry c;
            c.id = i; c.group = 0; c.lpi = static_cast<unsigned char>(i); c.eff = 0;
            cpus.push_back(c);
        }
        std::vector<CacheEntry> caches = {
            {96 * MB, 0, 0x0000FFFFull}, // CCD0 with 3D V-Cache: logical CPUs 0-15
            {32 * MB, 0, 0xFFFF0000ull}, // CCD1: logical CPUs 16-31
        };
        L3Selection s = SelectLargeL3(caches, cpus, 25);
        CHECK(s.asymmetric);
        CHECK(s.domains == 2);
        CHECK(s.maxBytes == 96 * MB);
        CHECK(s.minBytes == 32 * MB);
        CHECK(s.ids.size() == 16);
        CHECK(s.ids.front() == 0 && s.ids.back() == 15);

        // order of the cache list must not matter
        std::vector<CacheEntry> rev(caches.rbegin(), caches.rend());
        CHECK(SelectLargeL3(rev, cpus, 25).ids == s.ids);

        // V-Cache on the *second* CCD is picked just the same
        std::vector<CacheEntry> swapped = {
            {32 * MB, 0, 0x0000FFFFull},
            {96 * MB, 0, 0xFFFF0000ull},
        };
        L3Selection s2 = SelectLargeL3(swapped, cpus, 25);
        CHECK(s2.ids.size() == 16 && s2.ids.front() == 16 && s2.ids.back() == 31);

        // advantage threshold: 96 vs 32 is +200%, so a 300% requirement rejects it
        CHECK(!SelectLargeL3(caches, cpus, 300).asymmetric);
        CHECK(SelectLargeL3(caches, cpus, 200).asymmetric);
    }

    // --- CPU topology: single-CCD X3D (7800X3D-like) -> nothing to steer ------
    {
        const unsigned long long MB = 1024ull * 1024ull;
        std::vector<CpuEntry> cpus;
        for (unsigned i = 0; i < 16; ++i) {
            CpuEntry c; c.id = i; c.lpi = static_cast<unsigned char>(i);
            cpus.push_back(c);
        }
        std::vector<CacheEntry> one = {{96 * MB, 0, 0xFFFFull}};
        L3Selection s = SelectLargeL3(one, cpus, 25);
        CHECK(!s.asymmetric && s.ids.empty() && s.domains == 1);

        std::vector<CacheEntry> equal = {{32 * MB, 0, 0x00FFull}, {32 * MB, 0, 0xFF00ull}};
        CHECK(!SelectLargeL3(equal, cpus, 0).asymmetric);

        // 10% difference is below a 25% threshold
        std::vector<CacheEntry> close = {{32 * MB, 0, 0x00FFull}, {35 * MB, 0, 0xFF00ull}};
        CHECK(!SelectLargeL3(close, cpus, 25).asymmetric);
        CHECK(SelectLargeL3(close, cpus, 5).asymmetric);

        CHECK(!SelectLargeL3({}, cpus, 25).asymmetric);
    }

    // --- CPU topology: processor groups are respected ------------------------
    {
        const unsigned long long MB = 1024ull * 1024ull;
        std::vector<CpuEntry> cpus;
        for (unsigned g = 0; g < 2; ++g)
            for (unsigned i = 0; i < 4; ++i) {
                CpuEntry c; c.id = g * 4 + i; c.group = static_cast<unsigned short>(g);
                c.lpi = static_cast<unsigned char>(i);
                cpus.push_back(c);
            }
        // same mask in two different groups, only group 1 has the big L3
        std::vector<CacheEntry> caches = {{16 * MB, 0, 0xFull}, {64 * MB, 1, 0xFull}};
        L3Selection s = SelectLargeL3(caches, cpus, 25);
        CHECK(s.ids.size() == 4 && s.ids.front() == 4 && s.ids.back() == 7);
    }

    // --- cache plan across CPU shapes ----------------------------------------
    {
        const unsigned long long MB = 1024ull * 1024ull;
        auto makeCpus = [](unsigned n) {
            std::vector<CpuEntry> v;
            for (unsigned i = 0; i < n; ++i) {
                CpuEntry c; c.id = i; c.group = 0; c.lpi = static_cast<unsigned char>(i);
                v.push_back(c);
            }
            return v;
        };

        // The user's machine from UnifiedMemory.log: 8 logical CPUs, one 12 MB L3.
        {
            CachePlan p = ChooseCachePlan({{12 * MB, 0, 0xFFull}}, makeCpus(8), 25, 8, true);
            CHECK(p.kind == CacheKind::None);
            CHECK(p.ids.empty());
            CHECK(p.domains == 1);
            CHECK(p.chosenBytes == 12 * MB);
        }
        // V-Cache dual CCD, 7950X3D-like: big domain wins
        {
            CachePlan p = ChooseCachePlan({{96 * MB, 0, 0xFFFFull}, {32 * MB, 0, 0xFFFF0000ull}}, makeCpus(32), 25, 8, true);
            CHECK(p.kind == CacheKind::LargeL3 && p.ids.size() == 16 && p.ids.front() == 0);
        }
        // 7900X3D-like: V-Cache CCD only has 12 threads, still >= 8
        {
            CachePlan p = ChooseCachePlan({{96 * MB, 0, 0xFFFull}, {32 * MB, 0, 0xFFF000ull}}, makeCpus(24), 25, 8, true);
            CHECK(p.kind == CacheKind::LargeL3 && p.ids.size() == 12);
        }
        // Equal dual CCD (5950X-like, 16 threads each): pin to CCD0, only when allowed
        {
            std::vector<CacheEntry> c = {{32 * MB, 0, 0xFFFFull}, {32 * MB, 0, 0xFFFF0000ull}};
            CachePlan p = ChooseCachePlan(c, makeCpus(32), 25, 8, true);
            CHECK(p.kind == CacheKind::EqualDomain && p.ids.size() == 16 && p.ids.front() == 0 && p.ids.back() == 15);
            CHECK(ChooseCachePlan(c, makeCpus(32), 25, 8, false).kind == CacheKind::None);
        }
        // Ryzen 3600-like: two CCX of 6 threads, below the 8-thread guard -> untouched
        {
            CachePlan p = ChooseCachePlan({{16 * MB, 0, 0x3Full}, {16 * MB, 0, 0xFC0ull}}, makeCpus(12), 25, 8, true);
            CHECK(p.kind == CacheKind::None && p.ids.empty());
        }
        // Ryzen 3700X-like: two CCX of 8 threads -> one CCX
        {
            CachePlan p = ChooseCachePlan({{16 * MB, 0, 0xFFull}, {16 * MB, 0, 0xFF00ull}}, makeCpus(16), 25, 8, true);
            CHECK(p.kind == CacheKind::EqualDomain && p.ids.size() == 8 && p.ids.front() == 0);
        }
        // Four equal domains where the second has more CPUs: the biggest domain wins
        {
            std::vector<CacheEntry> c = {{16 * MB, 0, 0x0Full}, {16 * MB, 0, 0x3F0ull}, {16 * MB, 0, 0x3C00ull}, {16 * MB, 0, 0xC000ull}};
            CachePlan p = ChooseCachePlan(c, makeCpus(16), 25, 4, true);
            CHECK(p.kind == CacheKind::EqualDomain && p.ids.size() == 6 && p.ids.front() == 4);
        }
        // Asymmetric but the large domain is tiny -> refuse rather than squeeze the game
        {
            CachePlan p = ChooseCachePlan({{64 * MB, 0, 0x0Full}, {16 * MB, 0, 0xFF0ull}}, makeCpus(12), 25, 8, true);
            CHECK(p.kind == CacheKind::None);
        }
        // no cache information at all
        CHECK(ChooseCachePlan({}, makeCpus(8), 25, 8, true).kind == CacheKind::None);
    }

    // --- cache plan on Intel shapes -------------------------------------------
    {
        const unsigned long long MB = 1024ull * 1024ull;
        // helper: n logical CPUs, the first `nFast` in efficiency class `fastClass`, the rest in class 0
        auto cpusWith = [](unsigned n, unsigned nFast, unsigned char fastClass) {
            std::vector<CpuEntry> v;
            for (unsigned i = 0; i < n; ++i) {
                CpuEntry c; c.id = i; c.group = 0; c.lpi = static_cast<unsigned char>(i);
                c.eff = i < nFast ? fastClass : 0;
                v.push_back(c);
            }
            return v;
        };
        const std::vector<CacheEntry> oneL3_12 = {{12 * MB, 0, 0xFFull}};

        // i3-12100-like (the user's log): 4P/8T, single 12 MB L3, one core class -> nothing to steer
        {
            CachePlan p = ChooseCachePlan(oneL3_12, cpusWith(8, 0, 0), 25, 8, true);
            CHECK(p.kind == CacheKind::None && p.ids.empty());
            CHECK(std::string(p.reason) == "single L3 domain, nothing to steer");
        }
        // i5-12600K-like: 6P (12 threads) + 4E, one 20 MB L3 -> P-cores
        {
            CachePlan p = ChooseCachePlan({{20 * MB, 0, 0xFFFFull}}, cpusWith(16, 12, 1), 25, 8, true);
            CHECK(p.kind == CacheKind::FastCores && p.ids.size() == 12 && p.ids.front() == 0 && p.ids.back() == 11);
        }
        // i9-13900K-like: 8P (16 threads) + 16E, one 36 MB L3 -> P-cores
        {
            CachePlan p = ChooseCachePlan({{36 * MB, 0, 0xFFFFFFFFull}}, cpusWith(32, 16, 1), 25, 8, true);
            CHECK(p.kind == CacheKind::FastCores && p.ids.size() == 16);
        }
        // small hybrid laptop chip: 2P (4 threads) + 8E -> too few P threads, left alone
        {
            CachePlan p = ChooseCachePlan({{12 * MB, 0, 0x3FFull}}, cpusWith(12, 4, 1), 25, 8, true);
            CHECK(p.kind == CacheKind::None && p.ids.empty());
        }
        // hybrid pinning switched off
        {
            CachePlan p = ChooseCachePlan({{20 * MB, 0, 0xFFFFull}}, cpusWith(16, 12, 1), 25, 8, true, false);
            CHECK(p.kind == CacheKind::None);
        }
        // Core Ultra-like: three classes (P=2, E=1, LP-E=0) -> only the fastest class
        {
            std::vector<CpuEntry> v;
            for (unsigned i = 0; i < 22; ++i) {
                CpuEntry c; c.id = i; c.lpi = static_cast<unsigned char>(i);
                c.eff = i < 12 ? 2 : (i < 20 ? 1 : 0);
                v.push_back(c);
            }
            CachePlan p = ChooseCachePlan({{24 * MB, 0, 0x3FFFFFull}}, v, 25, 8, true);
            CHECK(p.kind == CacheKind::FastCores && p.ids.size() == 12 && p.ids.back() == 11);
        }
        // hybrid CPU with no L3 data still works
        {
            CachePlan p = ChooseCachePlan({}, cpusWith(16, 12, 1), 25, 8, true);
            CHECK(p.kind == CacheKind::FastCores && p.ids.size() == 12);
        }
        // two-domain Xeon-like layout (equal L3s) still pins one domain
        {
            std::vector<CacheEntry> c = {{36 * MB, 0, 0xFFFFull}, {36 * MB, 0, 0xFFFF0000ull}};
            CachePlan p = ChooseCachePlan(c, cpusWith(32, 0, 0), 25, 8, true);
            CHECK(p.kind == CacheKind::EqualDomain && p.ids.size() == 16 && p.ids.front() == 0);
        }
    }

    // --- CPU topology: hybrid P/E cores ---------------------------------------
    {
        std::vector<CpuEntry> cpus;
        for (unsigned i = 0; i < 12; ++i) {
            CpuEntry c; c.id = i; c.lpi = static_cast<unsigned char>(i);
            c.eff = i < 8 ? 1 : 0; // 8 P-class logical CPUs, 4 E-cores
            cpus.push_back(c);
        }
        std::vector<unsigned long> p = SelectFastestCores(cpus);
        CHECK(p.size() == 8 && p.front() == 0 && p.back() == 7);
        for (CpuEntry& c : cpus) c.eff = 0;
        CHECK(SelectFastestCores(cpus).empty()); // homogeneous
        CHECK(SelectFastestCores({}).empty());
    }

    // --- presenter selection (regressions measured with the Wine test game) ----
    {
        using V = PresenterSelector::Verdict;
        const unsigned long long big = 640ull * 480ull, small = 320ull * 240ull;
        // helper: feed a presenter the way the plugin does, return true if counted
        auto feed = [](PresenterSelector& s, unsigned long long k, int rank, unsigned long long area, double t) {
            return s.Touch(k, t) || s.Offer(k, rank, area, t) != V::Ignore;
        };
        { // two swap chains presented alternately: only one is counted (was 97 FPS for a 48 FPS game)
            PresenterSelector s; int n = 0;
            for (int i = 0; i < 50; ++i) { n += feed(s, 1, 2, big, i * 0.02); n += feed(s, 2, 2, big, i * 0.02 + 0.001); }
            CHECK(n == 50);
        }
        { // wrapper + real swap chain on another thread at a higher rate: stays on the first
            PresenterSelector s; CHECK(feed(s, 1, 2, big, 0.0));
            for (int i = 1; i < 100; ++i) CHECK(!feed(s, 2, 2, big, i * 0.005));
        }
        { // D3D12 on a translation layer: DXGI replaces Vulkan (was labelled "Vulkan")
            PresenterSelector s; CHECK(feed(s, 9, 1, 0, 0.0));
            CHECK(s.Offer(1, 2, big, 0.01) == V::Adopted);
            CHECK(!feed(s, 9, 1, 0, 0.02));
        }
        { // a tiny higher-rank overlay does not steal from a bigger lower-rank game window
            PresenterSelector s; CHECK(feed(s, 1, 1, big, 0.0));
            CHECK(!feed(s, 2, 2, small, 0.01));
        }
        { // small window seen first, main window replaces it
            PresenterSelector s; CHECK(feed(s, 2, 2, small, 0.0));
            CHECK(s.Offer(1, 2, big, 0.01) == V::Adopted);
            CHECK(!feed(s, 2, 2, small, 0.02));
        }
        { // swap chain recreated (resolution change): taken over after the old one goes quiet
            PresenterSelector s; CHECK(feed(s, 1, 2, big, 0.0));
            CHECK(!feed(s, 3, 2, big, 0.5));
            CHECK(s.Offer(3, 2, big, 1.2) == V::Adopted);
            s.Reset();
            CHECK(s.Offer(4, 0, 0, 1.3) == V::Adopted);
        }
    }

    // --- ClampInt / Trim ----------------------------------------------------
    CHECK(ClampInt(-5, 0, 10) == 0);
    CHECK(ClampInt(50, 0, 10) == 10);
    CHECK(ClampInt(5, 0, 10) == 5);
    CHECK(Trim("  hi \t") == "hi");
    CHECK(Trim("   ").empty());

    if (g_fail == 0) std::printf("All portable tests passed.\n");
    return g_fail == 0 ? 0 : 1;
}
