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

    // Largest bucket count the auto entry (autoBucketCount) will choose. It fits
    // each block to ~cache size, but never picks more buckets than this. The merge
    // kernel itself has NO hard run-count limit; 512 covers <=512-way parallelism
    // on today's largest nodes. To go higher, raise this AND re-run the kernel
    // tests at the new range (beyond the validated range is untested, not limited).
    inline constexpr size_t MAX_AUTO_BUCKETS = 512;

    // Bucket count for the auto entry: size each block (and thus its per-bucket
    // merge working set) to a thread's share of L3, never fewer than the threads
    // OpenMP will run, capped at MAX_AUTO_BUCKETS.
    //
    // The block budget is l3Total / share, where `share` is how many threads
    // effectively contend for L3 — driven by memChannels() (Hardware.hpp), the one
    // thing cpuinfo can't read:
    //   * Bandwidth-RICH (many channels): each of the T threads gets its own
    //     l3Total/T, and shrinking blocks to fit it keeps the block sort
    //     cache-resident → B grows with N and T (more buckets than threads). This
    //     is the win measured on a 32-core / 8-channel Zen3 (~10-20% at 2^27-2^28).
    //   * Bandwidth-POOR (few channels, e.g. a 2-channel laptop): that win is
    //     masked by the memory wall, so blocks stay ~whole-L3 sized → B ≈ threads
    //     (the broad-flat optimum measured there).
    // `rich` maps channels → [0,1] (2→0, 8→1), calibrated on the two machines we
    // have (2-ch laptop, 8-ch Zen3 server); no Zen5 yet for a third point. At the
    // default 2 channels (and on any single-L3 part) this is byte-identical to the
    // previous block≈L3 policy. See docs/origami_scaling_analysis.md §Edge 4.
    template <typename T>
    inline size_t autoBucketCount(size_t size) {
        const size_t threads = static_cast<size_t>(omp_get_max_threads());
        const size_t nbytes  = size * sizeof(T);

        const double rich   = clamp((memChannels() - 2) / 6.0, 0.0, 1.0);
        const size_t share  = max<size_t>(1, static_cast<size_t>(threads * rich + 0.5));
        const size_t budget = max<size_t>(l3TotalBytes() / share, sizeof(T));  // bytes/block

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
    // (rounded up to a power of two) and dispatches to the pipeline above. `in` is
    // scratched; `out` holds exactly n.
    template <class T>
    void sort(T* in, T* out, std::size_t n) {
        const std::size_t want = internal::autoBucketCount<T>(n);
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
