// buffer_override_check.cpp — F2 regression: the MS_L1_ITEMS / MS_L2_ITEMS buffer
// overrides must be safe for ANY value, not only multiples of W.
//
// Why: the merge kernels advance their output/input cursors in whole W-blocks and
// stop on `out != outEnd`, so every tree buffer window must be a multiple of W.
// The overrides used to be taken as given (only floored at W): MS_L1_ITEMS=50 or
// MS_L2_ITEMS=1001/100 on an 8-lane target made `out` step over outEnd and write
// past the pool (heap-buffer-overflow in storeOut under ASan). build() also
// derives an L2/8 fill-cap term from the override (1008/8 = 126, not a multiple
// of 8) that reached the buffer sizes unrounded. The fix rounds the overrides,
// and the derived L2/8 term, up to a multiple of W.
//
// How: the overrides are read ONCE per process (a static snapshot), so the parent
// re-executes itself (/proc/self/exe --child) once per environment combination —
// no override, MS_L1_ITEMS in {50,33,8,1,1000}, MS_L2_ITEMS in {1001,100,1,4,8,33}
// and a few pairs. Each child, for f32/f64/u32/u64 and K in {2,3,5,8,16,17,64,100,256},
// builds sorted runs whose sizes mix 0, 1, W-1, W, W+1 and random ~[0,3000) (total
// never a multiple of W) and checks against std::sort:
//   (1) VMM::merge(runs, dest) — prefix correct AND a canary tail past `total`
//       intact (the capped path writes exactly `total`),
//   (2) VMM::merge(runs) — returned vector,
//   (3) VMM::StreamW(runs, 3W+1) — concatenated pulls.
// The parent aggregates the children's counts, a child that fails or dies by a
// signal (e.g. an ASan abort) fails the test. Prints "TOTAL: N pass, M fail".
//
// Build:  g++ -O3 -march=native -fpermissive -w -std=c++23 -I include \
//             tests/buffer_override_check.cpp -lhwy_contrib -lhwy -fopenmp \
//             -latomic -o buffer_override_check
// ASan :  g++ -O1 -g -fsanitize=address -march=native -fpermissive -w -std=c++23 \
//             -I include tests/buffer_override_check.cpp -lhwy_contrib -lhwy \
//             -fopenmp -latomic -o buffer_override_check_asan
//         ASAN_OPTIONS=detect_leaks=0 ./buffer_override_check_asan
#include "VMM.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace hn = hwy::HWY_NAMESPACE;

static long long g_pass = 0, g_fail = 0;

// Bitwise equality (float canaries / values compared by representation).
template <class T>
static bool same(const T& a, const T& b) { return std::memcmp(&a, &b, sizeof(T)) == 0; }

template <class T>
static bool sameRange(const T* a, const T* b, std::size_t n) {
    return n == 0 || std::memcmp(a, b, n * sizeof(T)) == 0;
}

template <class T>
static T canaryValue() {
    if constexpr (std::is_floating_point_v<T>) return T(12345.5);   // data are integral
    else return static_cast<T>(0xCAFEBABEDEADBEEFull);               // data < 2^20
}

template <class T>
static T randomValue(std::mt19937_64& rng) {
    // Integral values in a modest range: plenty of ties, never the canary.
    const std::int64_t v = static_cast<std::int64_t>(rng() % 20001u);
    if constexpr (std::is_floating_point_v<T>) return static_cast<T>(v - 10000);
    else return static_cast<T>(v);
}

// Run sizes for one case. shape 0: only the W edges, 1: small random, 2: edges and
// random ~[0,3000) mixed, 3: random ~[0,3000). The total is never a multiple of W.
static std::vector<std::size_t> runSizes(std::size_t K, std::size_t W, int shape,
                                         std::mt19937_64& rng) {
    const std::size_t edges[] = {0, 1, W - 1, W, W + 1};
    std::vector<std::size_t> s(K);
    for (std::size_t i = 0; i < K; ++i) {
        switch (shape) {
            case 0:  s[i] = edges[(i + rng()) % 5]; break;
            case 1:  s[i] = rng() % 64; break;
            case 2:  s[i] = (rng() & 1) ? edges[rng() % 5] : rng() % 3000; break;
            default: s[i] = rng() % 3000; break;
        }
    }
    std::size_t total = 0;
    for (std::size_t v : s) total += v;
    if (total % W == 0) ++s[rng() % K];
    return s;
}

