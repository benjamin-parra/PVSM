#pragma once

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
