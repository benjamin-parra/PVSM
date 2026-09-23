#pragma once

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
                routeHeads(loadFrom, opposite);   // prime the NEXT load — seam 2 of 4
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
