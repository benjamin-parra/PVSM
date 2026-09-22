// guard_ratio_probe.cpp — what does the pivot guard of PVSM see, and how
// unbalanced is the partition for real?
//
// For each (distribution, n, seed) and a fixed bucket count B this probe runs
// the real phases of include/pvsm/Phases.hpp (block sort, pivot selection,
// zero-copy partition) and reports, as one CSV row:
//
//   guard_ratio    heaviest candidate bucket / (B-1), computed from the
//                  candidate pool and the per-column-median pivots exactly as the
//                  guard of pivotSelectionPhase does (the guard fires when it is
//                  above 8/5 = 1.6);
//   fired          1 if the guard condition holds (heaviest candidate bucket above
//                  8/5 of B-1), computed with the same integer test as Phases.hpp;
//   pivots_changed 1 if pivotSelectionPhase returned pivots different from the
//                  median-only pivots (the fallback can fire and still return the
//                  same pivots, e.g. when every candidate is equal);
//   imb_median     max bucket / (n/B) when partitioning with median-only pivots;
//   imb_final      same with the pivots pivotSelectionPhase returned;
//   consistent     1 unless pivots_changed=1 with fired=0 (a self-check that this
//                  probe replicates the guard; the other direction is allowed).
//
// It measures nothing about time. Candidate ratios and bucket sizes depend on n
// and B only through the data, so n, B, the seed and the generator are all in the
// output. Distributions are generated here (std::mt19937_64), not read from disk.
//
// Build (from the repository root, with Highway installed):
//   g++ -std=c++23 -O3 -march=native -fopenmp -w -fpermissive -Iinclude \
//       tools/guard_ratio_probe.cpp -o guard_ratio_probe \
//       -lhwy -lhwy_contrib -lcpuinfo -latomic -lpthread
// Run:
//   ./guard_ratio_probe [B=128] [n1,n2,...] [seeds=3]
//
// Output: CSV on stdout, '#' lines first carry the environment.
#include "PVSM.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <numeric>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include <omp.h>

using T = std::uint32_t;
namespace pi = PVSM::internal;

struct Dist {
    const char* name;
    const char* spec;
    std::function<void(std::vector<T>&, std::mt19937_64&)> fill;
};

static std::vector<Dist> distributions() {
    return {
        {"uniform", "uniform on [0, 2^32-2]", [](std::vector<T>& v, std::mt19937_64& g) {
            std::uniform_int_distribution<T> d(0, 0xFFFFFFFEu);
            for (auto& x : v) x = d(g);
        }},
        {"exponential", "floor(Exp(1)*3e8) clamped to 4e9", [](std::vector<T>& v, std::mt19937_64& g) {
            std::exponential_distribution<double> d(1.0);
            for (auto& x : v) x = (T)std::clamp(d(g) * 3.0e8, 0.0, 4.0e9);
        }},
        {"half-sorted", "first n/2 keys ascending (i*2), last n/2 uniform", [](std::vector<T>& v, std::mt19937_64& g) {
            std::uniform_int_distribution<T> d(0, 0xFFFFFFFEu);
            const std::size_t h = v.size() / 2;
            for (std::size_t i = 0; i < h; ++i) v[i] = (T)(2 * i);
            for (std::size_t i = h; i < v.size(); ++i) v[i] = d(g);
        }},
        {"almost-sorted", "ascending 0..n-1 then sqrt(n) random pair swaps (PBBS almostSorted)", [](std::vector<T>& v, std::mt19937_64& g) {
            for (std::size_t i = 0; i < v.size(); ++i) v[i] = (T)i;
            std::uniform_int_distribution<std::size_t> d(0, v.size() - 1);
            const std::size_t sw = (std::size_t)std::sqrt((double)v.size());
            for (std::size_t k = 0; k < sw; ++k) { const std::size_t x = d(g), y = d(g); std::swap(v[x], v[y]); }
        }},
        {"sorted", "ascending 0..n-1", [](std::vector<T>& v, std::mt19937_64&) {
            for (std::size_t i = 0; i < v.size(); ++i) v[i] = (T)i;
        }},
        {"distinct-256", "uniform over 256 values spaced 2^24", [](std::vector<T>& v, std::mt19937_64& g) {
            std::uniform_int_distribution<T> d(0, 255);
            for (auto& x : v) x = d(g) * 16777216u;
        }},
        {"distinct-16", "uniform over 16 values spaced 2^28", [](std::vector<T>& v, std::mt19937_64& g) {
            std::uniform_int_distribution<T> d(0, 15);
            for (auto& x : v) x = d(g) * 268435456u;
        }},
        {"zipf-1.5", "P(rank r) ~ r^-1.5, r in 1..2^20, key = r*4096", [](std::vector<T>& v, std::mt19937_64& g) {
            const std::size_t R = 1u << 20;
            std::vector<double> w(R);
            for (std::size_t r = 0; r < R; ++r) w[r] = std::pow((double)(r + 1), -1.5);
            std::discrete_distribution<std::size_t> d(w.begin(), w.end());
            for (auto& x : v) x = (T)((d(g) + 1) * 4096u);
        }},
        {"all-equal", "every key 1234567", [](std::vector<T>& v, std::mt19937_64&) {
            for (auto& x : v) x = 1234567u;
        }},
        {"dup-90pct", "90% of keys equal 1234567, rest uniform", [](std::vector<T>& v, std::mt19937_64& g) {
            std::uniform_int_distribution<T> d(0, 0xFFFFFFFEu);
            std::bernoulli_distribution dup(0.9);
            for (auto& x : v) x = dup(g) ? 1234567u : d(g);
        }},
        {"gaussian", "N(2e9, 3e8) clamped to [0,4e9]", [](std::vector<T>& v, std::mt19937_64& g) {
            std::normal_distribution<double> d(2.0e9, 3.0e8);
            for (auto& x : v) x = (T)std::clamp(d(g), 0.0, 4.0e9);
        }},
        {"bimodal", "two narrow normals at 2e8 and 3.8e9, sigma 5e6", [](std::vector<T>& v, std::mt19937_64& g) {
            std::bernoulli_distribution which(0.5);
            std::normal_distribution<double> lo(2.0e8, 5.0e6), hi(3.8e9, 5.0e6);
            for (auto& x : v) x = (T)std::clamp(which(g) ? hi(g) : lo(g), 0.0, 4.0e9);
        }},
    };
}

