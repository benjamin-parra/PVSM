#pragma once

#include "pvsm/Version.hpp"
#include "VMM.hpp"

#include "pvsm/Hardware.hpp"
#include "pvsm/Parallel.hpp"
#include "pvsm/Profile.hpp"
#include "pvsm/CountingSort.hpp"
#include "pvsm/Phases.hpp"

// ============================================================================
//  PVSM — Parallel Vectorized Sample-Merge
// ============================================================================
// The out-of-place sample-merge sort: cached stores straight into a contiguous
// output slice, NO non-temporal stores, NO padded pool, NO copyback.
//
// PVSM::sort IS the pipeline: it calls the four phase objects (pvsm/Phases.hpp)
// in order, then merges each bucket's runs into `out` with the capped (masked-
// store) merge. The phases are NAMED, isolated function objects — not inlined here
// and not passed as parameters — precisely so a phase can be swapped cleanly in ONE
// place when experimenting (edit the object; the pipeline picks it up). Count<B>
// keeps B a compile-time constant, so makeArray and the per-bucket loops still
// fully unroll.
//
// CONTRACT (all forms):
//   * `in` is SCRATCHED — the block-sort phase sorts the blocks IN PLACE inside
//     `in`, mutating it. The sorted result is written to `out`.
//   * `out` holds EXACTLY `n` items; ANY alignment (the capped merge never
//     overshoots).
//   * Keys: u8/i8 .. u64/i64, f32/f64. Floats may hold ±inf; NaN is NOT supported
//     (no total order: with a NaN in `in` the result is undefined). Not stable, and
//     for floats `out` is a permutation of `in` under ==, not bit for bit: when both
//     -0.0 and +0.0 occur, zeros may change sign (the -0.0/+0.0 counts may change).
//     Integer keys, and floats with a single zero sign, come out bit-exact.
//   * STACK: sort<B> keeps its B x B tables (the runs table, the pivot candidates)
//     on the CALLING thread's stack: ~2.1 MB for sort<256, int64_t>, ~8.4 MB for
//     sort<512, int64_t> — more than the default 8 MB main-thread stack on Linux,
//     and far more than a typical secondary or OpenMP worker thread gets. The auto
//     entry never picks more than 256 (detail::MAX_AUTO_BUCKETS); call an explicit
//     sort<512> only from a thread with a large enough stack.

namespace PVSM {

    // sort<B>(in, out, n) — THE pipeline. B is the bucket count (power of two). Calls
    // the phase objects (pvsm/Phases.hpp) in order, then the capped per-bucket merge.
    // `in` is scratched; `out` holds exactly n.
    template <std::size_t B, class T>
    void sort(T* in, T* out, std::size_t n) {
        namespace hn = hwy::HWY_NAMESPACE;
        namespace ms = hwy::HWY_NAMESPACE::vmm::detail;

        if (n < B * B) {
            detail::baseSort(in, n);
            std::memcpy(out, in, n * sizeof(T));
            return;
        }
        const hn::ScalableTag<T> d;

        // Pipeline: call the phase objects in order. Count<B> keeps B a compile-time
        // constant, deducible, so no .operator()<B> at the seam.
        auto blocks = detail::blockSortPhase(detail::Count<B>{}, in, n);  // sorts `in` in place
        auto pivots = detail::pivotSelectionPhase(blocks);
        auto runs   = detail::partitioningPhase(blocks, pivots);          // sub-spans of `in`

        auto offsets = detail::bucketOffsetsPhase(runs);   // where each bucket's slice starts

        // One capped cached merge per bucket, straight into its contiguous slot of
        // `out` (the masked final store never overshoots — clean seam, no repair).
        detail::parallelFor<detail::Schedule::Dynamic>(detail::Count<B>{},
                                                       [&](std::size_t b) __attribute__((always_inline)) {
            std::vector<ms::RunSpan<hn::ScalableTag<T>>> spans(B);
            for (std::size_t blk = 0; blk < B; ++blk) {
                const auto run = runs[blk][b];
                spans[blk] = { run.data(), run.data() + run.size() };
            }
            ms::merge(d, std::move(spans),          // the cached + capped merge (exactly the bucket's items)
                      out + offsets[b]);
        });
    }

    // sort(in, out, n) — auto bucket count. Picks B from the Profile
    // (Profile::bucketsFor: a pinned B or the auto rule; see pvsm/Profile.hpp — the
    // first call resolves the Profile lazily if init() was not called) and dispatches
    // to the pipeline above; B = 1 means base sort + copy, no merge. `in` is
    // scratched; `out` holds exactly n.
    template <class T>
    void sort(T* in, T* out, std::size_t n) {
        const std::size_t buckets = detail::activeProfile().bucketsFor<T>(n);
        if (buckets <= 1) {
            detail::baseSort(in, n);
            std::memcpy(out, in, n * sizeof(T));
            return;
        }
        // Dispatch to the power of two bucketsFor returned (2..MAX_AUTO_BUCKETS).
        [&]<std::size_t... I>(std::index_sequence<I...>) {
            (void)(... || ((std::size_t{2} << I) == buckets
                           ? (sort<(std::size_t{2} << I)>(in, out, n), true)
                           : false));
        }(std::make_index_sequence<std::bit_width(detail::MAX_AUTO_BUCKETS) - 1>{});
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
