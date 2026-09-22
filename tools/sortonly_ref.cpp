// sortonly_ref.cpp — C++ sort-only reference for the Python bench (bench/python).
//
// PVSM::sort(in, out, n) auto entry, same cases as the bench's main suite (int32, int64,
// float32, float64 x n in {1e6, 1e7, 1e8}, uniform), for each thread count given. Sort-only:
// `in` is memcpy'd from a pristine base OUTSIDE the timer, `out` is allocated and pre-touched
// once. 2 warm-ups, then 11 reps (n <= 1e7) or 7 (n > 1e7), like bench_sorts.py; reports the
// median. Integers: uniform over the full range; floats: standard normal (as the bench).
//
// CSV (stdout): host,T,type,n,B,median_ms,min_ms,ns_per_el
//
//   OMP_PROC_BIND=close OMP_PLACES=cores ./sortonly_ref <host> <T,T,..> [n,n,..]
#include "PVSM.hpp"
#include <chrono>
#include <cstdio>
#include <random>
#include <sstream>
#include <string>
#include <vector>
#include <omp.h>

using clk = std::chrono::steady_clock;

static std::vector<long long> parseList(const char* s) {
    std::vector<long long> v; std::stringstream ss(s); std::string tok;
    while (std::getline(ss, tok, ',')) v.push_back(static_cast<long long>(std::stod(tok)));
    return v;
}

template <class T>
void run(const char* host, const char* tname, const std::vector<long long>& Ts, const std::vector<long long>& ns) {
    for (long long nn : ns) {
        const size_t n = static_cast<size_t>(nn);
        std::vector<T> base(n), in(n), out(n);
        std::mt19937_64 rng(20260921);
        if constexpr (std::is_floating_point_v<T>) {
            std::normal_distribution<T> nd;
            for (auto& x : base) x = nd(rng);
        } else {
            for (auto& x : base) x = static_cast<T>(rng());
        }
        std::memset(out.data(), 0, n * sizeof(T));
        const int reps = n <= 10'000'000 ? 11 : 7;
        for (long long thr : Ts) {
            omp_set_num_threads(static_cast<int>(thr));
            std::vector<double> t;
            for (int r = 0; r < reps + 2; ++r) {
                std::memcpy(in.data(), base.data(), n * sizeof(T));
                auto t0 = clk::now();
                PVSM::sort<T>(in.data(), out.data(), n);
                const double ms = std::chrono::duration<double, std::milli>(clk::now() - t0).count();
                if (r >= 2) t.push_back(ms);
            }
            if (!std::is_sorted(out.begin(), out.end())) { fprintf(stderr, "WRONG\n"); std::exit(2); }
            std::sort(t.begin(), t.end());
            const double med = t[t.size() / 2];
            printf("%s,%lld,%s,%zu,%zu,%.3f,%.3f,%.4f\n", host, thr, tname, n,
                   std::max<size_t>(1, std::bit_ceil(PVSM::internal::autoBucketCount<T>(n))), med, t.front(), med * 1e6 / n);
            fflush(stdout);
        }
    }
}

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: sortonly_ref <host> <T,..> [n,..]\n"); return 1; }
    const auto Ts = parseList(argv[2]);
    const auto ns = parseList(argc > 3 ? argv[3] : "1e6,1e7,1e8");
    printf("host,T,type,n,B,median_ms,min_ms,ns_per_el\n");
    run<int32_t>(argv[1], "int32", Ts, ns);
    run<int64_t>(argv[1], "int64", Ts, ns);
    run<float>(argv[1], "float32", Ts, ns);
    run<double>(argv[1], "float64", Ts, ns);
}
