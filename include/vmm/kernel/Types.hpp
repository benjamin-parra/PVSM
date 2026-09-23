#pragma once

// ============================================================================
//  Types — merge kernel data types
// ============================================================================
// RunSpan, the two-state exhaust flag, the Source/Sink compile-time enums, and
// the persistent per-merger state (InputStream, Merger). No executable code,
// so this header sits OUTSIDE the no-if-conversion pin (NoIfConversion.hpp).
HWY_BEFORE_NAMESPACE();
namespace hwy {
namespace HWY_NAMESPACE {

namespace vmm::detail {

namespace hn = hwy::HWY_NAMESPACE;

template <class D>
struct RunSpan {
    using T = hn::TFromD<D>;

    const T* begin = nullptr;
    const T* end = nullptr;

    [[nodiscard]] constexpr size_t size() const noexcept {
        return static_cast<size_t>(end - begin);
    }
};

// The exhaustion model: one bool per channel — `exhausted` means both inputs
// drained AND the carry flushed. There is no drain state to track: a paused
// mid-drain channel is recognized on resume by its cursor sitting on the
// drained input's end, so the phase is re-derived from the cursors at the
// rare transitions rather than carried per element through the hot loop. A
// sentinel-saturated model (pad runs with MAX, no state) is unavailable:
// leaf runs are merged IN PLACE from the caller's contiguous array — no room
// for a sentinel between neighbors.

// What a node's pair mergers consume — the ONE leaf/internal distinction, resolved
// at compile time so each instantiation carries only its own load and drain code.
//   Leaf:     raw runs — terminal, masked final block when non-W-aligned.
//   Internal: child streams — refillable, drained only once the child exhausts.
enum class Source { Leaf, Internal };

// Where a node's join merger writes — the output ACCESS PATTERN, not a tree
// position (the dual tree's subtree roots stream into recycled batch windows):
//   Batch:  a bounded, resettable window into the node's own buffer (rotated
//           steady loop; the fill end is published on exit and every pause
//           leaves the heads routed for the next activation's load).
//   Stream: a monotonic cursor advanced across calls (load-at-top, MIN-guard
//           pinned — what lets a refill-on-exhaust resume cleanly).
enum class Sink { Batch, Stream };

// One of a node's four input streams.
//   blockEnd — where the loadable W-block stream ends. Cursors advance in whole
//              W-blocks and the drained-checks compare == against it. For a leaf
//              run this is the W-rounded (padded) end; for a child stream, the
//              child's batch fill end.
//   realEnd   — where the actual data ends; meaningful for leaf runs only.
//               realEnd < blockEnd only for an in-place non-W-aligned leaf run,
//               whose short final block the leaf kernel completes with MAX lanes.
//               A child stream's realEnd stays at its buffer capacity (set by
//               initialize; attachChild republishes only blockEnd/exhausted) and
//               is never read.
//   exhausted — whether the producing CHILD finished (internal nodes only; raw
//               runs have no producer).
template <class D>
struct InputStream {
    using T = hn::TFromD<D>;
    T* blockEnd = nullptr;
    T* realEnd = nullptr;
    bool exhausted = false;
};

// One binary sub-merger: two routed input cursors feeding one output, plus the
// carry register and exhaust flag that persist between activations. The Vec
// member leads so the struct packs without holes; it is MEMORY — the kernels
// copy it into a local while hot and store it back on pause.
//
// THE ROUTED-CURSOR INVARIANT (the one contract every seam upholds): whenever
// a steady loop can resume, loadFrom already points at the SMALLER head, so
// the resumed activation loads first and routes later. Enforced at exactly
// five seams: seedPairCarries (guarded — a sub-W run may sit on its end), the
// steady loop's own bottom route, reseatPairHead, refillInputs' trailing
// route, and the dual tree's binary head, which rewinds loadFrom onto a
// recycled half's fresh batch and re-routes (DualTree.hpp, BinaryHead::runTo).
// A cursor sitting AT an input's end is exempt — the drain/refill machinery
// owns it until a seam re-routes it. So is a merger's FIRST load while the
// carry still holds only opposite's first block: every other item is >= all
// of that block or >= all of the loaded block, so either head emits the W
// global smallest (the dual-tree head relies on this and seeds unrouted).
//
//   loadFrom/opposite — input cursors under the routed-cursor invariant
//   carry             — pending carry (DESCENDING under RSwapAD): the W
//                       largest elements in flight. Seeded by consuming
//                       opposite's FIRST block — which is why opposite starts
//                       one block ahead of what the carry holds
//   out / outEnd      — output begin / current fill end
//   outCap            — capacity end (outEnd is reset to it before a refill)
//   exhausted         — this channel finished (both inputs drained, carry flushed)
//   loadFromIsB       — loadFrom currently holds input B's cursor (routing swaps
//                       the cursors between inputs). Leaf pairs only: raw runs
//                       sit anywhere in the caller's memory, so a cursor may equal
//                       the OTHER run's end — the leaf kernel compares each cursor
//                       with its own run's end only (N1). Lives in the tail
//                       padding after `exhausted`: sizeof(Merger) is unchanged.
// SVE/RVV vectors are sizeless: the ACLE forbids them as class members.
// That holds on EVERY SVE target, scalable (SVE, SVE2) and fixed-width
// (SVE_256, SVE2_128), and on RVV: the carry is held as a lane array there.
// HWY_HAVE_SCALABLE alone is not enough: SVE_256/SVE2_128 define it to 0
// (Lanes() is a compile-time constant) yet the vector type is still sizeless.
// Everywhere else the alias is the plain vector (identical codegen).
template <class D>
struct CarryStore {
    using T = hn::TFromD<D>;
    using Vec = hn::VFromD<D>;

    alignas(HWY_ALIGNMENT) T lanes[HWY_MAX_LANES_D(D)];

    CarryStore() { hn::Store(hn::Zero(D()), D(), lanes); }
    HWY_INLINE CarryStore& operator=(Vec v) { hn::Store(v, D(), lanes); return *this; }
    HWY_INLINE operator Vec() const { return hn::Load(D(), lanes); }
};

template <class D>
using CarrySlot = std::conditional_t<HWY_HAVE_SCALABLE || HWY_TARGET_IS_SVE, CarryStore<D>,
                                     hn::VFromD<D>>;

template <class D>
struct Merger {
    using T = hn::TFromD<D>;
    using Vec = hn::VFromD<D>;
    CarrySlot<D> carry{};
    T* loadFrom = nullptr;
    T* opposite = nullptr;
    T* out = nullptr;
    T* outEnd = nullptr;
    T* outCap = nullptr;
    bool exhausted = false;
    bool loadFromIsB = false;

    // pause — the activation ends here: write the hot state back into the
    // channel (the mirror of the locals checkout at kernel entry). The root
    // kernel additionally advances `out`, its output cursor.
    HWY_INLINE void pause(Vec carry_, T* loadFrom_, T* opposite_) {
        carry    = carry_;
        loadFrom = loadFrom_;
        opposite = opposite_;
    }
};

} // namespace vmm::detail

} // namespace HWY_NAMESPACE
} // namespace hwy
HWY_AFTER_NAMESPACE();
