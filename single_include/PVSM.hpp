// PVSM.hpp — GENERATED single-file amalgamation. DO NOT EDIT BY HAND.
// Regenerate: python tools/amalgamate.py include/PVSM.hpp single_include/PVSM.hpp
// Preprocessor-equivalent to the split headers (verified by tools/check_equiv.sh).
#pragma once



// ============================================================================
//  Version — the library version (semantic versioning)
// ============================================================================
// 0.x: the algorithm's known debts are closed, but the API may still change
// between minor versions. CMakeLists.txt checks project(PVSM VERSION ...) against
// PVSM_VERSION_STRING at configure time.
#define PVSM_VERSION_MAJOR 0
#define PVSM_VERSION_MINOR 1
#define PVSM_VERSION_PATCH 0
#define PVSM_VERSION_STRING "0.1.0"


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

// ============================================================================
//  NoIfConversion — the GCC no-if-conversion pin, as one macro pair
// ============================================================================
// The merge guards are PREDICTABLE multi-term && chains (a cursor reaching an
// input's end, a batch filling up). GCC's cost model otherwise if-converts them
// into a branchless setne+and chain evaluated every steady iteration — measured
// ~2% on the hot loop — so every header that holds or inlines a merge loop
// (LeafOps, MergeCore, MergerNode, Tree, DualTree, Entry) wraps its body in
//   PVSM_NO_IF_CONVERSION_BEGIN ... PVSM_NO_IF_CONVERSION_END
// Types.hpp and OddWay8Branchy.hpp stay outside on purpose (no loops; the branchy
// 8-way root routing relies on its callers' pin). Head routing that must stay
// branchless under the pin is written as data flow (routeHeads' xor-mask) so it
// still folds to cmov. Clang has no equivalent option: there the macros are empty
// and the guards are left to its own cost model.

#if defined(__GNUC__) && !defined(__clang__)
#define PVSM_NO_IF_CONVERSION_BEGIN \
    _Pragma("GCC push_options") \
    _Pragma("GCC optimize(\"no-if-conversion\", \"no-if-conversion2\")")
#define PVSM_NO_IF_CONVERSION_END _Pragma("GCC pop_options")
#else
#define PVSM_NO_IF_CONVERSION_BEGIN
#define PVSM_NO_IF_CONVERSION_END
#endif

// ============================================================================
//  RSwap — bitonic in-register compare-exchange primitives
// ============================================================================
// Exposes HalfCleaner, BitonicMerge, RSwap, and RSwapAD.

HWY_BEFORE_NAMESPACE();
namespace hwy { namespace HWY_NAMESPACE { namespace vmm::detail {

    namespace hn = hwy::HWY_NAMESPACE;

    // The stride of a half-cleaner step is a std::integral_constant where it is known
    // at compile time (fixed-width targets) and a size_t on scalable ones; both
    // convert to the lane type the same way.
    namespace BitonicStride {
        // Output: v permuted so that v[i] = original_v[i XOR stride].
        template <typename D, typename Stride>
        HWY_INLINE hn::Vec<D> permute(D d, hn::Vec<D> v, Stride stride) {
            const auto du        = hn::RebindToUnsigned<D>{};
            const auto laneIndex = hn::Iota(du, 0);  // [0, 1, 2, ..., N-1]

            // XOR with stride flips bit log2(stride) of each lane index, which maps:
            //   even-block lane i (bit=0) → i + stride   (0 → 1: add stride)
            //   odd-block  lane i (bit=1) → i - stride   (1 → 0: subtract stride)
            //
            //   stride=4, N=16:
            //   laneIndex:  [ 0  1  2  3 | 4  5  6  7 | 8  9 10 11 | 12 13 14 15]
            //   XOR 4:      [ 4  5  6  7 | 0  1  2  3 | 12 13 14 15|  8  9 10 11]
            //                └─ +4 block ┘ └─ -4 block┘ └─  +4 block ┘ └─ -4 block┘
            //
            // Result: each lane holds the value of its compare-exchange partner.
            const auto partnerIdx = hn::Xor(laneIndex, hn::Set(du, static_cast<hn::TFromD<decltype(du)>>(stride))); // Because stride is power of 2, xor=modulo
            const auto table      = hn::IndicesFromVec(d, partnerIdx);
            return hn::TableLookupLanes(v, table);
        }
    }

    namespace BitonicBlend {
        // Output: mask where true  = "take MIN"  (even block: lane index has stride-bit = 0)
        //                   false = "take MAX"  (odd  block: lane index has stride-bit = 1)
        template <bool ASCENDING, typename D, typename Stride>
        HWY_INLINE hn::Mask<D> getMask(D d, Stride stride) {
            const auto du        = hn::RebindToUnsigned<D>{};
            const auto laneIndex = hn::Iota(du, 0);  // [0, 1, 2, ..., N-1]

            // AND with stride isolates the one bit that identifies which block each lane is in.
            // Because stride is a power of 2, bit log2(stride) flips every stride lanes:
            //
            //   stride=4, N=16:
            //   laneIndex: [ 0  1  2  3  4  5  6  7  8  9 10 11 12 13 14 15]
            //   & 4:       [ 0  0  0  0  4  4  4  4  0  0  0  0  4  4  4  4]
            //              └ even block ┘└odd block┘  (repeats)
            //
            // Comparing to zero: even blocks → all-ones (true = MIN), odd → all-zeros (false = MAX).
            const auto blockBit  = hn::And(laneIndex, hn::Set(du, static_cast<hn::TFromD<decltype(du)>>(stride)));
            if constexpr (ASCENDING) {
                // Ascending: even blocks take MIN, odd blocks take MAX.
                const auto isTakeMin = hn::Eq(blockBit, hn::Zero(du)); // Equal to 0 means take min.
                return hn::RebindMask(d, isTakeMin);
            } else {
                // Descending: even blocks take MAX, odd blocks take MIN.
                const auto isTakeMin = hn::Ne(blockBit, hn::Zero(du));
                return hn::RebindMask(d, isTakeMin);
            }
        }
    }

    // One half-cleaner step: compare-exchange every lane with lane i XOR stride.
    template <bool ASCENDING, typename Vec, typename Stride>
    HWY_INLINE void HalfCleaner(Vec& r1, Stride stride) {
        using D = DFromV<Vec>; D d{};

        auto r2 = BitonicStride::permute(d, r1, stride);

        const auto blendMask = BitonicBlend::getMask<ASCENDING>(d, stride);

        r1 = hn::MaskedMinOr(hn::Max(r1, r2), blendMask, r1, r2);
    }

    // BitonicMerge — sort one bitonic register: half-cleaners at strides W/2, W/4,
    // ..., 1, one step (HalfCleaner) for every target. Fixed-width targets recurse
    // over compile-time strides from HWY_MAX_LANES_D (the exact width there), so
    // the index/mask vectors are constants from the start; scalable targets (SVE,
    // RVV) loop over the runtime width — HWY_MAX_LANES_D is only an upper bound
    // there, so a width taken from it would stride past the live lanes. (A single
    // runtime loop for both unrolls too, but it changed how the merge kernels
    // inline: +0.9..1.3% on u64 VMM::merge on AVX2.)
    template <size_t STRIDE, bool ASCENDING, typename Vec>
    HWY_INLINE void BitonicMergeFrom(Vec& r1) {
        if constexpr (STRIDE != 0) {
            HalfCleaner<ASCENDING>(r1, std::integral_constant<size_t, STRIDE>{});
            BitonicMergeFrom<STRIDE / 2, ASCENDING>(r1);
        }
    }
    template <bool ASCENDING = true, typename Vec>
    HWY_INLINE void BitonicMerge(Vec& r1) {
        using D = hn::DFromV<Vec>;
        if constexpr (HWY_HAVE_SCALABLE) {
            for (size_t stride = hn::Lanes(D{}) / 2; stride > 0; stride >>= 1)
                HalfCleaner<ASCENDING>(r1, stride);
        } else {
            BitonicMergeFrom<HWY_MAX_LANES_D(D) / 2, ASCENDING>(r1);
        }
    }

    // RSwap — the reference ascending/ascending form: reverse r2, Min/Max, then two
    // ascending BitonicMerges. No kernel instantiates it; the merge kernels use
    // RSwapAD (below), which keeps the carry descending and skips the Reverse.
    template <typename Vec>
    HWY_INLINE void RSwap(Vec& r1, Vec& r2) {
        // Step 1: inter-register stride (REG_SIZE)
        // r1 keeps the smaller elements, r2 the larger

        using D = hn::DFromV<Vec>;

        r2 = hn::Reverse(D{}, r2); // Form a bitonic sequence (we assume two ascending sorted inputs).

        auto mins = hn::Min(r1, r2); // r1 is mins
        auto maxs = hn::Max(r1, r2); // r2 is maxs
        // That is only the inter-register stride; the rest is intra-register to complete the merge.

        // Step 2: internal merge within each register separately
        BitonicMerge<true>(mins);
        BitonicMerge<true>(maxs);

        r1=mins;
        r2=maxs;
    }

    template <typename Vec>
    HWY_INLINE void RSwapAD(Vec& r1, Vec& r2) {
        // Step 1: inter-register stride (REG_SIZE)
        // r1 keeps the smaller elements, r2 the larger

        auto mins = hn::Min(r1, r2); // r1 is mins
        auto maxs = hn::Max(r1, r2); // r2 is maxs
        // That is only the inter-register stride; the rest is intra-register to complete the merge.

        // Step 2: internal merge within each register separately
        BitonicMerge<true>(mins);
        BitonicMerge<false>(maxs);

        r1=mins;
        r2=maxs;
    }


}}}  // namespace vmm::detail, HWY_NAMESPACE, hwy
HWY_AFTER_NAMESPACE();

// ============================================================================
//  OddWay8Branchy — 8-way subtree-root branchy routing
// ============================================================================
// The one topology where branchless routeHeads (xor-mask -> cmov) is a net
// loss: the shallow 8-way subtree root routes heads often and its mispredicts
// are CHEAP, so cmov's extra ALU costs more than the mispredicts it removes
// (measured; deep trees are the opposite — see routeHeads). Self-contained;
// included above LeafOps.hpp so routeHeadsRoot can select it. When re-tuning,
// validate the FULL way-count range, not just powers of 4.

HWY_BEFORE_NAMESPACE();
namespace hwy {
namespace HWY_NAMESPACE {

namespace vmm::detail {

namespace kernel {
namespace way8 {

// Branchy head routing — semantics identical to kernel::routeHeads (loadFrom ->
// smaller head, ties swap: loadFrom yields on `*opposite <= *loadFrom`; either
// choice is valid — the merge is not stable), but a real `if` so it stays a
// DATA BRANCH.
// It keeps that shape because its callers sit inside the no-if-conversion pin;
// this leaf header needs (and wants) no pin of its own.
template <class T>
HWY_INLINE void routeHeadsBranchy(T*& loadFrom, T*& opposite) {
    if (*opposite <= *loadFrom) {
        T* t = loadFrom;
        loadFrom = opposite;
        opposite = t;
    }
}

}  // namespace way8
}  // namespace kernel

}  // namespace vmm::detail

}  // namespace HWY_NAMESPACE
}  // namespace hwy
HWY_AFTER_NAMESPACE();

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

// ============================================================================
//  LeafOps — kernel:: leaf/output SIMD primitives (+ DrainPlan)
// ============================================================================
// The per-block load/store/route helpers the merge kernels call. Pinned
// no-if-conversion (NoIfConversion.hpp); routeHeads is written as an xor-mask so
// it stays cmov anyway.

PVSM_NO_IF_CONVERSION_BEGIN

