#pragma once

// ============================================================================
//  LeafOps — kernel:: leaf/output SIMD primitives (+ DrainPlan)
// ============================================================================
// The per-block load/store/route helpers the merge kernels call.
//
// Pinned no-if-conversion (GCC): the merge guards are PREDICTABLE multi-term &&
// chains that GCC's cost model otherwise if-converts into branchless setne+and
// run every steady iteration (measured ~2%). The same pin spans MergeCore +
// MergerNode. routeHeads is written as an xor-mask so it stays cmov anyway.

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC push_options
#pragma GCC optimize("no-if-conversion", "no-if-conversion2")
#endif

HWY_BEFORE_NAMESPACE();
namespace hwy {
namespace HWY_NAMESPACE {

namespace vmm::internal {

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
// `loadFrom` at the smaller current head, `opposite` at the larger; ties keep
// loadFrom. Written as a data-flow xor-mask ON PURPOSE: the TU-wide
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

} // namespace vmm::internal

} // namespace HWY_NAMESPACE
} // namespace hwy
HWY_AFTER_NAMESPACE();

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC pop_options   // end no-if-conversion region (see push above)
#endif
