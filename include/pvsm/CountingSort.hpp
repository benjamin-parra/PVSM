#pragma once

// ============================================================================
//  CountingSort — 1-byte counting-sort base case
// ============================================================================
// The counting pass follows hist_8_8 of Turbo-Histogram (Powturbo, BSD 2-Clause,
// https://github.com/powturbo/Turbo-Histogram), see THIRD_PARTY_NOTICES.md.
namespace PVSM { namespace detail {

    // Counting sort for 1-byte keys (u8/i8). VQSort has no 1-byte overload (its
    // smallest key is uint16_t), and over a 256-value domain a single O(n) counting
    // pass beats any comparison sort. Sorts in place with O(1) scratch beyond the
    // histogram — the sorted output is regenerated from the counts, never moved.
    //
    // The count is software-pipelined across `width` partial histograms: routing
    // consecutive elements to different partials turns one serial counter
    // read-modify-write chain into many independent ones, hiding the store-to-load
    // latency that is the measured bottleneck (store-port bound, not bandwidth).
    // width = 16 is the measured optimum on tested x86 — the depth that saturates
    // that latency; more only adds L1 pressure and regresses sharply. It is a
    // measured constant, not a cache-size formula (the driver is latency, which no
    // cache query reports); the 16 KiB of partials stay well inside any L1d we
    // target (>= 32 KiB). Re-run the pipeline-width sweep when targeting a new
    // microarchitecture.
    template <typename T>
    HWY_INLINE void countingSort1B(T* HWY_RESTRICT p, std::size_t n) {
        static_assert(sizeof(T) == 1, "countingSort1B: 1-byte keys only");

        constexpr std::size_t width = 16;
        using Histogram = std::array<std::uint32_t, 256>;

        std::array<Histogram, width> partial{};
        const auto* in = reinterpret_cast<const std::uint8_t*>(p);

        // Count: one element per partial, round-robin — several RMW updates in flight.
        std::size_t i = 0;
        for (; i + width <= n; i += width)
            for (std::size_t lane = 0; lane < width; ++lane)
                ++partial[lane][in[i + lane]];
        for (; i < n; ++i) ++partial[0][in[i]];   // tail

        // Emit each value in ascending order, repeated by its total count. Walking
        // the value from min to max orders signed and unsigned alike — no bit tricks.
        auto* out = reinterpret_cast<std::uint8_t*>(p);
        std::size_t pos = 0;
        for (int value = std::numeric_limits<T>::min(); value <= std::numeric_limits<T>::max(); ++value) {
            const auto byte = static_cast<std::uint8_t>(static_cast<T>(value));
            std::size_t total = 0;
            for (const auto& lane : partial) total += lane[byte];
            std::memset(out + pos, byte, total);
            pos += total;
        }
    }

} }  // namespace PVSM::detail
