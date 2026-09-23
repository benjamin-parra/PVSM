#pragma once

// ============================================================================
//  RSwap — bitonic in-register compare-exchange primitives
// ============================================================================
// Exposes RSwap, RSwapAD, and BitonicMerge.

HWY_BEFORE_NAMESPACE();
namespace hwy { namespace HWY_NAMESPACE { namespace vmm::detail {

    namespace hn = hwy::HWY_NAMESPACE;

    namespace BitonicStride {
        // Output: v permuted so that v[i] = original_v[i XOR STRIDE].
        template <uint8_t STRIDE, typename D>
        HWY_INLINE hn::Vec<D> permute(D d, hn::Vec<D> v) {
            const auto du        = hn::RebindToUnsigned<D>{};
            const auto laneIndex = hn::Iota(du, 0);  // [0, 1, 2, ..., N-1]

            // XOR with STRIDE flips bit log2(STRIDE) of each lane index, which maps:
            //   even-block lane i (bit=0) → i + STRIDE   (0 → 1: add STRIDE)
            //   odd-block  lane i (bit=1) → i - STRIDE   (1 → 0: subtract STRIDE)
            //
            //   STRIDE=4, N=16:
            //   laneIndex:  [ 0  1  2  3 | 4  5  6  7 | 8  9 10 11 | 12 13 14 15]
            //   XOR 4:      [ 4  5  6  7 | 0  1  2  3 | 12 13 14 15|  8  9 10 11]
            //                └─ +4 block ┘ └─ -4 block┘ └─  +4 block ┘ └─ -4 block┘
            //
            // Result: each lane holds the value of its compare-exchange partner.
            const auto partnerIdx = hn::Xor(laneIndex, hn::Set(du, STRIDE)); // Because STRIDE is power of 2, xor=modulo
            const auto table      = hn::IndicesFromVec(d, partnerIdx);
            return hn::TableLookupLanes(v, table);
        }
    }

    namespace BitonicBlend {
        // Output: mask where true  = "take MIN"  (even block: lane index has STRIDE-bit = 0)
        //                   false = "take MAX"  (odd  block: lane index has STRIDE-bit = 1)
        template <uint8_t STRIDE, bool ASCENDING, typename D>
        HWY_INLINE hn::Mask<D> getMask(D d) {
            const auto du        = hn::RebindToUnsigned<D>{};
            const auto laneIndex = hn::Iota(du, 0);  // [0, 1, 2, ..., N-1]

            // AND with STRIDE isolates the one bit that identifies which block each lane is in.
            // Because STRIDE is a power of 2, bit log2(STRIDE) flips every STRIDE lanes:
            //
            //   STRIDE=4, N=16:
            //   laneIndex: [ 0  1  2  3  4  5  6  7  8  9 10 11 12 13 14 15]
            //   & 4:       [ 0  0  0  0  4  4  4  4  0  0  0  0  4  4  4  4]
            //              └ even block ┘└odd block┘  (repeats)
            //
            // Comparing to zero: even blocks → all-ones (true = MIN), odd → all-zeros (false = MAX).
            const auto blockBit  = hn::And(laneIndex, hn::Set(du, STRIDE));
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

    template <uint8_t STRIDE, bool ASCENDING=true, typename Vec>
    HWY_INLINE void BitonicSort(Vec& r1) {
        // The STRIDE != 0 guard keeps the compiler from instantiating permTable<N,0>
        // / getBlendMask<0,...> when the recursion reaches STRIDE=0 (constexpr div-by-zero).
        if constexpr (STRIDE != 0) {
            using D = DFromV<Vec>; D d{};

            auto r2 = BitonicStride::permute<STRIDE>(d, r1);
            
            const auto blendMask = BitonicBlend::getMask<STRIDE, ASCENDING>(d);
            
            r1 = hn::MaskedMinOr(hn::Max(r1, r2), blendMask, r1, r2);

            BitonicSort<STRIDE / 2, ASCENDING>(r1);
        }
    }

    // Runtime-stride twin of BitonicSort for scalable targets, where the lane
    // count is only known at runtime. HWY_MAX_LANES_D is the 2048-bit cap there,
    // not the real width, so the unrolled network would stride past the live lanes.
    template <typename D>
    HWY_INLINE hn::Vec<D> scalablePermute(D d, hn::Vec<D> v, size_t stride) {
        const auto du         = hn::RebindToUnsigned<D>{};
        const auto partnerIdx = hn::Xor(hn::Iota(du, 0),
                                        hn::Set(du, (hn::TFromD<decltype(du)>)stride));
        return hn::TableLookupLanes(v, hn::IndicesFromVec(d, partnerIdx));
    }
    template <bool ASCENDING, typename Vec>
    HWY_INLINE void BitonicSortScalable(Vec& r1) {
        using D = hn::DFromV<Vec>; D d{};
        const auto du = hn::RebindToUnsigned<D>{};
        for (size_t stride = hn::Lanes(d) / 2; stride > 0; stride >>= 1) {
            const auto r2       = scalablePermute(d, r1, stride);
            const auto blockBit = hn::And(hn::Iota(du, 0),
                                          hn::Set(du, (hn::TFromD<decltype(du)>)stride));
            const auto isTakeMin = ASCENDING ? hn::Eq(blockBit, hn::Zero(du))
                                             : hn::Ne(blockBit, hn::Zero(du));
            const auto blendMask = hn::RebindMask(d, isTakeMin);
            r1 = hn::MaskedMinOr(hn::Max(r1, r2), blendMask, r1, r2);
        }
    }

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
        if constexpr (HWY_HAVE_SCALABLE) {
            BitonicSortScalable<true>(mins);
            BitonicSortScalable<true>(maxs);
        } else {
            constexpr size_t REG_SIZE = HWY_MAX_LANES_D(D);
            BitonicSort<REG_SIZE / 2>(mins);
            BitonicSort<REG_SIZE / 2>(maxs);
        }

        r1=mins;
        r2=maxs;
    }

    template <typename Vec>
    HWY_INLINE void RSwapAD(Vec& r1, Vec& r2) {
        // Step 1: inter-register stride (REG_SIZE)
        // r1 keeps the smaller elements, r2 the larger

        using D = hn::DFromV<Vec>;

        auto mins = hn::Min(r1, r2); // r1 is mins
        auto maxs = hn::Max(r1, r2); // r2 is maxs
        // That is only the inter-register stride; the rest is intra-register to complete the merge.

        // Step 2: internal merge within each register separately
        if constexpr (HWY_HAVE_SCALABLE) {
            BitonicSortScalable<true>(mins);
            BitonicSortScalable<false>(maxs);
        } else {
            constexpr size_t REG_SIZE = HWY_MAX_LANES_D(D);
            BitonicSort<REG_SIZE / 2, true>(mins);
            BitonicSort<REG_SIZE / 2, false>(maxs);
        }

        r1=mins;
        r2=maxs;
    }


}}}  // namespace vmm::detail, HWY_NAMESPACE, hwy
HWY_AFTER_NAMESPACE();
