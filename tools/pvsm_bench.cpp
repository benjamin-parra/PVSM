// pvsm_bench.cpp — clean benchmark of the PUBLIC PVSM::sort facade vs std::sort
// (and Origami where valid). Replaces the old main.cpp TvsNT harness.
//
//   PVSM : PVSM::sort<B>(work, out, n)     -> result in `out` (out-of-place, capped,
//                                             contiguous, no copyback). `work` scratched.
//   std  : std::sort(work, work+n)         -> in-place reference baseline.
//   OG   : origami_sorter::sort_multi_thread (only for n >= 2^21; below that its MT
//          path needs min_k <= n/131072 and spins/deadlocks — same skip guard as the
//          old main.cpp).
//
// METHODOLOGY (hard-won): each variant is timed in its OWN separate rep loop, NOT
// interleaved within a rep — cross-variant cache/allocator/page coupling corrupts the
// A/B (it inflated whichever variant ran last). The `out` buffer is allocated INSIDE
// the timed region (DefaultInitAllocator -> no zero-init) so PVSM pays the same
// alloc+first-touch cost the in-place baselines pay for their scratch. Best-of-reps.
//
// Run:  ./pvsm_bench <B> <T> <full|lowcard> <n> <reps>
#include "PVSM.hpp"

// Origami is GPLv3 (Copyright (C) 2021 Arman & Loguinov, Texas A&M) and is NOT
// bundled with this MIT library. To benchmark against it, place its headers under
// third_party/origami/ yourself and configure with -DPVSM_BENCH_ORIGAMI=ON. Off by
// default — the bench then compares PVSM::sort against std::sort only.
#ifdef PVSM_BENCH_ORIGAMI
#include "origami/commons.h"     // origami (touchy port; compiled -fpermissive -w)
#include "origami/utils.h"
#include "origami/merge_utils.h"
#include "origami/sorter.h"
#ifdef min
#undef min
#endif
#ifdef max
#undef max
#endif
#endif  // PVSM_BENCH_ORIGAMI

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include <omp.h>

using Item  = std::uint32_t;     // == origami Itemtype `ui` (REG_TYPE=0,KEY_TYPE=0)
#ifdef PVSM_BENCH_ORIGAMI
using OReg  = Regtype;
#endif
using Clock = std::chrono::steady_clock;

namespace ms = hwy::HWY_NAMESPACE::vmm::internal;
template <class V> using AV = std::vector<V, ms::DefaultInitAllocator<V>>;

static double ms_since(Clock::time_point s) {
    return std::chrono::duration<double, std::milli>(Clock::now() - s).count();
}

