#pragma once

// ============================================================================
//  MergeCore — kernel:: shared batch skeleton + root streamer
// ============================================================================
// mergeCore (hot loop + drain tail, leaf/internal split via injected lambdas)
// backs the two batch entry kernels: mergeRunsToBatch and mergeStreamsToBatch.
// mergeToStream keeps the same carry/cursor state model but has its own
// output-bounded root loop. Same no-if-conversion pin as LeafOps.hpp.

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

// Shared merge skeleton: the steady hot loop AND the cold drain tail. The
// leaf/internal split is expressed by three injected call-site lambdas, not a
// duplicated drain body: `load` (the HOT difference: masked-leaf vs plain),
// `drainLoad` (the drain-loop load), `drainPolicy(loadFrom) -> DrainPlan`.
// `m` carries the persistent channel state; registers and cursors are copied
// into LOCALS here so the hot loop keeps them ZMM-resident past the may_alias
// output stores (lambdas take them by ref param, never capture), and the
// channel is written back once on pause.
template <class D, BlockLoader<D> LoadFn, BlockLoader<D> DrainLoadFn,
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

    // Rotated carry-only steady loop, under the ROUTED-CURSOR INVARIANT
    // (Types.hpp, Merger): every seam into this loop leaves the heads routed,
    // so the load address is ready the moment an activation resumes — no
    // route chain on the resume path. Routing swaps the cursors between
    // runs, so EITHER cursor may sit on EITHER end — all four cursor/end
    // pairs guard the loop.
    const bool roomToEmit = (out != outEnd);
    const bool headsLive  = loadFrom != blockEndA && loadFrom != blockEndB
                         && opposite != blockEndA && opposite != blockEndB;
    if (roomToEmit && headsLive) {
        do {
            load(loadFrom, block);            // the routed head, primed last time
            loadFrom += W;
            RSwapAD(block, carry);            // block -> W smallest, carry -> W largest
            storeOut(d, block, out);
            out += W;
            if (loadFrom == blockEndA || loadFrom == blockEndB
                || opposite == blockEndA || opposite == blockEndB)
                break;                        // a head reached an input's end -> tail
            routeHeads(loadFrom, opposite);   // prime the NEXT load — seam 2 of 4
        } while (out != outEnd);              // batch still has room
    }

    // Normalize "the drained side is loadFrom" before resolving the tail.
    const bool drainedSideIsOpposite =
        loadFrom != blockEndA && loadFrom != blockEndB
        && (opposite == blockEndA || opposite == blockEndB);
    if (drainedSideIsOpposite) std::swap(loadFrom, opposite);

    const bool batchHasRoom = (out != outEnd);
    if (batchHasRoom) {
        const DrainPlan<T> plan = drainPolicy(loadFrom);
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
                if (plan.normalizeSwap) std::swap(loadFrom, opposite);
            }
        }
    }

    m.pause(carry, loadFrom, opposite);
    *outEndPtr = outEnd;
    return out;
}

// Leaf pair merge: two raw runs -> the pair's L1 buffer (m.out, fill end
// m.outEnd). Early-out when the buffer is already full or the pair is exhausted
// (registers untouched).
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
    // Raw runs are terminal: always drain, always flush, never swap.
    auto drainPolicy = [&](T* loadFrom) -> DrainPlan<T> {
        return DrainPlan<T>{
            .shouldDrain   = true,
            .oppositeEnd   = (loadFrom == blockEndA) ? blockEndB : blockEndA,
            .flushCarry    = true,
            .normalizeSwap = false,
        };
    };

    mergeCore(d, m, m.out, blockEndA, blockEndB, &m.outEnd, load, load, drainPolicy);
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

    return mergeCore(d, m, out, blockEndA, blockEndB, outEndPtr, load, load, drainPolicy);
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

} // namespace vmm::internal

} // namespace HWY_NAMESPACE
} // namespace hwy
HWY_AFTER_NAMESPACE();

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC pop_options   // end no-if-conversion region (see push above)
#endif
