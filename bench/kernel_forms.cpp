// kernel_forms.cpp — cycle-level A/B of the two batch-merger loop forms:
//   held  : load-at-bottom, held block (the shipped form — the load is a
//           1-iteration software pipeline, off the critical path by design)
//   route : route-first load-at-top (Alt 4 candidate — carry-only state; the
//           load must hide behind the carry's bitonic chain on its own)
// Reports cycles/element (rdtscp ratio — turbo-invariant between forms) at
// L1/L2/DRAM working sets, for u32 (W=8 on AVX2: 3 bitonic stages) and f64
// (W=4: 2 stages — the SHORT-chain worst case for hiding the load).
// Steady loop only (no drains): the timing question lives in the hot loop.
#include "VMM.hpp"

#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>
#include <x86intrin.h>

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC push_options
#pragma GCC optimize("no-if-conversion", "no-if-conversion2")
#endif

namespace hn = hwy::HWY_NAMESPACE;
namespace kn = hwy::HWY_NAMESPACE::vmm::internal::kernel;

// ---- form A: held block (mirrors kernel::mergeCore's steady loop) ----------
template <class D, class T = hn::TFromD<D>>
HWY_NOINLINE T* mergeHeldBlock(D d, T* pa, T* ea, T* pb, T* eb, T* out) {
    const size_t W = hn::Lanes(d);
    T* loadFrom = pa; T* opposite = pb;
    hn::VFromD<D> loaded = hn::LoadU(d, loadFrom); loadFrom += W;
    hn::VFromD<D> carry  = hn::Reverse(d, hn::LoadU(d, opposite)); opposite += W;
    while (loadFrom != ea && loadFrom != eb && opposite != ea && opposite != eb) {
        kn::routeHeads(loadFrom, opposite);
        RSwapAD(loaded, carry);
        hn::StoreU(loaded, d, out); out += W;
        loaded = hn::LoadU(d, loadFrom); loadFrom += W;
    }
    hn::StoreU(carry, d, out); out += W;   // keep carry observable
    return out;
}

// ---- form B: route-first load-at-top (the Alt 4 candidate shape) -----------
template <class D, class T = hn::TFromD<D>>
HWY_NOINLINE T* mergeRouteFirst(D d, T* pa, T* ea, T* pb, T* eb, T* out) {
    const size_t W = hn::Lanes(d);
    T* loadFrom = pa; T* opposite = pb;
    hn::VFromD<D> carry = hn::Reverse(d, hn::LoadU(d, opposite)); opposite += W;
    while (loadFrom != ea && loadFrom != eb && opposite != ea && opposite != eb) {
        kn::routeHeads(loadFrom, opposite);
        hn::VFromD<D> block = hn::LoadU(d, loadFrom); loadFrom += W;
        RSwapAD(block, carry);
        hn::StoreU(block, d, out); out += W;
    }
    hn::StoreU(carry, d, out); out += W;
    return out;
}

// ---- form C: route-first + distance-4W prefetch (mitigation candidate for
// the short-chain (W=4) DRAM exposure; prefetch never faults, any address) ----
template <class D, class T = hn::TFromD<D>>
HWY_NOINLINE T* mergeRouteFirstPrefetch(D d, T* pa, T* ea, T* pb, T* eb, T* out) {
    const size_t W = hn::Lanes(d);
    T* loadFrom = pa; T* opposite = pb;
    hn::VFromD<D> carry = hn::Reverse(d, hn::LoadU(d, opposite)); opposite += W;
    while (loadFrom != ea && loadFrom != eb && opposite != ea && opposite != eb) {
        kn::routeHeads(loadFrom, opposite);
        _mm_prefetch(reinterpret_cast<const char*>(loadFrom + 4 * W), _MM_HINT_T0);
        hn::VFromD<D> block = hn::LoadU(d, loadFrom); loadFrom += W;
        RSwapAD(block, carry);
        hn::StoreU(block, d, out); out += W;
    }
    hn::StoreU(carry, d, out); out += W;
    return out;
}

