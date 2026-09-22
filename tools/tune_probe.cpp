// tune_probe.cpp — does a cheap runtime profiler converge on the best B?
//
// For each (T, n): (1) ORACLE = full sweep of B over {T/4..512} (pow2) sorting the
// real n, best-of-3 per B. (2) PROBE = local unimodal search seeded at the model's
// auto-B, but sorting only a SAMPLE of n/16 (and n/4), best-of-3; reports the B it
// converges to, the sorts it needed, and the time it cost. Then evaluates the probe's
// pick at the real n so we can quote the loss vs the oracle.
//
// Uniform i.i.d. keys, fresh rng per sort. Output: one CSV row per (machine, T, n,
// method, B, ms) to stdout; a summary to stderr.
//
//   g++ -std=c++23 -O3 -march=native -fopenmp tune_probe.cpp -I<inc> -lhwy -lhwy_contrib -lcpuinfo -o tune_probe
//   OMP_PROC_BIND=close OMP_PLACES=cores ./tune_probe <T> <n> [samples=1/16,1/4]
#include "PVSM.hpp"
#include <chrono>
#include <cstdio>
#include <random>
#include <string>
#include <vector>
#include <omp.h>

using T = uint32_t;
using clk = std::chrono::steady_clock;

template <size_t B> double runB(T* in, T* out, size_t n) {
    auto t0 = clk::now(); PVSM::sort<B, T>(in, out, n);
    return std::chrono::duration<double, std::milli>(clk::now() - t0).count();
}
double sortB(size_t B, T* in, T* out, size_t n) {
    switch (B) {
        case 4: return runB<4>(in,out,n);     case 8: return runB<8>(in,out,n);
        case 16: return runB<16>(in,out,n);   case 32: return runB<32>(in,out,n);
        case 64: return runB<64>(in,out,n);   case 128: return runB<128>(in,out,n);
        case 256: return runB<256>(in,out,n); default: return runB<512>(in,out,n);
    }
}
static std::mt19937_64 rng(20260922);
void fill(std::vector<T>& v) { for (auto& x : v) x = static_cast<T>(rng()); }

// best-of-k wall time for B at size n (fresh uniform data each time)
double measure(size_t B, size_t n, int k, std::vector<T>& in, std::vector<T>& out, double& cost) {
    double best = 1e300;
    for (int i = 0; i < k; ++i) { fill(in); double t = sortB(B, in.data(), out.data(), n); cost += t; best = std::min(best, t); }
    return best;
}
size_t clampB(long b) { return static_cast<size_t>(std::clamp<long>(b, 4, 512)); }

int main(int argc, char** argv) {
    const int threads = argc > 1 ? atoi(argv[1]) : omp_get_max_threads();
    const size_t n = argc > 2 ? strtoull(argv[2], nullptr, 10) : (size_t{1} << 27);
    omp_set_num_threads(threads);
    const char* host = getenv("PROBE_HOST") ? getenv("PROBE_HOST") : "?";
    std::vector<T> in(n), out(n);
    fill(in); PVSM::sort<T>(in.data(), out.data(), n);   // warm (pages, threads)
    const size_t autoB = PVSM::internal::autoBucketCount<T>(n);

    // ---- oracle: full sweep at real n
    double dummy = 0; size_t bestB = 0; double bestMs = 1e300;
    for (size_t B = 4; B <= 512; B *= 2) {
        double ms = measure(B, n, 3, in, out, dummy);
        printf("%s,%d,%zu,oracle,%zu,%.3f\n", host, threads, n, B, ms);
        if (ms < bestMs) { bestMs = ms; bestB = B; }
    }
    fprintf(stderr, "[%s T=%d n=%zu] autoB=%zu  oracle: B=%zu %.2f ms\n", host, threads, n, autoB, bestB, bestMs);

    // ---- probe: unimodal local search on a sample, seeded at autoB
    for (double frac : {1.0 / 16, 1.0 / 4}) {
        const size_t m = std::max<size_t>(n * frac, size_t{1} << 20);
        std::vector<T> sin(m), sout(m);
        double cost = 0; int sorts = 0;
        auto f = [&](size_t B) { ++sorts; sorts += 2; return measure(B, m, 3, sin, sout, cost); };
        size_t cur = std::min<size_t>(autoB, 512); double curMs = f(cur);
        // try both neighbours, walk in the improving direction until it stops improving
        size_t lo = clampB(cur / 2), hi = clampB(cur * 2);
        double loMs = lo != cur ? f(lo) : 1e300, hiMs = hi != cur ? f(hi) : 1e300;
        long dir = (loMs < curMs && loMs <= hiMs) ? -1 : (hiMs < curMs ? +1 : 0);
        if (dir) { cur = dir < 0 ? lo : hi; curMs = dir < 0 ? loMs : hiMs;
            for (;;) { size_t nx = clampB(dir < 0 ? cur / 2 : cur * 2); if (nx == cur) break;
                       double ms = f(nx); if (ms >= curMs) break; cur = nx; curMs = ms; } }
        double atN = measure(cur, n, 3, in, out, dummy);
        printf("%s,%d,%zu,probe_%.4g,%zu,%.3f\n", host, threads, n, frac, cur, atN);
        fprintf(stderr, "  probe sample=%zu (1/%g): picked B=%zu -> %.2f ms at n (loss %.1f%% vs oracle), cost %.0f ms / %d sorts\n",
                m, 1 / frac, cur, atN, 100 * (atN / bestMs - 1), cost, sorts);
    }
    double autoMs = measure(autoB, n, 3, in, out, dummy);
    printf("%s,%d,%zu,auto,%zu,%.3f\n", host, threads, n, autoB, autoMs);
    fprintf(stderr, "  auto B=%zu -> %.2f ms (loss %.1f%% vs oracle)\n", autoB, autoMs, 100 * (autoMs / bestMs - 1));
}