template <class T>
static void checkCase(const char* tname, std::size_t W, std::size_t K, int shape,
                      std::mt19937_64& rng) {
    const std::vector<std::size_t> sizes = runSizes(K, W, shape, rng);
    std::size_t total = 0;
    for (std::size_t v : sizes) total += v;

    // Each run in its own allocation, so an over-read/-write of one run is visible
    // to ASan instead of landing in a neighbour.
    std::vector<std::vector<T>> store(K);
    VMM::Runs<T> runs;
    std::vector<T> ref;
    ref.reserve(total);
    for (std::size_t i = 0; i < K; ++i) {
        store[i].resize(sizes[i]);
        for (T& x : store[i]) x = randomValue<T>(rng);
        std::sort(store[i].begin(), store[i].end());
        runs.emplace_back(store[i].data(), store[i].size());
        ref.insert(ref.end(), store[i].begin(), store[i].end());
    }
    std::sort(ref.begin(), ref.end());

    auto report = [&](bool good, const char* what, std::size_t got) {
        if (good) { ++g_pass; return; }
        ++g_fail;
        std::printf("  FAIL [%s %s] W=%zu K=%zu shape=%d total=%zu got=%zu\n",
                    tname, what, W, K, shape, total, got);
    };

    // (1) caller buffer with a canary tail past `total`.
    {
        const T canary = canaryValue<T>();
        const std::size_t cap = total + 4 * W + 64;
        std::vector<T> dest(cap, canary);
        VMM::merge(runs, dest.data());
        bool good = sameRange(ref.data(), dest.data(), total);
        std::size_t clobber = cap;
        for (std::size_t i = total; i < cap; ++i)
            if (!same(dest[i], canary)) { clobber = i; break; }
        report(good && clobber == cap, "merge(dest)+canary", clobber);
    }
    // (2) returned vector.
    {
        std::vector<T> got = VMM::merge(runs);
        report(got.size() == total && sameRange(ref.data(), got.data(), total),
               "merge()", got.size());
    }
    // (3) streaming pulls of 3W+1 (not a divisor of total).
    {
        const std::size_t chunk = 3 * W + 1;
        VMM::Stream<T> s = VMM::StreamW(runs, chunk);
        std::vector<T> collected, buf(chunk);
        collected.reserve(total);
        std::size_t pulls = 0;
        const std::size_t pullMax = total / chunk + 16;
        bool terminated = true;
        while (s) {
            const std::span<T> got = s.pull(buf.data());
            if (got.empty()) break;
            collected.insert(collected.end(), got.begin(), got.end());
            if (++pulls > pullMax) { terminated = false; break; }
        }
        report(terminated && collected.size() == total
                   && sameRange(ref.data(), collected.data(), total),
               "StreamW", collected.size());
    }
}

template <class T>
static void checkType(const char* tname, std::uint64_t seed) {
    const std::size_t W = hn::Lanes(hn::ScalableTag<T>());
    std::mt19937_64 rng(seed);
    for (std::size_t K : {2, 3, 5, 8, 16, 17, 64, 100, 256})
        for (int shape = 0; shape < 4; ++shape)
            for (int rep = 0; rep < 2; ++rep) checkCase<T>(tname, W, K, shape, rng);
}