HWY_BEFORE_NAMESPACE();
namespace hwy {
namespace HWY_NAMESPACE {

namespace vmm::detail {

namespace hn = hwy::HWY_NAMESPACE;

namespace kernel {

template <class D>
HWY_INLINE void loadForward(D d, hn::TFromD<D>* block, hn::VFromD<D>& dst) {
    dst = hn::LoadU(d, block);
}

// The carry is kept DESCENDING by RSwapAD, so it is loaded/stored reversed.
// Returned by value rather than through a ref: on SVE the destination may be a
// CarrySlot, which is a lane array, not an hn::VFromD<D>&.
template <class D>
HWY_INLINE hn::VFromD<D> loadCarry(D d, hn::TFromD<D>* block) {
    return hn::Reverse(d, hn::LoadU(d, block));
}

// Output store (temporal StoreU). `storeCarry` additionally reverses the
// descending carry before storing.
template <class D>
HWY_INLINE void storeOut(D d, hn::VFromD<D> src, hn::TFromD<D>* out) {
    hn::StoreU(src, d, out);
}
template <class D>
HWY_INLINE void storeCarry(D d, hn::VFromD<D> carry, hn::TFromD<D>* out) {
    storeOut(d, hn::Reverse(d, carry), out);
}

// Capped root store: the caller's buckets are CONTIGUOUS in `out`, so the root
// must not overshoot outputEnd into the next bucket. `out` is monotone, so
// EXACTLY ONE store per merge straddles outputEnd — the predicted branch takes
// plain StoreU for every in-bounds store and StoreN (a TRUE masked store, no
// read of the unwritten lanes — race-safe at the seam) only for that straddle.
// Caps only the store WIDTH; cursor advance and loop guards stay byte-identical
// to the uncapped form, and the dropped lanes are provably MAX-pad sentinels.
template <bool cap, class D>
HWY_INLINE void storeOutRoot(D d, hn::VFromD<D> src, hn::TFromD<D>* out,
                             hn::TFromD<D>* outputEnd) {
    if constexpr (cap) {
        const size_t W = hn::Lanes(d);
        const bool fullStoreFits = (out + W <= outputEnd);
        if (fullStoreFits) hn::StoreU(src, d, out);                            // predicted
        else hn::StoreN(src, d, out, static_cast<size_t>(outputEnd - out));    // final straddle
    } else {
        storeOut(d, src, out);
    }
}
template <bool cap, class D>
HWY_INLINE void storeCarryRoot(D d, hn::VFromD<D> carry, hn::TFromD<D>* out,
                               hn::TFromD<D>* outputEnd) {
    storeOutRoot<cap>(d, hn::Reverse(d, carry), out, outputEnd);
}

// Branchless head routing (the cmov pointer advance of Algorithm 2): point
// `loadFrom` at the smaller current head, `opposite` at the larger; ties swap
// (loadFrom yields on `*opposite <= *loadFrom`; either choice is valid — the
// merge is not stable). Written as a data-flow xor-mask ON PURPOSE: the TU-wide
// no-if-conversion pin would leave a `?:` here as a ~50/50 data branch
// (measured: ~2.3x branch mispredicts, saturating bad-speculation on deep
// trees); pure dataflow folds to cmov regardless of the pin.
template <class T>
HWY_INLINE void routeHeads(T*& loadFrom, T*& opposite) {
    const uintptr_t a  = reinterpret_cast<uintptr_t>(loadFrom);
    const uintptr_t b  = reinterpret_cast<uintptr_t>(opposite);
    // swap mask: all-ones when loadFrom must yield, i.e. (*opposite <= *loadFrom).
    const uintptr_t sw = uintptr_t(0) - uintptr_t(*opposite <= *loadFrom);
    const uintptr_t delta = (a ^ b) & sw;
    loadFrom = reinterpret_cast<T*>(a ^ delta);
    opposite = reinterpret_cast<T*>(b ^ delta);
}

// Sided routing (leaf pairs, N1): routeHeads, and the two run ends follow
// their cursors under the SAME swap mask, so `loadEnd`/`oppEnd` stay the ends
// of the runs `loadFrom`/`opposite` walk. `endDiff` = blockEndA ^ blockEndB,
// hoisted by the caller.
template <class T>
HWY_INLINE void routeHeadsSided(T*& loadFrom, T*& opposite,
                                T*& loadEnd, T*& oppEnd, uintptr_t endDiff) {
    const uintptr_t a  = reinterpret_cast<uintptr_t>(loadFrom);
    const uintptr_t b  = reinterpret_cast<uintptr_t>(opposite);
    const uintptr_t sw = uintptr_t(0) - uintptr_t(*opposite <= *loadFrom);
    const uintptr_t delta    = (a ^ b) & sw;
    const uintptr_t endDelta = endDiff & sw;
    loadFrom = reinterpret_cast<T*>(a ^ delta);
    opposite = reinterpret_cast<T*>(b ^ delta);
    loadEnd  = reinterpret_cast<T*>(reinterpret_cast<uintptr_t>(loadEnd) ^ endDelta);
    oppEnd   = reinterpret_cast<T*>(reinterpret_cast<uintptr_t>(oppEnd)  ^ endDelta);
}

// Compile-time root-routing selector: branchless by default; branchy ONLY for
// the odd 8-way subtree root, where the branch measurably wins (see
// OddWay8Branchy.hpp). The default arm is byte-identical to a direct
// routeHeads call, so every other instantiation is unchanged.
template <bool branchyRoot, class T>
HWY_INLINE void routeHeadsRoot(T*& loadFrom, T*& opposite) {
    if constexpr (branchyRoot) way8::routeHeadsBranchy(loadFrom, opposite);
    else                        routeHeads(loadFrom, opposite);
}

// loadRunTail — read the `liveLanes` real lanes of a run's final block and
// complete the vector with MAX, WITHOUT touching memory past the run (the run
// sits in place in the caller's array; over-reading it is out-of-bounds —
// found by ASan on logen/AVX2). LoadNOr is the ONE Highway op whose contract
// guarantees that on every target; MaskedLoadOr does not (where masked ops may
// fault it lowers to a full-width LoadU + blend). Portability comes from the
// API contract, never from per-target forms. Cold: only a run's final block.
template <class D>
HWY_INLINE hn::VFromD<D> loadRunTail(D d, hn::TFromD<D>* block, size_t liveLanes) {
    using T = hn::TFromD<D>;
    // Provable at every call site (blockEnd = roundUpToLanes(realEnd), and the
    // callers only route here on shortTail && atLastBlock): the tail is a
    // strict sub-vector. Stating it lets the compiler prune LoadNOr's
    // full-vector and zero-count arms, which our control flow already excludes.
    [[assume(liveLanes > 0 && liveLanes < hn::Lanes(d))]];
    const hn::VFromD<D> maxFill = hn::Set(d, hwy::PositiveInfOrHighestValue<T>());
    return hn::LoadNOr(maxFill, d, block, liveLanes);
}

// Leaf-block load for in-place runs (either of the pair's two runs may end in a
// short, non-W-aligned final block). `block` is the W-block about to be loaded;
// a run needs completing only at its LAST block (blockEnd - W, a unique
// in-range address), and only when its real data falls short of that block's
// end. Out-of-run lanes read MAX and sort past the kept output.
template <class D>
HWY_INLINE void loadLeafMasked(
    D d, hn::TFromD<D>* block,
    hn::TFromD<D>* blockEndA, hn::TFromD<D>* realEndA,
    hn::TFromD<D>* blockEndB, hn::TFromD<D>* realEndB,
    hn::VFromD<D>& dst
) {
    const size_t W = hn::Lanes(d);

    const bool shortTailA   = (realEndA != blockEndA);
    const bool atLastBlockA = (block == blockEndA - W);
    const bool shortTailB   = (realEndB != blockEndB);
    const bool atLastBlockB = (block == blockEndB - W);

    if (shortTailA && atLastBlockA)
        dst = loadRunTail(d, block, static_cast<size_t>(realEndA - block));
    else if (shortTailB && atLastBlockB)
        dst = loadRunTail(d, block, static_cast<size_t>(realEndB - block));
    else
        dst = hn::LoadU(d, block);
}

template <bool mask, class D>
HWY_INLINE void loadLeaf(D d, hn::TFromD<D>* block,
                         hn::TFromD<D>* blockEndA, hn::TFromD<D>* realEndA,
                         hn::TFromD<D>* blockEndB, hn::TFromD<D>* realEndB,
                         hn::VFromD<D>& dst) {
    if constexpr (mask) loadLeafMasked(d, block, blockEndA, realEndA, blockEndB, realEndB, dst);
    else                 dst = hn::LoadU(d, block);
}

// Masked block load when the block's run is KNOWN (the seed path): same as
// loadLeafMasked but with a single candidate run. Seed-only, cold.
template <class D>
HWY_INLINE hn::VFromD<D> loadLeafMaskedSingleRun(
    D d, hn::TFromD<D>* block,
    hn::TFromD<D>* blockEnd, hn::TFromD<D>* realEnd
) {
    hn::VFromD<D> dst;
    loadLeafMasked(d, block, blockEnd, realEnd, blockEnd, realEnd, dst);
    return dst;
}

// Drain policy, resolved per call after the hot loop by the variant's
// `drainPolicy` lambda. Spells out what the shared drain tail in mergeCore does:
//   shouldDrain    — drain the live side at all? (leaf: always; internal: only
//                    when the drained child is exhausted, else yield for refill)
//   oppositeEnd    — the run/buffer end that bounds the live (opposite) side
//   flushCarry     — emit the pending carry block once the live side is drained?
//   normalizeSwap  — restore "drained side is loadFrom" by swapping afterwards?
//                    (leaf is terminal so never; internal always)
template <class T>
struct DrainPlan {
    bool shouldDrain;
    T*   oppositeEnd;
    bool flushCarry;
    bool normalizeSwap;
};

// The kernel's two injected policy shapes, as compiler-checked contracts
// (pure compile-time: constraints emit no code). mergeCore's signature names
// WHAT each callable is instead of taking three anonymous `class F`s.
//   BlockLoader — fills a vector from a block cursor (plain, masked-leaf, ...)
//   DrainPolicyFor — resolves how the drain tail must treat a drained side
template <class F, class D>
concept BlockLoader = requires(F f, hn::TFromD<D>* block, hn::VFromD<D>& dst) {
    f(block, dst);
};
template <class F, class D>
concept DrainPolicyFor = requires(F f, hn::TFromD<D>* loadFrom) {
    { f(loadFrom) } -> std::same_as<DrainPlan<hn::TFromD<D>>>;
};

} // namespace kernel

} // namespace vmm::detail

} // namespace HWY_NAMESPACE
} // namespace hwy
HWY_AFTER_NAMESPACE();

PVSM_NO_IF_CONVERSION_END

// ============================================================================
//  MergeCore — kernel:: shared batch skeleton + root streamer
// ============================================================================
// mergeCore (hot loop + drain tail, leaf/internal split via injected lambdas)
// backs the two batch entry kernels: mergeRunsToBatch and mergeStreamsToBatch.
// mergeToStream keeps the same carry/cursor state model but has its own
// output-bounded root loop. Pinned no-if-conversion (NoIfConversion.hpp).

PVSM_NO_IF_CONVERSION_BEGIN

HWY_BEFORE_NAMESPACE();
namespace hwy {
namespace HWY_NAMESPACE {

namespace vmm::detail {

namespace hn = hwy::HWY_NAMESPACE;

namespace kernel {

// Shared merge skeleton: the steady hot loop AND the cold drain tail. The
// leaf/internal split is expressed by three injected call-site lambdas, not a
// duplicated drain body: `load` (the HOT difference: masked-leaf vs plain),
// `drainLoad` (the drain-loop load), `drainPolicy(loadFrom) -> DrainPlan`.
// `m` carries the persistent channel state; registers and cursors are copied
// into LOCALS here so the hot loop keeps them ZMM-resident past the may_alias
// output stores (lambdas take them by ref param, never capture), and the
// channel is written back once on pause.
//
// `sided` (leaf pairs): the two inputs are raw runs anywhere in the caller's
// memory, so one run's end may coincide with a cursor of the OTHER run (e.g. B
// just below A: B's rounded end == A.begin, N1). The kernel then tracks each
// cursor's OWN end in locals (loadEnd/oppEnd, swapped with the cursors by
// routeHeadsSided; the side persists as m.loadFromIsB) and compares only those.
// Unsided (internal): the inputs are pool buffers separated by pads, never
// coincident — each cursor is compared against both ends.
template <class D, bool sided, BlockLoader<D> LoadFn, BlockLoader<D> DrainLoadFn,
          DrainPolicyFor<D> DrainPolicyFn>
HWY_INLINE hn::TFromD<D>* mergeCore(
    D d, Merger<D>& m,
    hn::TFromD<D>* out,
    hn::TFromD<D>* blockEndA,
    hn::TFromD<D>* blockEndB,
    hn::TFromD<D>** outEndPtr,
    LoadFn load,
    DrainLoadFn drainLoad,
    DrainPolicyFn drainPolicy
) {
    using T = hn::TFromD<D>;
    const size_t W = hn::Lanes(d);

    hn::VFromD<D> carry = m.carry;
    hn::VFromD<D> block;

    T* outEnd   = *outEndPtr;
    T* loadFrom = m.loadFrom;
    T* opposite = m.opposite;

    // Sided: each cursor's own end, resolved once per activation (branchless).
    [[maybe_unused]] const uintptr_t endDiff =
        reinterpret_cast<uintptr_t>(blockEndA) ^ reinterpret_cast<uintptr_t>(blockEndB);
    [[maybe_unused]] T* loadEnd = blockEndA;
    [[maybe_unused]] T* oppEnd  = blockEndB;
    if constexpr (sided) {
        const uintptr_t flip = endDiff & (uintptr_t(0) - uintptr_t(m.loadFromIsB));
        loadEnd = reinterpret_cast<T*>(reinterpret_cast<uintptr_t>(blockEndA) ^ flip);
        oppEnd  = reinterpret_cast<T*>(reinterpret_cast<uintptr_t>(blockEndB) ^ flip);
    }

    // Rotated carry-only steady loop, under the ROUTED-CURSOR INVARIANT
    // (Types.hpp, Merger): every seam into this loop leaves the heads routed,
    // so the load address is ready the moment an activation resumes — no
    // route chain on the resume path. Routing swaps the cursors between
    // runs: unsided, EITHER cursor may sit on EITHER end — all four
    // cursor/end pairs guard the loop; sided, each against its own end.
    const bool roomToEmit = (out != outEnd);
    bool headsLive;
    if constexpr (sided) headsLive = loadFrom != loadEnd && opposite != oppEnd;
    else headsLive = loadFrom != blockEndA && loadFrom != blockEndB
                  && opposite != blockEndA && opposite != blockEndB;
    if (roomToEmit && headsLive) {
        do {
            load(loadFrom, block);            // the routed head, primed last time
            loadFrom += W;
            RSwapAD(block, carry);            // block -> W smallest, carry -> W largest
            storeOut(d, block, out);
            out += W;
            if constexpr (sided) {
                if (loadFrom == loadEnd || opposite == oppEnd)
                    break;                    // a head reached its own end -> tail
                routeHeadsSided(loadFrom, opposite, loadEnd, oppEnd, endDiff);
            } else {
                if (loadFrom == blockEndA || loadFrom == blockEndB
                    || opposite == blockEndA || opposite == blockEndB)
                    break;                    // a head reached an input's end -> tail
                routeHeads(loadFrom, opposite);   // prime the NEXT load — seam 2 of 5
            }
        } while (out != outEnd);              // batch still has room
    }

    // Normalize "the drained side is loadFrom" before resolving the tail.
    bool drainedSideIsOpposite;
    if constexpr (sided) drainedSideIsOpposite = loadFrom != loadEnd && opposite == oppEnd;
    else drainedSideIsOpposite = loadFrom != blockEndA && loadFrom != blockEndB
                              && (opposite == blockEndA || opposite == blockEndB);
    if (drainedSideIsOpposite) {
        std::swap(loadFrom, opposite);
        if constexpr (sided) std::swap(loadEnd, oppEnd);
    }

    const bool batchHasRoom = (out != outEnd);
    if (batchHasRoom) {
        DrainPlan<T> plan = drainPolicy(loadFrom);
        // Sided: the live side's own end, known without a pointer compare.
        if constexpr (sided) plan.oppositeEnd = oppEnd;
        if (plan.shouldDrain) {
            // No held block: nothing is in flight when a side drains — drain
            // the live side directly against the carry.
            while (out != outEnd && opposite != plan.oppositeEnd) {
                drainLoad(opposite, block);
                opposite += W;
                RSwapAD(block, carry);
                storeOut(d, block, out);
                out += W;
            }
            if (out != outEnd) {
                if (plan.flushCarry) {
                    storeCarry(d, carry, out);
                    out += W;
                    m.exhausted = true;
                    outEnd = out;
                }
                if (plan.normalizeSwap) {
                    std::swap(loadFrom, opposite);
                    if constexpr (sided) std::swap(loadEnd, oppEnd);
                }
            }
        }
    }

    m.pause(carry, loadFrom, opposite);
    if constexpr (sided) m.loadFromIsB = (loadEnd != blockEndA);
    *outEndPtr = outEnd;
    return out;
}

// Leaf pair merge: two raw runs -> the pair's L1 buffer, rewritten from its
// FIXED start m.out (the join consumed the previous batch) up to m.outEnd,
// which stays at capacity until the final carry flush pulls it in to the real
// fill end and sets m.exhausted. Early-out once exhausted (registers
// untouched): re-entering would flush the carry a second time. m.out ==
// m.outEnd means an EMPTY window, not a full buffer; since the flush leaves
// outEnd >= m.out + W and the buffer is >= W items (Tree::build), it never
// holds on entry — kept only because dropping it perturbs codegen
// (asm_gate: CHANGED); mergeCore's own room guards make it a no-op anyway.
template <bool mask = false, class D>
HWY_INLINE void mergeRunsToBatch(D d, Merger<D>& m,
                                    const InputStream<D>& a,
                                    const InputStream<D>& b) {
    using T = hn::TFromD<D>;

    const bool batchFull = (m.out == m.outEnd);
    if (batchFull || m.exhausted) return;

    // Hoist the stream bounds into LOCALS: the lambdas must not read them
    // through the InputStream references, or the may_alias output stores force
    // a reload of all four pointers every hot-loop iteration (measured ~5%).
    T* const blockEndA = a.blockEnd;
    T* const realEndA  = a.realEnd;
    T* const blockEndB = b.blockEnd;
    T* const realEndB  = b.realEnd;

    auto load = [&](T* block, hn::VFromD<D>& dst) {
        loadLeaf<mask>(d, block, blockEndA, realEndA, blockEndB, realEndB, dst);
    };
    // Raw runs are terminal: always drain, always flush, never swap. The drain
    // bound is the live run's own end, which the sided kernel already holds.
    auto drainPolicy = [&](T*) -> DrainPlan<T> {
        return DrainPlan<T>{
            .shouldDrain   = true,
            .oppositeEnd   = nullptr,
            .flushCarry    = true,
            .normalizeSwap = false,
        };
    };

    mergeCore<D, /*sided=*/true>(d, m, m.out, blockEndA, blockEndB, &m.outEnd, load, load, drainPolicy);
}

// Internal merge: two refillable child streams [ends/exhausts given by the
// caller: InputStreams for a pair refill, the pair channels for a node-level
// merge] -> out. Early-out publishes the empty batch (*outEndPtr = out) when
// already exhausted. Returns the fill end.
template <class D>
HWY_INLINE hn::TFromD<D>* mergeStreamsToBatch(
    D d, Merger<D>& m,
    hn::TFromD<D>* blockEndA,
    hn::TFromD<D>* blockEndB,
    bool exhaustedA,
    bool exhaustedB,
    hn::TFromD<D>* out,
    hn::TFromD<D>** outEndPtr
) {
    using T = hn::TFromD<D>;

    if (m.exhausted) {
        *outEndPtr = out;
        return out;
    }

    auto load = [&](T* block, hn::VFromD<D>& dst) { loadForward(d, block, dst); };
    // Refillable children: drain ONLY when the drained child is exhausted (else
    // yield so the caller refills it), flush iff the other side is exhausted
    // too, then normalize-swap.
    auto drainPolicy = [&](T* loadFrom) -> DrainPlan<T> {
        const bool drainedAForGood = (exhaustedA && loadFrom == blockEndA);
        const bool drainedBForGood = (exhaustedB && loadFrom == blockEndB);
        if (drainedAForGood)
            return DrainPlan<T>{ .shouldDrain   = true,
                                 .oppositeEnd   = blockEndB,
                                 .flushCarry    = exhaustedB,
                                 .normalizeSwap = true };
        if (drainedBForGood)
            return DrainPlan<T>{ .shouldDrain   = true,
                                 .oppositeEnd   = blockEndA,
                                 .flushCarry    = exhaustedA,
                                 .normalizeSwap = true };
        return DrainPlan<T>{ .shouldDrain   = false,
                             .oppositeEnd   = nullptr,
                             .flushCarry    = false,
                             .normalizeSwap = false };
    };

    return mergeCore<D, /*sided=*/false>(d, m, out, blockEndA, blockEndB, outEndPtr, load, load, drainPolicy);
}

// Root merge: the channel's two inputs -> m.out, which here is the OUTPUT CURSOR
// (advances across calls), bounded by outputEnd. What distinguishes it from the
// batch kernel is the refill contract, not the register set: after advancing,
// the routing compare reads the guard slot at a drained buffer's end — a MIN
// sentinel that pins loadFrom at the boundary so the loop exits for a refill
// (control flow only, never loaded nor emitted). Stores are gated by
// `output < outputEnd` (`<`, not `!=`: the output total need not be a
// W-multiple), so the final block may straddle outputEnd into discarded pad,
// never past the pool.
template <bool branchyRoot = false, bool cap = false, class D>
HWY_INLINE void mergeToStream(
    D d, Merger<D>& m,
    hn::TFromD<D>* blockEndA,
    hn::TFromD<D>* blockEndB,
    bool exhaustedA,
    bool exhaustedB,
    hn::TFromD<D>* outputEnd
) {
    using T = hn::TFromD<D>;
    const size_t W = hn::Lanes(d);

    hn::VFromD<D> carry = m.carry;
    T* loadFrom = m.loadFrom;
    T* opposite = m.opposite;
    T* output = m.out;
    hn::VFromD<D> block;

    // While output remains and loadFrom is not pinned on a drained input's end
    // (guard kept raw — pinned hot-loop branch, see the file header).
    while (loadFrom != blockEndA && loadFrom != blockEndB && output < outputEnd) {
        loadForward(d, loadFrom, block);
        loadFrom += W;
        routeHeadsRoot<branchyRoot>(loadFrom, opposite);

        RSwapAD(block, carry);
        storeOutRoot<cap>(d, block, output, outputEnd);
        output += W;
    }

    // Drain the live side against the carry, output-bounded. The two end
    // cases are mirror images.
    auto drainTail = [&](T* endOther, bool exhaustedOther) {
        while (opposite != endOther && output < outputEnd) {
            loadForward(d, opposite, block);
            opposite += W;
            RSwapAD(block, carry);
            storeOutRoot<cap>(d, block, output, outputEnd);
            output += W;
        }
        const bool allInputConsumed = exhaustedOther;
        if (allInputConsumed && output < outputEnd) {
            storeCarryRoot<cap>(d, carry, output, outputEnd);
            output += W;
        }
        std::swap(loadFrom, opposite);
    };

    const bool outputHasRoom = (output < outputEnd);
    if (outputHasRoom) {
        const bool drainedAForGood = (exhaustedA && loadFrom == blockEndA);
        const bool drainedBForGood = (exhaustedB && loadFrom == blockEndB);
        if (drainedAForGood)      drainTail(blockEndB, exhaustedB);
        else if (drainedBForGood) drainTail(blockEndA, exhaustedA);
    }

    m.pause(carry, loadFrom, opposite);
    m.out = output;   // the root's output cursor advances across activations
}

} // namespace kernel

} // namespace vmm::detail

} // namespace HWY_NAMESPACE
} // namespace hwy
HWY_AFTER_NAMESPACE();

