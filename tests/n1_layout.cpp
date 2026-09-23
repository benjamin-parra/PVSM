// n1_layout.cpp — regression test for N1: VMM::merge must not depend on WHERE the
// runs live in memory.
//
// The leaf kernel once decided "a run is drained" by comparing each cursor
// against BOTH runs' W-rounded block ends. When a pair's second run B sits just
// below its first run A (B.begin + roundUp(|B|, W) == A.begin), A's untouched
// cursor equals B's block end and the pair drained early (wrong output).
//
// Every run lives in ONE arena at deterministic offsets (no malloc in the
// layout), so each layout is reproducible bit for bit. Layouts:
//   gap      — ascending, 3W apart: no coincidence at all (control)
//   bBelowA  — per leaf pair (2i, 2i+1): B placed so its rounded end == A.begin
//   aBelowB  — per leaf pair: A placed so its rounded end == B.begin
//   descPack — all runs packed in DESCENDING index order at rounded ends
//              (every pair B-below-A, plus every cross-pair coincidence)
//   ascPack  — all runs packed ascending at rounded ends
//   descTight— descending, packed at REAL ends (B's padded block overlaps A)
//   randPack — random address order, packed at rounded ends
//   sameSpan — pairs share the SAME span (the same pointer passed twice)
//   heap     — the glibc layout of a failing trial from the audit (K=8, W=8)
// Run lengths mix empty, sub-W, exactly-W, short tails (> W, not a multiple of
// W) and whole-block multiples, for K in {2,3,4,8,16,17,33,64,100,128,256}: full
// and partial trees up to WAY 256 and DualTrees (8 -> WAY 4 halves, 17 -> WAY 16,
// 100/128 -> WAY 64). Every trial checks three public entry points:
// VMM::merge into a caller buffer (plus a canary past total), the allocating
// VMM::merge, and VMM::Stream pulled in odd-sized chunks — against std::sort.
//
// Also pins sizeof(Merger<D>) to the pre-fix layout (carry + 5 pointers + bool):
// the fix must not grow the per-merger state.
//
//   ./n1_layout [trials=1000]      "TOTAL: N pass, M fail", exit 1 on any fail
#include "VMM.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>
#include <span>
#include <string>
#include <vector>

namespace hn = hwy::HWY_NAMESPACE;
namespace vi = hwy::HWY_NAMESPACE::vmm::detail;

// Pre-fix Merger<D> layout; the fixed Merger must be exactly this size.
template <class D>
struct MergerLayoutV0 {
    vi::CarrySlot<D> carry;
    hn::TFromD<D>* p[5];
    bool exhausted;
};
#define PIN_MERGER(T)                                                          \
    static_assert(sizeof(vi::Merger<hn::ScalableTag<T>>) ==                    \
                  sizeof(MergerLayoutV0<hn::ScalableTag<T>>),                  \
                  "Merger<D> grew")
PIN_MERGER(float);
PIN_MERGER(double);
PIN_MERGER(int32_t);
PIN_MERGER(uint64_t);

enum Layout { Gap, BBelowA, ABelowB, DescPack, AscPack, DescTight, RandPack, SameSpan, Heap, NLayouts };
static const char* layoutName[NLayouts] = {"gap", "bBelowA", "aBelowB", "descPack", "ascPack",
                                           "descTight", "randPack", "sameSpan", "heap"};

static long long g_pass = 0, g_fail = 0;

static size_t roundUp(size_t n, size_t W) { return (n + W - 1) / W * W; }

// Run length classes, drawn per run. Weighted toward the trigger: short tails
// longer than one block.
static size_t drawLen(std::mt19937_64& rng, size_t W, bool allowEmpty) {
    const unsigned c = rng() % 16;
    if (c == 0 && allowEmpty) return 0;
    if (c <= 2) return 1 + rng() % (W - 1 ? W - 1 : 1);          // sub-W (single block)
    if (c == 3) return W;                                          // exactly one block
    if (c <= 5) return W * (2 + rng() % 4);                        // whole blocks > W
    if (c <= 13) {                                                 // short tail > W
        size_t n = W + 1 + rng() % (5 * W);
        if (n % W == 0) ++n;
        return n;
    }
    return 50 + rng() % 400;                                       // longer, any tail
}

