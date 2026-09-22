// profile_probe.cpp — A3: a cheap cost-model profiler, profile(targetN) -> B.
//
// Evaluation tool, NOT library code. Instead of sorting samples of the input (the
// tune_probe approach, which picks B(n/16) rather than B(n)), measure three machine
// constants and plug them into a two-phase cost model at the TARGET n:
//
//   (i)   BW        — STREAM copy with T threads over a 4 x L3total footprint, best of 3.
//   (ii)  c_sort(m) — single-thread VQSort ns/elem on ONE block of m = targetN/B elements
//                     (for m > 2^20 measured at 2^20 and scaled by log2(m)/log2(2^20)).
//   (iii) c_mrg(K)  — single-thread VMM K-way merge ns/elem on a 2^22 sample cut into K
//                     sorted runs (the runs are sorted outside the timer, but inside the
//                     profiler's cost).
//
//   blockSort(B) = max( ceil(B/T) * m * c_sort(m),                       compute
//                       2*N*s * (1 + log2(max(1, m*s / (L3total/T)))) / BW )  traffic
//   merge(B)     = max( N * c_mrg(B) / min(B, T),  2*N*s / BW )
//   T_est(B)     = blockSort(B) + merge(B);   pick = argmin over the oracle's B set.
//
// The traffic term counts one read+write of the data plus one per quicksort level until a
// partition fits the thread's L3 share. Nothing of size targetN is ever sorted.
//
// CSV (stdout): host,T,type,n,rep,B,est_ms,sort_ms,merge_ms,c_sort,c_mrg,bw_GBs,pick,cost_ms
//
//   OMP_PROC_BIND=close OMP_PLACES=cores ./profile_probe <host> <channels(unused)> <T,..> [log2n,..] [reps=3]
#include "PVSM.hpp"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <vector>
#include <omp.h>

using clk = std::chrono::steady_clock;
static double ms_since(clk::time_point t0) {
    return std::chrono::duration<double, std::milli>(clk::now() - t0).count();
}
static std::vector<int> parseList(const char* s) {
    std::vector<int> v; std::stringstream ss(s); std::string tok;
    while (std::getline(ss, tok, ',')) v.push_back(std::stoi(tok));
    return v;
}

// (i) STREAM copy, T threads, footprint 4 x L3total (src + dst = 2 x L3total each), GB/s.
static double streamBW(int T) {
    const size_t bytes = 2 * PVSM::internal::l3TotalBytes();
    const size_t n = bytes / sizeof(double);
    double* a = static_cast<double*>(std::aligned_alloc(64, bytes));
    double* b = static_cast<double*>(std::aligned_alloc(64, bytes));
    #pragma omp parallel for num_threads(T) schedule(static)
    for (size_t i = 0; i < n; ++i) { a[i] = 1.0; b[i] = 0.0; }  // first touch, same partition
    double best = 1e300;
    for (int r = 0; r < 3; ++r) {
        auto t0 = clk::now();
        #pragma omp parallel for num_threads(T) schedule(static)
        for (size_t i = 0; i < n; ++i) b[i] = a[i];
        best = std::min(best, ms_since(t0));
    }
    volatile double sink = b[n / 2]; (void)sink;
    std::free(a); std::free(b);
    return 2.0 * bytes / (best * 1e6);   // GB/s, STREAM convention (read + write)
}

template <class T> struct Profile {
    size_t pick = 0; double cost_ms = 0, bw = 0;
    std::map<size_t, double> est, sortMs, mrgMs, cSort, cMrg;
};

