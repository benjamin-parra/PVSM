#pragma once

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

// Routed-cursor invariant (Types.hpp, Merger), seam 1 of 4: leave the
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
// (routed-cursor invariant, seam 3 of 4).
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
    kernel::routeHeadsRoot<branchyRoot>(join.loadFrom, join.opposite);   // routed-cursor invariant, seam 4 of 4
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