PVSM_NO_IF_CONVERSION_END
// tree/ — the K-way merge tree built on the kernel: the 4-way node (its state,
// then its refill protocol), the power-of-4 Tree, and the binary-head DualTree
// that composes two of them.

// ============================================================================
//  MergerNode — the 4-way merge node: state
// ============================================================================
// One node of the K-way merge tree: three binary mergers + four input streams
// packed in one struct, the pair views over them, the wiring the tree sets up
// (initialize/setLeafReals/attachChild) and the queries it reads. How a node is
// DRIVEN — seed, init, produce, refill cascade — is its protocol, declared here
// and defined in RefillProtocol.hpp. Pinned no-if-conversion (NoIfConversion.hpp).

PVSM_NO_IF_CONVERSION_BEGIN

HWY_BEFORE_NAMESPACE();
namespace hwy {
namespace HWY_NAMESPACE {

namespace vmm::detail {

namespace hn = hwy::HWY_NAMESPACE;

template <class D>
struct MergerNode {
    using T = hn::TFromD<D>;
    using Vec = hn::VFromD<D>;

    // Three binary mergers in one struct (co-located so switching the active
    // sub-merger never changes objects):
    //   in[0],in[1] -> ab   -> ab.out (L1 buffer)
    //   in[2],in[3] -> cd   -> cd.out (L1 buffer)
    //   ab.out, cd.out -> join -> join.out (node output)
    // `join` JOINS the two pair streams into the node's output (named so it does
    // not collide with the tree's root NODE). join.exhausted is the whole node's
    // state — what the parent's attachChild reads and exhausted() exposes.
    Merger<D> ab, cd, join;
    InputStream<D>  in[4];
    bool maskLeaf = false;  // any in-place non-W-aligned run among the four inputs

    // This node's four children (contiguous span into the tree's node pool;
    // empty for a leaf-merging node). The refill cascade recurses through this
    // link — a node refills its own drained children — so the tree never walks
    // a flat array by index; it just drives the root.
    std::span<MergerNode> children;

    // A pair VIEW: the binding of one merger with ITS two input streams —
    // references only, so the node's type-grouped layout (the measured
    // optimum) is untouched; the compiler dissolves the view. Call sites say
    // abPair().refill(d) instead of restating the pairing. Behavior that
    // only makes sense for the trio lives here.
    struct PairView {
        Merger<D>&      m;
        InputStream<D>& a;
        InputStream<D>& b;

        // Protocol (RefillProtocol.hpp).
        HWY_INLINE void seedCarry(D d, bool maskLeaf);   // seed the carry from `opposite`
        HWY_INLINE void routeIfLive();                   // route the heads for the first fill
        template <Source source, bool mask = false>
        HWY_INLINE void refill(D d);                     // refill the pair's L1 batch
        HWY_INLINE void reseatHead(T* oldEnd, T* fresh); // swing a head onto a refilled input
    };
    HWY_INLINE PairView abPair() { return {ab, in[0], in[1]}; }
    HWY_INLINE PairView cdPair() { return {cd, in[2], in[3]}; }
    // The pair fed by child slot 0..3 (0,1 -> ab; 2,3 -> cd).
    HWY_INLINE PairView pairFeeding(unsigned slot) { return slot < 2 ? abPair() : cdPair(); }

    // Intent messages for the node's output cursor — the tree and DualTree drive
    // the node through these instead of reaching into `join`'s fields, so "where
    // this node's output goes" has one owner. Hot loops still touch `join`
    // directly (same object, no cost).
    HWY_INLINE void aimOutput(T* begin, T* end) { join.out = begin; join.outEnd = end; }
    HWY_INLINE T*   outputCursor() const { return join.out; }     // how far output has advanced
    HWY_INLINE T*   outputBound()  const { return join.outEnd; }  // current output window end
    HWY_INLINE bool exhausted()    const { return join.exhausted; }

    void initialize(T* const leafBegin[4], T* const leafEnd[4],
                    T* const l1Buf[2], T* const l1End[2],
                    T* outputP, T* outputEndP) noexcept {
        ab.loadFrom = leafBegin[0];  ab.opposite = leafBegin[1];
        cd.loadFrom = leafBegin[2];  cd.opposite = leafBegin[3];

        // Default: realEnd == blockEnd (no masking); Tree::build overrides
        // via setLeafReals for in-place non-W-aligned leaf runs.
        for (unsigned i = 0; i < 4; ++i)
            in[i] = {.blockEnd = leafEnd[i], .realEnd = leafEnd[i]};
        maskLeaf = false;

        ab.out = l1Buf[0];  ab.outEnd = ab.outCap = l1End[0];
        cd.out = l1Buf[1];  cd.outEnd = cd.outCap = l1End[1];

        join.loadFrom = ab.out;
        join.opposite = cd.out;
        join.out = outputP;  join.outEnd = join.outCap = outputEndP;

        ab.exhausted = cd.exhausted = join.exhausted = false;
        ab.loadFromIsB = cd.loadFromIsB = join.loadFromIsB = false;
    }

    // Set the four leaf inputs' real (unpadded) ends; masking fires iff any run
    // is in-place non-W-aligned. Leaf-level nodes only.
    HWY_INLINE void setLeafReals(T* const realEnds[4]) noexcept {
        maskLeaf = false;
        for (unsigned i = 0; i < 4; ++i) {
            in[i].realEnd = realEnds[i];
            maskLeaf |= (realEnds[i] != in[i].blockEnd);
        }
    }

    // Publish child `slot` (0..3) into this parent: mirror the child's overall
    // exhaust state and batch fill end into the matching input stream.
    HWY_INLINE void attachChild(unsigned slot, const MergerNode& child) {
        in[slot].exhausted = child.join.exhausted;
        in[slot].blockEnd = child.join.outEnd;
    }

    // 4-bit mask: bit i set iff input i is drained — its pair's cursor, in
    // EITHER the loadFrom or opposite role, reached the input's block end
    // (checking both roles closes the opposite-side gap for partial/unequal
    // runs). The end-taking form lets the per-batch drivers hoist in[].blockEnd
    // ONCE past the may_alias output stores (they are stable across a do-while;
    // only the post-return reseat advances them).
    [[nodiscard]] HWY_INLINE uint8_t emptyMaskFrom(T* in0End, T* in1End,
                                                   T* in2End, T* in3End) const {
        auto drained = [](const Merger<D>& s, T* end) {
            return unsigned(s.loadFrom == end || s.opposite == end);
        };
        return static_cast<uint8_t>(
                  drained(ab, in0End)      | drained(ab, in1End) << 1
                | drained(cd, in2End) << 2 | drained(cd, in3End) << 3);
    }
    [[nodiscard]] HWY_INLINE uint8_t emptyMask() const {
        return emptyMaskFrom(in[0].blockEnd, in[1].blockEnd,
                             in[2].blockEnd, in[3].blockEnd);
    }

    // childDrained — bit `slot` of the mask produceBatch/produceStream return:
    // child `slot` reached its input end during the merge and needs a refill.
    HWY_INLINE static bool childDrained(uint8_t drainedMask, unsigned slot) {
        return (drainedMask >> slot) & 1u;
    }

    // ---- Protocol (defined in RefillProtocol.hpp) ---------------------------
    // Seed and init: carries first, then the first pair fills.
    HWY_INLINE void seedPairCarries(D d);
    void seedJoinCarry(D d);
    template <Source source, Sink sink>
    void init(D d);

    // Produce: drive the join merger into a batch (produceBatch) or the final
    // output stream (produceStream), refilling the pairs as their L1 batches
    // drain; returns the 4-bit mask of children to refill before the next call.
    template <Source source, bool mask = false>
    HWY_INLINE void refillPairs(D d);
    template <Source source, bool mask = false, bool branchyRoot = false>
    HWY_INLINE HWY_FLATTEN void refillInputs(D d, T*& abFrontier, T*& cdFrontier,
                                             bool& abExhausted, bool& cdExhausted);
    template <Source source, bool mask = false>
    HWY_INLINE uint8_t produceBatchLoop(D d);
    template <Source source, bool mask = false, bool cap = false>
    HWY_INLINE uint8_t produceStreamLoop(D d);
    template <Source source>
    uint8_t produceBatch(D d);
    template <Source source, bool cap = false>
    uint8_t produceStream(D d);
    bool refillEmptyJoinInputs(D d);

    // Refill cascade (tree traversal): a node refills its OWN drained children,
    // recursively, through the `children` link.
    void refill(D d);
    HWY_INLINE void reseatPairHead(unsigned slot, T* oldEnd, T* fresh);
    void reseatDrainedChildren(D d, uint8_t drainedMask);
    template <bool cap = false>
    void stepAsRoot(D d);
    void driveInitAsRoot(D d);
};

} // namespace vmm::detail

} // namespace HWY_NAMESPACE
} // namespace hwy
HWY_AFTER_NAMESPACE();