// Candidate pool, median-only pivots and the guard ratio, as in Phases.hpp.
template <std::size_t B>
struct GuardView {
    std::array<T, B - 1> medianPivots{};
    double ratio = 0.0;
    std::uint32_t maxHist = 0;
};

template <std::size_t B>
static GuardView<B> guardView(const std::array<pi::Block<T>, B>& blocks) {
    std::array<std::array<T, B - 1>, B> cand{};
    for (std::size_t b = 0; b < B; ++b) {
        const auto blk = blocks[b];
        const std::size_t stride = blk.size() / B;
        for (std::size_t j = 0; j < B - 1; ++j) cand[b][j] = blk[(j + 1) * stride];
    }
    GuardView<B> gv;
    for (std::size_t j = 0; j < B - 1; ++j) {
        std::array<T, B> col{};
        for (std::size_t b = 0; b < B; ++b) col[b] = cand[b][j];
        std::sort(col.begin(), col.end());
        gv.medianPivots[j] = col[B / 2];
    }
    std::array<std::uint32_t, B> hist{};
    for (const auto& row : cand) {
        std::size_t bucket = 0;
        for (const T c : row) {
            while (bucket + 1 < B && gv.medianPivots[bucket] < c) ++bucket;
            ++hist[bucket];
        }
    }
    gv.maxHist = *std::max_element(hist.begin(), hist.end());
    gv.ratio = (double)gv.maxHist / (double)(B - 1);
    return gv;
}

template <std::size_t B>
static double imbalance(const std::array<pi::Block<T>, B>& blocks,
                        const std::array<T, B - 1>& pivots, std::size_t n) {
    auto runs = pi::partitioningPhase(blocks, pivots);
    std::array<std::size_t, B> sz{};
    for (const auto& blockRuns : runs)
        for (std::size_t i = 0; i < B; ++i) sz[i] += blockRuns[i].size();
    const std::size_t mx = *std::max_element(sz.begin(), sz.end());
    return (double)mx / ((double)n / B);
}

static std::string cpuModel() {
    std::ifstream f("/proc/cpuinfo");
    std::string l;
    while (std::getline(f, l))
        if (l.rfind("model name", 0) == 0) return l.substr(l.find(':') + 2);
    return "unknown";
}

template <std::size_t B>
static void runAll(const std::vector<std::size_t>& ns, int seeds) {
    std::printf("dist,spec,key_type,B,n,seed,guard_ratio,threshold,fired,pivots_changed,imb_median,imb_final,consistent\n");
    for (const auto& d : distributions()) {
        for (std::size_t n : ns) {
            if (n < B * B) continue;
            for (int s = 0; s < seeds; ++s) {
                std::mt19937_64 g(0xABCDEF01ull ^ (n * 1009u) ^ (B << 8) ^ ((std::uint64_t)s << 32));
                std::vector<T> buf(n);
                d.fill(buf, g);
                auto blocks = pi::blockSortPhase(pi::Count<B>{}, buf.data(), n);
                const auto gv = guardView<B>(blocks);
                const auto pNew = pi::pivotSelectionPhase(blocks);
                const bool fired = (std::uint64_t)gv.maxHist * 5 > (std::uint64_t)(B - 1) * 8;
                const bool changed = !std::equal(pNew.begin(), pNew.end(), gv.medianPivots.begin());
                const bool consistent = fired || !changed;
                std::printf("%s,\"%s\",u32,%zu,%zu,%d,%.4f,1.6,%d,%d,%.4f,%.4f,%d\n", d.name, d.spec, B, n, s,
                            gv.ratio, (int)fired, (int)changed, imbalance<B>(blocks, gv.medianPivots, n),
                            imbalance<B>(blocks, pNew, n), (int)consistent);
                std::fflush(stdout);
            }
        }
    }
}

int main(int argc, char** argv) {
    const std::size_t B = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 128;
    std::vector<std::size_t> ns{1u << 20, 1u << 24, 1u << 26};
    if (argc > 2) {
        ns.clear();
        std::stringstream ss(argv[2]);
        std::string tok;
        while (std::getline(ss, tok, ',')) ns.push_back(std::strtoull(tok.c_str(), nullptr, 10));
    }
    const int seeds = argc > 3 ? std::atoi(argv[3]) : 3;
    std::printf("# guard_ratio_probe\n# host=%s\n# cpu=%s\n# omp_threads=%d\n# key_type=u32 B=%zu seeds=%d\n",
                std::getenv("PROBE_HOST") ? std::getenv("PROBE_HOST") : "unset", cpuModel().c_str(),
                omp_get_max_threads(), B, seeds);
    std::printf("# pvsm_git=%s\n", std::getenv("PROBE_GIT") ? std::getenv("PROBE_GIT") : "unset");
    if (B == 64) runAll<64>(ns, seeds);
    else if (B == 128) runAll<128>(ns, seeds);
    else if (B == 256) runAll<256>(ns, seeds);
    else { std::fprintf(stderr, "B must be 64, 128 or 256\n"); return 2; }
    return 0;
}
