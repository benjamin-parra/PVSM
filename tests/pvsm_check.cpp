// pvsm_check.cpp — fresh correctness harness for the PUBLIC PVSM/VMM API
// (PVSM.hpp / VMM.hpp). Replaces the old capcheck.cpp (which poked the impl kernel
// directly). Two layers, all on uint32_t:
//
//   LAYER A — merge correctness (the sharp test). For run-counts K in
//     {1,2,3,5,8,16,17,33,64,65,100,128,200,256} — full WAY 4/16/64/256 trees,
//     partial ones (e.g. 33 -> WAY 64, 200 -> WAY 256) and DualTrees (e.g. 17 ->
//     WAY 16 halves, 65/100/128 -> WAY 64 halves) — and run SHAPES (balanced / tiny /
//     skew / empty-mix / all-equal) at totals landing on W-alignment edges, build
//     K independently-sorted runs in a backing buffer and:
//       (1) VMM::merge into a dest whose tail past `total` holds a CANARY; verify the
//           prefix == std::sort(concatenation) AND the canary tail is INTACT (zero
//           overshoot — VMM::merge is the capped path, must not write past total).
//       (2) VMM::merge (returned vector) equals the reference.
//       (3) VMM::StreamW concatenated chunks equal the reference.
//
//   LAYER B — sort end-to-end. For B in {auto,2,4,16,64,256} and n small->large:
//     PVSM::sort(in,out,n) and PVSM::sort(in,n)->vector vs std::sort — full
//     permutation equality (std::equal against the sorted reference) + a canary tail
//     on `out` to confirm zero overshoot. (B=2 exercised a now-fixed overshoot bug.)
//
// Layer A runs single-threaded (deterministic). Layer B runs single-threaded AND is
// repeated under 8 threads to stress the parallel seam.
//
// Build:  g++ -O3 -march=native -fpermissive -w -std=c++23 pvsm_check.cpp \
//             -lhwy_contrib -lhwy -fopenmp -o pvsm_check
// ASan :  g++ -O1 -g -fsanitize=address -march=native -fpermissive -w -std=c++23 \
//             pvsm_check.cpp -lhwy_contrib -lhwy -fopenmp -o pvsm_check_asan
//         ASAN_OPTIONS=detect_leaks=0 ./pvsm_check_asan
#include "PVSM.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <random>
#include <span>
#include <vector>

#include <omp.h>

using T = std::uint32_t;

// W (= SIMD lane count for u32) drives the alignment edges Layer A probes. Read it
// from the public-API-adjacent tag so the edges track the build's actual vector.
namespace hn = hwy::HWY_NAMESPACE;
static const hn::ScalableTag<T> g_d;
static const std::size_t W = hn::Lanes(g_d);

static const T CANARY = 0xCAFEBABEu;

static long long g_pass = 0, g_fail = 0;

static void ok(bool cond, const char* fmt, std::size_t a = 0, std::size_t b = 0,
               std::size_t c = 0) {
    if (cond) { ++g_pass; return; }
    ++g_fail;
    std::printf("  FAIL: ");
    std::printf(fmt, a, b, c);
    std::printf("\n");
}

// ============================================================================
//  LAYER A — VMM merge correctness + zero-overshoot canary
// ============================================================================

// Build K sorted runs of the given sizes inside one backing buffer, return the
// spans + the sorted reference of the concatenation.
struct BuiltRuns {
    std::vector<T>               backing;   // owns the run data
    std::vector<std::span<T>>    spans;     // VMM::Runs<T>
    std::vector<T>               reference; // std::sort(concatenation)
    std::size_t                  total = 0;
};

static BuiltRuns buildRuns(const std::vector<std::size_t>& sizes, std::uint64_t seed,
                           bool allEqual) {
    BuiltRuns br;
    for (auto s : sizes) br.total += s;

    // +1 guard element so empty trailing runs still get a valid (begin==end) ptr
    // inside the buffer; never read.
    br.backing.assign(br.total + 1, 0u);
    br.spans.resize(sizes.size());
    br.reference.reserve(br.total);

    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<T> dist(0, 0xFFFFFFFEu);  // leave MAX free

    std::size_t pos = 0;
    for (std::size_t i = 0; i < sizes.size(); ++i) {
        T* base = br.backing.data() + pos;
        for (std::size_t j = 0; j < sizes[i]; ++j) {
            T v = allEqual ? 7u : dist(rng);
            base[j] = v;
            br.reference.push_back(v);
        }
        std::sort(base, base + sizes[i]);          // each run sorted ascending
        br.spans[i] = std::span<T>(base, sizes[i]);
        pos += sizes[i];
    }
    std::sort(br.reference.begin(), br.reference.end());
    return br;
}

