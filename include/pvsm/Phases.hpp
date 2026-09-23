#pragma once

// ============================================================================
//  Phases — sample-sort phase primitives (named function objects)
// ============================================================================
// The data-parallel phases of the sample sort, each a named FUNCTION OBJECT (an
// `inline constexpr` instance of a small struct with a template operator(), not a
// free function) on purpose: an experiment can substitute or configure a phase
// from outside the API knowing only its contract, and `inline` gives every
// translation unit the same object. Data flows phase to phase with no shared
// state. The driver (PVSM.hpp) wires them, then merges each bucket's runs into
// the contiguous output.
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
// VQSort): the same swap-one-object contract as the phases, edited once and
// picked up at every base-sort site. makeArray is a declarative std::array helper.

namespace PVSM { namespace detail {

    namespace hn = hwy::HWY_NAMESPACE;
    namespace ms = hwy::HWY_NAMESPACE::vmm::detail;

    template<typename T>
    using Block = std::span<T>;

    template<typename T, std::size_t BUCKETS>
    using RunsForBucket = std::array<std::span<T>, BUCKETS>;

    // Compile-time bucket-count tag. Passed as an argument it makes BUCKETS
    // DEDUCIBLE (so blockSortPhase needs no .operator()<B>) while staying a
    // compile-time constant — makeArray<BUCKETS> and the per-bucket loops still
    // unroll/specialize on it exactly as with an explicit template argument.
    template <std::size_t BUCKETS>
    using Count = std::integral_constant<std::size_t, BUCKETS>;

    // array<R, N> from a generator f(i) — the declarative bridge ranges::to
    // cannot provide for std::array (no range constructor).
    template <std::size_t N, class F>
    auto makeArray(F&& f) {
        return [&]<std::size_t... I>(std::index_sequence<I...>) {
            return std::array{ f(I)... };
        }(std::make_index_sequence<N>{});
    }

    // baseSort — THE base-case primitive, one swappable object: 1-byte keys ->
    // counting sort, everything else -> VQSort. Edit here and every base-sort site
    // picks it up (block sort, pivot candidates, small-input short-circuit) — the
    // same swap-one-object contract as the phases. On [u]int8_t this both compiles
    // (VQSort has no 1-byte pointer overload) and stays fast.
    struct BaseSort {
        template <typename T>
        void operator()(T* p, std::size_t n) const {
            if constexpr (sizeof(T) == 1) countingSort1B<T>(p, n);
            else hwy::VQSort(p, n, hwy::SortAscending());
        }
    };
    inline constexpr BaseSort baseSort{};

    struct BlockSortPhase {
        template <std::size_t BUCKETS, typename T>
        std::array<Block<T>, BUCKETS> operator()(
            Count<BUCKETS>,
            T* start,
            std::size_t size
        ) const {

            // Quotient split: block i = [i*size/B, (i+1)*size/B). Balanced to ±1 and
            // never empty for size >= BUCKETS (the driver guarantees size >= BUCKETS²).
            auto blocks = makeArray<BUCKETS>([=](std::size_t i) -> Block<T> {
                return { start + i * size / BUCKETS,
                         (i + 1) * size / BUCKETS - i * size / BUCKETS };
            });

            #pragma omp parallel for schedule(static)
            for (std::int64_t i = 0; i < static_cast<std::int64_t>(BUCKETS); ++i) {
                auto block = blocks[static_cast<std::size_t>(i)];
                baseSort(block.data(), block.size());
            }

            return blocks;
        }
    };
    inline constexpr BlockSortPhase blockSortPhase{};