// ---- form D: route-at-bottom (rotated) — carry-only state; the ADDRESS is
// pipelined one iteration ahead instead of the data block (the route at the
// loop bottom decides the next iteration's load, so the load issues at the
// top with a full iteration of slack). The guard runs BEFORE every route, so
// boundary slots are never read — in-place-leaf safe, no prefetch needed.
template <class D, class T = hn::TFromD<D>>
HWY_NOINLINE T* mergeRouteBottom(D d, T* pa, T* ea, T* pb, T* eb, T* out) {
    const size_t W = hn::Lanes(d);
    T* loadFrom = pa; T* opposite = pb;
    hn::VFromD<D> carry = hn::Reverse(d, hn::LoadU(d, opposite)); opposite += W;
    if (loadFrom != ea && loadFrom != eb && opposite != ea && opposite != eb) {
        kn::routeHeads(loadFrom, opposite);
        for (;;) {
            hn::VFromD<D> block = hn::LoadU(d, loadFrom); loadFrom += W;
            RSwapAD(block, carry);
            hn::StoreU(block, d, out); out += W;
            if (loadFrom == ea || loadFrom == eb || opposite == ea || opposite == eb) break;
            kn::routeHeads(loadFrom, opposite);
        }
    }
    hn::StoreU(carry, d, out); out += W;
    return out;
}

// ---- form E: rotated + held ("route-at-bottom, load-at-bottom") — the H4
// candidate. Same decide(route)->fetch(load)->consume(swap, next iter) DAG as
// held, but route and load sit together AFTER the emit: the first swap of any
// resumed activation depends on NOTHING computed this activation, and the
// route is adjacent to the load it decides (the rotated scheduling shape that
// wins u32 W=16 standalone). End-checks run BEFORE the route, so no slot at a
// run's end is ever read — same guard budget as held, statements rotated.
template <class D, class T = hn::TFromD<D>>
HWY_NOINLINE T* mergeRotatedHeld(D d, T* pa, T* ea, T* pb, T* eb, T* out) {
    const size_t W = hn::Lanes(d);
    T* loadFrom = pa; T* opposite = pb;
    hn::VFromD<D> loaded = hn::LoadU(d, loadFrom); loadFrom += W;
    hn::VFromD<D> carry  = hn::Reverse(d, hn::LoadU(d, opposite)); opposite += W;
    for (;;) {
        if (loadFrom == ea || loadFrom == eb || opposite == ea || opposite == eb) break;
        RSwapAD(loaded, carry);
        hn::StoreU(loaded, d, out); out += W;
        kn::routeHeads(loadFrom, opposite);
        loaded = hn::LoadU(d, loadFrom); loadFrom += W;
    }
    hn::StoreU(carry, d, out); out += W;
    return out;
}

// ---- masked-leaf forms (E2): the in-tree leaf path loads EVERY block through
// loadLeaf<true> (two per-block final-block checks + LoadNOr short tail); the
// plain forms above never exercise it. Both runs are non-W-aligned on purpose.
template <class D, class T = hn::TFromD<D>>
HWY_NOINLINE T* mergeHeldBlockMasked(D d, T* pa, T* eaB, T* eaR,
                                     T* pb, T* ebB, T* ebR, T* out) {
    const size_t W = hn::Lanes(d);
    T* loadFrom = pa; T* opposite = pb;
    hn::VFromD<D> loaded, carry;
    kn::loadLeafMaskedSingleRun(d, loadFrom, eaB, eaR, loaded); loadFrom += W;
    kn::loadLeafMaskedSingleRun(d, opposite, ebB, ebR, carry);
    carry = hn::Reverse(d, carry); opposite += W;
    while (loadFrom != eaB && loadFrom != ebB && opposite != eaB && opposite != ebB) {
        kn::routeHeads(loadFrom, opposite);
        RSwapAD(loaded, carry);
        hn::StoreU(loaded, d, out); out += W;
        kn::loadLeaf<true>(d, loadFrom, eaB, eaR, ebB, ebR, loaded);
        loadFrom += W;
    }
    hn::StoreU(carry, d, out); out += W;
    return out;
}

template <class D, class T = hn::TFromD<D>>
HWY_NOINLINE T* mergeRouteFirstMasked(D d, T* pa, T* eaB, T* eaR,
                                      T* pb, T* ebB, T* ebR, T* out) {
    const size_t W = hn::Lanes(d);
    T* loadFrom = pa; T* opposite = pb;
    hn::VFromD<D> carry;
    kn::loadLeafMaskedSingleRun(d, opposite, ebB, ebR, carry);
    carry = hn::Reverse(d, carry); opposite += W;
    while (loadFrom != eaB && loadFrom != ebB && opposite != eaB && opposite != ebB) {
        kn::routeHeads(loadFrom, opposite);
        hn::VFromD<D> block;
        kn::loadLeaf<true>(d, loadFrom, eaB, eaR, ebB, ebR, block);
        loadFrom += W;
        RSwapAD(block, carry);
        hn::StoreU(block, d, out); out += W;
    }
    hn::StoreU(carry, d, out); out += W;
    return out;
}

