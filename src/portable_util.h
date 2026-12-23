// portable_util.h
// Platform-independent helpers used by UnifiedMemory.asi.
// Nothing in here touches the Windows API, so tests/test_portable.cpp can
// build and run it on any OS.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

namespace um {

// ---------------------------------------------------------------------------
// Frame statistics
// ---------------------------------------------------------------------------

struct FrameStats {
    bool   valid      = false;
    size_t frames     = 0;   // samples inside the window
    double fps        = 0.0; // average FPS over the window
    double avgMs      = 0.0; // average frame time
    double maxMs      = 0.0; // worst frame time
    double low1PctFps = 0.0; // FPS equivalent of the worst 1% of frames
    double low1PctMs  = 0.0; // average frame time of the worst 1% of frames
};

// Fixed-capacity ring of (timestamp, frame time) samples.
// NOT thread-safe: the caller serialises push() / compute() / clear().
class FrameRing {
public:
    explicit FrameRing(size_t capacity = 8192)
        : buf_(capacity ? capacity : 1) {}

    void push(double tSec, float dtMs) {
        buf_[head_] = Sample{tSec, dtMs};
        head_ = (head_ + 1) % buf_.size();
        if (count_ < buf_.size()) ++count_;
    }

    void clear() {
        head_  = 0;
        count_ = 0;
    }

    // Statistics over the samples whose timestamp is within `windowSec`
    // before `nowSec`. Returns valid == false when the window is empty.
    FrameStats compute(double nowSec, double windowSec = 1.0) const {
        FrameStats r;
        std::vector<float> dts;
        dts.reserve(256);
        double sum = 0.0;
        double mx  = 0.0;

        for (size_t i = 0; i < count_; ++i) {
            const size_t idx = (head_ + buf_.size() - 1 - i) % buf_.size(); // newest first
            const Sample& s  = buf_[idx];
            if (nowSec - s.tSec > windowSec) break;
            dts.push_back(s.dtMs);
            sum += s.dtMs;
            if (s.dtMs > mx) mx = s.dtMs;
        }

        if (dts.empty() || sum <= 0.0) return r;

        r.valid  = true;
        r.frames = dts.size();
        r.avgMs  = sum / static_cast<double>(dts.size());
        r.fps    = 1000.0 / r.avgMs;
        r.maxMs  = mx;

        std::sort(dts.begin(), dts.end(), std::greater<float>());
        const size_t k = std::max<size_t>(1, dts.size() / 100);
        double worst = 0.0;
        for (size_t i = 0; i < k; ++i) worst += dts[i];
        r.low1PctMs  = worst / static_cast<double>(k);
        r.low1PctFps = r.low1PctMs > 0.0 ? 1000.0 / r.low1PctMs : 0.0;
        return r;
    }

private:
    struct Sample {
        double tSec  = 0.0;
        float  dtMs  = 0.0f;
    };
    std::vector<Sample> buf_;
    size_t head_  = 0;
    size_t count_ = 0;
};

// ---------------------------------------------------------------------------
// Which presenter gets counted
// ---------------------------------------------------------------------------
// A process can present through several objects at once: a wrapper (ReShade,
// OptiScaler) around the real swap chain, a frame-generation thread, an overlay
// or second window, or a translation layer (D3D on Vulkan). Counting all of them
// adds the rates together, so exactly one presenter is counted:
//   * the first one seen, until it goes quiet for `idleSec`;
//   * an application-level API (higher `rank`) replaces a lower-level one;
//   * a clearly larger window (> 1.5x area) replaces a smaller one of equal rank.
class PresenterSelector {
public:
    explicit PresenterSelector(double idleSec = 1.0) : idle_(idleSec) {}

    enum class Verdict { Ignore, Count, Adopted };

    // Fast path: true (and refreshes it) when `key` is the counted presenter.
    bool Touch(unsigned long long key, double t) {
        if (key_ == 0 || key != key_) return false;
        last_ = t;
        return true;
    }

    // For any other presenter. `area` is its window area in pixels (0 = unknown).
    Verdict Offer(unsigned long long key, int rank, unsigned long long area, double t) {
        if (Touch(key, t)) return Verdict::Count;
        bool take = key_ == 0 || t - last_ > idle_;
        if (!take && rank > rank_) take = area == 0 || area_ == 0 || area >= area_;
        if (!take && rank == rank_) take = area_ != 0 && area > area_ + area_ / 2;
        if (!take) return Verdict::Ignore;
        key_ = key; rank_ = rank; area_ = area; last_ = t;
        return Verdict::Adopted;
    }