PVSM_NO_IF_CONVERSION_END

// ============================================================================
//  RefillProtocol — how a MergerNode is driven (seed/init/produce/refill)
// ============================================================================
// The protocol of the 4-way merge node declared in MergerNode.hpp (which holds
// its state): seed the carries, init (first pair fills), produce a batch or the
// final stream while refilling the pairs' L1 batches, and the refill cascade the
// tree drives through each node's `children`. Out-of-class member definitions:
// the always-inline ones keep HWY_INLINE, every other one is marked `inline`
// explicitly (as its in-class definition implicitly was). Pinned no-if-conversion
// (NoIfConversion.hpp).

PVSM_NO_IF_CONVERSION_BEGIN

HWY_BEFORE_NAMESPACE();
namespace hwy {
namespace HWY_NAMESPACE {

namespace vmm::detail {

// Seed the carry from the opposite input (reversed — the descending
// carry under RSwapAD). Carry-only kernels hold no other register:
// the loadFrom side's first block is loaded by the steady loop
// itself, which also masks a sub-W run's single (= final) block.
template <class D>
HWY_INLINE void MergerNode<D>::PairView::seedCarry(D d, bool maskLeaf) {
    if (maskLeaf) {
        // Reverse a local, not m.carry: on SVE m.carry is a CarrySlot and
        // hn::Reverse would deduce that type instead of converting to Vec.
        const hn::VFromD<D> seeded =
            kernel::loadLeafMaskedSingleRun(d, m.opposite, b.blockEnd, b.realEnd);
        m.carry = hn::Reverse(d, seeded);
    } else {
        m.carry = kernel::loadCarry(d, m.opposite);
    }
    m.opposite += hn::Lanes(d);
}

// Routed-cursor invariant (Types.hpp, Merger), seam 1 of 5: leave the
// heads routed for the first fill. Guarded: a sub-W run's opposite
// already sits ON its block end after the +W advance — routing it
// would read past the run (user memory on in-place leaves), and an
// at-end cursor is exempt from the invariant anyway. Unrouted yet,
// so loadFrom is a's cursor and opposite b's: each is checked against
// its OWN end (a raw run's begin may equal the other's end, N1), and
// the route records the side for the sided leaf kernel.
template <class D>
HWY_INLINE void MergerNode<D>::PairView::routeIfLive() {
    const bool headsLive = m.loadFrom != a.blockEnd && m.opposite != b.blockEnd;
    if (headsLive) {
        T* const aHead = m.loadFrom;
        kernel::routeHeads(m.loadFrom, m.opposite);
        m.loadFromIsB = (m.loadFrom != aHead);
    }
}

// Refill the pair's L1 batch from ITS two streams — the single place
// where the node-level leaf/internal split lives. Internal pairs
// reset the end to capacity first and capture the real fill end (the
// kernel only writes the end on full exhaust).
template <class D>
template <Source source, bool mask>
HWY_INLINE void MergerNode<D>::PairView::refill(D d) {
    if constexpr (source == Source::Leaf) {
        kernel::mergeRunsToBatch<mask>(d, m, a, b);
    } else {
        m.outEnd = m.outCap;
        m.outEnd = kernel::mergeStreamsToBatch(d, m,
                                               a.blockEnd, b.blockEnd,
                                               a.exhausted, b.exhausted,
                                               m.out, &m.outEnd);
    }
}

// A child input refilled and its batch moved: swing whichever head
// sits on the pre-refill frontier onto the fresh batch, then re-route
// (routed-cursor invariant, seam 3 of 5).
template <class D>
HWY_INLINE void MergerNode<D>::PairView::reseatHead(T* oldEnd, T* fresh) {
    if      (m.loadFrom == oldEnd) m.loadFrom = fresh;
    else if (m.opposite == oldEnd) m.opposite = fresh;
    kernel::routeHeads(m.loadFrom, m.opposite);
}

template <class D>
HWY_INLINE void MergerNode<D>::seedPairCarries(D d) {
    abPair().seedCarry(d, maskLeaf);  abPair().routeIfLive();
    cdPair().seedCarry(d, maskLeaf);  cdPair().routeIfLive();
}

template <class D>
template <Source source, bool mask>
HWY_INLINE void MergerNode<D>::refillPairs(D d) {
    abPair().template refill<source, mask>(d);
    cdPair().template refill<source, mask>(d);
}

// Seed the join merger's carry from its cd-side L1 input, which MUST be
// non-empty: init drives an internal node's buffers non-empty first.
template <class D>
inline void MergerNode<D>::seedJoinCarry(D d) {
    join.carry = kernel::loadCarry(d, join.opposite);
    join.opposite += hn::Lanes(d);
}

// One init for the (source, sink) grid — what a fixed-K tree writes as
// separate per-role init functions. Seed the pair carries, run the first
// pair fills, then seed the join carry. The rule, at EVERY level: no carry
// is ever seeded from an empty buffer. Leaf pairs merge terminal runs, so
// their first fill always holds a block. Internal pairs read refillable
// children: the pair seed can consume a child's whole first batch (a
// one-block batch — a partial one, or MS_L2_ITEMS = W) and leave the pair
// pinned on it, so the one-shot fill comes up EMPTY and not exhausted; a
// join carry seeded from it would load guard paint and park join.opposite
// one block PAST cd.outEnd, where the `==` end compares never see it drain.
// So every internal node — the root and each non-root internal node alike —
// first drives both L1 buffers non-empty via the steady cascade (refill the
// empty pair, then refill/reseat the children it drained), then seeds.
// Terminating: primeBottomUp inits bottom-up, so the children are already
// primed and linked through `children`, and the leaf level always yields a
// block or exhausts (an exhausted pair's flush always writes one).
template <class D>
template <Source source, Sink sink>
inline void MergerNode<D>::init(D d) {
    seedPairCarries(d);
    // Leaf fills dispatch ONCE on maskLeaf (constant, perfectly-predicted
    // branch per merge); internal fills capture the actual fill end so a
    // partial first batch does not leave outEnd stale at capacity.
    if constexpr (source == Source::Leaf) {
        if (maskLeaf) refillPairs<source, true>(d);
        else          refillPairs<source, false>(d);
    } else {
        refillPairs<source>(d);
        while (refillEmptyJoinInputs(d)) {
            const uint8_t drained = emptyMask();
            if (drained == 0) break;       // nothing refillable; exhaust settles below
            reseatDrainedChildren(d, drained);
        }
    }
    seedJoinCarry(d);
}

// refillInputs — refill whichever join input (loadFrom and/or opposite)
// reached its L1 buffer end, then re-route the heads. The opposite side
// mirrors loadFrom (a no-op for equal full chunks; required for unequal/
// tiny runs, where the carry seed can leave `opposite` on its end). The
// pair gates (batch frontier + exhaust state) are read fresh here each
// call and handed back through the out-params so neither the refills nor
// the caller's kernel call re-read the four struct fields past the
// may_alias stores (measured load overhead — this path runs ~every 2
// output blocks, L1 = 2 SIMD blocks). THIS SEAM IS THE MEASURED OPTIMUM
// (ledger, pass 3): one driveJoin<Sink> re-measured +0.6% wall deep with
// clean methodology, and hoisting the gates across iterations was wall-
// neutral but +724 static insns of spill traffic. HWY_FLATTEN keeps the
// refill lambda inlined (~1 call/block otherwise).
template <class D>
template <Source source, bool mask, bool branchyRoot>
HWY_INLINE HWY_FLATTEN void MergerNode<D>::refillInputs(D d,
                                                        T*& abFrontier, T*& cdFrontier,
                                                        bool& abExhausted, bool& cdExhausted) {
    abFrontier = ab.outEnd; cdFrontier = cd.outEnd;
    abExhausted = ab.exhausted; cdExhausted = cd.exhausted;
    auto refillIfDrained = [&](T*& head) {
        const bool abDrained = head == abFrontier && !abExhausted;
        const bool cdDrained = head == cdFrontier && !cdExhausted;
        if (abDrained) {
            abPair().template refill<source, mask>(d);  head = ab.out;
            abFrontier = ab.outEnd; abExhausted = ab.exhausted;
        } else if (cdDrained) {
            cdPair().template refill<source, mask>(d);  head = cd.out;
            cdFrontier = cd.outEnd; cdExhausted = cd.exhausted;
        }
    };
    refillIfDrained(join.loadFrom);
    refillIfDrained(join.opposite);
    kernel::routeHeadsRoot<branchyRoot>(join.loadFrom, join.opposite);   // routed-cursor invariant, seam 4 of 5
}

// Produce one batch into the node's output buffer: drive the join merger
// until the batch is full or it must yield. An Internal source yields
// whenever a child input empties — the returned 4-bit mask tells the caller
// which children to refill before re-calling. A Leaf source's inputs are
// terminal (mask stays 0). Publishes the fill end in join.outEnd.
template <class D>
template <Source source, bool mask>
HWY_INLINE uint8_t MergerNode<D>::produceBatchLoop(D d) {
    T* out          = join.out;      // local cursor; join.out stays at the batch start
    T* outWindowEnd = join.outCap;   // shrinkable fill window end
    uint8_t childEmpty = 0;

    // in[].blockEnd are stable across the do-while (only the post-return
    // reseat advances them) — hoist once past the may_alias stores.
    [[maybe_unused]] T* const in0End = in[0].blockEnd; [[maybe_unused]] T* const in1End = in[1].blockEnd;
    [[maybe_unused]] T* const in2End = in[2].blockEnd; [[maybe_unused]] T* const in3End = in[3].blockEnd;

    do {
        T* abFrontier; T* cdFrontier; bool abExhausted; bool cdExhausted;
        refillInputs<source, mask>(d, abFrontier, cdFrontier, abExhausted, cdExhausted);
        out = kernel::mergeStreamsToBatch(d, join,
                        abFrontier, cdFrontier, abExhausted, cdExhausted,
                        out, &outWindowEnd);
        if constexpr (source == Source::Internal)
            childEmpty = emptyMaskFrom(in0End, in1End, in2End, in3End);
    } while (childEmpty == 0 && out < outWindowEnd);

    join.outEnd = out;   // publish the fill end
    return childEmpty;
}

// Drive the join merger writing the FINAL output stream (join.out IS the
// advancing output cursor, bounded by join.outEnd). Same yield contract as
// produceBatchLoop. Shallow roots route branchy (measured — see
// OddWay8Branchy.hpp): the standalone WAY=4 root and the odd 8-way subtree
// root; deep roots route branchless.
template <class D>
template <Source source, bool mask, bool cap>
HWY_INLINE uint8_t MergerNode<D>::produceStreamLoop(D d) {
    constexpr bool branchyRoot = (source == Source::Leaf);
    uint8_t childEmpty = 0;

    // in[].blockEnd stable across the do-while — hoist once.
    [[maybe_unused]] T* const in0End = in[0].blockEnd; [[maybe_unused]] T* const in1End = in[1].blockEnd;
    [[maybe_unused]] T* const in2End = in[2].blockEnd; [[maybe_unused]] T* const in3End = in[3].blockEnd;

    do {
        T* abFrontier; T* cdFrontier; bool abExhausted; bool cdExhausted;
        refillInputs<source, mask, branchyRoot>(d, abFrontier, cdFrontier, abExhausted, cdExhausted);
        kernel::mergeToStream<branchyRoot, cap>(d, join,
                        abFrontier, cdFrontier,
                        abExhausted, cdExhausted, join.outEnd);
        if constexpr (source == Source::Internal)
            childEmpty = emptyMaskFrom(in0End, in1End, in2End, in3End);
    } while (childEmpty == 0 && join.out < join.outEnd);

    return childEmpty;
}

// produceBatch / produceStream — the two intents the tree drives a node with.
// Each resolves the runtime `maskLeaf` flag to the compile-time `mask`
// template ONCE per call (a runtime branch inside the hot loop instead was
// measured 40->70 ops).
template <class D>
template <Source source>
inline uint8_t MergerNode<D>::produceBatch(D d) {
    if constexpr (source == Source::Leaf) {
        if (maskLeaf) return produceBatchLoop<source, true>(d);
    }
    return produceBatchLoop<source, false>(d);
}

template <class D>
template <Source source, bool cap>
inline uint8_t MergerNode<D>::produceStream(D d) {
    if constexpr (source == Source::Leaf) {
        if (maskLeaf) return produceStreamLoop<source, true, cap>(d);
    }
    return produceStreamLoop<source, false, cap>(d);
}

// Re-fill whichever of the join's L1 buffers is currently EMPTY, continuing
// from the present child cursors (an already-produced batch is never
// overwritten). Returns whether ANY input was empty-and-refillable — the
// internal-node init drive loops on exactly that fact. The caller reads the
// resulting child state via emptyMask() (command/query split).
template <class D>
inline bool MergerNode<D>::refillEmptyJoinInputs(D d) {
    const bool abEmptyAndRefillable =
        ab.outEnd == ab.out && !ab.exhausted;
    const bool cdEmptyAndRefillable =
        cd.outEnd == cd.out && !cd.exhausted;
    if (abEmptyAndRefillable) {
        abPair().template refill<Source::Internal>(d);  join.loadFrom = ab.out;
    }
    if (cdEmptyAndRefillable) {
        cdPair().template refill<Source::Internal>(d);  join.opposite = cd.out;
    }
    return abEmptyAndRefillable || cdEmptyAndRefillable;
}

// ---- Refill cascade (tree traversal): a node refills its OWN drained
//      children, recursively, through the `children` link.

// refill — make this node's output non-empty again. A leaf-merging node
// re-merges raw runs; an internal node re-merges its two L1 buffers, then
// refills whichever of its children drained.
template <class D>
inline void MergerNode<D>::refill(D d) {
    if (children.empty()) { produceBatch<Source::Leaf>(d); return; }  // leaf: raw runs
    reseatDrainedChildren(d, produceBatch<Source::Internal>(d));
}

// reseatPairHead — child `slot` just refilled: its batch moved; the
// feeding pair swings its head and re-routes (PairView::reseatHead).
template <class D>
HWY_INLINE void MergerNode<D>::reseatPairHead(unsigned slot, T* oldEnd, T* fresh) {
    pairFeeding(slot).reseatHead(oldEnd, fresh);
}

// reseatDrainedChildren — walk the four children once: refill each one the
// merge drained (unless already exhausted), swing the pair head onto its
// fresh output, and republish its end + exhaust. Read AFTER the refill,
// in[slot].blockEnd is still the pre-refill frontier (refill mutates the
// child; only attachChild below republishes it) — reading it late keeps the
// value out of a register across the recursive call.
template <class D>
inline void MergerNode<D>::reseatDrainedChildren(D d, uint8_t drainedMask) {
    for (unsigned slot = 0; slot < 4; ++slot) {
        if (childDrained(drainedMask, slot) && !children[slot].exhausted()) {
            children[slot].refill(d);
            reseatPairHead(slot, /*oldEnd=*/in[slot].blockEnd,
                           /*fresh=*/children[slot].outputCursor());
        }
        attachChild(slot, children[slot]);   // republish this child's end + exhaust
    }
}

// stepAsRoot — one root batch (this node IS the tree root, WAY>=16): produce
// a batch of FINAL output, then refill/reseat whichever children drained.
template <class D>
template <bool cap>
inline void MergerNode<D>::stepAsRoot(D d) {
    reseatDrainedChildren(d, produceStream<Source::Internal, cap>(d));
}

// driveInitAsRoot — root init (WAY>=16): the internal init writing the final
// stream. The drive-non-empty-then-seed loop is init's, shared with every
// non-root internal node.
template <class D>
inline void MergerNode<D>::driveInitAsRoot(D d) {
    init<Source::Internal, Sink::Stream>(d);
}

} // namespace vmm::detail

} // namespace HWY_NAMESPACE
} // namespace hwy
HWY_AFTER_NAMESPACE();