// ---- windowed forms (E4): the tree never runs the steady loop to exhaustion —
// it pauses every L1 window (32 items = 4 iterations at W=8) with the state
// round-tripping through the Merger struct across a call boundary. The
// noinline step + in-memory state reproduces that activation pattern exactly
// (the ABI already kills every vector register at the boundary). What differs
// on RESUME: held restores its pending block from the HOT struct line and the
// first RSwapAD fires immediately; carry-only must route and re-fetch from the
// STREAM (whatever tier it lives in) before the first swap.
template <class D>
struct WinState {
    hn::VFromD<D> loaded;   // held form only
    hn::VFromD<D> carry;
    hn::TFromD<D>* loadFrom;
    hn::TFromD<D>* opposite;
};

template <class D, class T = hn::TFromD<D>>
HWY_NOINLINE T* stepHeldWindow(D d, WinState<D>& st, T* ea, T* eb,
                               T* out, T* outEnd) {
    const size_t W = hn::Lanes(d);
    hn::VFromD<D> loaded = st.loaded;
    hn::VFromD<D> carry  = st.carry;
    T* loadFrom = st.loadFrom; T* opposite = st.opposite;
    while (out != outEnd && loadFrom != ea && loadFrom != eb
           && opposite != ea && opposite != eb) {
        kn::routeHeads(loadFrom, opposite);
        RSwapAD(loaded, carry);
        hn::StoreU(loaded, d, out); out += W;
        loaded = hn::LoadU(d, loadFrom); loadFrom += W;
    }
    st.loaded = loaded; st.carry = carry;
    st.loadFrom = loadFrom; st.opposite = opposite;
    return out;
}

template <class D, class T = hn::TFromD<D>>
HWY_NOINLINE T* stepRouteWindow(D d, WinState<D>& st, T* ea, T* eb,
                                T* out, T* outEnd) {
    const size_t W = hn::Lanes(d);
    hn::VFromD<D> carry = st.carry;
    T* loadFrom = st.loadFrom; T* opposite = st.opposite;
    while (out != outEnd && loadFrom != ea && loadFrom != eb
           && opposite != ea && opposite != eb) {
        kn::routeHeads(loadFrom, opposite);
        hn::VFromD<D> block = hn::LoadU(d, loadFrom); loadFrom += W;
        RSwapAD(block, carry);
        hn::StoreU(block, d, out); out += W;
    }
    st.carry = carry; st.loadFrom = loadFrom; st.opposite = opposite;
    return out;
}

// H1 windowed: carry-only + PRIMED CURSOR. The route runs at the bottom of the
// PREVIOUS activation, so the state pauses routed and the resume pays only
// load->swap (the address is ready at entry). Entry contract: heads routed.
// The bottom route may read a head sitting on an end (control only) — the
// bench arrays carry one element of slack for it, as the tree's guard slots
// would in-tree.
template <class D, class T = hn::TFromD<D>>
HWY_NOINLINE T* stepRotatedWindow(D d, WinState<D>& st, T* ea, T* eb,
                                  T* out, T* outEnd) {
    const size_t W = hn::Lanes(d);
    hn::VFromD<D> carry = st.carry;
    T* loadFrom = st.loadFrom; T* opposite = st.opposite;
    for (;;) {
        if (loadFrom == ea || loadFrom == eb || opposite == ea || opposite == eb) break;
        hn::VFromD<D> block = hn::LoadU(d, loadFrom); loadFrom += W;
        RSwapAD(block, carry);
        hn::StoreU(block, d, out); out += W;
        kn::routeHeads(loadFrom, opposite);
        if (out == outEnd) break;
    }
    st.carry = carry; st.loadFrom = loadFrom; st.opposite = opposite;
    return out;
}