static void caseMerge(const char* tag, const std::vector<std::size_t>& sizes,
                      std::uint64_t seed, bool allEqual = false) {
    BuiltRuns br = buildRuns(sizes, seed, allEqual);
    const std::size_t total = br.total;
    const std::size_t K = sizes.size();

    // (1) VMM::merge into a caller buffer with a canary tail past `total`.
    {
        const std::size_t cap = total + 4 * W + 64;   // generous tail to catch overshoot
        std::vector<T> dest(cap, CANARY);
        VMM::merge(br.spans, dest.data());

        bool prefixOk = std::equal(br.reference.begin(), br.reference.end(), dest.begin());
        std::size_t firstBad = 0;
        if (!prefixOk)
            for (std::size_t i = 0; i < total; ++i)
                if (dest[i] != br.reference[i]) { firstBad = i; break; }

        bool canaryOk = true;
        std::size_t firstClobber = 0;
        for (std::size_t i = total; i < cap; ++i)
            if (dest[i] != CANARY) { canaryOk = false; firstClobber = i; break; }

        if (prefixOk && canaryOk) ++g_pass;
        else {
            ++g_fail;
            std::printf("  FAIL [Merge %s] K=%zu total=%zu (mod W=%zu)\n",
                        tag, K, total, total % W);
            if (!prefixOk)
                std::printf("       prefix wrong at i=%zu: got %u want %u\n",
                            firstBad, dest[firstBad], br.reference[firstBad]);
            if (!canaryOk)
                std::printf("       OVERSHOOT: canary clobbered at total+%zu (got %u)\n",
                            firstClobber - total, dest[firstClobber]);
        }
    }

    // (2) VMM::merge (returns a vector sized exactly `total`).
    {
        std::vector<T> got = VMM::merge(br.spans);
        bool sz = (got.size() == total);
        bool eq = sz && std::equal(br.reference.begin(), br.reference.end(), got.begin());
        if (sz && eq) ++g_pass;
        else { ++g_fail; std::printf("  FAIL [merge %s] K=%zu total=%zu size=%zu\n",
                                     tag, K, total, got.size()); }
    }

    // (3) VMM::StreamW — concatenated chunks must equal the reference.
    {
        const std::size_t chunk = (W * 3) + 1;   // not a divisor of total: partial pulls
        VMM::Stream<T> s = VMM::StreamW(br.spans, chunk);
        std::vector<T> collected;
        collected.reserve(total);
        std::vector<T> buf(chunk == 0 ? 1 : chunk);
        std::size_t guard = 0, guardMax = total / (chunk ? chunk : 1) + 16;
        bool terminated = true;
        while (s) {
            const std::span<T> chunk = s.pull(buf.data());
            if (chunk.empty()) break;
            collected.insert(collected.end(), chunk.begin(), chunk.end());
            if (++guard > guardMax) { terminated = false; break; }
        }
        bool sz = (collected.size() == total);
        bool eq = sz && std::equal(br.reference.begin(), br.reference.end(), collected.begin());
        if (terminated && sz && eq) ++g_pass;
        else { ++g_fail; std::printf("  FAIL [StreamW %s] K=%zu total=%zu got=%zu%s\n",
                                     tag, K, total, collected.size(),
                                     terminated ? "" : " (no termination)"); }
    }
}

// Run-size shape builders.
static std::vector<std::size_t> balanced(std::size_t K, std::size_t total) {
    std::vector<std::size_t> v(K, total / K);
    for (std::size_t i = 0; i < total % K; ++i) ++v[i];
    return v;
}
static std::vector<std::size_t> tiny(std::size_t K) { return std::vector<std::size_t>(K, 1); }
static std::vector<std::size_t> skew(std::size_t K, std::size_t big) {
    std::vector<std::size_t> v(K, 1); v[K / 2] = big; return v;
}
static std::vector<std::size_t> emptymix(std::size_t K, std::size_t each) {
    std::vector<std::size_t> v(K, each);
    for (std::size_t i = 0; i < K; i += 3) v[i] = 0;   // ~1/3 empty
    return v;
}