template <class T>
static T drawVal(std::mt19937_64& rng, bool lowCard) {
    if constexpr (std::is_floating_point_v<T>) {
        if (lowCard) {
            const int v = int(rng() % 9) - 4;
            if (v == 0) return (rng() & 1) ? T(0) : -T(0);          // signed zeros as ties
            return T(v) * T(0.5);
        }
        return T(std::uniform_real_distribution<double>(-1e6, 1e6)(rng));
    } else {
        if (lowCard) return T(rng() % 9) + (std::is_signed_v<T> ? T(-4) : T(0));
        return T(rng());
    }
}

template <class T>
struct Case {
    std::vector<T> arena;
    VMM::Runs<T> runs;
    std::vector<T> ref;
};

// Build K runs (values + lengths from rng) and place them per `layout`.
template <class T>
static bool buildCase(Case<T>& c, Layout layout, size_t K, size_t W, std::mt19937_64& rng) {
    const bool lowCard = rng() & 1;
    std::vector<size_t> len(K);
    for (size_t k = 0; k < K; ++k) len[k] = drawLen(rng, W, layout != Heap);
    if (layout == Heap) {
        if (K != 8 || W != 8) return false;
        len = {1, 8, 2, 9, 3, 10, 4, 11};
    }
    if (layout == SameSpan)                       // odd run of each pair aliases the even one
        for (size_t k = 1; k < K; k += 2) len[k] = len[k - 1];

    // Offsets (elements, relative to the arena's run area).
    std::vector<size_t> off(K, 0);
    size_t span = 0;                              // extent of the run area
    auto packInOrder = [&](const std::vector<size_t>& order, bool rounded) {
        size_t pos = 0;
        for (size_t k : order) { off[k] = pos; pos += rounded ? roundUp(len[k], W) : len[k]; }
        span = pos;
    };
    std::vector<size_t> order(K);
    for (size_t k = 0; k < K; ++k) order[k] = k;
    switch (layout) {
    case Gap: case SameSpan: {
        size_t pos = 0;
        for (size_t k = 0; k < K; ++k) {
            if (layout == SameSpan && (k & 1)) { off[k] = off[k - 1]; continue; }
            off[k] = pos; pos += len[k] + 3 * W;
        }
        span = pos;
        break;
    }
    case BBelowA: case ABelowB: {
        size_t pos = 0;
        for (size_t k = 0; k < K; k += 2) {
            if (k + 1 == K) { off[k] = pos; pos += len[k] + 3 * W; break; }
            const size_t lo = (layout == BBelowA) ? k + 1 : k, hi = (layout == BBelowA) ? k : k + 1;
            off[lo] = pos;
            off[hi] = pos + roundUp(len[lo], W);     // lo's rounded end == hi.begin
            pos = off[hi] + len[hi] + 3 * W;
        }
        span = pos;
        break;
    }
    case DescPack:  std::reverse(order.begin(), order.end()); packInOrder(order, true);  break;
    case AscPack:   packInOrder(order, true);                                             break;
    case DescTight: std::reverse(order.begin(), order.end()); packInOrder(order, false); break;
    case RandPack:  std::shuffle(order.begin(), order.end(), rng); packInOrder(order, true); break;
    case Heap:
        off = {0, 16, 8, 28, 276, 284, 784, 768};
        span = 800;
        break;
    default: break;
    }

    // Arena: 2W lead (the base phase varies with the trial so run starts are not
    // always vector-aligned) + run area + tail. Filler is a mid-range value so the
    // result cannot be right by accident through over-reads.
    const size_t lead = 2 * W, phase = rng() % W;
    c.arena.assign(lead + phase + span + 4 * W, drawVal<T>(rng, false));
    T* base = c.arena.data() + lead + phase;
    c.runs.clear(); c.ref.clear();
    for (size_t k = 0; k < K; ++k) {
        T* p = base + off[k];
        if (!(layout == SameSpan && (k & 1))) {
            for (size_t i = 0; i < len[k]; ++i) p[i] = drawVal<T>(rng, lowCard);
            std::sort(p, p + len[k]);
        }
        c.runs.push_back(std::span<T>(p, len[k]));
        c.ref.insert(c.ref.end(), p, p + len[k]);
    }
    std::sort(c.ref.begin(), c.ref.end());
    return true;
}

