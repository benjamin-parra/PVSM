// scaling: sort-only (no alloc/copy in timer) vs threads, plus python-binding call via numpy
#include "PVSM.hpp"
#include <chrono>
#include <cstdio>
#include <random>
#include <vector>
#include <omp.h>
using clk = std::chrono::steady_clock;
int main(int argc, char** argv) {
    size_t n = argc > 1 ? strtoull(argv[1], 0, 10) : 100000000;
    using T = int32_t; std::mt19937_64 rng(1); std::vector<T> base(n), in(n), out(n, T{});
    for (auto& x : base) x = (T)rng();
    for (int T_ : {1, 8, 16, 32, 48, 64}) {
        omp_set_num_threads(T_);
        double b = 1e300, vq = 1e300;
        for (int r = 0; r < 5; ++r) { in = base; auto t0 = clk::now(); PVSM::sort<T>(in.data(), out.data(), n); b = std::min(b, std::chrono::duration<double, std::milli>(clk::now() - t0).count()); }
        printf("T=%2d n=%zu  PVSM auto(B=%zu) %.1f ms  %.2f ns/el  speedup x%.2f\n", T_, n, PVSM::internal::autoBucketCount<T>(n), b, b*1e6/n, 0.0);
    }
}
