// oracle.cpp — A1: full B sweep, sort-only, to fix the auto-B policy.
//
// For each type (int32, int64), n, thread count T: PVSM::sort<B> for every power of two
// B in [max(2, pow2floor(T/2)), min(512, pow2ceil(8T))], plus the B the CURRENT
// autoBucketCount would pick at 2 channels (the shipped default) and at the machine's
// real channel count (arg 2). Best-of-5 per point. Sort-only: the input is memcpy'd from
// a pristine base OUTSIDE the timer; `out` is allocated and pre-touched once. Also
// times single-thread hwy::VQSort on the same input as a reference (method vqsort1).
//
// CSV to stdout: host,T,type,n,method,B,best_ms,ns_per_el,reps_ms(;-separated)
//
//   g++ -std=c++23 -O3 -march=native -fopenmp oracle.cpp -Iinclude -lhwy -lhwy_contrib -lcpuinfo -o oracle
//   OMP_PROC_BIND=close OMP_PLACES=cores ./oracle <host> <channels> <T,T,..> [log2n,..=24,26,28] [types=int32,int64] [B,B,..]
//
// B = 0 is the library's auto entry (PVSM::sort(in, out, n)) as compiled — build with
// -DPVSM_MEM_CHANNELS=<real> to validate the shipped policy. B = 1 means "no merge": base-sort the whole input in place (VQSort) + memcpy to out, i.e.
// what a 1-thread auto path could do instead of a B-way merge. The optional B list replaces
// the default sweep set (used to fill in points a candidate rule picks but the sweep missed).
//
// NOTE: sort<512, int64_t> needs more than the default 8 MB main-thread stack (the B x B
// run table of the partition phase lives on it) — run under `ulimit -s unlimited`.
#include "PVSM.hpp"
#include <chrono>
#include <cstdio>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include <omp.h>

using clk = std::chrono::steady_clock;
static double ms_since(clk::time_point t0) {
    return std::chrono::duration<double, std::milli>(clk::now() - t0).count();
}

template <class T, size_t B> void runB(T* in, T* out, size_t n) { PVSM::sort<B, T>(in, out, n); }
template <class T> void sortB(size_t B, T* in, T* out, size_t n) {
    switch (B) {
        case 0: PVSM::sort<T>(in, out, n); return;   // the library's auto entry, as shipped
        case 1: PVSM::internal::baseSort(in, n); std::memcpy(out, in, n * sizeof(T)); return;  // no merge
        case 2: return runB<T, 2>(in, out, n);     case 4: return runB<T, 4>(in, out, n);
        case 8: return runB<T, 8>(in, out, n);     case 16: return runB<T, 16>(in, out, n);
        case 32: return runB<T, 32>(in, out, n);   case 64: return runB<T, 64>(in, out, n);
        case 128: return runB<T, 128>(in, out, n); case 256: return runB<T, 256>(in, out, n);
        case 512: return runB<T, 512>(in, out, n);
        default: fprintf(stderr, "bad B %zu\n", B); std::exit(1);
    }
}

// The shipped autoBucketCount formula, parameterised on channels (so one binary can
// report what the current rule would pick at 2 channels and at the real count).
static size_t currentAutoB(size_t T, size_t nbytes, size_t elem, int channels) {
    const double rich   = std::clamp((channels - 2) / 6.0, 0.0, 1.0);
    const size_t share  = std::max<size_t>(1, static_cast<size_t>(T * rich + 0.5));
    const size_t budget = std::max<size_t>(PVSM::internal::l3TotalBytes() / share, elem);
    const size_t want   = std::min<size_t>(std::max<size_t>(T, (nbytes + budget - 1) / budget), 512);
    return std::max<size_t>(2, std::bit_ceil(want));
}

static std::vector<int> parseList(const char* s) {
    std::vector<int> v; std::stringstream ss(s); std::string tok;
    while (std::getline(ss, tok, ',')) v.push_back(std::stoi(tok));
    return v;
}

