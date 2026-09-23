// pvsm_bench.cpp — the minimal PVSM::sort<B> timer the G2 gate runs
// (tools/g2_bench.sh). Comparisons against other sorters live in pvsm-bench.
//
//   PVSM::sort<B>(work, out, n) -> result in `out` (out-of-place, capped,
//                                  contiguous, no copyback). `work` scratched.
//
// METHODOLOGY (hard-won): the `out` buffer is allocated INSIDE the timed region
// (HWY_ALIGNMENT-aligned, default-init, no zero fill) so PVSM pays its
// alloc+first-touch cost, as an in-place sort pays for its scratch. `work` is
// refilled from a master copy outside the timer. Best-of-reps.
//
// Run:  ./pvsm_bench <B> <T> <full|lowcard> <n> <reps>
// Out:  "  PVSM::sort  : <best ms> ms  <ns/elem> ns/elem  ok"   (parsed by g2_bench.sh)
#include "PVSM.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <random>
#include <string>
#include <vector>

#include <omp.h>

using Item  = std::uint32_t;
using Clock = std::chrono::steady_clock;

struct AlignedDelete {
    void operator()(Item* p) const { ::operator delete[](p, std::align_val_t{HWY_ALIGNMENT}); }
};
using OutBuffer = std::unique_ptr<Item[], AlignedDelete>;
static OutBuffer allocOut(std::size_t n) {
    return OutBuffer(static_cast<Item*>(
        ::operator new[](n * sizeof(Item), std::align_val_t{HWY_ALIGNMENT})));
}

static double ms_since(Clock::time_point s) {
    return std::chrono::duration<double, std::milli>(Clock::now() - s).count();
}

template <std::size_t B>
static void benchOne(int T, bool lowcard, std::size_t n, int reps) {
    omp_set_num_threads(T);

    std::vector<Item> master(n);
    std::mt19937_64 rng(0xC0FFEEu);
    std::uniform_int_distribution<Item> dist(0, lowcard ? 1000000u : 0xFFFFFFFFu);
    for (auto& x : master) x = dist(rng);

    std::vector<Item> work(n);
    double best = 1e18;
    bool ok = true;
    for (int r = 0; r < reps; ++r) {
        std::copy(master.begin(), master.end(), work.begin());
        auto s = Clock::now();
        OutBuffer out = allocOut(n);
        PVSM::sort<B>(work.data(), out.get(), n);
        best = (std::min)(best, ms_since(s));
        if (r == 0) ok = std::is_sorted(out.get(), out.get() + n);
    }

    std::printf("B=%-3zu T=%-2d %-7s n=%zu  reps=%d\n", B, T,
                lowcard ? "lowcard" : "full", n, reps);
    std::printf("  PVSM::sort  : %9.3f ms  %.4f ns/elem  %s\n",
                best, best * 1e6 / (double)n, ok ? "ok" : "**NO**");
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