    struct PivotSelectionPhase {
        template <typename T, std::size_t BUCKETS>
        std::array<T, BUCKETS - 1> operator()(
            std::array<Block<T>, BUCKETS> blocks
        ) const {
            // Each sorted block contributes BUCKETS-1 quantiles to a contiguous pool,
            // BUCKETS×(BUCKETS-1); rows are sorted runs, &candidates[0][0] is flat.
            // Every block has >= BUCKETS items (driver bound), so stride >= 1 and
            // (BUCKETS-1)*stride < block.size() — the quantile index is always valid.
            const auto candidates = makeArray<BUCKETS>([&](std::size_t i) {
                const auto block  = blocks[i];
                const auto stride = block.size() / BUCKETS;
                return makeArray<BUCKETS - 1>([=](std::size_t j) { return block[(j + 1) * stride]; });
            });

            // Layer 1 — per-column median; non-decreasing in j ⇒ pivots stays sorted.
            const auto pivots = makeArray<BUCKETS - 1>([&](std::size_t j) {
                auto column = makeArray<BUCKETS>([&](std::size_t b) { return candidates[b][j]; });
                baseSort(column.data(), BUCKETS);
                return column[BUCKETS / 2];
            });

            // Layer 2 — balance guard. Row and pivots both sorted ⇒ one linear merge
            // per row (bucket only advances): O(BUCKETS) per row, O(BUCKETS²) total.
            std::array<std::uint32_t, BUCKETS> histogram{};
            for (const auto& row : candidates) {
                std::size_t bucket = 0;
                for (const T candidate : row) {
                    while (bucket + 1 < BUCKETS && pivots[bucket] < candidate) ++bucket;
                    ++histogram[bucket];
                }
            }

            // Fast path while the heaviest bucket stays within 8:5 (1.6×) of its fair
            // load (BUCKETS-1); integer ratio, exact value pending calibration.
            if (std::ranges::max(histogram) * 5 <= (BUCKETS - 1) * 8) return pivots;

            // Layer 3 — flat fallback: VQSort (zero-gather / countingSort for 1-byte
            // keys) the whole candidate pool, then take BUCKETS-1 equispaced ranks.
            // bit_cast the nested pool to a flat array (same layout, both trivially
            // copyable, equal size) so the sort walks ONE contiguous object — no
            // cross-subarray pointer arithmetic. Same single copy as before.
            auto flat = std::bit_cast<std::array<T, BUCKETS * (BUCKETS - 1)>>(candidates);
            baseSort(flat.data(), flat.size());
            return makeArray<BUCKETS - 1>([&](std::size_t j) { return flat[(j + 1) * (BUCKETS - 1)]; });
        }
    };
    inline constexpr PivotSelectionPhase pivotSelectionPhase{};

    struct PartitioningPhase {
        template <typename T, std::size_t BUCKETS>
        std::array<RunsForBucket<T, BUCKETS>, BUCKETS> operator()(
            std::array<Block<T>, BUCKETS> blocks,
            std::array<T, BUCKETS - 1> pivots
        ) const {

            std::array<RunsForBucket<T, BUCKETS>, BUCKETS> runs{};

            #pragma omp parallel for
            for (
                std::int64_t block_i = 0;
                block_i < static_cast<std::int64_t>(BUCKETS);
                ++block_i
            ) {
                auto block = blocks[static_cast<std::size_t>(block_i)];

                // Blocks are sorted: bucket boundaries are upper_bound positions.
                // The runs stay where they are — sub-spans of the original array.
                std::array<typename Block<T>::iterator, BUCKETS + 1> bounds{};
                bounds.front() = block.begin();
                bounds.back()  = block.end();

                for (std::size_t i = 0; i < BUCKETS - 1; ++i)
                    bounds[i + 1] = std::upper_bound(bounds[i], bounds.back(), pivots[i]);

                runs[static_cast<std::size_t>(block_i)] = makeArray<BUCKETS>(
                    [&](std::size_t i) { return std::span<T>{bounds[i], bounds[i + 1]}; });
            }

            return runs;
        }
    };
    inline constexpr PartitioningPhase partitioningPhase{};

    // bucketOffsetsPhase — where each bucket's sorted slice begins in the output.
    // Bucket i's size is the sum of its runs across all blocks; its offset is the
    // exclusive prefix sum of those sizes. Default layout is CONTIGUOUS — the
    // slices pack tightly, so `out` holds exactly n. Swap this object to pad or
    // align the slices (e.g. start each bucket on a cache line, 64/sizeof(T)
    // items); a padded layout needs the caller to size `out` for the gaps.
    //
    // The offsets stay a materialized array on purpose: the per-bucket merge is a
    // parallel loop that random-accesses offsets[bucket], so a lazy prefix-sum view
    // (there is no std::views scan anyway) would recompute O(BUCKETS) per bucket.
    // This runs once over BUCKETS counts, off the hot path.
    struct BucketOffsetsPhase {
        template <typename T, std::size_t BUCKETS>
        std::array<std::size_t, BUCKETS> operator()(
            const std::array<RunsForBucket<T, BUCKETS>, BUCKETS>& runs
        ) const {
            std::array<std::size_t, BUCKETS> offsets{};
            std::size_t acc = 0;
            for (std::size_t bucket = 0; bucket < BUCKETS; ++bucket) {
                offsets[bucket] = acc;                             // start of this bucket's slice
                for (std::size_t block = 0; block < BUCKETS; ++block)
                    acc += runs[block][bucket].size();             // its size = Σ runs over blocks
            }
            return offsets;
        }
    };
    inline constexpr BucketOffsetsPhase bucketOffsetsPhase{};

} }  // namespace PVSM::detail