PVSM_NO_IF_CONVERSION_END

// ============================================================================
//  Tree — pool/buffer sizing + the Tree (power-of-4) merge tree
// ============================================================================
// The shared sizing/allocation prelude and the Tree class: a power-of-4
// tree that owns its pool, its flat node array, and the root drive over the
// node graph. Pinned no-if-conversion (NoIfConversion.hpp): the refill cascade
// is the short-run hot path and inlines the node kernels.

PVSM_NO_IF_CONVERSION_BEGIN

HWY_BEFORE_NAMESPACE();
namespace hwy {
namespace HWY_NAMESPACE {

namespace vmm::detail {

namespace hn = hwy::HWY_NAMESPACE;

// Pool-base alignment. HWY_ALIGNMENT (>= vector width and >= cache line on
// every Highway target) covers both needs: vector-width alignment for the block
// stores, and no W-block access split across cache lines.
inline constexpr size_t poolAlign = HWY_ALIGNMENT;

// std::vector allocator that (a) default-initializes — scalars stay
// UNINITIALIZED, skipping the multi-MB zero-fill per merge — and (b) returns
// poolAlign-aligned storage. Sound because no slot is READ before it is WRITTEN
// (not because the whole pool is written up front): build() paints every guard
// region (the root's pair buffers and their pads MIN; every deeper buffer and
// pad and the sentinel block MAX), and an output region (the pool tail,
// DualTree::outputOwned) is read only below the producer's output cursor, i.e.
// only where the root has already stored.
template <class U>
struct DefaultInitAllocator {
    using value_type = U;
    DefaultInitAllocator() noexcept = default;
    template <class V>
    DefaultInitAllocator(const DefaultInitAllocator<V>&) noexcept {}

    U* allocate(size_t n) {
        return static_cast<U*>(
            ::operator new(n * sizeof(U), std::align_val_t{poolAlign}));
    }
    void deallocate(U* p, size_t) noexcept {
        ::operator delete(p, std::align_val_t{poolAlign});
    }

    // The one override that earns its keep: default-init (NOT value-init) on a
    // no-arg construct. Everything else falls through to allocator_traits.
    template <class V>
    void construct(V* p) noexcept(std::is_nothrow_default_constructible_v<V>) {
        ::new (static_cast<void*>(p)) V;
    }

    template <class V>
    bool operator==(const DefaultInitAllocator<V>&) const noexcept { return true; }
};

// ---------------------------------------------------------------------------
// Buffer size helpers (runtime, Highway-aware)
// ---------------------------------------------------------------------------

// Round a count up to a whole number of SIMD blocks (W lanes): cursors advance
// in whole W-blocks, so run and buffer ends are W-rounded.
inline size_t roundUpToLanes(size_t items, size_t W) {
    return (items + W - 1) / W * W;
}

// Fixed, tuned intermediate buffer sizes; a runtime cache-/problem-aware rule
// did NOT beat them. The env overrides exist solely so mergeSizeSweep can re-map
// the response surface on a new machine; read exactly once into this snapshot.
// An override is rounded UP to a multiple of W (at least W) by the helpers
// below: the kernels advance their cursors in whole W-blocks and stop on `!=`,
// so a window that is not a multiple of W would run past its end. build()
// rounds the sizes it derives from them (the l2BufN / 8 fill-cap floor) too.
struct BufferOverrides {
    size_t l1;   // items, 0 = use the tuned default
    size_t l2;
};
inline const BufferOverrides& bufferOverrides() {
    static const BufferOverrides cfg = [] {
        auto env = [](const char* name) -> size_t {
            const char* v = std::getenv(name);
            return v ? static_cast<size_t>(std::strtoull(v, nullptr, 0)) : 0;
        };
        return BufferOverrides{env("MS_L1_ITEMS"), env("MS_L2_ITEMS")};
    }();
    return cfg;
}

// L1 buffer (odd intermediate levels + the join inputs). Must stay hot in L1;
// growing it only hurts (measured). Do NOT scale this up. An MS_L1_ITEMS
// override is rounded up to a multiple of W.
template <class D>
size_t computeL1BufferItems(D d) {
    const size_t W = hn::Lanes(d);
    if (size_t o = bufferOverrides().l1) return roundUpToLanes(std::max(o, W), W);
    return std::max(size_t{2} * W, size_t{32});
}

// L2 buffer (even intermediate levels), in ITEMS. The 256 is a LANES MULTIPLIER
// (256 vectors), NOT a run/bucket count — do not conflate it with WAY. Tuned to
// 4096: fewer refills = fewer DRAM passes; saturates ~4096-8192. The tree has NO
// hard run-count cap (WAY = next pow-4 >= runs, all buffers dynamic) — beyond
// the measured range (~256 runs) it is untuned, not limited. An MS_L2_ITEMS
// override is rounded up to a multiple of W (and so is the l2BufN / 8 term
// build() derives from it).
template <class D>
size_t computeL2BufferItems(D d) {
    const size_t W = hn::Lanes(d);
    if (size_t o = bufferOverrides().l2) return roundUpToLanes(std::max(o, W), W);
    return std::max(size_t{256} * W, size_t{4096});
}

// Output-overshoot slack for an UNCAPPED root drive (streaming-pull path and the
// dual tree's subtree batch buffers, which overshoot into their own pool slack instead
// of masking). The roots are `<`-bounded, so the final block straddles by at
// most W-1; two vectors is the conservative floor. (The capped external-dest
// path needs no slack.)
template <class D>
size_t mergeRunsToBufferTailItems(D d) {
    return size_t{2} * hn::Lanes(d);
}

// ---------------------------------------------------------------------------
// Tree-geometry helpers — name the arithmetic that sizes and wires a 4-ary tree
// of 4-way nodes, so build() reads as its narration. All build-time.
// ---------------------------------------------------------------------------

// WAY, the tree's fan-out: the smallest power of four covering the runs.
inline unsigned nextPowerOfFour(size_t runs) {
    unsigned way = 4;
    while (way < runs) way *= 4;
    return way;
}

// Nodes in a tree of `levels` 4-way levels: 1 + 4 + ... + 4^(levels-1)
// = (4^levels - 1) / 3  (1, 5, 21, 85 for 1..4 levels).
inline unsigned fourAryNodeCount(unsigned levels) {
    return ((1u << (2u * levels)) - 1u) / 3u;
}

// Nodes on the k-th 4-way level (k = 0 is the root level): 4^k.
inline unsigned fourwayLevelWidth(unsigned level) {
    return 1u << (2u * level);
}

// Flat 4-ary node layout (root = node 0, node n's four children = 4n+1..4n+4):
// step from a node to its parent and to the child slot it fills there.
inline unsigned parentOf(unsigned nodeIdx)     { return (nodeIdx - 1) / 4; }
inline unsigned slotInParent(unsigned nodeIdx) { return (nodeIdx - 1) % 4; }

// ===========================================================================
// Tree — a power-of-4 (WAY) merge tree over already-sorted runs. It OWNS
// its buffer pool, its flat node array, and the tree geometry; the refill
// cascade itself lives on the NODE (a node refills its own drained children
// through its `children` link), so the tree just builds the graph and drives
// the root: to completion with run(), or one root batch at a time via
// step()/pull() (streaming). The dual tree (DualTree) composes two of these
// under a binary head.
// ===========================================================================
template <class D>
class Tree {
    using T   = hn::TFromD<D>;
    using Node = MergerNode<D>;

public:
    Tree() = default;   // default-built; DualTree holds two, filled by build

    // Build a WAY=next-power-of-4(runs.size()) tree over `runs`. Non-null
    // `externalOut`: the root writes the merged output straight there;
    // otherwise it fills an owned pool region drained by step()/output().
    // `capTail` masks the root's final straddling store exactly at outputEnd
    // (external contiguous dest) instead of overshooting into pad.
    // Precondition: runs.size() >= 2.
    Tree(D d, const std::vector<RunSpan<D>>& runs,
              T* externalOut = nullptr, bool capTail = false) { build(d, runs, externalOut, capTail); }

    // driveTo — THE production primitive: advance the root's output cursor to
    // at least `bound` (a floor within the aimed window; production is
    // batch-granular, so the cursor may overshoot it). A WAY==4 tree's root IS
    // a leaf-merging node — terminal inputs never yield, so one call produces
    // its whole aimed window; a deeper root produces one batch per step.
    // run/pull (and the dual tree's Subtree::recycle, via aim+run) are adapters
    // that only choose the bound.
    template <bool cap = false>
    void driveTo(T* bound) {
        Node& r = nodeStore[0];
        if (r.children.empty()) {
            if (r.outputCursor() < bound) r.template produceStream<Source::Leaf, cap>(tag);
            return;
        }
        while (r.outputCursor() < bound) r.template stepAsRoot<cap>(tag);
    }

    // Drive the root to its current output bound. cap masks the final store at
    // outputEnd (external dest) vs overshooting into pool slack (pull).
    template <bool cap = false>
    void run() { driveTo<cap>(root().outputBound()); }

    // Re-aim the root's output window to [out, end) — the dual tree recycles a
    // small batch buffer per side, driving one bounded window at a time.
    HWY_INLINE void aimRoot(T* out, T* end) { root().aimOutput(out, end); }

    // pull — streaming consumption: copy up to maxItems already-produced items
    // into `out`, driving the root past the served frontier as needed.
    // `produced` (caller-owned) counts items handed out across pulls. Requires
    // an internal output buffer (no external dest). Returns items served.
    size_t pull(T* out, size_t maxItems, size_t& produced) {
        const size_t totalN = total;
        size_t served = 0;
        while (served < maxItems && produced < totalN) {
            // Produced into the buffer but not yet handed out.
            const size_t buffered =
                std::min<size_t>(root().outputCursor() - outBuffer, totalN);
            if (buffered > produced) {
                const size_t take = std::min(buffered - produced, maxItems - served);
                std::memcpy(out + served, outBuffer + produced, take * sizeof(T));
                produced += take;
                served   += take;
                continue;
            }
            // Buffer drained to `produced` — produce at least one item past the
            // served frontier (bound <= outputEnd since produced < totalN; the
            // root's overshoot slack makes the bound always reachable).
            driveTo(outBuffer + produced + 1);
        }
        return served;
    }

    HWY_INLINE T*     outputCursor()     { return root().outputCursor(); }  // how far the root has produced
    HWY_INLINE size_t totalItems() const { return total; }
    HWY_INLINE T*          output()           { return outBuffer; }
    HWY_INLINE T*          outputEnd()        { return outBuffer + total; }

private:
    HWY_INLINE Node& root() { return nodeStore[0]; }