// H4 windowed: the e1c shape — held state, statements rotated. End-checks
// first (so the route never reads an end slot), swap+emit of the PENDING
// block (resume-critical path = nothing), then route+load adjacent at the
// bottom. Identical per-iteration check budget to stepHeldWindow.
template <class D, class T = hn::TFromD<D>>
HWY_NOINLINE T* stepRotatedHeldWindow(D d, WinState<D>& st, T* ea, T* eb,
                                      T* out, T* outEnd) {
    const size_t W = hn::Lanes(d);
    hn::VFromD<D> loaded = st.loaded;
    hn::VFromD<D> carry  = st.carry;
    T* loadFrom = st.loadFrom; T* opposite = st.opposite;
    for (;;) {
        if (loadFrom == ea || loadFrom == eb || opposite == ea || opposite == eb) break;
        RSwapAD(loaded, carry);
        hn::StoreU(loaded, d, out); out += W;
        kn::routeHeads(loadFrom, opposite);
        loaded = hn::LoadU(d, loadFrom); loadFrom += W;
        if (out == outEnd) break;
    }
    st.loaded = loaded; st.carry = carry;
    st.loadFrom = loadFrom; st.opposite = opposite;
    return out;
}

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC pop_options
#endif

static inline uint64_t cyclesNow() {
    unsigned aux;
    return __rdtscp(&aux);
}

template <class D>
static void bench(D d, const char* type, size_t perRun, const char* tier) {
    using T = hn::TFromD<D>;
    const size_t W = hn::Lanes(d);
    const size_t n = perRun - (perRun % W);

    std::mt19937_64 rng(0xBEEF);
    std::vector<T> a(n), b(n), out(2 * n + 4 * W);
    if constexpr (std::is_integral_v<T>) {
        std::uniform_int_distribution<uint64_t> dist(0, 0xFFFFFFF0u);
        for (auto& x : a) x = static_cast<T>(dist(rng));
        for (auto& x : b) x = static_cast<T>(dist(rng));
    } else {
        std::uniform_real_distribution<double> dist(0.0, 1e9);
        for (auto& x : a) x = static_cast<T>(dist(rng));
        for (auto& x : b) x = static_cast<T>(dist(rng));
    }
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());

    // Repetitions sized so each timed region runs ~10M elements.
    const int reps = static_cast<int>(std::max<size_t>(1, 10'000'000 / (2 * n)));

    volatile T sink{};
    auto timeForm = [&](auto&& form) -> double {
        size_t emitted = 0;
        const uint64_t t0 = cyclesNow();
        for (int r = 0; r < reps; ++r) {
            T* end = form(d, a.data(), a.data() + n, b.data(), b.data() + n, out.data());
            emitted += static_cast<size_t>(end - out.data());
            sink = out[n / 2];
        }
        const uint64_t t1 = cyclesNow();
        return static_cast<double>(t1 - t0) / static_cast<double>(emitted);
    };

    // Warm all, then interleave 7 rounds, keep the min (thermal/turbo shared).
    (void)timeForm([](auto... xs) { return mergeHeldBlock(xs...); });
    (void)timeForm([](auto... xs) { return mergeRouteFirst(xs...); });
    (void)timeForm([](auto... xs) { return mergeRouteFirstPrefetch(xs...); });
    (void)timeForm([](auto... xs) { return mergeRouteBottom(xs...); });
    (void)timeForm([](auto... xs) { return mergeRotatedHeld(xs...); });
    double held = 1e18, route = 1e18, routePf = 1e18, rotated = 1e18, rotHeld = 1e18;
    for (int round = 0; round < 7; ++round) {
        held    = std::min(held,    timeForm([](auto... xs) { return mergeHeldBlock(xs...); }));
        route   = std::min(route,   timeForm([](auto... xs) { return mergeRouteFirst(xs...); }));
        routePf = std::min(routePf, timeForm([](auto... xs) { return mergeRouteFirstPrefetch(xs...); }));
        rotated = std::min(rotated, timeForm([](auto... xs) { return mergeRouteBottom(xs...); }));
        rotHeld = std::min(rotHeld, timeForm([](auto... xs) { return mergeRotatedHeld(xs...); }));
    }
    std::printf("%-4s W=%zu %-5s (%8zu items/run): held %6.3f  route %6.3f (%+5.1f%%)  route+pf %6.3f (%+5.1f%%)  rotated %6.3f (%+5.1f%%)  rotHeld %6.3f (%+5.1f%%)  tsc/elem\n",
                type, W, tier, n, held, route, 100.0 * (route / held - 1.0),
                routePf, 100.0 * (routePf / held - 1.0),
                rotated, 100.0 * (rotated / held - 1.0),
                rotHeld, 100.0 * (rotHeld / held - 1.0));
}

