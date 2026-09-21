#pragma once

// ============================================================================
//  Phases — sample-sort phase primitives (configurable lambdas)
// ============================================================================
// The data-parallel phases of the sample sort, each a generic LAMBDA (a callable
// object, not a free function) on purpose: an experiment can substitute or
// configure a phase from outside the API knowing only its contract. Data flows
// phase to phase with no shared state. The driver (PVSM.hpp) wires them, then
// merges each bucket's runs into the contiguous output.
//
//   1. blockSortPhase<BUCKETS>(start, size) — split [start,size) into BUCKETS
//        balanced blocks, base-sort each in place; returns the block spans.
//   2. pivotSelectionPhase(blocks)          — BUCKETS-1 pivots from the per-block
//        quantile pool. Fast path: per-column medians (well balanced on i.i.d.
//        inputs). If a balance guard fires (a skewed / low-cardinality input left
//        one bucket too heavy), it falls back to equispaced ranks of the whole
//        flattened candidate pool.
//   3. partitioningPhase(blocks, pivots)    — ZERO-COPY: per sorted block, the
//        upper_bound bucket boundaries; runs[block][bucket] are sub-spans of the
//        original array (arbitrary, non-W-aligned sizes).
//   4. bucketOffsetsPhase(runs)             — where each bucket's slice begins in
//        the output: the exclusive prefix sum of the per-bucket sizes. Default is
//        a CONTIGUOUS layout (out holds exactly n); swap to pad/align the slices
//        (out then needs room for the padding). Runs once over BUCKETS counts.
//
// baseSort is the swappable base-case PRIMITIVE (1-byte -> counting sort, else
// VQSort): the same swap-one-lambda contract as the phases, edited once and
// picked up at every base-sort site. makeArray is a declarative std::array helper.

namespace PVSM { namespace internal {

    using namespace std;

    namespace hn = hwy::HWY_NAMESPACE;
    namespace ms = hwy::HWY_NAMESPACE::vmm::internal;

    template<typename T>
    using Block = span<T>;

    template<typename T, size_t BUCKETS>
    using RunsForBucket = array<span<T>, BUCKETS>;

    // Compile-time bucket-count tag. Passed as an argument it makes BUCKETS
    // DEDUCIBLE (so blockSortPhase needs no .operator()<B>) while staying a
    // compile-time constant — makeArray<BUCKETS> and the per-bucket loops still
    // unroll/specialize on it exactly as with an explicit template argument.
    template <size_t BUCKETS>
    using Count = integral_constant<size_t, BUCKETS>;

    // array<R, N> from a generator f(i) — the declarative bridge ranges::to
    // cannot provide for std::array (no range constructor).
    template <size_t N, class F>
    auto makeArray(F&& f) {
        return [&]<size_t... I>(index_sequence<I...>) {
            return array{ f(I)... };
        }(make_index_sequence<N>{});
    }

    // baseSort — THE base-case primitive, one swappable lambda: 1-byte keys ->
    // counting sort, everything else -> VQSort. Edit here and every base-sort site
    // picks it up (block sort, pivot candidates, small-input short-circuit) — the
    // same swap-one-lambda contract as the phases. On [u]int8_t this both compiles
    // (VQSort has no 1-byte pointer overload) and stays fast.
    inline auto baseSort = []<typename T>(T* p, size_t n) {
        if constexpr (sizeof(T) == 1) countingSort1B<T>(p, n);
        else hwy::VQSort(p, n, hwy::SortAscending());
    };

    inline auto blockSortPhase = []<size_t BUCKETS, typename T>(
        Count<BUCKETS>,
        T* start,
        size_t size
    ) -> array<Block<T>, BUCKETS> {

        // Quotient split: block i = [i*size/B, (i+1)*size/B). Balanced to ±1 and
        // never empty for size >= BUCKETS (the driver guarantees size >= BUCKETS²).
        auto blocks = makeArray<BUCKETS>([=](size_t i) -> Block<T> {
            return { start + i * size / BUCKETS,
                     (i + 1) * size / BUCKETS - i * size / BUCKETS };
        });

        #pragma omp parallel for schedule(static)
        for (int64_t i = 0; i < static_cast<int64_t>(BUCKETS); ++i) {
            auto block = blocks[static_cast<size_t>(i)];
            baseSort(block.data(), block.size());
        }

        return blocks;
    };

