#pragma once

#include "VMM.hpp"

#include "pvsm/Hardware.hpp"
#include "pvsm/CountingSort.hpp"
#include "pvsm/Phases.hpp"

// ============================================================================
//  PVSM — Parallel Vectorized Sample-Merge
// ============================================================================
// The out-of-place sample-merge sort: cached stores straight into a contiguous
// output slice, NO non-temporal stores, NO padded pool, NO copyback.
//
// PVSM::sort IS the pipeline: it calls the four phase lambdas (pvsm/Phases.hpp)
// in order, then merges each bucket's runs into `out` with the capped (masked-
// store) merge. The phases are NAMED, isolated lambdas — not inlined here and not
// passed as parameters — precisely so a phase can be swapped cleanly in ONE place
// when experimenting (edit the lambda; the pipeline picks it up). Count<B> keeps B
// a compile-time constant, so makeArray and the per-bucket loops still fully unroll.
//
// CONTRACT (all forms):
//   * `in` is SCRATCHED — the block-sort phase sorts the blocks IN PLACE inside
//     `in`, mutating it. The sorted result is written to `out`.
//   * `out` holds EXACTLY `n` items; ANY alignment (the capped merge never
//     overshoots).

namespace PVSM { namespace internal {

    using namespace std;

    // Largest bucket count the auto entry (autoBucketCount) will choose. The merge
    // kernel itself has NO hard run-count limit, but sort<B> keeps a B x B run table
    // on the calling thread's stack: sort<512, int64_t> needs ~8.4 MB, more than the
    // default 8 MB main-thread stack (it segfaults), sort<256, int64_t> ~2.1 MB. In the
    // full B sweep 512 was never the best B (10-11% behind 256 where it was reachable),
    // so the auto path stops at 256. Explicit sort<512> still needs a larger stack.
    inline constexpr size_t MAX_AUTO_BUCKETS = 256;

    // Bucket count for the auto entry (B is parallelism; oversplitting only pays when it
    // keeps the per-thread block sort cache-resident). Measured on a 2-ch 6c/12t Zen3, a
    // 32-core 8-ch Zen3 and a 64-core 12-ch Zen4 (tools/oracle.cpp, full B sweeps):
    //   * 1 thread: 1 — no merge (base sort + copy was 9-21% faster than any B >= 2).
    //   * Balance: the block sort is a static schedule of B blocks over T threads, so B
    //     is the smallest power of two >= max(4, T) whose rounds are within 1/8 of even
    //     (T=6 -> 16, T=12 -> 32; B = 8 blocks on 6 threads cost 25-60%).
    //   * T > 2: blocks of ~2x a thread's share of its L3 — share = L3 / (threads on
    //     that L3), threads = min(T, logical processors per L3) — never fewer buckets
    //     than the balance term. Two threads do not saturate memory: bigger blocks win.
    // Worst loss vs the per-point best B: 8.4% / 4.8% / 1.5% on the three machines. No
    // memory-channel input: the per-thread L3 share already captures it.
    template <typename T>
    inline size_t autoBucketCount(size_t size) {
        const size_t threads = static_cast<size_t>(omp_get_max_threads());
        if (threads <= 1) return 1;

        size_t buckets = bit_ceil(max<size_t>(4, threads));
        while ((buckets + threads - 1) / threads * threads * 8 > buckets * 9) buckets *= 2;

        if (threads > 2) {
            const size_t onL3   = min(threads, l3Sharers());
            const size_t budget = max<size_t>(2 * l3Bytes() / onL3, sizeof(T));  // bytes/block
            buckets = max(buckets, (size * sizeof(T) + budget - 1) / budget);
        }
        return min(buckets, MAX_AUTO_BUCKETS);
    }

} }  // namespace PVSM::internal

namespace PVSM {

    // sort<B>(in, out, n) — THE pipeline. B is the bucket count (power of two). Calls
    // the phase lambdas (pvsm/Phases.hpp) in order, then the capped per-bucket merge.
    // `in` is scratched; `out` holds exactly n.
    template <std::size_t B, class T>
    void sort(T* in, T* out, std::size_t n) {
        using namespace std;
        namespace hn = hwy::HWY_NAMESPACE;
        namespace ms = hwy::HWY_NAMESPACE::vmm::internal;

        if (n < B * B) {
            internal::baseSort(in, n);
            memcpy(out, in, n * sizeof(T));
            return;
        }
        const hn::ScalableTag<T> d;

        // Pipeline: call the phase lambdas in order. Count<B> keeps B a compile-time
        // constant, deducible, so no .operator()<B> at the seam.
        auto blocks = internal::blockSortPhase(internal::Count<B>{}, in, n);  // sorts `in` in place
        auto pivots = internal::pivotSelectionPhase(blocks);
        auto runs   = internal::partitioningPhase(blocks, pivots);          // sub-spans of `in`

        auto offsets = internal::bucketOffsetsPhase(runs);   // where each bucket's slice starts

        // One capped cached merge per bucket, straight into its contiguous slot of
        // `out` (the masked final store never overshoots — clean seam, no repair).
        #pragma omp parallel for schedule(dynamic)
        for (int64_t b = 0; b < static_cast<int64_t>(B); ++b) {
            vector<ms::RunSpan<hn::ScalableTag<T>>> spans(B);
            for (std::size_t blk = 0; blk < B; ++blk) {
                const auto run = runs[blk][static_cast<std::size_t>(b)];
                spans[blk] = { run.data(), run.data() + run.size() };
            }
            ms::merge(d, move(spans),               // default flags = cached + capped
                      out + offsets[static_cast<std::size_t>(b)]);
        }
    }

    // sort(in, out, n) — auto bucket count. Picks B via internal::autoBucketCount
    // (rounded up to a power of two) and dispatches to the pipeline above; B = 1 means
    // base sort + copy, no merge. `in` is scratched; `out` holds exactly n.
    template <class T>
    void sort(T* in, T* out, std::size_t n) {
        const std::size_t want = internal::autoBucketCount<T>(n);
        if (want <= 1) {
            internal::baseSort(in, n);
            std::memcpy(out, in, n * sizeof(T));
            return;
        }
        // Dispatch to the smallest power of two >= want.
        [&]<std::size_t... I>(std::index_sequence<I...>) {
            (void)(... || ((std::size_t{2} << I) >= want
                           ? (sort<(std::size_t{2} << I)>(in, out, n), true)
                           : false));
        }(std::make_index_sequence<std::bit_width(internal::MAX_AUTO_BUCKETS) - 1>{});
    }

    // sort<B>(in, n) -> vector — convenience (standard phases): allocate the
    // output, sort into it, return it. `in` is STILL SCRATCHED.
    template <std::size_t B, class T>
    [[nodiscard]] inline std::vector<T> sort(T* in, std::size_t n) {
        std::vector<T> out(n);
        sort<B>(in, out.data(), n);
        return out;
    }

    // sort(in, n) -> vector — auto-B convenience (standard phases). `in` scratched.
    template <class T>
    [[nodiscard]] inline std::vector<T> sort(T* in, std::size_t n) {
        std::vector<T> out(n);
        sort(in, out.data(), n);
        return out;
    }

}  // namespace PVSM