template <class D>
static void benchMasked(D d, const char* type, size_t perRun, const char* tier) {
    using T = hn::TFromD<D>;
    const size_t W = hn::Lanes(d);
    const size_t realN  = perRun - (perRun % W) - 3;           // non-W-aligned real end
    const size_t blockN = (realN + W - 1) / W * W;             // padded block end

    std::mt19937_64 rng(0xFACE);
    std::vector<T> a(blockN), b(blockN), out(2 * blockN + 4 * W);
    if constexpr (std::is_integral_v<T>) {
        std::uniform_int_distribution<uint64_t> dist(0, 0xFFFFFFF0u);
        for (size_t i = 0; i < realN; ++i) { a[i] = static_cast<T>(dist(rng)); b[i] = static_cast<T>(dist(rng)); }
    } else {
        std::uniform_real_distribution<double> dist(0.0, 1e9);
        for (size_t i = 0; i < realN; ++i) { a[i] = static_cast<T>(dist(rng)); b[i] = static_cast<T>(dist(rng)); }
    }
    std::sort(a.begin(), a.begin() + realN);
    std::sort(b.begin(), b.begin() + realN);

    const int reps = static_cast<int>(std::max<size_t>(1, 10'000'000 / (2 * realN)));
    volatile T sink{};
    auto timeForm = [&](auto&& form) -> double {
        size_t emitted = 0;
        const uint64_t t0 = cyclesNow();
        for (int r = 0; r < reps; ++r) {
            T* end = form(d, a.data(), a.data() + blockN, a.data() + realN,
                             b.data(), b.data() + blockN, b.data() + realN, out.data());
            emitted += static_cast<size_t>(end - out.data());
            sink = out[realN / 2];
        }
        const uint64_t t1 = cyclesNow();
        return static_cast<double>(t1 - t0) / static_cast<double>(emitted);
    };

    (void)timeForm([](auto... xs) { return mergeHeldBlockMasked(xs...); });
    (void)timeForm([](auto... xs) { return mergeRouteFirstMasked(xs...); });
    double held = 1e18, route = 1e18;
    for (int round = 0; round < 7; ++round) {
        held  = std::min(held,  timeForm([](auto... xs) { return mergeHeldBlockMasked(xs...); }));
        route = std::min(route, timeForm([](auto... xs) { return mergeRouteFirstMasked(xs...); }));
    }
    std::printf("%-4s W=%zu %-5s (%8zu items/run, MASKED): held %6.3f  route %6.3f (%+5.1f%%)  tsc/elem\n",
                type, W, tier, realN, held, route, 100.0 * (route / held - 1.0));
}

