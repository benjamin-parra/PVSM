#pragma once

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
