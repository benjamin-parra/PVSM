// pivot_robustness.cpp — does the new 3-layer pivotSelectionPhase actually buy
// robustness on the distributions where median-of-quantiles is known to wobble?
//
// The fast-path pivots (per-column medians) balance i.i.d. uniform inputs to
// ~1.00x already, so a uniform test proves nothing. The real weakness of sample
// sort is SKEW and LOW CARDINALITY (heavy duplicates): there the medians can
// leave one bucket far over its fair share. Layer 2 is a balance guard that, when
// the heaviest candidate-pool bucket exceeds 1.6x fair load, swaps to Layer 3
// (equispaced ranks of the whole flattened candidate pool).
//
// This harness, for a battery of distributions and bucket counts:
//   (1) measures the partition imbalance (max bucket / fair share) the OLD pivots
//       (Layer 1 only, recomputed here) vs the integrated NEW pivots would yield,
//       partitioning the actual sorted blocks via the public phase;
//   (2) reports whether the guard fired (new pivots != median-only pivots);
//   (3) confirms PVSM::sort is still a correct permutation under every input.
//
// It is honest about the cases no pivot choice can fix (e.g. one value at 90%):
// imbalance there stays high for BOTH — that bucket MUST hold all the duplicates.
//
// Build (from repo root):
//   g++ -O3 -march=native -fpermissive -w -std=c++23 -Iinclude \
//       tests/pivot_robustness.cpp -lhwy_contrib -lhwy -lcpuinfo -fopenmp \
//       -o /tmp/pivot_robustness
#include "PVSM.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <random>
#include <string>
#include <vector>

#include <omp.h>

using T = std::uint32_t;
namespace pi = PVSM::internal;

static long long g_fail = 0;

// ---- distributions ---------------------------------------------------------
// Each fills `v` (size n) with a named shape. Seeded for reproducibility.
struct Dist {
    const char* name;
    std::function<void(std::vector<T>&, std::mt19937_64&)> fill;
};

static std::vector<Dist> distributions() {
    return {
        {"uniform", [](std::vector<T>& v, std::mt19937_64& g) {
            std::uniform_int_distribution<T> d(0, 0xFFFFFFFEu);
            for (auto& x : v) x = d(g);
        }},
        {"gaussian", [](std::vector<T>& v, std::mt19937_64& g) {
            std::normal_distribution<double> d(2.0e9, 3.0e8);
            for (auto& x : v) x = (T)std::clamp(d(g), 0.0, 4.0e9);
        }},
        {"exponential", [](std::vector<T>& v, std::mt19937_64& g) {
            std::exponential_distribution<double> d(1.0);
            for (auto& x : v) x = (T)std::clamp(d(g) * 3.0e8, 0.0, 4.0e9);
        }},
        {"lognormal-skew", [](std::vector<T>& v, std::mt19937_64& g) {
            std::lognormal_distribution<double> d(0.0, 2.0);
            for (auto& x : v) x = (T)std::clamp(d(g) * 1.0e6, 0.0, 4.0e9);
        }},
        {"low-card-256", [](std::vector<T>& v, std::mt19937_64& g) {  // 256 distinct
            std::uniform_int_distribution<T> d(0, 255);
            for (auto& x : v) x = d(g) * 16777216u;
        }},
        {"low-card-16", [](std::vector<T>& v, std::mt19937_64& g) {   // 16 distinct
            std::uniform_int_distribution<T> d(0, 15);
            for (auto& x : v) x = d(g) * 268435456u;
        }},
        {"zipf-ish", [](std::vector<T>& v, std::mt19937_64& g) {      // power-law ranks
            std::uniform_real_distribution<double> u(0.0, 1.0);
            for (auto& x : v) x = (T)std::clamp(std::pow(u(g), 8.0) * 4.0e9, 0.0, 4.0e9);
        }},
        {"bimodal", [](std::vector<T>& v, std::mt19937_64& g) {       // two narrow clusters
            std::bernoulli_distribution which(0.5);
            std::normal_distribution<double> lo(2.0e8, 5.0e6), hi(3.8e9, 5.0e6);
            for (auto& x : v) x = (T)std::clamp(which(g) ? hi(g) : lo(g), 0.0, 4.0e9);
        }},
        {"sorted-input", [](std::vector<T>& v, std::mt19937_64&) {    // already ascending
            for (std::size_t i = 0; i < v.size(); ++i) v[i] = (T)i;
        }},
        {"dup-90pct", [](std::vector<T>& v, std::mt19937_64& g) {     // 90% one value
            std::uniform_int_distribution<T> d(0, 0xFFFFFFFEu);
            std::bernoulli_distribution dup(0.9);
            for (auto& x : v) x = dup(g) ? 1234567u : d(g);
        }},
    };
}

