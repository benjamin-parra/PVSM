// inf_check.cpp — ±inf in f32/f64 keys, element-wise against std::sort.
//
// The kernels pad short blocks and guard buffers with sentinels; for floats those
// must be ±infinity, not numeric_limits<T>::max()/lowest(), or a real +inf sorts
// after the MAX pad and the capped store drops it (emitting MAX instead). Covers:
//
//   * PVSM::sort<B> (B = 4, 8, 16) and the auto entry, n not a multiple of W
//     (1000 .. 4000037, the large ones through the multiway merge), with +inf /
//     -inf densities {0, 1e-5, 1%, 30%} — including inputs made only of +inf or
//     only of -inf (every run of every bucket is inf).
//   * VMM::merge with K in {2, 3, 4, 5, 8, 16, 17, 64, 65, 256} — K not a power of
//     4 pads the tree with sentinel leaves — and run 0 entirely +inf / -inf.
//
// NaN is outside the contract (no total order) and is not generated.
// Exits nonzero on failure; "TOTAL: N pass, M fail". Ported from the 0.1.0 audit
// (pvsm-audit/audit/c1_inf.cpp).
#include "PVSM.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <vector>

static int g_fail = 0, g_pass = 0;

template <class T>
static void check(const char* tag, const std::vector<T>& got, std::vector<T> ref) {
    std::sort(ref.begin(), ref.end());
    std::size_t bad = 0, first = SIZE_MAX;
    for (std::size_t i = 0; i < ref.size(); ++i)
        if (!(got[i] == ref[i])) { if (first == SIZE_MAX) first = i; ++bad; }
    if (bad == 0) { ++g_pass; return; }
    ++g_fail;
    const T inf = std::numeric_limits<T>::infinity(), max = std::numeric_limits<T>::max();
    std::printf("  FAIL: %-44s n=%zu bad=%zu first=%zu got=%g ref=%g | +inf ref/got=%zu/%zu"
                " -inf ref/got=%zu/%zu MAX got=%zu\n",
                tag, ref.size(), bad, first, (double)got[first], (double)ref[first],
                (std::size_t)std::count(ref.begin(), ref.end(), inf),
                (std::size_t)std::count(got.begin(), got.end(), inf),
                (std::size_t)std::count(ref.begin(), ref.end(), -inf),
                (std::size_t)std::count(got.begin(), got.end(), -inf),
                (std::size_t)std::count(got.begin(), got.end(), max));
}

// Uniform finite values in (-1e6, 1e6), each replaced by +inf with probability
// pInfPos and by -inf with probability pInfNeg.
template <class T>
static std::vector<T> gen(std::size_t n, double pInfPos, double pInfNeg, std::mt19937_64& rng) {
    std::uniform_real_distribution<double> v(-1e6, 1e6), u(0, 1);
    std::vector<T> a(n);
    for (auto& x : a) {
        const double r = u(rng);
        if (r < pInfPos)                x = std::numeric_limits<T>::infinity();
        else if (r < pInfPos + pInfNeg) x = -std::numeric_limits<T>::infinity();
        else                            x = static_cast<T>(v(rng));
    }
    return a;
}

template <std::size_t B, class T>
static void runSort(const char* tname, std::size_t n, double pp, double pn, std::mt19937_64& rng) {
    const auto a = gen<T>(n, pp, pn, rng);
    auto in = a;
    std::vector<T> out(n);
    PVSM::sort<B>(in.data(), out.data(), n);
    char tag[128];
    std::snprintf(tag, sizeof tag, "sort<%zu,%s> p+inf=%.3g p-inf=%.3g", B, tname, pp, pn);
    check(tag, out, a);
}

template <class T>
static void runAuto(const char* tname, std::size_t n, double pp, double pn, std::mt19937_64& rng) {
    const auto a = gen<T>(n, pp, pn, rng);
    auto in = a;
    std::vector<T> out(n);
    PVSM::sort(in.data(), out.data(), n);
    char tag[128];
    std::snprintf(tag, sizeof tag, "sort<auto,%s> p+inf=%.3g p-inf=%.3g", tname, pp, pn);
    check(tag, out, a);
}

// VMM::merge over K sorted runs of non-W-multiple lengths; allInfRun = +1 / -1
// makes run 0 entirely +inf / -inf. The runs sit in ONE ascending arena with
// 64-item gaps (the layout-independence of the merge is n1_layout's job).
template <class T>
static void runMerge(const char* tname, std::size_t K, std::size_t runLen, double pp, double pn,
                     int allInfRun, std::mt19937_64& rng) {
    std::vector<std::vector<T>> store(K);
    std::vector<T> all;
    for (std::size_t k = 0; k < K; ++k) {
        store[k] = gen<T>(runLen + (k * 7) % 13, pp, pn, rng);
        if (k == 0 && allInfRun != 0)
            std::fill(store[k].begin(), store[k].end(),
                      allInfRun > 0 ? std::numeric_limits<T>::infinity()
                                    : -std::numeric_limits<T>::infinity());
        std::sort(store[k].begin(), store[k].end());
        all.insert(all.end(), store[k].begin(), store[k].end());
    }
    std::vector<T> arena(all.size() + 64 * (K + 1), T(0));
    VMM::Runs<T> runs;
    std::size_t off = 64;
    for (const auto& s : store) {
        std::copy(s.begin(), s.end(), arena.begin() + off);
        runs.push_back({arena.data() + off, s.size()});
        off += s.size() + 64;
    }
    char tag[128];
    std::snprintf(tag, sizeof tag, "merge<%s> K=%zu allInfRun=%d len=%zu", tname, K, allInfRun, runLen);
    check(tag, VMM::merge(runs), all);
}

template <class T>
static void suite(const char* tname) {
    std::mt19937_64 rng(12345);
    const std::size_t ns[] = {1000, 100003, 1000001, 4000037};
    const double probs[][2] = {{0, 0}, {1e-5, 1e-5}, {0.01, 0.01}, {0.3, 0.0}, {0.0, 0.3}, {0.3, 0.3}};
    for (std::size_t n : ns)
        for (const auto& p : probs) {
            runSort<4, T>(tname, n, p[0], p[1], rng);
            runSort<8, T>(tname, n, p[0], p[1], rng);
            runSort<16, T>(tname, n, p[0], p[1], rng);
            runAuto<T>(tname, n, p[0], p[1], rng);
        }
    for (std::size_t n : {std::size_t(1000), std::size_t(100003), std::size_t(1000001)}) {
        runSort<8, T>(tname, n, 1.0, 0.0, rng);   // all +inf
        runSort<8, T>(tname, n, 0.0, 1.0, rng);   // all -inf
    }
    for (std::size_t K : {2, 3, 4, 5, 8, 16, 17, 64, 65, 256})
        for (int allInf : {0, 1, -1})
            for (std::size_t len : {std::size_t(1), std::size_t(7), std::size_t(1000), std::size_t(20011)})
                runMerge<T>(tname, K, len, 0.05, 0.05, allInf, rng);
}

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    suite<float>("f32");
    suite<double>("f64");
    std::printf("TOTAL: %d pass, %d fail\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