    // build — plan the pool, allocate + paint guards, wire the node graph,
    // and prime it bottom-up. On return the tree produces from output().
    //
    // Pool layout is PER NODE, in node order (root first, then each level
    // left-to-right); every buffer is followed by a W pad:
    //   node 0:   [ ab | cd ]            output = dest or the pool tail
    //   node n>0: [ ab | cd | batch ]    batch = what the parent reads
    // then the shared MAX sentinel block and (no external dest) the output.
    // Leaf runs are merged IN PLACE from the caller's memory — no pool space.
    void build(D d, const std::vector<RunSpan<D>>& runs, T* externalOut, bool capTail) {
        tag = d;
        total = 0;
        for (const RunSpan<D>& run : runs) total += run.size();

        // ---- Geometry: a 4-ary tree of 4-way nodes (nothing persisted — the
        // drive paths read the node graph) ------------------------------------
        const unsigned way       = nextPowerOfFour(runs.size());
        const unsigned depths    = static_cast<unsigned>(std::bit_width(way)) / 2;
        const unsigned nodeCount = fourAryNodeCount(depths);
        const unsigned leafNodes = fourwayLevelWidth(depths - 1);

        // ---- Buffer sizing ---------------------------------------------------
        // Two sizes cover the whole tree: every node's ab/cd pair buffers
        // (tuned L1) and every non-root node's batch buffer (tuned L2). Both
        // are capped by the problem: no buffer needs more capacity than the
        // stream, and the guard fill below scales with pool CAPACITY, so small
        // buckets on wide trees cap at ~3*total/way (ledger: uncapped, the fill
        // dwarfed the merge 5-10x; the floor stays above the WAY>64 guard-leak
        // edge, and the cap is GLOBAL to preserve the L2>L1 relationship).
        const size_t W        = hn::Lanes(d);
        const size_t pad      = W;   // per-buffer SIMD over-read guard
        const size_t l1BufN   = computeL1BufferItems(d);
        const size_t l2BufN   = computeL2BufferItems(d);
        const size_t bufFloor = std::max(size_t{2} * W, size_t{32});
        const size_t fillCap  =
            std::min(roundUpToLanes(total, W),                                 // the stream
                     std::max(std::max(roundUpToLanes(l2BufN / 8, W), bufFloor),   // leak-safe floor
                              roundUpToLanes(3 * total / way, W)));           // ~data share
        auto capped = [&](size_t tuned) {
            return std::clamp(fillCap, std::min(bufFloor, tuned), tuned);
        };
        const size_t pairBufN  = capped(l1BufN);
        const size_t batchBufN = capped(l2BufN);

        // ---- Pool plan: closed-form offsets (all non-root regions are equal) -
        const size_t pairRegion = 2 * (pairBufN + pad);           // [ab|cd]
        const size_t nodeRegion = pairRegion + batchBufN + pad;   // + [batch]
        auto regionOf = [&](unsigned n) -> size_t {
            return (n == 0) ? 0 : pairRegion + (n - 1) * nodeRegion;
        };
        const size_t sentinelOfs = regionOf(nodeCount);   // one past the last node
        const size_t outputOfs   = sentinelOfs + W + pad;
        const size_t outSlack    = mergeRunsToBufferTailItems(d);
        const bool hasExternal = (externalOut != nullptr);
        const size_t poolItems =
            outputOfs + (hasExternal ? size_t{0} : total + outSlack);
        pool.resize(poolItems);   // default-init: no redundant zero-fill
        T* const poolBase      = pool.data();
        T* const sentinelBlock = poolBase + sentinelOfs;

        // ---- Guards: ROLE-based ----------------------------------------------
        // MIN in the root's two pair buffers — the root (load-at-top) routes
        // right after advancing, so a head on a buffer's frontier reads that slot
        // as a scalar: the pad or unwritten paint (MIN WINS the compare and pins
        // the head for a refill) or an earlier fill's item (a lower bound on the
        // pair's next item, so the route stays correct). Never loaded as data.
        // MAX in every deeper buffer: likewise only a routing read at a drained
        // end, not load-bearing (the batch kernel re-derives the drained side
        // from its cursors). Only the sentinel block is loaded as data (empty
        // and padding leaf slots): its MAX bubbles to the discarded tail.
        const T MIN = hwy::NegativeInfOrLowestValue<T>();
        const T MAX = hwy::PositiveInfOrHighestValue<T>();
        std::fill(poolBase, poolBase + pairRegion, MIN);
        std::fill(poolBase + pairRegion, poolBase + outputOfs, MAX);

        // ---- Output: the caller's buffer or the pool tail ---------------------
        outBuffer = hasExternal ? externalOut : poolBase + outputOfs;
        // Guard the overshoot slack (defensive: the slack only absorbs the root's
        // straddling store; nothing reads a slack slot that store did not write)
        // — SKIPPED when capping (the dest tail is
        // the next contiguous bucket; the capped root never overshoots it).
        if (!capTail)
            std::fill(outBuffer + total, outBuffer + total + outSlack, MAX);

        // ---- Leaf slots: in-place runs; empty and padding slots alias the
        // sentinel block (an exhausted-from-the-start input; reads only) -------
        std::vector<T*> leafBegin(way, sentinelBlock);
        std::vector<T*> leafEnd  (way, sentinelBlock + W);
        std::vector<T*> leafReal (way, sentinelBlock + W);
        for (size_t s = 0; s < runs.size(); ++s) {
            if (runs[s].size() == 0) continue;              // keep the sentinel slot
            T* base = const_cast<T*>(runs[s].begin);        // sound: leaves are read-only
            leafBegin[s] = base;
            leafEnd[s]   = base + roundUpToLanes(runs[s].size(), W);
            leafReal[s]  = base + runs[s].size();
        }

        // ---- Wire the node graph ----------------------------------------------
        auto abOf    = [&](unsigned n) { return poolBase + regionOf(n); };
        auto cdOf    = [&](unsigned n) { return abOf(n) + pairBufN + pad; };
        auto batchOf = [&](unsigned n) { return cdOf(n) + pairBufN + pad; };

        nodeStore.resize(nodeCount);   // 0-based: root at [0], node n's children at 4n+1..4n+4
        const unsigned firstLeafNode = nodeCount - leafNodes;

        for (unsigned n = 0; n < nodeCount; ++n) {
            const bool isLeafNode = (n >= firstLeafNode);

            T* pairBuf[2] = { abOf(n), cdOf(n) };
            T* pairEnd[2] = { pairBuf[0] + pairBufN, pairBuf[1] + pairBufN };
            T* outP       = (n == 0) ? outBuffer         : batchOf(n);
            T* outEndP    = (n == 0) ? outBuffer + total : batchOf(n) + batchBufN;

            // Inputs: the four leaf slots, or the four children's batch buffers.
            T* ins[4]; T* insEnd[4];
            for (unsigned c = 0; c < 4; ++c) {
                if (isLeafNode) {
                    const unsigned slot = 4 * (n - firstLeafNode) + c;
                    ins[c] = leafBegin[slot];      insEnd[c] = leafEnd[slot];
                } else {
                    const unsigned child = 4 * n + 1 + c;
                    ins[c] = batchOf(child);       insEnd[c] = batchOf(child) + batchBufN;
                }
            }

            nodeStore[n].initialize(ins, insEnd, pairBuf, pairEnd, outP, outEndP);
            if (isLeafNode)
                nodeStore[n].setLeafReals(&leafReal[4 * (n - firstLeafNode)]);
            else
                nodeStore[n].children = std::span<Node>(nodeStore).subspan(4u * n + 1, 4);
        }

        primeBottomUp(d, depths);
    }

    // primeBottomUp — the initialization sequence: leaf-merging nodes first
    // (each produces its first batch and publishes into its parent), then the
    // internal levels, then the root drive. In the flat root-first layout,
    // level k occupies [fourAryNodeCount(k), fourAryNodeCount(k+1)).
    void primeBottomUp(D d, unsigned depths) {
        if (depths == 1) {   // a single node is both leaf-merger and root
            nodeStore[0].template init<Source::Leaf, Sink::Stream>(d);
            return;
        }

        auto level = [](unsigned k) {
            return std::views::iota(fourAryNodeCount(k), fourAryNodeCount(k + 1))
                 | std::views::reverse;
        };

        for (unsigned idx : level(depths - 1)) {
            nodeStore[idx].template init<Source::Leaf, Sink::Batch>(d);
            nodeStore[idx].template produceBatch<Source::Leaf>(d);
            nodeStore[parentOf(idx)].attachChild(slotInParent(idx), nodeStore[idx]);
        }

        for (unsigned lvl = depths - 2; lvl > 0; --lvl) {
            for (unsigned idx : level(lvl)) {
                nodeStore[idx].template init<Source::Internal, Sink::Batch>(d);
                nodeStore[idx].template produceBatch<Source::Internal>(d);
                // A one-shot fill can hand up an EMPTY first batch when a
                // small, refillable child drains mid-fill — re-run the cascade
                // until the node yields a batch or truly exhausts, so no parent
                // ever seeds a pair carry from an empty child batch (init
                // itself seeds the join carry only from non-empty buffers).
                while (nodeStore[idx].outputCursor() == nodeStore[idx].outputBound()
                       && !nodeStore[idx].exhausted()) {
                    nodeStore[idx].refill(d);
                }
                nodeStore[parentOf(idx)].attachChild(slotInParent(idx), nodeStore[idx]);
            }
        }

        nodeStore[0].driveInitAsRoot(d);
    }

    // Owned state. The nodes and their `children` spans all point into
    // nodeStore's buffer, which keeps its addresses across a move, so a
    // moved-from Tree stays valid — DualTree moves two of these in.
    D           tag{};
    std::vector<T, DefaultInitAllocator<T>> pool;
    std::vector<Node>  nodeStore;
    T*          outBuffer = nullptr;
    size_t total     = 0;
};

} // namespace vmm::detail

} // namespace HWY_NAMESPACE
} // namespace hwy
HWY_AFTER_NAMESPACE();

PVSM_NO_IF_CONVERSION_END

// ============================================================================
//  DualTree — the binary-head merge tree (8/32/128-way)
// ============================================================================
// A run count whose power-of-2 ceiling is an ODD exponent would waste a whole
// binary level as padding in a pure power-of-4 tree. DualTree instead splits the
// runs into two balanced power-of-4 Trees joined by one binary head; every Tree
// invariant (masked leaves, per-WAY caps) is inherited unchanged. Pinned
// no-if-conversion (NoIfConversion.hpp). The odd/even decision itself lives at the entry
// (useDualTree in Entry.hpp), not here — this type only builds the shape.

PVSM_NO_IF_CONVERSION_BEGIN

HWY_BEFORE_NAMESPACE();
namespace hwy {
namespace HWY_NAMESPACE {

namespace vmm::detail {

namespace hn = hwy::HWY_NAMESPACE;

// ===========================================================================
// DualTree — two balanced HALF-WAY power-of-4 subtrees under a single binary
// head. Each half produces its output one small RECYCLED batch at a time
// (cache-resident, re-driven on demand); the head merges the two batch streams
// into the final output, so the halves are never fully materialized.
// ===========================================================================
template <class D>
class DualTree {
    using T = hn::TFromD<D>;

public:
    DualTree() = default;

    // Build both HALF-WAY subtrees, prime one batch from each, and seed the
    // binary head over the two batch buffers. Non-null `externalOut`: the head
    // writes the merged output straight there. Precondition: useDualTree(runs).
    DualTree(D d, const std::vector<RunSpan<D>>& runs, T* externalOut = nullptr) : tag(d) {
        const size_t mid = runs.size() / 2;
        side[0].tree = Tree<D>(d, {runs.begin(), runs.begin() + mid});
        side[1].tree = Tree<D>(d, {runs.begin() + mid, runs.end()});

        // useDualTree() guarantees both halves are non-empty, so each first
        // batch has real data and the head's carry seeds from valid items.
        side[0].recycle(d);
        side[1].recycle(d);

        // The head is seeded UNROUTED: loadFrom = left's first block A0, the
        // carry = right's first block B0. The first step is right whatever the
        // heads compare: every other item is >= all of A0 or >= all of B0, so
        // RSwapAD(A0, B0) emits exactly the W global smallest. mergeToStream
        // routes right after that first load (load, advance, route); from then
        // on the carry holds only items <= their own side's next head, the
        // state every routed load relies on. `opposite` may land on the right
        // half's frontier (a one-block batch): that slot is the MIN guard
        // recycle() wrote, inside the half's 2W output slack.
        head.m.loadFrom = side[0].tree.output();
        head.m.opposite = side[1].tree.output();
        head.m.carry = kernel::loadCarry(d, head.m.opposite);
        head.m.opposite += hn::Lanes(d);

        if (externalOut) {
            outBuffer = externalOut;
        } else {
            outputOwned.resize(totalItems() + mergeRunsToBufferTailItems(d));
            outBuffer = outputOwned.data();
        }
        head.m.out = outBuffer;
    }

    // Drive the head until its output cursor reaches `untilOut` (the global end
    // for a full drive, or a chunk bound for an incremental pull). Resumable:
    // the head cursors/carry persist across calls. When a half drains its
    // batch, recycle that side and re-route the heads.
    template <bool cap = false>
    void run(T* untilOut) { head.template runTo<cap>(tag, untilOut, side[0], side[1]); }

    size_t totalItems() const { return side[0].total() + side[1].total(); }
    T*          output()           { return outBuffer; }
    T*          outputEnd()        { return outBuffer + totalItems(); }

    // pull — streaming consumption. The halves stay recycled/cache-resident, so
    // the head materializes the whole output on the first pull that needs data
    // (its own cursor is the completion flag), then serves copies.
    size_t pull(T* out, size_t maxItems, size_t& produced) {
        if (head.m.out < outputEnd()) run<false>(outputEnd());
        size_t take = std::min(maxItems, totalItems() - produced);
        std::memcpy(out, outBuffer + produced, take * sizeof(T));
        produced += take;
        return take;
    }

private:
    // One recycled half: a power-of-4 Tree united with the cursor state the head
    // reads off it — the current batch frontier and how much the half has
    // emitted. NOT an alias for Tree: `produced` is cumulative output that the
    // tree's rewinding batch buffer erases from its own cursor, so the half
    // holds it. Exhaustion and recycling are the half's OWN behavior.
    struct Subtree {
        Tree<D> tree;
        T*      frontier = nullptr;   // end of the current recycled batch
        size_t  produced = 0;         // items emitted so far (survives the rewind)

        size_t total() const { return tree.totalItems(); }
        // produced may overshoot total by up to W-1 MAX-pad items on the final
        // block; >= is the exhaustion test. Exhaustion is a PREDICATE, not a
        // flag (one owner per fact) — the kernel takes it as the bool it is.
        bool exhausted() const { return produced >= total(); }

        // Recycle one batch into the half's output buffer, capped to
        // min(L2, remaining) — a count the subtree is GUARANTEED to reach, so
        // the last partial batch can never spin. Writes the MIN guard at the
        // new frontier so the head pins there exactly as on a MIN-guarded
        // level-1 buffer.
        void recycle(D d) {
            const size_t batchCap =
                std::min(computeL2BufferItems(d), total() - produced);
            tree.aimRoot(tree.output(), tree.output() + batchCap);
            tree.template run<false>();
            frontier = tree.outputCursor();
            produced += static_cast<size_t>(frontier - tree.output());
            *frontier = hwy::NegativeInfOrLowestValue<T>();
        }
    };

    D    tag{};
    Subtree side[2];                                 // [0]=left, [1]=right
    // The binary head: joins the two halves' batch streams. NOT a tree — a
    // bare merger (two routed cursors into the halves' batch buffers + carry;
    // outEnd/outCap unused, the root kernel is bounded by the caller's
    // `untilOut`) plus the resume logic that recycles whichever half pins it.
    // Persists across chunked pulls.
    struct BinaryHead {
        Merger<D> m;

        // Drive the head until its output cursor reaches `untilOut`.
        // Resumable: when the kernel pins m.loadFrom at a drained half's
        // frontier, THAT half is the one that must produce more — recycle it,
        // rewind onto its fresh batch, re-route.
        template <bool cap>
        void runTo(D d, T* untilOut, Subtree& left, Subtree& right) {
            while (m.out < untilOut) {
                kernel::mergeToStream<false, cap>(d, m, left.frontier, right.frontier,
                                                  left.exhausted(), right.exhausted(), untilOut);
                if (m.out >= untilOut) break;
                Subtree* pinned = m.loadFrom == left.frontier  && !left.exhausted()  ? &left
                                : m.loadFrom == right.frontier && !right.exhausted() ? &right
                                : nullptr;
                if (!pinned) break;   // both halves exhausted and drained by the kernel tail
                pinned->recycle(d);
                // Seam 5 of the routed-cursor invariant (Types.hpp, Merger): the
                // fresh batch's head must be compared with the other half's
                // cursor before the next load. That cursor is mid-batch (real
                // data) or ON the other half's frontier, whose MIN guard wins the
                // compare and pins loadFrom there: exhausted -> the next kernel
                // call drains this batch against the carry; live -> that call
                // is empty and this loop recycles the other half. A frontier
                // stays below total + W, so the guard read is in bounds.
                m.loadFrom = pinned->tree.output();
                kernel::routeHeads(m.loadFrom, m.opposite);
            }
        }
    };
    BinaryHead head;
    // When no external dest. Left unpainted (DefaultInitAllocator): pull() first
    // drives the head to outputEnd(), then copies only [produced, total); the
    // 2W slack past total only absorbs the head's straddling store.
    std::vector<T, DefaultInitAllocator<T>> outputOwned;
    T*           outBuffer = nullptr;                // == externalOut or outputOwned.data()
};

} // namespace vmm::detail

} // namespace HWY_NAMESPACE
} // namespace hwy
HWY_AFTER_NAMESPACE();