    void Reset() { key_ = 0; rank_ = 0; area_ = 0; last_ = 0.0; }

private:
    double             idle_;
    unsigned long long key_  = 0;
    int                rank_ = 0;
    unsigned long long area_ = 0;
    double             last_ = 0.0;
};

// ---------------------------------------------------------------------------
// CPU topology selection (pure logic; the plugin feeds it data from Windows)
// ---------------------------------------------------------------------------

// One logical processor as reported by GetSystemCpuSetInformation.
struct CpuEntry {
    unsigned long  id    = 0; // CPU set id
    unsigned short group = 0; // processor group
    unsigned char  lpi   = 0; // logical processor index inside the group
    unsigned char  eff   = 0; // efficiency class (higher = faster core class)
};

// One L3 cache domain as reported by GetLogicalProcessorInformationEx(RelationCache).
struct CacheEntry {
    unsigned long long sizeBytes = 0;
    unsigned short     group     = 0;
    unsigned long long mask      = 0; // logical processors (within `group`) sharing this L3
};

struct L3Selection {
    std::vector<unsigned long> ids;     // CPU set ids sitting on the largest L3 (empty if symmetric)
    unsigned long long         maxBytes = 0;
    unsigned long long         minBytes = 0;
    size_t                     domains  = 0;
    bool                       asymmetric = false;
};

// Picks the CPUs that share the largest L3, but only when the L3 domains really
// differ (e.g. AMD X3D dual-CCD: 96 MB vs 32 MB). `minAdvantagePct` is how much
// bigger (in percent) the largest L3 must be than the smallest.
inline L3Selection SelectLargeL3(const std::vector<CacheEntry>& caches,
                                 const std::vector<CpuEntry>& cpus,
                                 int minAdvantagePct) {
    L3Selection r;
    r.domains = caches.size();
    if (caches.empty()) return r;

    unsigned long long mx = 0, mn = ~0ull;
    for (const CacheEntry& c : caches) {
        if (c.sizeBytes > mx) mx = c.sizeBytes;
        if (c.sizeBytes < mn) mn = c.sizeBytes;
    }
    r.maxBytes = mx;
    r.minBytes = mn;
    if (minAdvantagePct < 0) minAdvantagePct = 0;
    if (!(mx > mn && mx * 100ull >= mn * (100ull + static_cast<unsigned long long>(minAdvantagePct))))
        return r; // symmetric (single L3, or all domains the same size)
    r.asymmetric = true;

    for (const CacheEntry& c : caches) {
        if (c.sizeBytes != mx) continue;
        for (const CpuEntry& p : cpus) {
            if (p.group == c.group && p.lpi < 64 && ((c.mask >> p.lpi) & 1ull))
                r.ids.push_back(p.id);
        }
    }
    std::sort(r.ids.begin(), r.ids.end());
    r.ids.erase(std::unique(r.ids.begin(), r.ids.end()), r.ids.end());
    return r;
}

// Hybrid CPUs (Intel P+E cores): ids of the fastest efficiency class.
// Empty when every CPU is in the same class.
inline std::vector<unsigned long> SelectFastestCores(const std::vector<CpuEntry>& cpus) {
    std::vector<unsigned long> ids;
    if (cpus.empty()) return ids;
    unsigned char mx = 0;
    for (const CpuEntry& c : cpus) if (c.eff > mx) mx = c.eff;
    for (const CpuEntry& c : cpus) if (c.eff == mx) ids.push_back(c.id);
    if (ids.size() == cpus.size()) ids.clear();
    return ids;
}

enum class CacheKind { None = 0, LargeL3 = 1, EqualDomain = 2, FastCores = 3 };

struct CachePlan {
    CacheKind                  kind = CacheKind::None;
    std::vector<unsigned long> ids;           // CPU set ids to run on (empty when kind == None)
    size_t                     domains = 0;
    unsigned long long         maxBytes = 0, minBytes = 0, chosenBytes = 0;
    const char*                reason = "not probed"; // short ASCII text, shown on screen / in the log
};

// Decides where a game should run so it stays on the cores with the best cache:
//   * unequal L3 domains (AMD 3D V-Cache dual-CCD)  -> the largest one
//   * several equal domains (multi-CCX / multi-CCD) -> one of them (needs `pinEqualDomains`)
//   * hybrid CPU with one L3 (Intel P+E cores)      -> the performance cores, which have
//     private L2 and faster L3 access (needs `pinFastCores`)
//   * a single L3 on a uniform CPU (most Intel, single-CCD AMD) -> nothing to do
// A group with fewer than `minLogicalCpus` logical CPUs is never chosen, so the game
// is never squeezed onto a handful of threads.
inline CachePlan ChooseCachePlan(const std::vector<CacheEntry>& caches,
                                 const std::vector<CpuEntry>& cpus,
                                 int minAdvantagePct, size_t minLogicalCpus,
                                 bool pinEqualDomains, bool pinFastCores = true) {
    CachePlan p;
    p.domains = caches.size();

    // --- AMD-style: L3 domains that differ or repeat ---------------------------
    if (caches.size() > 1) {
        const L3Selection s = SelectLargeL3(caches, cpus, minAdvantagePct);
        p.maxBytes = s.maxBytes;
        p.minBytes = s.minBytes;

        if (s.asymmetric) {
            if (s.ids.size() < minLogicalCpus) {
                p.reason = "largest L3 domain has too few CPUs";
                return p;
            }
            p.kind        = CacheKind::LargeL3;
            p.ids         = s.ids;
            p.chosenBytes = s.maxBytes;
            p.reason      = "pinned to the largest L3 (3D V-Cache)";
            return p;
        }

        if (pinEqualDomains) {
            // Equal domains: most logical CPUs wins, then larger L3, then lowest CPU id.
            std::vector<unsigned long> best;
            unsigned long long bestBytes = 0;
            for (const CacheEntry& c : caches) {
                std::vector<unsigned long> ids;
                for (const CpuEntry& cpu : cpus)
                    if (cpu.group == c.group && cpu.lpi < 64 && ((c.mask >> cpu.lpi) & 1ull))
                        ids.push_back(cpu.id);
                if (ids.empty()) continue;
                std::sort(ids.begin(), ids.end());
                const bool better =
                    best.empty() || ids.size() > best.size() ||
                    (ids.size() == best.size() && (c.sizeBytes > bestBytes ||
                                                   (c.sizeBytes == bestBytes && ids.front() < best.front())));
                if (better) { best = ids; bestBytes = c.sizeBytes; }
            }
            if (best.size() >= minLogicalCpus) {
                p.kind        = CacheKind::EqualDomain;
                p.ids         = best;
                p.chosenBytes = bestBytes;
                p.reason      = "pinned to one L3 domain (CCX/CCD)";
                return p;
            }
            p.reason = "L3 domains too small to pin a game";
            return p;
        }
        p.reason = "equal L3 domains, PinEqualL3Domains=0";
        return p;
    }

    if (caches.size() == 1) {
        p.maxBytes = p.minBytes = p.chosenBytes = caches[0].sizeBytes;
    }

    // --- Intel-style: one L3, but P-cores and E-cores -------------------------
    const std::vector<unsigned long> fast = SelectFastestCores(cpus);
    if (!fast.empty()) {
        if (!pinFastCores) {
            p.reason = "hybrid CPU, PinPerformanceCoresOnHybrid=0";
            return p;
        }
        if (fast.size() < minLogicalCpus) {
            p.reason = "hybrid CPU, too few P-core threads to pin";
            return p;
        }
        p.kind   = CacheKind::FastCores;
        p.ids    = fast;
        p.reason = "pinned to the performance cores (hybrid)";
        return p;
    }

    p.reason = caches.empty() ? "no L3 information" : "single L3 domain, nothing to steer";
    return p;
}

// ---------------------------------------------------------------------------
// INI value helpers
// ---------------------------------------------------------------------------

inline std::string Trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

inline int ClampInt(long v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return static_cast<int>(v);
}

// Parses a hotkey from the INI into a Windows virtual-key code.
//   "F9", "f12"        -> VK_F9 .. VK_F24
//   "A".."Z", "0".."9" -> the ASCII value (matches VK_ codes)
//   "Insert", "Home"   -> named keys (see table)
//   "0x78"             -> raw VK code, 1..0xFE
//   "None"/"Off"       -> 0 (hotkey disabled)
// Anything unparsable returns `fallback`.
inline int ParseHotkey(const std::string& text, int fallback) {
    const std::string s = Trim(text);
    if (s.empty()) return fallback;

    std::string u;
    u.reserve(s.size());
    for (char c : s) u.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));

    if (u == "NONE" || u == "OFF" || u == "DISABLED") return 0;

    if (u.size() >= 2 && u[0] == 'F') {
        bool allDigits = true;
        for (size_t i = 1; i < u.size(); ++i)
            if (!std::isdigit(static_cast<unsigned char>(u[i]))) { allDigits = false; break; }
        if (allDigits) {
            const int n = std::atoi(u.c_str() + 1);
            if (n >= 1 && n <= 24) return 0x6F + n; // VK_F1 = 0x70
            return fallback;
        }
    }

    if (u.size() == 1 && ((u[0] >= 'A' && u[0] <= 'Z') || (u[0] >= '0' && u[0] <= '9')))
        return static_cast<unsigned char>(u[0]);

    struct Named { const char* name; int vk; };
    static const Named kNamed[] = {
        {"TAB", 0x09},      {"PAUSE", 0x13},   {"PAGEUP", 0x21}, {"PAGEDOWN", 0x22},
        {"END", 0x23},      {"HOME", 0x24},    {"INSERT", 0x2D}, {"DELETE", 0x2E},
        {"SCROLLLOCK", 0x91},
    };
    for (const Named& n : kNamed)
        if (u == n.name) return n.vk;

    if (u.size() > 2 && u[0] == '0' && u[1] == 'X') {
        char* end = nullptr;
        const long v = std::strtol(u.c_str() + 2, &end, 16);
        if (end && *end == '\0' && v >= 1 && v <= 0xFE) return static_cast<int>(v);
    }

    return fallback;
}

} // namespace um