template <class T>
Profile<T> profile(size_t N, int thr, const std::vector<size_t>& Bs) {
    Profile<T> P;
    auto t0 = clk::now();
    std::mt19937_64 rng(7);
    P.bw = streamBW(thr);

    // (ii) single-thread block-sort cost per element, one block per candidate
    constexpr size_t MCAP = size_t{1} << 20;
    std::vector<T> blk(MCAP);
    std::map<size_t, double> cAt;   // measured size -> ns/elem (cache repeated sizes)
    for (size_t B : Bs) {
        const size_t m = N / B, mm = std::min(m, MCAP);
        if (!cAt.count(mm)) {
            double best = 1e300;
            for (int r = 0; r < (mm <= (size_t{1} << 18) ? 3 : 1); ++r) {
                for (size_t i = 0; i < mm; ++i) blk[i] = static_cast<T>(rng());
                auto s0 = clk::now(); hwy::VQSort(blk.data(), mm, hwy::SortAscending());
                best = std::min(best, ms_since(s0));
            }
            cAt[mm] = best * 1e6 / mm;
        }
        P.cSort[B] = cAt[mm] * (m > MCAP ? std::log2(double(m)) / std::log2(double(MCAP)) : 1.0);
    }

    // (iii) single-thread K-way merge cost per element on a 2^22 sample
    constexpr size_t S = size_t{1} << 22;
    std::vector<T> smp(S), out(S);
    for (size_t B : Bs) {
        for (auto& x : smp) x = static_cast<T>(rng());
        VMM::Runs<T> runs(B);
        #pragma omp parallel for num_threads(thr) schedule(static)
        for (int64_t k = 0; k < int64_t(B); ++k) {
            const size_t lo = S * k / B, hi = S * (k + 1) / B;
            hwy::VQSort(smp.data() + lo, hi - lo, hwy::SortAscending());
        }
        for (size_t k = 0; k < B; ++k) runs[k] = { smp.data() + S * k / B, S * (k + 1) / B - S * k / B };
        auto s0 = clk::now(); VMM::merge(runs, out.data());
        P.cMrg[B] = ms_since(s0) * 1e6 / S;
    }
    P.cost_ms = ms_since(t0);

    // model
    const double s = sizeof(T), bytesPerNs = P.bw;   // GB/s == bytes/ns
    const double share = double(PVSM::internal::l3TotalBytes()) / thr;
    double bestEst = 1e300;
    for (size_t B : Bs) {
        const double m = double(N) / B;
        const double rounds = std::ceil(double(B) / thr);
        const double sortCompute = rounds * m * P.cSort[B];
        const double levels = 1.0 + std::log2(std::max(1.0, m * s / share));
        const double sortTraffic = 2.0 * N * s * levels / bytesPerNs;
        const double mrgCompute = N * P.cMrg[B] / std::min<double>(B, thr);
        const double mrgTraffic = 2.0 * N * s / bytesPerNs;
        P.sortMs[B] = std::max(sortCompute, sortTraffic) * 1e-6;
        P.mrgMs[B]  = std::max(mrgCompute, mrgTraffic) * 1e-6;
        P.est[B] = P.sortMs[B] + P.mrgMs[B];
        if (P.est[B] < bestEst) { bestEst = P.est[B]; P.pick = B; }
    }
    return P;
}

template <class T>
void run(const char* host, const char* tname, const std::vector<int>& Ts, const std::vector<int>& logns, int reps) {
    for (int rp = 0; rp < reps; ++rp)
    for (int lg : logns) {
        const size_t N = size_t{1} << lg;
        for (int thr : Ts) {
            omp_set_num_threads(thr);
            const size_t lo = std::max<size_t>(2, std::bit_floor(std::max<size_t>(1, thr / 2)));
            const size_t hi = std::min<size_t>(512, std::bit_ceil(size_t(8) * thr));
            std::vector<size_t> Bs;
            for (size_t B = lo; B <= hi; B *= 2) Bs.push_back(B);
            // warm the team once so the first profile does not pay thread creation
            #pragma omp parallel
            { volatile int x = omp_get_thread_num(); (void)x; }
            auto P = profile<T>(N, thr, Bs);
            for (size_t B : Bs)
                printf("%s,%d,%s,%zu,%d,%zu,%.3f,%.3f,%.3f,%.4f,%.4f,%.1f,%zu,%.1f\n", host, thr, tname, N, rp, B,
                       P.est[B], P.sortMs[B], P.mrgMs[B], P.cSort[B], P.cMrg[B], P.bw, P.pick, P.cost_ms);
            fflush(stdout);
            fprintf(stderr, "[%s %s n=2^%d T=%d] pick B=%zu  bw=%.1f GB/s  cost=%.1f ms\n",
                    host, tname, lg, thr, P.pick, P.bw, P.cost_ms);
        }
    }
}

int main(int argc, char** argv) {
    if (argc < 4) { fprintf(stderr, "usage: profile_probe <host> <channels> <T,..> [log2n,..]\n"); return 1; }
    const auto Ts = parseList(argv[3]);
    const auto logns = parseList(argc > 4 ? argv[4] : "24,26,28");
    const int reps = argc > 5 ? atoi(argv[5]) : 3;
    printf("host,T,type,n,rep,B,est_ms,sort_ms,merge_ms,c_sort,c_mrg,bw_GBs,pick,cost_ms\n");
    run<int32_t>(argv[1], "int32", Ts, logns, reps);
    run<int64_t>(argv[1], "int64", Ts, logns, reps);
}