PVSM_NO_IF_CONVERSION_END
// Entry — merge (drive-all) + the streaming pipeline (Passthrough/select/MergeStream).

// ============================================================================
//  Entry — merge (drive-all) + the streaming pipeline (Passthrough/select/MergeStream)
// ============================================================================
// The two ways to consume a merge: `merge` drives to completion straight into
// the caller's buffer (cached + capped); `MergeStream` is the pull-based
// chunked producer. Both share the same run-count dispatch. Pinned
// no-if-conversion (NoIfConversion.hpp).

PVSM_NO_IF_CONVERSION_BEGIN

HWY_BEFORE_NAMESPACE();
namespace hwy {
namespace HWY_NAMESPACE {

namespace vmm::detail {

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

} // namespace vmm::detail

} // namespace HWY_NAMESPACE
} // namespace hwy
HWY_AFTER_NAMESPACE();

PVSM_NO_IF_CONVERSION_END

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


// ============================================================================
//  Hardware — cache topology read from the OS (static, detected once)
// ============================================================================
// What the auto bucket count needs from the machine: the size of one last-level
// cache instance, how many logical processors share it, how many instances there
// are, and the L1d size. Read once from the OS — no CPUID tables, no probes, no
// timing, no dependency:
//   Linux (x86, Arm, ...)  /sys/devices/system/cpu/cpu*/cache/index*/
//                          {level,type,size,shared_cpu_list}
//   Windows                GetLogicalProcessorInformationEx(RelationCache); the
//                          sharers are the bits of each cache's GroupMask
//   macOS                  sysctlbyname: hw.perflevel0.* (Apple silicon, the
//                          performance cores), else hw.*
// A machine without an L3 (Apple silicon, many Arm cores) reports its L2 as the
// last level: l3Level = 2 and the l3* values describe the L2. Anything the OS does
// not report stays 0 here; the Profile (Profile.hpp) then falls back to an explicit
// default and marks the field `default`. Nothing here asserts.

// Standard headers unconditionally (tools/amalgamate.py de-duplicates includes, so
// one inside a platform branch would be the only copy); OS headers per platform.
#include <charconv>
#include <fstream>
#include <string>
#include <string_view>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>        // same guards as Highway's hwy/timer.h
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/types.h>
#endif

namespace PVSM { namespace detail {

    // What the OS reports about the caches. 0 = not reported.
    struct CacheTopology {
        std::size_t l1dBytes     = 0;   // largest L1d instance
        std::size_t l3Bytes      = 0;   // largest last-level instance (L3; L2 if no L3)
        std::size_t l3Sharers    = 0;   // logical processors sharing that instance
        std::size_t l3Instances  = 0;   // instances of the last level
        std::size_t l3TotalBytes = 0;   // their sum
        unsigned    l3Level      = 0;   // 3, or 2 when there is no L3
    };

    // One data/unified cache instance, as the OS lists it.
    struct CacheInstance {
        unsigned    level;
        std::size_t bytes;
        std::size_t sharers;
    };

    // Reduce the instance list: the largest L1d; the largest instance of the last
    // level (L3, else L2) with ITS sharer count (first one on a size tie), the
    // instance count and the total of that level.
    inline CacheTopology summarizeCaches(const std::vector<CacheInstance>& caches) {
        CacheTopology t;
        for (const CacheInstance& c : caches)
            if (c.level == 1) t.l1dBytes = std::max(t.l1dBytes, c.bytes);
        for (unsigned level : {3u, 2u}) {
            for (const CacheInstance& c : caches) {
                if (c.level != level || c.bytes == 0) continue;
                if (c.bytes > t.l3Bytes) { t.l3Bytes = c.bytes; t.l3Sharers = c.sharers; }
                ++t.l3Instances;
                t.l3TotalBytes += c.bytes;
            }
            if (t.l3Instances) { t.l3Level = level; break; }
        }
        return t;
    }

#if defined(_WIN32)

    inline std::vector<CacheInstance> listCaches() {
        std::vector<CacheInstance> caches;
        DWORD len = 0;
        GetLogicalProcessorInformationEx(RelationCache, nullptr, &len);
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || len == 0) return caches;
        std::vector<std::uint64_t> buf((len + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t));
        auto* first = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data());
        if (!GetLogicalProcessorInformationEx(RelationCache, first, &len)) return caches;
        // One record per cache instance. GroupMask is the instance's processors in
        // its group (a cache spanning processor groups — > 64 logical processors on
        // one L3 — would be undercounted; no such part exists today).
        for (DWORD off = 0; off < len;) {
            const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
                reinterpret_cast<const char*>(first) + off);
            if (info->Relationship == RelationCache) {
                const CACHE_RELATIONSHIP& c = info->Cache;
                if (c.Type == CacheData || c.Type == CacheUnified)
                    caches.push_back({ c.Level, c.CacheSize,
                        static_cast<std::size_t>(std::popcount(
                            static_cast<std::uint64_t>(c.GroupMask.Mask))) });
            }
            off += info->Size;
        }
        return caches;
    }

#elif defined(__APPLE__)

    // A sysctl integer (32- or 64-bit), 0 when the name does not exist.
    inline std::uint64_t sysctlValue(const char* name) {
        std::uint64_t v = 0;
        std::size_t len = sizeof v;
        if (sysctlbyname(name, &v, &len, nullptr, 0) != 0) return 0;
        if (len == sizeof(std::uint32_t)) {
            std::uint32_t w;
            std::memcpy(&w, &v, sizeof w);
            return w;
        }
        return len == sizeof v ? v : 0;
    }
    inline std::uint64_t sysctlFirst(const char* a, const char* b) {
        const std::uint64_t v = sysctlValue(a);
        return v ? v : sysctlValue(b);
    }

    // macOS reports sizes per level, not instances: one instance per `sharers`
    // logical processors of the performance level (efficiency clusters ignored).
    inline std::vector<CacheInstance> listCaches() {
        std::vector<CacheInstance> caches;
        std::uint64_t config[16] = {};   // hw.cacheconfig[k] = sharers of level k
        std::size_t len = sizeof config;
        if (sysctlbyname("hw.cacheconfig", config, &len, nullptr, 0) != 0) len = 0;
        const std::uint64_t cpus = sysctlFirst("hw.perflevel0.logicalcpu", "hw.logicalcpu");

        const std::uint64_t l1d = sysctlFirst("hw.perflevel0.l1dcachesize", "hw.l1dcachesize");
        if (l1d) caches.push_back({ 1, l1d, 1 });

        auto addLevel = [&](unsigned level, const char* size0, const char* size,
                            const char* sharers0) {
            const std::uint64_t bytes = sysctlFirst(size0, size);
            std::uint64_t sharers = sysctlValue(sharers0);
            if (!sharers && len > level * sizeof(std::uint64_t)) sharers = config[level];
            if (!bytes || !sharers) return;
            const std::uint64_t instances = cpus ? (cpus + sharers - 1) / sharers : 1;
            for (std::uint64_t i = 0; i < instances; ++i) caches.push_back({ level, bytes, sharers });
        };
        addLevel(2, "hw.perflevel0.l2cachesize", "hw.l2cachesize", "hw.perflevel0.cpusperl2");
        addLevel(3, "hw.perflevel0.l3cachesize", "hw.l3cachesize", "hw.perflevel0.cpusperl3");
        return caches;
    }

#else

    namespace sysfs {
        inline std::string readLine(const std::string& path) {
            std::ifstream f(path);
            std::string line;
            std::getline(f, line);
            return line;
        }

        // "32768K" -> 33554432 (K/M/G suffixes); 0 when unparsable.
        inline std::size_t parseBytes(std::string_view s) {
            std::size_t v = 0;
            const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
            if (ec != std::errc{}) return 0;
            switch (end == s.data() + s.size() ? '\0' : *end) {
                case 'K': return v << 10;
                case 'M': return v << 20;
                case 'G': return v << 30;
                default:  return v;
            }
        }

        // Calls f(cpu) for every CPU of a list like "0-5,12-17"; returns the count.
        template <class F>
        inline std::size_t forEachCpu(std::string_view list, F&& f) {
            std::size_t count = 0;
            while (!list.empty()) {
                const std::size_t comma = list.find(',');
                const std::string_view item = list.substr(0, comma);
                list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
                unsigned lo = 0, hi = 0;
                const char* const end = item.data() + item.size();
                const auto first = std::from_chars(item.data(), end, lo);
                if (first.ec != std::errc{}) break;
                hi = lo;
                if (first.ptr != end && *first.ptr == '-'
                    && std::from_chars(first.ptr + 1, end, hi).ec != std::errc{}) break;
                for (unsigned cpu = lo; cpu <= hi; ++cpu, ++count) f(cpu);
            }
            return count;
        }
    }  // namespace sysfs

    // Every online CPU lists its caches; one instance per distinct
    // (level, shared_cpu_list) of the data/unified caches.
    inline std::vector<CacheInstance> listCaches() {
        struct Seen { unsigned level; std::string cpus; };
        std::vector<CacheInstance> caches;
        std::vector<Seen> seen;
        const std::string root = "/sys/devices/system/cpu/";
        sysfs::forEachCpu(sysfs::readLine(root + "online"), [&](unsigned cpu) {
            const std::string cpuDir = root + "cpu" + std::to_string(cpu) + "/cache/index";
            for (unsigned idx = 0;; ++idx) {
                const std::string dir = cpuDir + std::to_string(idx) + "/";
                const std::string levelText = sysfs::readLine(dir + "level");
                if (levelText.empty()) break;
                const std::string type = sysfs::readLine(dir + "type");
                if (type != "Data" && type != "Unified") continue;
                const unsigned level = static_cast<unsigned>(std::strtoul(levelText.c_str(), nullptr, 10));
                std::string cpus = sysfs::readLine(dir + "shared_cpu_list");
                const bool known = std::ranges::any_of(seen, [&](const Seen& s) {
                    return s.level == level && s.cpus == cpus;
                });
                if (known) continue;
                caches.push_back({ level, sysfs::parseBytes(sysfs::readLine(dir + "size")),
                                   std::max<std::size_t>(1, sysfs::forEachCpu(cpus, [](unsigned) {})) });
                seen.push_back({ level, std::move(cpus) });
            }
        });
        return caches;
    }

#endif

    // The machine's cache topology, read once per process (thread-safe).
    inline const CacheTopology& cacheTopology() {
        static const CacheTopology topology = summarizeCaches(listCaches());
        return topology;
    }

} }  // namespace PVSM::detail

// ============================================================================
//  Parallel — the one place PVSM talks to OpenMP
// ============================================================================
// Every OpenMP pragma and runtime call of the sort lives here: the parallel loop
// the phases and the per-bucket merge run on, and the thread-count query/setup
// init() uses. The merge (VMM) itself is single-threaded and needs none of it.
#include <omp.h>

namespace PVSM { namespace detail {

    enum class Schedule {
        Static,    // equal contiguous chunks: B equal-cost iterations (block sort,
                   // partition), which the auto rule keeps balanced over the threads
        Dynamic    // one iteration at a time: the per-bucket merge, whose bucket
                   // sizes vary with the pivots
    };

    // parallelFor(n, f) — f(i) for every i in [0, n) across the OpenMP team. `n` is
    // a std::size_t or a Count<N>; with a Count the trip count stays a compile-time
    // constant inside the outlined loop, as a literal bound would. The callers mark
    // f __attribute__((always_inline)) (after the parameter list: accepted by GCC and
    // Clang in C++20 and C++23): the outlined loop calls f through a reference, and a
    // large body (the partition's unrolled upper_bound chain) would otherwise stay an
    // out-of-line call per iteration.
    template <Schedule schedule = Schedule::Static, class Count, class F>
    inline void parallelFor(Count n, F&& f) {
        const std::int64_t count = static_cast<std::int64_t>(n);
        if constexpr (schedule == Schedule::Static) {
            #pragma omp parallel for schedule(static)
            for (std::int64_t i = 0; i < count; ++i) f(static_cast<std::size_t>(i));
        } else {
            #pragma omp parallel for schedule(dynamic)
            for (std::int64_t i = 0; i < count; ++i) f(static_cast<std::size_t>(i));
        }
    }

    // OpenMP's thread count for the next parallel region (what init() detects).
    inline std::size_t maxThreads() { return static_cast<std::size_t>(omp_get_max_threads()); }

    // Set it (what init() applies from Profile::threads).
    inline void setThreads(std::size_t threads) { omp_set_num_threads(static_cast<int>(threads)); }

    // Start the thread pool now — an empty parallel region — instead of inside the
    // first sort.
    inline void warmUpThreads() {
        #pragma omp parallel
        { }
    }

} }  // namespace PVSM::detail

// ============================================================================
//  Profile — PVSM::Config, PVSM::Profile, PVSM::init and the auto bucket count
// ============================================================================
// init(config) resolves every input of the auto bucket count ONCE, each field from
// the first source that has it:
//   given     the Config field passed to init()
//   env       a PVSM_* environment variable (PVSM_THREADS, PVSM_BUCKETS,
//             PVSM_L3_BYTES, PVSM_L3_SHARERS, PVSM_L1D_BYTES; byte counts accept
//             a K/M/G suffix, e.g. PVSM_L3_BYTES=32M)
//   detected  OpenMP (threads) and the OS cache topology (Hardware.hpp)
//   default   an explicit fallback: L3 8 MiB, L3 sharers = threads, one L3
//             instance, L1d 32 KiB, buckets = auto
// A 0 (given or env) counts as unset. The resolved Profile keeps value + origin per
// field and prints itself (to_string(), operator<<, std::format). init() also sets
// OpenMP's thread count to Profile::threads and starts the thread pool, so the
// first sort does not pay for it.
//
// init() is idempotent: after the first call it returns the same Profile and
// ignores its argument, unless Config::force is set (then it re-resolves, re-reads
// the environment and re-applies the thread count; the detected cache topology is
// read once per process). Profiles are never freed, so a returned reference stays
// valid across a later forced init().
//
// sort() without init() — DECISION FOR REVIEW: the auto entry resolves the Profile
// lazily, ONCE, on its first call, as init() with an empty Config would (environment
// + static OS detection; no probes, no timing), including setting OpenMP's thread
// count to Profile::threads, but without the thread-pool warm-up. A later explicit
// init() still applies. Explicit sort<B> never reads the Profile.
//
// The auto bucket count reads Profile::threads, not omp_get_max_threads() at call
// time: after changing OpenMP's thread count, call init({.threads = T, .force = true})
// so the rule follows.

#include <atomic>
#include <deque>
#include <mutex>
#include <optional>
#include <ostream>
#include <version>
#if __has_include(<format>)
#include <format>
#endif

namespace PVSM {

    // Where a Profile field's value came from.
    enum class Origin : std::uint8_t { Given, Env, Detected, Default };