template <class D>
static void benchWindowed(D d, const char* type, size_t perRun,
                          const char* tier, size_t windowItems) {
    using T = hn::TFromD<D>;
    const size_t W = hn::Lanes(d);
    const size_t n = perRun - (perRun % W);
    const size_t window = windowItems - (windowItems % W);

    std::mt19937_64 rng(0xBEEF);
    // One element of slack past each run: H1's bottom route may READ a head
    // sitting on an end (control only) — the tree's guard slots in miniature.
    std::vector<T> a(n + 1), b(n + 1), out(2 * n + 4 * W);
    if constexpr (std::is_integral_v<T>) {
        std::uniform_int_distribution<uint64_t> dist(0, 0xFFFFFFF0u);
        for (auto& x : a) x = static_cast<T>(dist(rng));
        for (auto& x : b) x = static_cast<T>(dist(rng));
    } else {
        std::uniform_real_distribution<double> dist(0.0, 1e9);
        for (auto& x : a) x = static_cast<T>(dist(rng));
        for (auto& x : b) x = static_cast<T>(dist(rng));
    }
    std::sort(a.begin(), a.begin() + n);
    std::sort(b.begin(), b.begin() + n);

    const int reps = static_cast<int>(std::max<size_t>(1, 10'000'000 / (2 * n)));
    T* const ea = a.data() + n;
    T* const eb = b.data() + n;

    volatile T sink{};
    // Drive one full merge as a sequence of window-bounded activations; stop at
    // the first cursor-on-end (like the standalone forms, no drain).
    auto atEnd = [&](const WinState<D>& st) {
        return st.loadFrom == ea || st.loadFrom == eb
            || st.opposite == ea || st.opposite == eb;
    };
    auto timeDrive = [&](auto&& step, bool seedLoaded, bool seedRoute) -> double {
        size_t emitted = 0;
        const uint64_t t0 = cyclesNow();
        for (int r = 0; r < reps; ++r) {
            WinState<D> st;
            st.loadFrom = a.data(); st.opposite = b.data();
            st.carry = hn::Reverse(d, hn::LoadU(d, st.opposite));
            st.opposite += W;
            if (seedLoaded) { st.loaded = hn::LoadU(d, st.loadFrom); st.loadFrom += W; }
            if (seedRoute)  kn::routeHeads(st.loadFrom, st.opposite);
            T* o = out.data();
            while (!atEnd(st)) o = step(d, st, ea, eb, o, o + window);
            hn::StoreU(st.carry, d, o); o += W;
            emitted += static_cast<size_t>(o - out.data());
            sink = out[n / 2];
        }
        const uint64_t t1 = cyclesNow();
        return static_cast<double>(t1 - t0) / static_cast<double>(emitted);
    };

    // Function POINTERS, not generic lambdas: `auto...` would take WinState by
    // VALUE and the caller's state would never advance (infinite drive, OOB).
    using T2 = hn::TFromD<D>;
    using StepFn = T2* (*)(D, WinState<D>&, T2*, T2*, T2*, T2*);
    StepFn heldStep    = &stepHeldWindow<D>;
    StepFn routeStep   = &stepRouteWindow<D>;
    StepFn rotStep     = &stepRotatedWindow<D>;        // H1: carry-only, primed cursor
    StepFn rotHeldStep = &stepRotatedHeldWindow<D>;    // H4: held state, rotated body
    (void)timeDrive(heldStep, true, false);
    (void)timeDrive(routeStep, false, false);
    (void)timeDrive(rotStep, false, true);
    (void)timeDrive(rotHeldStep, true, false);
    double held = 1e18, route = 1e18, rot = 1e18, rotHeld = 1e18;
    for (int round = 0; round < 7; ++round) {
        held    = std::min(held,    timeDrive(heldStep, true, false));
        route   = std::min(route,   timeDrive(routeStep, false, false));
        rot     = std::min(rot,     timeDrive(rotStep, false, true));
        rotHeld = std::min(rotHeld, timeDrive(rotHeldStep, true, false));
    }
    std::printf("%-4s W=%zu %-5s (%8zu items/run, WIN=%3zu): held %6.3f  route %6.3f (%+5.1f%%)  rot %6.3f (%+5.1f%%)  rotHeld %6.3f (%+5.1f%%)  tsc/elem\n",
                type, W, tier, n, window, held,
                route, 100.0 * (route / held - 1.0),
                rot, 100.0 * (rot / held - 1.0),
                rotHeld, 100.0 * (rotHeld / held - 1.0));
}

int main(int argc, char** argv) {
    const hn::ScalableTag<uint32_t> d32;
    const hn::ScalableTag<double>   d64;
    const bool windowedOnly = argc > 1 && argv[1][0] == 'w';

    if (!windowedOnly) {
    // Working-set tiers per run (x2 runs + output live simultaneously):
    // L1 (32K/core), L2 (512K/core Zen3), DRAM.
    bench(d32, "u32", 2048,      "L1");
    bench(d32, "u32", 32768,     "L2");
    bench(d32, "u32", 8'388'608, "DRAM");
    bench(d64, "f64", 1024,      "L1");
    bench(d64, "f64", 16384,     "L2");
    bench(d64, "f64", 4'194'304, "DRAM");

    // E2: the masked-leaf path (what PVSM's in-place buckets actually run).
    benchMasked(d32, "u32", 2048,      "L1");
    benchMasked(d32, "u32", 8'388'608, "DRAM");
    benchMasked(d64, "f64", 1024,      "L1");
    benchMasked(d64, "f64", 4'194'304, "DRAM");
    }  // !windowedOnly

    // E4: windowed activations. WIN=32 is the real tree window (L1_ITEMS);
    // larger windows amortize the resume, so the delta should decay ~1/WIN if
    // the resume chain is the in-tree mechanism.
    for (size_t win : {32u, 64u, 128u, 256u}) benchWindowed(d32, "u32", 2048, "L1", win);
    for (size_t win : {32u, 64u, 128u, 256u}) benchWindowed(d32, "u32", 8'388'608, "DRAM", win);
    for (size_t win : {32u, 64u, 128u, 256u}) benchWindowed(d64, "f64", 4'194'304, "DRAM", win);
    return 0;
}
