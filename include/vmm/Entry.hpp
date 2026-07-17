#pragma once

// ============================================================================
//  Entry — merge (drive-all) + the streaming pipeline (Passthrough/select/MergeStream)
// ============================================================================
// The two ways to consume a merge: `merge` drives to completion straight into
// the caller's buffer (cached + capped); `MergeStream` is the pull-based
// chunked producer. Both share the same run-count dispatch. Same
// no-if-conversion pin as LeafOps.hpp.

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC push_options
#pragma GCC optimize("no-if-conversion", "no-if-conversion2")
#endif

HWY_BEFORE_NAMESPACE();
namespace hwy {
namespace HWY_NAMESPACE {

namespace vmm::internal {

namespace hn = hwy::HWY_NAMESPACE;

// useDualTree — THE odd/even split, made at the ENTRY (not on the tree: the
// tree is 4-way and nothing else). A DualTree pays off exactly when the run
// count's power-of-two ceiling is an ODD exponent (8/32/128-way): padding up to
// the next power of four (16/64/256) would spend a whole extra 4-ary merge level
// on empty leaves, where a binary head over two power-of-4 halves spends one
// cheaper binary level instead. Both halves must carry data (an empty half could
// not seed the head's carry); WAY=2 has no power-of-4 half and stays a plain Tree.
template <class D>
HWY_INLINE bool useDualTree(const std::vector<RunSpan<D>>& runs) {
    const size_t n = runs.size();
    const unsigned ceilLog2 = static_cast<unsigned>(std::bit_width(std::bit_ceil(n))) - 1;
    const bool oddExponent  = (ceilLog2 & 1u) != 0;        // 8/32/128-way for n <= 256
    const bool hasPow4Half  = ceilLog2 >= 3;               // 2-way has none: plain Tree
    if (!oddExponent || !hasPow4Half) return false;

    const size_t mid = n / 2;
    size_t leftItems = 0, rightItems = 0;
    for (size_t i = 0;   i < mid; ++i) leftItems  += runs[i].size();
    for (size_t i = mid; i < n;   ++i) rightItems += runs[i].size();
    return leftItems > 0 && rightItems > 0;   // an empty half could not seed the head's carry
}

// merge — merge sorted runs into caller-owned `dest`, CACHED + CAPPED: exactly
// totalItems written contiguously, zero overshoot, any alignment (the root's
// final straddling store is masked). The one path VMM::merge and PVSM::sort
// use; `dest` needs capacity for exactly totalItems(runs), no slack.
// Dispatch: 0 runs no-op, 1 run memcpy, odd power-of-two exponent (8/32/128)
// the binary-head dual tree, everything else the power-of-4 tree (2 runs take
// WAY=4 — the capped root never overshoots the caller's buffer).
template <class D>
void merge(D d, std::vector<RunSpan<D>> runs, hn::TFromD<D>* dest) {
    using T = hn::TFromD<D>;

    const size_t numRealRuns = runs.size();
    if (numRealRuns == 0) return;
    if (numRealRuns == 1) {
        std::memcpy(dest, runs[0].begin, runs[0].size() * sizeof(T));
        return;
    }

    if (useDualTree(runs)) {
        DualTree<D> dual(d, runs, dest);
        dual.template run</*cap=*/true>(dual.outputEnd());     // straight to dest
        return;
    }

    Tree<D> tree(d, runs, dest, /*capTail=*/true);
    tree.template run</*cap=*/true>();                          // straight to dest
}

// Passthrough — the trivial strategy: 0 or 1 run is already sorted; hold that
// run's data and hand it out in chunks.
template <class D>
class Passthrough {
public:
    using T = hn::TFromD<D>;
    Passthrough() = default;
    explicit Passthrough(const std::vector<RunSpan<D>>& runs) {
        if (!runs.empty()) data.assign(runs[0].begin, runs[0].end);
    }
    size_t totalItems() const { return data.size(); }
    size_t pull(T* out, size_t maxItems, size_t& produced) {
        size_t take = std::min(maxItems, data.size() - produced);
        std::memcpy(out, data.data() + produced, take * sizeof(T));
        produced += take;
        return take;
    }
private:
    std::vector<T> data;
};

// A streaming merge strategy: the plan chosen for a given run set. All three
// produce the same sorted stream through the same totalItems()/pull() surface;
// they differ only in structure.
template <class D>
using Strategy = std::variant<Passthrough<D>, Tree<D>, DualTree<D>>;

// select — THE run-count dispatch, in ONE place: 0/1 run passthrough, odd
// power-of-two exponent the binary-head dual tree, everything else the
// power-of-4 tree. Each strategy is built for an internal buffer, drained by pull().
template <class D>
Strategy<D> select(D d, const std::vector<RunSpan<D>>& runs) {
    if (runs.size() <= 1)      return Passthrough<D>(runs);
    if (useDualTree(runs))     return DualTree<D>(d, runs);
    return Tree<D>(d, runs);
}

// MergeStream — pull-based chunked production. Builds the chosen strategy once
// into a variant; pull() dispatches to that strategy's own streaming step, so
// concatenating the chunks yields exactly `merge`'s stream. The strategy owns
// all producer state; MergeStream owns only the two cursors every strategy
// shares — how many items exist and how many have been handed out.
template <class D>
class MergeStream {
public:
    using T = hn::TFromD<D>;

    MergeStream(D d, std::vector<RunSpan<D>> runs) : plan(select(d, runs)) {
        itemCount = std::visit([](auto& p) { return p.totalItems(); }, plan);
    }

    [[nodiscard]] size_t total() const noexcept { return itemCount; }
    [[nodiscard]] size_t produced() const noexcept { return producedCount; }
    [[nodiscard]] bool done() const noexcept { return producedCount >= itemCount; }

    // Copy up to maxItems more sorted items into `out` (0 once fully drained).
    size_t pull(T* out, size_t maxItems) {
        if (maxItems == 0 || done()) return 0;
        return std::visit([&](auto& p) { return p.pull(out, maxItems, producedCount); }, plan);
    }

private:
    Strategy<D> plan;
    size_t itemCount     = 0;
    size_t producedCount = 0;
};

} // namespace vmm::internal

} // namespace HWY_NAMESPACE
} // namespace hwy
HWY_AFTER_NAMESPACE();

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC pop_options   // end no-if-conversion region (see push above)
#endif