template <std::size_t B>
static void benchOne(int T, bool lowcard, std::size_t n, int reps) {
    const hwy::HWY_NAMESPACE::ScalableTag<Item> d;
    const std::size_t slack = ms::mergeRunsToBufferTailItems(d);
    omp_set_num_threads(T);

    std::vector<Item> master(n);
    std::mt19937_64 rng(0xC0FFEEu);
    std::uniform_int_distribution<Item> dist(0, lowcard ? 1000000u : 0xFFFFFFFFu);
    for (auto& x : master) x = dist(rng);

    std::vector<Item> work(n);

    double bestStd = 1e18, bestPV = 1e18;
    bool okStd = true, okPV = true;
#ifdef PVSM_BENCH_ORIGAMI
    // origami buffers (allocated once, outside the timed region, like the old main).
    const std::size_t PAD = 1u << 20;
    Item* og_data = (Item*)std::aligned_alloc(64, (n + PAD) * sizeof(Item));
    Item* og_out  = (Item*)std::aligned_alloc(64, (n + PAD) * sizeof(Item));
    std::size_t kbytes = (std::size_t)T * (8u << 20);
    Item* og_kway = (Item*)std::aligned_alloc(64, kbytes);
    double bestOG = 1e18;
    bool okOG = true;
    const bool ogRun = (n >= (1u << 21));   // origami valid only for large n
#endif

    // --- std::sort (in place) -------------------------------------------------
    for (int r = 0; r < reps; ++r) {
        std::copy(master.begin(), master.end(), work.begin());
        auto s = Clock::now();
        std::sort(work.begin(), work.end());
        bestStd = (std::min)(bestStd, ms_since(s));
        if (r == 0) okStd = std::is_sorted(work.begin(), work.end());
    }

    // --- PVSM::sort (out of place, cached, contiguous, capped) ----------------
    // Allocate `out` INSIDE the timed region so PVSM pays its alloc+first-touch
    // cost, isolating the sort itself (matches the old main.cpp discipline). The
    // capped store needs no overshoot slack, but we keep a small tail for safety.
    for (int r = 0; r < reps; ++r) {
        std::copy(master.begin(), master.end(), work.begin());
        auto s = Clock::now();
        AV<Item> out(n + slack + 64);
        PVSM::sort<B>(work.data(), out.data(), n);
        bestPV = (std::min)(bestPV, ms_since(s));
        if (r == 0) okPV = std::is_sorted(out.begin(), out.begin() + n);
    }

    // --- Origami (optional, only where valid) --------------------------------
#ifdef PVSM_BENCH_ORIGAMI
    if (ogRun) {
        for (int r = 0; r < reps; ++r) {
            std::copy(master.begin(), master.end(), og_data);
            std::memset(og_kway, 0, kbytes);
            auto s = Clock::now();
            Item* o = origami_sorter::sort_multi_thread<Item, OReg>(
                og_data, og_out, n, (ui)T, (ui)T, (ui)4, og_kway);
            bestOG = (std::min)(bestOG, ms_since(s));
            if (r == 0) okOG = std::is_sorted(o, o + n);
        }
    }
#endif

    auto nse = [&](double m) { return m * 1e6 / (double)n; };
    std::printf("B=%-3zu T=%-2d %-7s n=%zu  reps=%d\n", (std::size_t)B, T,
                lowcard ? "lowcard" : "full", n, reps);
    std::printf("  std::sort   : %9.3f ms  %.4f ns/elem  %s\n",
                bestStd, nse(bestStd), okStd ? "ok" : "**NO**");
    std::printf("  PVSM::sort  : %9.3f ms  %.4f ns/elem  %s   (vs std::sort %+.1f%%)\n",
                bestPV, nse(bestPV), okPV ? "ok" : "**NO**",
                100.0 * (bestPV / bestStd - 1.0));
#ifdef PVSM_BENCH_ORIGAMI
    if (ogRun)
        std::printf("  Origami     : %9.3f ms  %.4f ns/elem  %s   (vs std::sort %+.1f%%)\n",
                    bestOG, nse(bestOG), okOG ? "ok" : "**NO**",
                    100.0 * (bestOG / bestStd - 1.0));
    else
        std::printf("  Origami     : skipped (n < 2^21)\n");

    std::free(og_data); std::free(og_out); std::free(og_kway);
#endif
}

static void dispatch(int B, int T, bool lc, std::size_t n, int reps) {
    switch (B) {
        case 2:   benchOne<2>(T, lc, n, reps);   break;
        case 4:   benchOne<4>(T, lc, n, reps);   break;
        case 16:  benchOne<16>(T, lc, n, reps);  break;
        case 32:  benchOne<32>(T, lc, n, reps);  break;
        case 64:  benchOne<64>(T, lc, n, reps);  break;
        case 128: benchOne<128>(T, lc, n, reps); break;
        case 256: benchOne<256>(T, lc, n, reps); break;
        default:  std::fprintf(stderr, "B must be in {2,4,16,32,64,128,256}\n");
    }
}

int main(int argc, char** argv) {
    int B          = argc > 1 ? std::atoi(argv[1]) : 64;
    int T          = argc > 2 ? std::atoi(argv[2]) : 8;
    bool lowcard   = argc > 3 && std::string(argv[3]) == "lowcard";
    std::size_t n  = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : (1u << 20);
    int reps       = argc > 5 ? std::atoi(argv[5]) : 5;
    dispatch(B, T, lowcard, n, reps);
    return 0;
}
