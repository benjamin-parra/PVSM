#pragma once

// ============================================================================
//  Parallel — the one place PVSM talks to OpenMP
// ============================================================================
// Every OpenMP pragma and runtime call of the sort lives here: the parallel loop
// the phases and the per-bucket merge run on, and the thread-count query/setup
// init() uses. The merge (VMM) itself is single-threaded and needs none of it.
#include <omp.h>

namespace PVSM { namespace detail {

    enum class Schedule {
        Static,    // equal contiguous chunks: B equal-cost iterations (block sort,
                   // partition), which the auto rule keeps balanced over the threads
        Dynamic    // one iteration at a time: the per-bucket merge, whose bucket
                   // sizes vary with the pivots
    };

    // parallelFor(n, f) — f(i) for every i in [0, n) across the OpenMP team. `n` is
    // a std::size_t or a Count<N>; with a Count the trip count stays a compile-time
    // constant inside the outlined loop, as a literal bound would. The callers mark
    // f __attribute__((always_inline)) (after the parameter list: accepted by GCC and
    // Clang in C++20 and C++23): the outlined loop calls f through a reference, and a
    // large body (the partition's unrolled upper_bound chain) would otherwise stay an
    // out-of-line call per iteration.
    template <Schedule schedule = Schedule::Static, class Count, class F>
    inline void parallelFor(Count n, F&& f) {
        const std::int64_t count = static_cast<std::int64_t>(n);
        if constexpr (schedule == Schedule::Static) {
            #pragma omp parallel for schedule(static)
            for (std::int64_t i = 0; i < count; ++i) f(static_cast<std::size_t>(i));
        } else {
            #pragma omp parallel for schedule(dynamic)
            for (std::int64_t i = 0; i < count; ++i) f(static_cast<std::size_t>(i));
        }
    }

    // OpenMP's thread count for the next parallel region (what init() detects).
    inline std::size_t maxThreads() { return static_cast<std::size_t>(omp_get_max_threads()); }

    // Set it (what init() applies from Profile::threads).
    inline void setThreads(std::size_t threads) { omp_set_num_threads(static_cast<int>(threads)); }

    // Start the thread pool now — an empty parallel region — instead of inside the
    // first sort.
    inline void warmUpThreads() {
        #pragma omp parallel
        { }
    }

} }  // namespace PVSM::detail