static int child() {
    const char* l1 = std::getenv("MS_L1_ITEMS");
    const char* l2 = std::getenv("MS_L2_ITEMS");
    checkType<float>("f32", 0x9E3779B97F4A7C15ull);
    checkType<double>("f64", 0xD1B54A32D192ED03ull);
    checkType<std::uint32_t>("u32", 0x94D049BB133111EBull);
    checkType<std::uint64_t>("u64", 0xBF58476D1CE4E5B9ull);
    std::printf("CHILD L1=%s L2=%s: %lld pass, %lld fail\n",
                l1 ? l1 : "-", l2 ? l2 : "-", g_pass, g_fail);
    std::fflush(stdout);
    return g_fail ? 1 : 0;
}

// Run this binary once with --child under `environ` minus any MS_L*_ITEMS plus the
// given overrides, fold its "CHILD ...: N pass, M fail" line into the totals.
static void runChild(const char* l1, const char* l2) {
    std::vector<std::string> envs;
    for (char** e = environ; *e; ++e)
        if (std::strncmp(*e, "MS_L1_ITEMS=", 12) && std::strncmp(*e, "MS_L2_ITEMS=", 12))
            envs.emplace_back(*e);
    if (l1) envs.push_back(std::string("MS_L1_ITEMS=") + l1);
    if (l2) envs.push_back(std::string("MS_L2_ITEMS=") + l2);
    std::vector<char*> envp;
    for (std::string& s : envs) envp.push_back(s.data());
    envp.push_back(nullptr);

    int fds[2];
    if (pipe(fds) != 0) { std::perror("pipe"); ++g_fail; return; }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&fa, fds[0]);
    posix_spawn_file_actions_addclose(&fa, fds[1]);
    char self[] = "/proc/self/exe";
    char flag[] = "--child";
    char* argv[] = {self, flag, nullptr};
    pid_t pid;
    const int rc = posix_spawn(&pid, self, &fa, nullptr, argv, envp.data());
    posix_spawn_file_actions_destroy(&fa);
    close(fds[1]);
    if (rc != 0) {
        std::printf("  FAIL: posix_spawn: %s\n", std::strerror(rc));
        close(fds[0]);
        ++g_fail;
        return;
    }

    std::string out;
    char buf[4096];
    for (ssize_t n; (n = read(fds[0], buf, sizeof buf)) > 0;) out.append(buf, std::size_t(n));
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    std::fputs(out.c_str(), stdout);

    long long p = 0, f = 0;
    const std::size_t at = out.rfind("CHILD ");
    const std::size_t colon = at == std::string::npos ? at : out.find(": ", at);
    const bool parsed = colon != std::string::npos
                     && std::sscanf(out.c_str() + colon, ": %lld pass, %lld fail", &p, &f) == 2;
    g_pass += p;
    g_fail += f;
    if (WIFSIGNALED(status)) {
        std::printf("  FAIL: child L1=%s L2=%s killed by signal %d\n",
                    l1 ? l1 : "-", l2 ? l2 : "-", WTERMSIG(status));
        ++g_fail;
    } else if (!parsed || WEXITSTATUS(status) != 0) {
        if (f == 0 || !parsed) {   // exit without reported failures (e.g. ASan abort)
            std::printf("  FAIL: child L1=%s L2=%s exit=%d%s\n", l1 ? l1 : "-",
                        l2 ? l2 : "-", WEXITSTATUS(status), parsed ? "" : " (no CHILD line)");
            ++g_fail;
        }
    }
    std::fflush(stdout);
}

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--child") == 0) return child();

    std::printf("== buffer_override_check: MS_L1_ITEMS / MS_L2_ITEMS not multiples of W ==\n");
    std::fflush(stdout);
    const std::pair<const char*, const char*> combos[] = {
        {nullptr, nullptr},
        {"50", nullptr}, {"33", nullptr}, {"8", nullptr}, {"1", nullptr}, {"1000", nullptr},
        {nullptr, "1001"}, {nullptr, "100"}, {nullptr, "1"}, {nullptr, "4"},
        {nullptr, "8"}, {nullptr, "33"},
        {"50", "1001"}, {"33", "100"}, {"1000", "33"}, {"1", "1"},
    };
    for (auto [l1, l2] : combos) runChild(l1, l2);
    std::printf("TOTAL: %lld pass, %lld fail\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
