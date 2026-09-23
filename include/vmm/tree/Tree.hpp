#pragma once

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