static void layerA() {
    std::printf("== LAYER A: VMM merge correctness + zero-overshoot canary (W=%zu) ==\n", W);
    const long long before = g_fail;
    const std::size_t Ks[] = {1, 2, 3, 5, 8, 16, 17, 33, 64, 65, 100, 128, 200, 256};
    std::uint64_t seed = 0x9E3779B9u;

    for (std::size_t K : Ks) {
        // balanced i.i.d., totals at W-alignment edges across several scales.
        for (std::size_t base : {K * 1, K * 4, K * 17, K * 200, K * 1500}) {
            for (long delta : {0L, 1L, -1L, (long)(W / 2), (long)(W - 1)}) {
                long t = (long)base + delta;
                if (t < (long)K) continue;             // need >=1 per run on average
                caseMerge("balanced", balanced(K, (std::size_t)t), seed++);
            }
        }
        caseMerge("tiny",     tiny(K),                  seed++);  // every run 1 elem
        if (K >= 2) caseMerge("skew", skew(K, 5000),    seed++);  // one big, rest 1
        caseMerge("emptymix", emptymix(K, 37),          seed++);  // ~1/3 empty runs
        caseMerge("all-equal", balanced(K, K * 50),     seed++, /*allEqual=*/true);
    }
    std::printf("   A: %lld pass, %lld fail\n", g_pass, g_fail - before);
}

// ============================================================================
//  LAYER B — PVSM::sort end-to-end vs std::sort + zero-overshoot canary
// ============================================================================

// B==0 means "auto" (PVSM::sort with no explicit bucket count).
template <std::size_t B>
static void endToEnd(std::size_t n) {
    std::vector<T> orig(n);
    std::mt19937_64 rng(0xC0FFEEull + n + (B << 20));
    std::uniform_int_distribution<T> dist(0, 0xFFFFFFFEu);
    for (auto& x : orig) x = dist(rng);

    std::vector<T> ref(orig);
    std::sort(ref.begin(), ref.end());

    const char* tag = (B == 0) ? "auto" : "B";

    // (1) PVSM::sort(in, out, n) into a canary-tailed `out` (zero-overshoot check).
    {
        std::vector<T> in(orig);                         // scratched by the sort
        const std::size_t cap = n + 4 * W + 64;
        std::vector<T> out(cap, CANARY);
        if constexpr (B == 0) PVSM::sort(in.data(), out.data(), n);
        else                  PVSM::sort<B>(in.data(), out.data(), n);

        bool perm = std::equal(ref.begin(), ref.end(), out.begin());
        bool canaryOk = true; std::size_t firstClobber = 0;
        for (std::size_t i = n; i < cap; ++i)
            if (out[i] != CANARY) { canaryOk = false; firstClobber = i; break; }

        if (perm && canaryOk) ++g_pass;
        else {
            ++g_fail;
            std::printf("  FAIL [sort(in,out,n) %s=%zu n=%zu]%s%s\n",
                        tag, (std::size_t)B, n,
                        perm ? "" : " not a permutation",
                        canaryOk ? "" : " OVERSHOOT");
            if (!canaryOk)
                std::printf("       canary clobbered at n+%zu (got %u)\n",
                            firstClobber - n, out[firstClobber]);
        }
    }

    // (2) PVSM::sort(in, n) -> vector convenience form.
    {
        std::vector<T> in(orig);                         // scratched
        std::vector<T> out = (B == 0) ? PVSM::sort(in.data(), n)
                                      : PVSM::sort<(B == 0 ? 2 : B)>(in.data(), n);
        bool sz = (out.size() == n);
        bool perm = sz && std::equal(ref.begin(), ref.end(), out.begin());
        if (sz && perm) ++g_pass;
        else { ++g_fail; std::printf("  FAIL [sort(in,n)->vec %s=%zu n=%zu] size=%zu%s\n",
                                     tag, (std::size_t)B, n, out.size(),
                                     perm ? "" : " not a permutation"); }
    }
}

static void layerB(int threads) {
    omp_set_num_threads(threads);
    std::printf("== LAYER B: PVSM::sort vs std::sort + canary (%d thread%s) ==\n",
                threads, threads == 1 ? "" : "s");
    const long long before = g_fail;

    // n spanning the crossover (tiny buckets ~ B^2) up to large. Each B family runs
    // across the whole n range; auto-B (B=0) picks its own bucket count per n.
    const std::size_t ns[] = {256u, 4096u, 65536u, (1u << 20)};
    for (std::size_t n : ns) {
        endToEnd<0>(n);     // auto
        endToEnd<2>(n);     // B=2 — exercised a now-fixed overshoot bug
        endToEnd<4>(n);
        endToEnd<16>(n);
        endToEnd<64>(n);
        endToEnd<256>(n);
    }
    std::printf("   B: %lld new fail\n", g_fail - before);
}

int main() {
    std::printf("=== pvsm_check : public PVSM/VMM correctness ===\n");

    omp_set_num_threads(1);   // Layer A: deterministic single merge
    layerA();

    layerB(1);   // single-threaded determinism
    layerB(8);   // stress the parallel seam

    std::printf("\nTOTAL: %lld pass, %lld fail\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
