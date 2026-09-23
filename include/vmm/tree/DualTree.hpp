#pragma once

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