    inline auto pivotSelectionPhase = []<typename T, size_t BUCKETS>(
        array<Block<T>, BUCKETS> blocks
    ) -> array<T, BUCKETS - 1> {
        // Each sorted block contributes BUCKETS-1 quantiles to a contiguous pool,
        // BUCKETS×(BUCKETS-1); rows are sorted runs, &candidates[0][0] is flat.
        // Every block has >= BUCKETS items (driver bound), so stride >= 1 and
        // (BUCKETS-1)*stride < block.size() — the quantile index is always valid.
        const auto candidates = makeArray<BUCKETS>([&](size_t i) {
            const auto block  = blocks[i];
            const auto stride = block.size() / BUCKETS;
            return makeArray<BUCKETS - 1>([=](size_t j) { return block[(j + 1) * stride]; });
        });

        // Layer 1 — per-column median; non-decreasing in j ⇒ pivots stays sorted.
        const auto pivots = makeArray<BUCKETS - 1>([&](size_t j) {
            auto column = makeArray<BUCKETS>([&](size_t b) { return candidates[b][j]; });
            baseSort(column.data(), BUCKETS);
            return column[BUCKETS / 2];
        });

        // Layer 2 — balance guard. Row and pivots both sorted ⇒ one linear merge
        // per row (bucket only advances): O(BUCKETS) per row, O(BUCKETS²) total.
        array<uint32_t, BUCKETS> histogram{};
        for (const auto& row : candidates) {
            size_t bucket = 0;
            for (const T candidate : row) {
                while (bucket + 1 < BUCKETS && pivots[bucket] < candidate) ++bucket;
                ++histogram[bucket];
            }
        }

        // Fast path while the heaviest bucket stays within 8:5 (1.6×) of its fair
        // load (BUCKETS-1); integer ratio, exact value pending calibration.
        if (ranges::max(histogram) * 5 <= (BUCKETS - 1) * 8) return pivots;

        // Layer 3 — flat fallback: VQSort (zero-gather / countingSort for 1-byte
        // keys) the whole candidate pool, then take BUCKETS-1 equispaced ranks.
        // bit_cast the nested pool to a flat array (same layout, both trivially
        // copyable, equal size) so the sort walks ONE contiguous object — no
        // cross-subarray pointer arithmetic. Same single copy as before.
        auto flat = bit_cast<array<T, BUCKETS * (BUCKETS - 1)>>(candidates);
        baseSort(flat.data(), flat.size());
        return makeArray<BUCKETS - 1>([&](size_t j) { return flat[(j + 1) * (BUCKETS - 1)]; });
    };

    inline auto partitioningPhase = []<typename T, size_t BUCKETS>(
        array<Block<T>, BUCKETS> blocks,
        array<T, BUCKETS - 1> pivots
    ) -> array<RunsForBucket<T, BUCKETS>, BUCKETS> {

        array<RunsForBucket<T, BUCKETS>, BUCKETS> runs{};

        #pragma omp parallel for
        for (
            int64_t block_i = 0;
            block_i < static_cast<int64_t>(BUCKETS);
            ++block_i
        ) {
            auto block = blocks[static_cast<size_t>(block_i)];

            // Blocks are sorted: bucket boundaries are upper_bound positions.
            // The runs stay where they are — sub-spans of the original array.
            array<typename Block<T>::iterator, BUCKETS + 1> bounds{};
            bounds.front() = block.begin();
            bounds.back()  = block.end();

            for (size_t i = 0; i < BUCKETS - 1; ++i)
                bounds[i + 1] = upper_bound(bounds[i], bounds.back(), pivots[i]);

            runs[static_cast<size_t>(block_i)] = makeArray<BUCKETS>(
                [&](size_t i) { return span<T>{bounds[i], bounds[i + 1]}; });
        }

        return runs;
    };

    // bucketOffsetsPhase — where each bucket's sorted slice begins in the output.
    // Bucket i's size is the sum of its runs across all blocks; its offset is the
    // exclusive prefix sum of those sizes. Default layout is CONTIGUOUS — the
    // slices pack tightly, so `out` holds exactly n. Swap this lambda to pad or
    // align the slices (e.g. start each bucket on a cache line, 64/sizeof(T)
    // items); a padded layout needs the caller to size `out` for the gaps.
    //
    // The offsets stay a materialized array on purpose: the per-bucket merge is a
    // parallel loop that random-accesses offsets[bucket], so a lazy prefix-sum view
    // (there is no std::views scan anyway) would recompute O(BUCKETS) per bucket.
    // This runs once over BUCKETS counts, off the hot path.
    inline auto bucketOffsetsPhase = []<typename T, size_t BUCKETS>(
        const array<RunsForBucket<T, BUCKETS>, BUCKETS>& runs
    ) -> array<size_t, BUCKETS> {
        array<size_t, BUCKETS> offsets{};
        size_t acc = 0;
        for (size_t bucket = 0; bucket < BUCKETS; ++bucket) {
            offsets[bucket] = acc;                             // start of this bucket's slice
            for (size_t block = 0; block < BUCKETS; ++block)
                acc += runs[block][bucket].size();             // its size = Σ runs over blocks
        }
        return offsets;
    };

} }  // namespace PVSM::internal
