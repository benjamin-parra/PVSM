#pragma once

#include "pvsm/Version.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <numeric>
#include <ranges>
#include <span>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <hwy/aligned_allocator.h>
#include <hwy/base.h>
#include <hwy/cache_control.h>
#include <hwy/contrib/sort/vqsort.h>
#include <hwy/highway.h>

// kernel/ — the SIMD merge machinery (in-register primitives, per-block ops, and
// the merge loops). Included in dependency order; these headers do not #include
// each other (unity-build style — the order below is the contract).
#include "vmm/kernel/NoIfConversion.hpp"
#include "vmm/kernel/RSwap.hpp"
#include "vmm/kernel/OddWay8Branchy.hpp"
#include "vmm/kernel/Types.hpp"
#include "vmm/kernel/LeafOps.hpp"
#include "vmm/kernel/MergeCore.hpp"
// tree/ — the K-way merge tree built on the kernel: the 4-way node (its state,
// then its refill protocol), the power-of-4 Tree, and the binary-head DualTree
// that composes two of them.
#include "vmm/tree/MergerNode.hpp"
#include "vmm/tree/RefillProtocol.hpp"
#include "vmm/tree/Tree.hpp"
#include "vmm/tree/DualTree.hpp"
// Entry — merge (drive-all) + the streaming pipeline (Passthrough/select/MergeStream).
#include "vmm/Entry.hpp"

// ============================================================================
//  VMM — Vectorized Multiway Merge
// ============================================================================
// Merge any number of already-sorted runs into one sorted sequence. Inputs are
// passed as a `VMM::Runs<T>` (a vector of run spans); the merge is the CAPPED
// cached path, so the output is written contiguously with EXACTLY `total` items
// and zero overshoot, at any alignment.
// Not stable: equal keys from different runs come out in no particular order.
// For floats the output is a permutation of the inputs under ==, not bit for
// bit: when both -0.0 and +0.0 occur, zeros may change sign. Integer keys, and
// floats with a single zero sign, are reproduced bit-exact. Floats may hold
// ±inf; NaN is NOT supported (no total order: the result is undefined).
namespace VMM {

    // Internal aliases (kept local; callers never name the impl types directly).
    namespace detail {
        template <class T> using Tag = hwy::HWY_NAMESPACE::ScalableTag<T>;
        template <class T> using Run = hwy::HWY_NAMESPACE::vmm::detail::RunSpan<Tag<T>>;

        // Convert the public spans into the impl's RunSpan vector (read in place,
        // never copied). Kept internal so the public API stays free of impl types.
        template <class T>
        inline std::vector<Run<T>> toRunSpans(const std::vector<std::span<T>>& runs) {
            std::vector<Run<T>> out;
            out.reserve(runs.size());
            for (const std::span<T>& r : runs)
                out.push_back(Run<T>{ .begin = r.data(), .end = r.data() + r.size() });
            return out;
        }
    }

    // Public input type: a collection of already-sorted runs, each a half-open
    // [begin, end) span<T>. T DEDUCES from here, so VMM::merge / VMM::StreamW need no
    // explicit template argument. Run contents must be sorted ascending (no NaN);
    // they are read in place, never copied or mutated.
    template <class T>
    using Runs = std::vector<std::span<T>>;

    // Total item count across all runs.
    template <class T>
    inline std::size_t totalItems(const Runs<T>& runs) {
        std::size_t total = 0;
        for (const std::span<T>& r : runs) total += r.size();
        return total;
    }

    // merge — fire-and-forget: merge all runs and return the sorted result sized
    // EXACTLY to the total item count (no overshoot). Allocates the output for you.
    template <class T>
    inline std::vector<T> merge(const Runs<T>& runs) {
        namespace ms = hwy::HWY_NAMESPACE::vmm::detail;
        const detail::Tag<T> d;
        const std::size_t total = totalItems(runs);
        std::vector<T> out(total);
        if (total == 0) return out;
        ms::merge(d, detail::toRunSpans(runs), out.data());  // the cached + capped merge (exactly `total` items)
        return out;
    }

    // merge (overload) — merge all runs into the caller's buffer via the CAPPED
    // cached path. `output` must hold exactly `total` items (= VMM::totalItems(runs));
    // ANY alignment is fine (the capped store never overshoots into trailing memory).
    template <class T>
    inline void merge(const Runs<T>& runs, T* output) {
        namespace ms = hwy::HWY_NAMESPACE::vmm::detail;
        const detail::Tag<T> d;
        if (totalItems(runs) == 0) return;
        ms::merge(d, detail::toRunSpans(runs), output);  // the cached + capped merge (exactly `total` items)
    }

    // Streaming multiway merge. Wraps the impl's MergeStream so the merged
    // output is produced in chunks of at most `n` items per pull. Faithful to
    // MergeStream: concatenating every chunk yields exactly VMM::merge's result.
    //
    // Usage:
    //   VMM::Stream<T> s = VMM::StreamW(std::move(runs), chunk);
    //   while (s) { auto chunk = s.pull(dst); /* consume chunk == dst[0..size) */ }
    template <class T>
    struct Stream {
        using PullMerger = hwy::HWY_NAMESPACE::vmm::detail::MergeStream<detail::Tag<T>>;

        Stream(const Runs<T>& runs, std::size_t chunkSize)
            : pullMerger(detail::Tag<T>{}, detail::toRunSpans(runs)), chunk(chunkSize) {}

        // Pull the next chunk (up to the configured width) into `dst`, advancing the
        // stream. Returns a view over exactly what was written into `dst` (empty once
        // drained) -- the length travels with the data, no count to fetch separately.
        // The span is just {dst, n}, so it folds away at -O3: identical codegen to
        // returning the bare count, but self-describing at the call site.
        std::span<T> pull(T* dst) { return { dst, pullMerger.pull(dst, chunk) }; }

        // Total items the stream will produce overall.
        [[nodiscard]] std::size_t total() const noexcept { return pullMerger.total(); }
        // Items produced so far.
        [[nodiscard]] std::size_t produced() const noexcept { return pullMerger.produced(); }
        // True while more output remains (false once fully drained).
        [[nodiscard]] bool done() const noexcept { return pullMerger.done(); }
        explicit operator bool() const noexcept { return !pullMerger.done(); }

    private:
        PullMerger  pullMerger;
        std::size_t chunk;
    };

    // StreamW — build a streaming merger producing at most `n` items per `>>` pull.
    template <class T>
    inline Stream<T> StreamW(const Runs<T>& runs, std::size_t n) {
        return Stream<T>(runs, n);
    }

}  // namespace VMM