template <class T>
static bool eq(const T* a, const std::vector<T>& ref) {
    return std::equal(ref.begin(), ref.end(), a);
}

template <class T>
static void runType(const char* tn, size_t trials) {
    const size_t W = hn::Lanes(hn::ScalableTag<T>());
    const T canary = std::numeric_limits<T>::max() / T(3);
    for (size_t K : {2, 3, 4, 8, 16, 17, 33, 64, 100, 128, 256}) {
        for (int L = 0; L < NLayouts; ++L) {
            std::mt19937_64 rng(0x4E31u * 1000003u + K * 131u + L);   // fixed per (K, layout)
            long long fails = 0, done = 0;
            size_t firstFail = SIZE_MAX;
            Case<T> c;
            for (size_t t = 0; t < trials; ++t) {
                if (!buildCase(c, Layout(L), K, W, rng)) break;
                const size_t total = c.ref.size();
                ++done;
                bool ok = true;
                if (total > 0) {
                    std::vector<T> dst(total + W, canary);
                    VMM::merge(c.runs, dst.data());
                    ok &= eq(dst.data(), c.ref);
                    ok &= std::all_of(dst.begin() + total, dst.end(), [&](T x) { return x == canary; });

                    const std::vector<T> owned = VMM::merge(c.runs);
                    ok &= owned.size() == total && eq(owned.data(), c.ref);

                    const size_t chunk = 1 + (t % 5) * 37;
                    std::vector<T> streamed, buf(chunk);
                    VMM::Stream<T> s = VMM::StreamW(c.runs, chunk);
                    while (s) { auto got = s.pull(buf.data()); if (got.empty()) break;
                                streamed.insert(streamed.end(), got.begin(), got.end()); }
                    ok &= streamed.size() == total && eq(streamed.data(), c.ref);
                }
                if (!ok) { ++fails; if (firstFail == SIZE_MAX) firstFail = t; }
            }
            if (done == 0) continue;
            g_pass += done - fails; g_fail += fails;
            if (fails)
                std::printf("  FAIL %-4s K=%3zu %-9s  %lld/%lld trials (first t=%zu)\n",
                            tn, K, layoutName[L], fails, done, firstFail);
        }
    }
}

int main(int argc, char** argv) {
    const size_t trials = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1000;
    std::printf("n1_layout: %zu trials per (type, K, layout); W f32=%zu f64=%zu\n", trials,
                hn::Lanes(hn::ScalableTag<float>()), hn::Lanes(hn::ScalableTag<double>()));
    std::printf("sizeof(Merger<D>): f32=%zu f64=%zu i32=%zu u64=%zu\n",
                sizeof(vi::Merger<hn::ScalableTag<float>>), sizeof(vi::Merger<hn::ScalableTag<double>>),
                sizeof(vi::Merger<hn::ScalableTag<int32_t>>), sizeof(vi::Merger<hn::ScalableTag<uint64_t>>));
    runType<float>("f32", trials);
    runType<double>("f64", trials);
    runType<int32_t>("i32", trials);
    runType<uint64_t>("u64", trials);
    std::printf("TOTAL: %lld pass, %lld fail\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