// ---- per-column medians = the OLD Layer-1-only pivots ----------------------
template <std::size_t B>
static std::array<T, B - 1> medianOnlyPivots(const std::array<pi::Block<T>, B>& blocks) {
    std::array<std::array<T, B - 1>, B> cand{};
    for (std::size_t b = 0; b < B; ++b) {
        const auto blk = blocks[b];
        const std::size_t stride = blk.size() / B;
        for (std::size_t j = 0; j < B - 1; ++j) cand[b][j] = blk[(j + 1) * stride];
    }
    std::array<T, B - 1> piv{};
    for (std::size_t j = 0; j < B - 1; ++j) {
        std::array<T, B> col{};
        for (std::size_t b = 0; b < B; ++b) col[b] = cand[b][j];
        pi::baseSort(col.data(), B);
        piv[j] = col[B / 2];
    }
    return piv;
}

// Partition the sorted blocks with a pivot set; return imbalance = max bucket /
// fair share (n/B). 1.0 = perfect; higher = worse.
template <std::size_t B>
static double imbalance(const std::array<pi::Block<T>, B>& blocks,
                        const std::array<T, B - 1>& pivots, std::size_t n) {
    auto runs = pi::partitioningPhase(blocks, pivots);
    std::array<std::size_t, B> sz{};
    for (const auto& blockRuns : runs)
        for (std::size_t i = 0; i < B; ++i) sz[i] += blockRuns[i].size();
    std::size_t mx = *std::max_element(sz.begin(), sz.end());
    return (double)mx / ((double)n / B);
}

template <std::size_t B>
static void run(const Dist& dist, std::size_t n) {
    std::mt19937_64 g(0xABCDEF01ull ^ (n * 1009u) ^ (B << 8));
    std::vector<T> data(n);
    dist.fill(data, g);

    // reference + correctness of the FULL pipeline
    std::vector<T> ref(data);
    std::sort(ref.begin(), ref.end());
    std::vector<T> in(data), out(n);
    PVSM::sort<B>(in.data(), out.data(), n);
    bool correct = std::equal(ref.begin(), ref.end(), out.begin());

    // blocks once; measure both pivot strategies on the same sorted blocks
    std::vector<T> blkbuf(data);
    auto blocks  = pi::blockSortPhase(pi::Count<B>{}, blkbuf.data(), n);
    auto pNew    = pi::pivotSelectionPhase(blocks);
    auto pMedian = medianOnlyPivots<B>(blocks);
    bool fired   = !std::equal(pNew.begin(), pNew.end(), pMedian.begin());

    double imbMed = imbalance<B>(blocks, pMedian, n);
    double imbNew = imbalance<B>(blocks, pNew, n);

    std::printf("  %-16s B=%-4zu n=%-9zu | median %5.2fx | new %5.2fx | guard %-3s | %s%s\n",
                dist.name, B, n, imbMed, imbNew, fired ? "ON" : "off",
                correct ? "ok" : "PERMUTATION FAIL", "");
    if (!correct) ++g_fail;
    // a fired guard that makes things WORSE would be a regression worth flagging
    if (fired && imbNew > imbMed * 1.02) {
        std::printf("       ^^ WARN: guard fired but imbalance worsened (%.2f -> %.2f)\n",
                    imbMed, imbNew);
    }
}

int main() {
    std::printf("=== pivot_robustness : Layer-1-median vs 3-layer guarded pivots ===\n");
    std::printf("    imbalance = max bucket / fair share (1.00 = perfect)\n\n");
    omp_set_num_threads(omp_get_max_threads());

    for (const auto& d : distributions()) {
        run<64>(d, 1u << 20);
        run<256>(d, 1u << 22);
        std::printf("\n");
    }

    std::printf("TOTAL correctness failures: %lld\n", g_fail);
    return g_fail ? 1 : 0;
}
