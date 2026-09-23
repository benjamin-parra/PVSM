#pragma once

// ============================================================================
//  RSwap — bitonic in-register compare-exchange primitives
// ============================================================================
// Exposes HalfCleaner, BitonicMerge, RSwap, and RSwapAD.

HWY_BEFORE_NAMESPACE();
namespace hwy { namespace HWY_NAMESPACE { namespace vmm::detail {

    namespace hn = hwy::HWY_NAMESPACE;

    // The stride of a half-cleaner step is a std::integral_constant where it is known
    // at compile time (fixed-width targets) and a size_t on scalable ones; both
    // convert to the lane type the same way.
    namespace BitonicStride {
        // Output: v permuted so that v[i] = original_v[i XOR stride].
        template <typename D, typename Stride>
        HWY_INLINE hn::Vec<D> permute(D d, hn::Vec<D> v, Stride stride) {
            const auto du        = hn::RebindToUnsigned<D>{};
            const auto laneIndex = hn::Iota(du, 0);  // [0, 1, 2, ..., N-1]

            // XOR with stride flips bit log2(stride) of each lane index, which maps:
            //   even-block lane i (bit=0) → i + stride   (0 → 1: add stride)
            //   odd-block  lane i (bit=1) → i - stride   (1 → 0: subtract stride)
            //
            //   stride=4, N=16:
            //   laneIndex:  [ 0  1  2  3 | 4  5  6  7 | 8  9 10 11 | 12 13 14 15]
            //   XOR 4:      [ 4  5  6  7 | 0  1  2  3 | 12 13 14 15|  8  9 10 11]
            //                └─ +4 block ┘ └─ -4 block┘ └─  +4 block ┘ └─ -4 block┘
            //
            // Result: each lane holds the value of its compare-exchange partner.
            const auto partnerIdx = hn::Xor(laneIndex, hn::Set(du, static_cast<hn::TFromD<decltype(du)>>(stride))); // Because stride is power of 2, xor=modulo
            const auto table      = hn::IndicesFromVec(d, partnerIdx);
            return hn::TableLookupLanes(v, table);
        }
    }

    namespace BitonicBlend {
        // Output: mask where true  = "take MIN"  (even block: lane index has stride-bit = 0)
        //                   false = "take MAX"  (odd  block: lane index has stride-bit = 1)
        template <bool ASCENDING, typename D, typename Stride>
        HWY_INLINE hn::Mask<D> getMask(D d, Stride stride) {
            const auto du        = hn::RebindToUnsigned<D>{};
            const auto laneIndex = hn::Iota(du, 0);  // [0, 1, 2, ..., N-1]

            // AND with stride isolates the one bit that identifies which block each lane is in.
            // Because stride is a power of 2, bit log2(stride) flips every stride lanes:
            //
            //   stride=4, N=16:
            //   laneIndex: [ 0  1  2  3  4  5  6  7  8  9 10 11 12 13 14 15]
            //   & 4:       [ 0  0  0  0  4  4  4  4  0  0  0  0  4  4  4  4]
            //              └ even block ┘└odd block┘  (repeats)
            //
            // Comparing to zero: even blocks → all-ones (true = MIN), odd → all-zeros (false = MAX).
            const auto blockBit  = hn::And(laneIndex, hn::Set(du, static_cast<hn::TFromD<decltype(du)>>(stride)));
            if constexpr (ASCENDING) {
                // Ascending: even blocks take MIN, odd blocks take MAX.
                const auto isTakeMin = hn::Eq(blockBit, hn::Zero(du)); // Equal to 0 means take min.
                return hn::RebindMask(d, isTakeMin);
            } else {
                // Descending: even blocks take MAX, odd blocks take MIN.
                const auto isTakeMin = hn::Ne(blockBit, hn::Zero(du));
                return hn::RebindMask(d, isTakeMin);
            }
        }
    }

    // One half-cleaner step: compare-exchange every lane with lane i XOR stride.
    template <bool ASCENDING, typename Vec, typename Stride>
    HWY_INLINE void HalfCleaner(Vec& r1, Stride stride) {
        using D = DFromV<Vec>; D d{};

        auto r2 = BitonicStride::permute(d, r1, stride);

        const auto blendMask = BitonicBlend::getMask<ASCENDING>(d, stride);

        r1 = hn::MaskedMinOr(hn::Max(r1, r2), blendMask, r1, r2);
    }

    // BitonicMerge — sort one bitonic register: half-cleaners at strides W/2, W/4,
    // ..., 1, one step (HalfCleaner) for every target. Fixed-width targets recurse
    // over compile-time strides from HWY_MAX_LANES_D (the exact width there), so
    // the index/mask vectors are constants from the start; scalable targets (SVE,
    // RVV) loop over the runtime width — HWY_MAX_LANES_D is only an upper bound
    // there, so a width taken from it would stride past the live lanes. (A single
    // runtime loop for both unrolls too, but it changed how the merge kernels
    // inline: +0.9..1.3% on u64 VMM::merge on AVX2.)
    template <size_t STRIDE, bool ASCENDING, typename Vec>
    HWY_INLINE void BitonicMergeFrom(Vec& r1) {
        if constexpr (STRIDE != 0) {
            HalfCleaner<ASCENDING>(r1, std::integral_constant<size_t, STRIDE>{});
            BitonicMergeFrom<STRIDE / 2, ASCENDING>(r1);
        }
    }
    template <bool ASCENDING = true, typename Vec>
    HWY_INLINE void BitonicMerge(Vec& r1) {
        using D = hn::DFromV<Vec>;
        if constexpr (HWY_HAVE_SCALABLE) {
            for (size_t stride = hn::Lanes(D{}) / 2; stride > 0; stride >>= 1)
                HalfCleaner<ASCENDING>(r1, stride);
        } else {
            BitonicMergeFrom<HWY_MAX_LANES_D(D) / 2, ASCENDING>(r1);
        }
    }

    // RSwap — the reference ascending/ascending form: reverse r2, Min/Max, then two
    // ascending BitonicMerges. No kernel instantiates it; the merge kernels use
    // RSwapAD (below), which keeps the carry descending and skips the Reverse.
    template <typename Vec>
    HWY_INLINE void RSwap(Vec& r1, Vec& r2) {
        // Step 1: inter-register stride (REG_SIZE)
        // r1 keeps the smaller elements, r2 the larger

        using D = hn::DFromV<Vec>;

        r2 = hn::Reverse(D{}, r2); // Form a bitonic sequence (we assume two ascending sorted inputs).

        auto mins = hn::Min(r1, r2); // r1 is mins
        auto maxs = hn::Max(r1, r2); // r2 is maxs
        // That is only the inter-register stride; the rest is intra-register to complete the merge.

        // Step 2: internal merge within each register separately
        BitonicMerge<true>(mins);
        BitonicMerge<true>(maxs);

        r1=mins;
        r2=maxs;
    }

    template <typename Vec>
    HWY_INLINE void RSwapAD(Vec& r1, Vec& r2) {
        // Step 1: inter-register stride (REG_SIZE)
        // r1 keeps the smaller elements, r2 the larger

        auto mins = hn::Min(r1, r2); // r1 is mins
        auto maxs = hn::Max(r1, r2); // r2 is maxs
        // That is only the inter-register stride; the rest is intra-register to complete the merge.

        // Step 2: internal merge within each register separately
        BitonicMerge<true>(mins);
        BitonicMerge<false>(maxs);

        r1=mins;
        r2=maxs;
    }


}}}  // namespace vmm::detail, HWY_NAMESPACE, hwy
HWY_AFTER_NAMESPACE();