    [[nodiscard]] constexpr std::string_view to_string(Origin origin) noexcept {
        switch (origin) {
            case Origin::Given:    return "given";
            case Origin::Env:      return "env";
            case Origin::Detected: return "detected";
            case Origin::Default:  return "default";
        }
        return "?";
    }

    template <class V>
    struct Field {
        V      value{};
        Origin origin = Origin::Default;
    };

    // What the caller pins. Unset fields come from the environment, then detection,
    // then the defaults (see the file header).
    struct Config {
        std::optional<std::size_t> threads{};     // OpenMP threads             (PVSM_THREADS)
        std::optional<std::size_t> buckets{};     // B for the auto entry: 1 = no merge, else
                                                  // rounded up to a power of two, max 256
                                                  // (PVSM_BUCKETS); unset = the auto rule
        std::optional<std::size_t> l3Bytes{};     // one L3 instance, bytes     (PVSM_L3_BYTES)
        std::optional<std::size_t> l3Sharers{};   // logical processors per L3  (PVSM_L3_SHARERS)
        std::optional<std::size_t> l1dBytes{};    // L1d, bytes                 (PVSM_L1D_BYTES)
        bool force = false;                       // re-resolve even if init() already ran
    };

    // The resolved inputs of the auto bucket count, each with its origin.
    struct Profile {
        Field<std::size_t> threads;        // OpenMP threads the sort runs with
        Field<std::size_t> buckets;        // pinned B; 0 = auto (bucketsFor's rule)
        Field<std::size_t> l3Bytes;        // one last-level instance, bytes
        Field<std::size_t> l3Sharers;      // logical processors sharing it
        Field<std::size_t> l3Instances;    // instances (informational)
        Field<std::size_t> l3TotalBytes;   // their sum (informational)
        Field<std::size_t> l1dBytes;       // L1d, bytes (informational)
        Field<unsigned>    l3Level;        // 3; 2 on machines without L3 (the l3*
                                           // fields then describe the L2)

        // The bucket count the auto entry sort(in, out, n) uses for n items of T:
        // 1 (base sort + copy, no merge) or a power of two in [2, 256].
        template <class T>
        [[nodiscard]] std::size_t bucketsFor(std::size_t n) const;

        // One line: "threads=12 (detected), buckets=auto (default), ...".
        [[nodiscard]] std::string to_string() const;
    };

}  // namespace PVSM

namespace PVSM { namespace detail {

    // Largest bucket count the auto entry will choose. The merge kernel itself has
    // NO hard run-count limit, but sort<B> keeps its B x B tables (runs, pivot
    // candidates) on the calling thread's stack: sort<512, int64_t> needs ~8.4 MB,
    // more than the default 8 MB main-thread stack, sort<256, int64_t> ~2.1 MB. In
    // the full B sweep 512 was never the best B (7% to 2x slower than 256), so the
    // auto path stops at 256. Explicit sort<512> needs a larger stack.
    inline constexpr std::size_t MAX_AUTO_BUCKETS = 256;

    // Bucket count for the auto entry (B is parallelism; oversplitting only pays when
    // it keeps the per-thread block sort cache-resident); p = Profile::threads, T the
    // key type. Measured on a 2-ch 6c/12t Zen3, a 32-core 8-ch Zen3 and a 64-core
    // 12-ch Zen4 (full B sweeps):
    //   * 1 thread: 1 — no merge (base sort + copy was 10-27% faster than any B >= 2).
    //   * Balance: the block sort is a static schedule of B blocks over p threads, so B
    //     is the smallest power of two >= max(4, p) whose rounds are within 1/8 of even
    //     (p=6 -> 16, p=12 -> 32; B = 8 blocks on 6 threads cost 29-62%).
    //   * p > 2: blocks of ~2x a thread's share of its L3 — share = L3 / (threads on
    //     that L3), threads = min(p, logical processors per L3) — never fewer buckets
    //     than the balance term. Two threads do not saturate memory: bigger blocks win.
    // Worst loss vs the per-point best B: 8.4% / 4.8% / 1.5% on the three machines. No
    // memory-channel input: the per-thread L3 share already captures it. Returns the
    // raw count; bucketsFor rounds it up to the power of two sort dispatches to.
    template <typename T>
    inline std::size_t autoBucketCount(std::size_t size, const Profile& profile) {
        const std::size_t threads = profile.threads.value;
        if (threads <= 1) return 1;

        std::size_t buckets = std::bit_ceil(std::max<std::size_t>(4, threads));
        while ((buckets + threads - 1) / threads * threads * 8 > buckets * 9) buckets *= 2;

        if (threads > 2) {
            const std::size_t onL3   = std::min(threads, profile.l3Sharers.value);
            const std::size_t budget =
                std::max<std::size_t>(2 * profile.l3Bytes.value / onL3, sizeof(T));  // bytes/block
            buckets = std::max(buckets, (size * sizeof(T) + budget - 1) / budget);
        }
        return std::min(buckets, MAX_AUTO_BUCKETS);
    }

    // A pinned B: 1 stays 1 (no merge), anything else rounds up to a power of two,
    // capped at MAX_AUTO_BUCKETS (the auto entry dispatches to 2..256 only).
    inline std::size_t normalizeBuckets(std::size_t b) {
        return b <= 1 ? b : std::min(std::bit_ceil(b), MAX_AUTO_BUCKETS);
    }

    // PVSM_* environment value: a positive integer with an optional K/M/G (x1024)
    // suffix; nullopt when unset, 0 or unparsable.
    inline std::optional<std::size_t> envValue(const char* name) {
        const char* text = std::getenv(name);
        if (!text || !*text) return std::nullopt;
        char* end = nullptr;
        std::size_t v = static_cast<std::size_t>(std::strtoull(text, &end, 10));
        if (end == text) return std::nullopt;
        switch (*end) {
            case 'K': case 'k': v <<= 10; ++end; break;
            case 'M': case 'm': v <<= 20; ++end; break;
            case 'G': case 'g': v <<= 30; ++end; break;
            default: break;
        }
        if (*end != '\0' || v == 0) return std::nullopt;
        return v;
    }

    // given > env > detected > default, for one field (env == nullptr: no variable).
    inline Field<std::size_t> resolveField(std::optional<std::size_t> given, const char* env,
                                           std::size_t detected, std::size_t fallback) {
        if (given && *given) return { *given, Origin::Given };
        if (env)
            if (const auto e = envValue(env)) return { *e, Origin::Env };
        if (detected) return { detected, Origin::Detected };
        return { fallback, Origin::Default };
    }

    inline Profile resolveProfile(const Config& config, const CacheTopology& hw = cacheTopology()) {
        Profile p;
        p.threads = resolveField(config.threads, "PVSM_THREADS", maxThreads(), 1);
        p.buckets = resolveField(config.buckets, "PVSM_BUCKETS", 0, 0);
        p.buckets.value = normalizeBuckets(p.buckets.value);
        p.l3Bytes   = resolveField(config.l3Bytes, "PVSM_L3_BYTES", hw.l3Bytes, std::size_t{8} << 20);
        p.l3Sharers = resolveField(config.l3Sharers, "PVSM_L3_SHARERS", hw.l3Sharers, p.threads.value);
        p.l3Instances  = resolveField(std::nullopt, nullptr, hw.l3Instances, 1);
        p.l3TotalBytes = resolveField(std::nullopt, nullptr, hw.l3TotalBytes,
                                      p.l3Bytes.value * p.l3Instances.value);
        p.l1dBytes  = resolveField(config.l1dBytes, "PVSM_L1D_BYTES", hw.l1dBytes, std::size_t{32} << 10);
        p.l3Level   = hw.l3Level ? Field<unsigned>{ hw.l3Level, Origin::Detected }
                                 : Field<unsigned>{ 3, Origin::Default };
        return p;
    }

    // Every Profile ever resolved (never freed: returned references stay valid) and
    // the current one.
    struct ProfileState {
        std::mutex                  mutex;
        std::deque<Profile>         profiles;
        std::atomic<const Profile*> current{ nullptr };
        bool                        initialized = false;   // an explicit init() ran
    };
    inline ProfileState& profileState() {
        static ProfileState state;
        return state;
    }

    // Resolve, publish and apply a Profile (caller holds the mutex).
    inline const Profile& publishProfile(ProfileState& s, const Config& config) {
        const Profile& p = s.profiles.emplace_back(resolveProfile(config));
        setThreads(p.threads.value);
        s.current.store(&p, std::memory_order_release);
        return p;
    }

    // The Profile the auto entry reads: the current one, or — first sort before any
    // init() — a lazy resolution with an empty Config (see the file header).
    inline const Profile& activeProfile() {
        ProfileState& s = profileState();
        if (const Profile* p = s.current.load(std::memory_order_acquire)) return *p;
        std::lock_guard<std::mutex> lock(s.mutex);
        if (const Profile* p = s.current.load(std::memory_order_acquire)) return *p;
        return publishProfile(s, Config{});
    }

    inline std::string formatBytes(std::size_t bytes) {
        if (bytes && bytes % (std::size_t{1} << 20) == 0) return std::to_string(bytes >> 20) + " MiB";
        if (bytes && bytes % (std::size_t{1} << 10) == 0) return std::to_string(bytes >> 10) + " KiB";
        return std::to_string(bytes) + " B";
    }

} }  // namespace PVSM::detail

namespace PVSM {

    template <class T>
    std::size_t Profile::bucketsFor(std::size_t n) const {
        const std::size_t want = buckets.value ? buckets.value : detail::autoBucketCount<T>(n, *this);
        return want <= 1 ? 1 : std::bit_ceil(want);
    }

    inline std::string Profile::to_string() const {
        std::string s;
        auto add = [&](std::string_view name, const std::string& value, Origin origin) {
            if (!s.empty()) s += ", ";
            s.append(name).append("=").append(value).append(" (")
             .append(PVSM::to_string(origin)).append(")");
        };
        add("threads", std::to_string(threads.value), threads.origin);
        add("buckets", buckets.value ? std::to_string(buckets.value) : "auto", buckets.origin);
        add("l3Bytes", detail::formatBytes(l3Bytes.value), l3Bytes.origin);
        add("l3Sharers", std::to_string(l3Sharers.value), l3Sharers.origin);
        add("l3Instances", std::to_string(l3Instances.value), l3Instances.origin);
        add("l3TotalBytes", detail::formatBytes(l3TotalBytes.value), l3TotalBytes.origin);
        add("l1dBytes", detail::formatBytes(l1dBytes.value), l1dBytes.origin);
        add("l3Level", std::to_string(l3Level.value), l3Level.origin);
        return s;
    }

    inline std::ostream& operator<<(std::ostream& os, const Profile& profile) {
        return os << profile.to_string();
    }

    // Resolve the Profile (see the file header), set OpenMP's thread count to
    // Profile::threads and start the thread pool. Idempotent unless config.force.
    // Config by value: a const& parameter makes GCC's -Wdangling-reference flag
    // every `const Profile& p = init({...});`.
    inline const Profile& init(Config config = {}) {
        detail::ProfileState& s = detail::profileState();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (s.initialized && !config.force) return *s.current.load(std::memory_order_acquire);
        const Profile& p = detail::publishProfile(s, config);
        s.initialized = true;
        detail::warmUpThreads();
        return p;
    }

}  // namespace PVSM

#if defined(__cpp_lib_format)
template <>
struct std::formatter<PVSM::Profile, char> : std::formatter<std::string_view, char> {
    auto format(const PVSM::Profile& profile, std::format_context& ctx) const {
        return std::formatter<std::string_view, char>::format(profile.to_string(), ctx);
    }
};
#endif

// ============================================================================
//  CountingSort — 1-byte counting-sort base case
// ============================================================================
namespace PVSM { namespace detail {

    // Counting sort for 1-byte keys (u8/i8). VQSort has no 1-byte overload (its
    // smallest key is uint16_t), and over a 256-value domain a single O(n) counting
    // pass beats any comparison sort. Sorts in place with O(1) scratch beyond the
    // histogram — the sorted output is regenerated from the counts, never moved.
    //
    // The count is software-pipelined across `width` partial histograms: routing
    // consecutive elements to different partials turns one serial counter
    // read-modify-write chain into many independent ones, hiding the store-to-load
    // latency that is the measured bottleneck (store-port bound, not bandwidth).
    // width = 16 is the measured optimum on tested x86 — the depth that saturates
    // that latency; more only adds L1 pressure and regresses sharply. It is a
    // measured constant, not a cache-size formula (the driver is latency, which no
    // cache query reports); the 16 KiB of partials stay well inside any L1d we
    // target (>= 32 KiB). Re-run the pipeline-width sweep when targeting a new
    // microarchitecture.
    template <typename T>
    HWY_INLINE void countingSort1B(T* HWY_RESTRICT p, std::size_t n) {
        static_assert(sizeof(T) == 1, "countingSort1B: 1-byte keys only");

        constexpr std::size_t width = 16;
        using Histogram = std::array<std::uint32_t, 256>;

        std::array<Histogram, width> partial{};
        const auto* in = reinterpret_cast<const std::uint8_t*>(p);

        // Count: one element per partial, round-robin — several RMW updates in flight.
        std::size_t i = 0;
        for (; i + width <= n; i += width)
            for (std::size_t lane = 0; lane < width; ++lane)
                ++partial[lane][in[i + lane]];
        for (; i < n; ++i) ++partial[0][in[i]];   // tail

        // Emit each value in ascending order, repeated by its total count. Walking
        // the value from min to max orders signed and unsigned alike — no bit tricks.
        auto* out = reinterpret_cast<std::uint8_t*>(p);
        std::size_t pos = 0;
        for (int value = std::numeric_limits<T>::min(); value <= std::numeric_limits<T>::max(); ++value) {
            const auto byte = static_cast<std::uint8_t>(static_cast<T>(value));
            std::size_t total = 0;
            for (const auto& lane : partial) total += lane[byte];
            std::memset(out + pos, byte, total);
            pos += total;
        }
    }

} }  // namespace PVSM::detail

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

            parallelFor(Count<BUCKETS>{}, [&](std::size_t i) __attribute__((always_inline)) {
                auto block = blocks[i];
                baseSort(block.data(), block.size());
            });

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

            parallelFor(Count<BUCKETS>{}, [&](std::size_t block_i) __attribute__((always_inline)) {
                auto block = blocks[block_i];

                // Blocks are sorted: bucket boundaries are upper_bound positions.
                // The runs stay where they are — sub-spans of the original array.
                std::array<typename Block<T>::iterator, BUCKETS + 1> bounds{};
                bounds.front() = block.begin();
                bounds.back()  = block.end();

                for (std::size_t i = 0; i < BUCKETS - 1; ++i)
                    bounds[i + 1] = std::upper_bound(bounds[i], bounds.back(), pivots[i]);

                runs[block_i] = makeArray<BUCKETS>(
                    [&](std::size_t i) { return std::span<T>{bounds[i], bounds[i + 1]}; });
            });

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