template <class T>
void sweep(const char* host, const char* tname, int channels, const std::vector<int>& Ts,
           const std::vector<int>& logns, const std::vector<int>& onlyB) {
    constexpr int REPS = 5;
    for (int lg : logns) {
        const size_t n = size_t{1} << lg;
        std::vector<T> base(n), in(n), out(n);
        std::mt19937_64 rng(20260922 + lg);
        for (auto& x : base) x = static_cast<T>(rng());
        std::memset(out.data(), 0, n * sizeof(T));   // pre-touch

        auto emit = [&](int thr, const char* method, size_t B, const std::vector<double>& t) {
            double best = *std::min_element(t.begin(), t.end());
            printf("%s,%d,%s,%zu,%s,%zu,%.3f,%.4f,", host, thr, tname, n, method, B, best, best * 1e6 / n);
            for (size_t i = 0; i < t.size(); ++i) printf("%s%.3f", i ? ";" : "", t[i]);
            printf("\n"); fflush(stdout);
        };

        if (onlyB.empty()) {   // single-thread VQSort reference (in place on the copy)
            std::vector<double> t;
            for (int r = 0; r < REPS; ++r) {
                std::memcpy(in.data(), base.data(), n * sizeof(T));
                auto t0 = clk::now(); hwy::VQSort(in.data(), n, hwy::SortAscending()); t.push_back(ms_since(t0));
            }
            if (!std::is_sorted(in.begin(), in.end())) { fprintf(stderr, "vqsort WRONG\n"); std::exit(2); }
            emit(1, "vqsort1", 0, t);
        }

        for (int thr : Ts) {
            omp_set_num_threads(thr);
            const size_t lo = std::max<size_t>(2, std::bit_floor(std::max<size_t>(1, thr / 2)));
            const size_t hi = std::min<size_t>(512, std::bit_ceil(size_t(8) * thr));
            std::set<size_t> Bs;
            for (size_t B = lo; B <= hi; B *= 2) Bs.insert(B);
            const size_t a2 = currentAutoB(thr, n * sizeof(T), sizeof(T), 2);
            const size_t aC = currentAutoB(thr, n * sizeof(T), sizeof(T), channels);
            Bs.insert(a2); Bs.insert(aC);
            if (thr == 1) Bs.insert(1);
            if (!onlyB.empty()) Bs = std::set<size_t>(onlyB.begin(), onlyB.end());
            fprintf(stderr, "[%s %s n=2^%d T=%d] B in %zu..%zu, auto@2ch=%zu auto@%dch=%zu\n",
                    host, tname, lg, thr, *Bs.begin(), *Bs.rbegin(), a2, channels, aC);
            // warm the OpenMP team at this T
            std::memcpy(in.data(), base.data(), n * sizeof(T)); sortB<T>(*Bs.begin(), in.data(), out.data(), n);
            for (size_t B : Bs) {
                std::vector<double> t;
                for (int r = 0; r < REPS; ++r) {
                    std::memcpy(in.data(), base.data(), n * sizeof(T));
                    auto t0 = clk::now(); sortB<T>(B, in.data(), out.data(), n); t.push_back(ms_since(t0));
                }
                if (!std::is_sorted(out.begin(), out.end())) { fprintf(stderr, "PVSM WRONG B=%zu\n", B); std::exit(2); }
                emit(thr, B == 0 ? "auto" : "pvsm", B == 0 ? PVSM::internal::autoBucketCount<T>(n) : B, t);
            }
            printf("%s,%d,%s,%zu,auto2ch,%zu,,,\n%s,%d,%s,%zu,autoCh%d,%zu,,,\n",
                   host, thr, tname, n, a2, host, thr, tname, n, channels, aC);
        }
    }
}

int main(int argc, char** argv) {
    if (argc < 4) { fprintf(stderr, "usage: oracle <host> <channels> <T,..> [log2n,..]\n"); return 1; }
    const char* host = argv[1];
    const int channels = atoi(argv[2]);
    const auto Ts = parseList(argv[3]);
    const auto logns = parseList(argc > 4 ? argv[4] : "24,26,28");
    fprintf(stderr, "l3Total=%zu MB l3=%zu MB maxthreads=%d\n", PVSM::internal::l3TotalBytes() >> 20,
            PVSM::internal::l3Bytes() >> 20, omp_get_max_threads());
    const std::string types = argc > 5 ? argv[5] : "int32,int64";
    printf("host,T,type,n,method,B,best_ms,ns_per_el,reps_ms\n");
    const auto onlyB = argc > 6 ? parseList(argv[6]) : std::vector<int>{};
    if (types.find("int32") != std::string::npos) sweep<int32_t>(host, "int32", channels, Ts, logns, onlyB);
    if (types.find("int64") != std::string::npos) sweep<int64_t>(host, "int64", channels, Ts, logns, onlyB);
}
