#pragma once

// ============================================================================
//  MergerNode — the 4-way merge node (init/produceBatch/produceStream/refill)
// ============================================================================
// One node of the K-way merge tree: three binary mergers + four input streams
// packed in one struct, with the seed/init/produce/refill methods that drive a
// 4-way merge. Same no-if-conversion pin as LeafOps.hpp.

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC push_options
#pragma GCC optimize("no-if-conversion", "no-if-conversion2")
#endif

HWY_BEFORE_NAMESPACE();
namespace hwy {
namespace HWY_NAMESPACE {

namespace vmm::internal {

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

        // Seed the carry from the opposite input (reversed — the descending
        // carry under RSwapAD). Carry-only kernels hold no other register:
        // the loadFrom side's first block is loaded by the steady loop
        // itself, which also masks a sub-W run's single (= final) block.
        HWY_INLINE void seedCarry(D d, bool maskLeaf) {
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
        HWY_INLINE void routeIfLive() {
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
        template <Source source, bool mask = false>
        HWY_INLINE void refill(D d) {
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
        HWY_INLINE void reseatHead(T* oldEnd, T* fresh) {
            if      (m.loadFrom == oldEnd) m.loadFrom = fresh;
            else if (m.opposite == oldEnd) m.opposite = fresh;
            kernel::routeHeads(m.loadFrom, m.opposite);
        }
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

    HWY_INLINE void seedPairCarries(D d) {
        abPair().seedCarry(d, maskLeaf);  abPair().routeIfLive();
        cdPair().seedCarry(d, maskLeaf);  cdPair().routeIfLive();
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

    template <Source source, bool mask = false>
    HWY_INLINE void refillPairs(D d) {
        abPair().template refill<source, mask>(d);
        cdPair().template refill<source, mask>(d);
    }

    // Seed the join merger's carry from its (non-empty) cd-side L1 input.
    // Split out from init because the tree-root init drives the buffers
    // non-empty BEFORE seeding the carry.
    void seedJoinCarry(D d) {
        join.carry = kernel::loadCarry(d, join.opposite);
        join.opposite += hn::Lanes(d);
    }

    // One init for the (source, sink) grid — what a fixed-K tree writes as
    // separate per-role init functions. Seed the pair carries, run the first
    // pair fills, then seed the join carry — EXCEPT Stream+Internal: with
    // arbitrary/partial child buffers either L1 buffer can come up EMPTY from
    // this one-shot fill, and a carry seeded from an empty buffer would read
    // the MIN guard; driveInitAsRoot first drives both non-empty, then seeds.
    template <Source source, Sink sink>
    void init(D d) {
        seedPairCarries(d);
        // Leaf fills dispatch ONCE on maskLeaf (constant, perfectly-predicted
        // branch per merge); internal fills capture the actual fill end so a
        // partial first batch does not leave outEnd stale at capacity.
        if constexpr (source == Source::Leaf) {
            if (maskLeaf) refillPairs<source, true>(d);
            else          refillPairs<source, false>(d);
        } else {
            refillPairs<source>(d);
        }
        if constexpr (sink == Sink::Batch || source == Source::Leaf) seedJoinCarry(d);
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
    template <Source source, bool mask = false, bool branchyRoot = false>
    HWY_INLINE HWY_FLATTEN void refillInputs(D d,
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
    template <Source source, bool mask = false>
    HWY_INLINE uint8_t produceBatchLoop(D d) {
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
    template <Source source, bool mask = false, bool cap = false>
    HWY_INLINE uint8_t produceStreamLoop(D d) {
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
    template <Source source>
    uint8_t produceBatch(D d) {
        if constexpr (source == Source::Leaf) {
            if (maskLeaf) return produceBatchLoop<source, true>(d);
        }
        return produceBatchLoop<source, false>(d);
    }
    template <Source source, bool cap = false>
    uint8_t produceStream(D d) {
        if constexpr (source == Source::Leaf) {
            if (maskLeaf) return produceStreamLoop<source, true, cap>(d);
        }
        return produceStreamLoop<source, false, cap>(d);
    }

    // Re-fill whichever of the join's L1 buffers is currently EMPTY, continuing
    // from the present child cursors (an already-produced batch is never
    // overwritten). Returns whether ANY input was empty-and-refillable — the
    // root-init drive loops on exactly that fact. The caller reads the
    // resulting child state via emptyMask() (command/query split).
    bool refillEmptyJoinInputs(D d) {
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

    // -- refill cascade (tree traversal): a node refills its OWN drained
    //    children, recursively, through the `children` link.

    // refill — make this node's output non-empty again. A leaf-merging node
    // re-merges raw runs; an internal node re-merges its two L1 buffers, then
    // refills whichever of its children drained.
    void refill(D d) {
        if (children.empty()) { produceBatch<Source::Leaf>(d); return; }  // leaf: raw runs
        reseatDrainedChildren(d, produceBatch<Source::Internal>(d));
    }

    // childDrained — bit `slot` of the mask produceBatch/produceStream return:
    // child `slot` reached its input end during the merge and needs a refill.
    HWY_INLINE static bool childDrained(uint8_t drainedMask, unsigned slot) {
        return (drainedMask >> slot) & 1u;
    }

    // reseatPairHead — child `slot` just refilled: its batch moved; the
    // feeding pair swings its head and re-routes (PairView::reseatHead).
    HWY_INLINE void reseatPairHead(unsigned slot, T* oldEnd, T* fresh) {
        pairFeeding(slot).reseatHead(oldEnd, fresh);
    }

    // reseatDrainedChildren — walk the four children once: refill each one the
    // merge drained (unless already exhausted), swing the pair head onto its
    // fresh output, and republish its end + exhaust. Read AFTER the refill,
    // in[slot].blockEnd is still the pre-refill frontier (refill mutates the
    // child; only attachChild below republishes it) — reading it late keeps the
    // value out of a register across the recursive call.
    void reseatDrainedChildren(D d, uint8_t drainedMask) {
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
    template <bool cap = false>
    void stepAsRoot(D d) {
        reseatDrainedChildren(d, produceStream<Source::Internal, cap>(d));
    }

    // driveInitAsRoot — root init (WAY>=16): fill the root's two L1 buffers,
    // then drive both non-empty via the steady cascade BEFORE seeding the carry
    // (a small, refillable child may have produced only the block the pair seed
    // consumed). Terminating: the leaf level always yields a block or exhausts.
    void driveInitAsRoot(D d) {
        init<Source::Internal, Sink::Stream>(d);
        while (refillEmptyJoinInputs(d)) {
            uint8_t drained = emptyMask();
            if (drained == 0) break;           // nothing refillable; exhaust settles below
            reseatDrainedChildren(d, drained);
        }
        seedJoinCarry(d);
    }

};

} // namespace vmm::internal

} // namespace HWY_NAMESPACE
} // namespace hwy
HWY_AFTER_NAMESPACE();

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC pop_options   // end no-if-conversion region (see push above)
#endif
