#pragma once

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
