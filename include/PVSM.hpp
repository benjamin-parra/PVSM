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

    // Bucket count for the auto entry. Oversplitting (B > threads) buys no
    // parallelism; it only pays where it keeps the block sort cache-resident while the
    // threads saturate DRAM, which only a bandwidth-rich machine can exploit. So:
    //   * 1 thread: 1 — no merge at all (base sort + copy); any B-way merge only adds
    //     work (base sort + copy was 9-21% faster than the best B at 1 thread).
    //   * Bandwidth-POOR (memChannels() <= 2, the default): B = threads.
    //   * Bandwidth-RICH (memChannels() > 2): blocks of ~L3/4 (8 MB on a 32 MB-CCD
    //     Zen3/Zen4), never fewer buckets than threads: max(T, n*sizeof(T) / (L3/4)).
    // Capped at MAX_AUTO_BUCKETS. Fitted to a full B sweep (tools/oracle.cpp) on a
    // 32-core/8-ch Zen3 and a 64-core/12-ch Zen4 (worst loss vs the per-point best B:
    // 4% / 0.6%); see tools/probe_results/A-REPORT.md and docs/05-choosing-B.md.
    template <typename T>
    inline size_t autoBucketCount(size_t size) {
        const size_t threads = static_cast<size_t>(omp_get_max_threads());
        if (threads <= 1) return 1;
        if (memChannels() <= 2) return min(threads, MAX_AUTO_BUCKETS);

        const size_t nbytes = size * sizeof(T);
        const size_t budget = max<size_t>(l3Bytes() / 4, sizeof(T));  // bytes/block
        return min(max<size_t>(threads, (nbytes + budget - 1) / budget),
                   MAX_AUTO_BUCKETS);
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
