// deep_tree_check.cpp — F10-bis regression: no merge-node carry is ever seeded
// from an empty L1 buffer, at any level of a deep tree (WAY >= 64).
//
// Why: a non-root internal node's init seeded its join carry right after the
// one-shot pair fills. When the first batch its child in[3] published held ONE
// block (a child's partial batch — a grandchild emptied mid-fill — or any child
// with MS_L2_ITEMS = W), the cd pair's carry seed consumed it whole, the pinned
// pair refill produced nothing, and the join carry was then seeded from the
// EMPTY cd buffer: guard paint loaded as data and join.opposite parked one block
// PAST cd.outEnd, where the `==` end compares never see it drain — it read the
// pad, the next buffers and memory past the pool (wrong output; ASan
// heap-buffer-overflow in routeHeads). Only the root drove its buffers non-empty
// first. Reached with the default sizes by i16/u16 on AVX2 (W=16) with K > 128
// and a handful of items (PVSM::sort<256> on skewed 16-bit keys). The fix runs
// that drive in init for every internal node.
//
// How: the buffer overrides are read ONCE per process (a static snapshot), so
// the parent re-executes itself (/proc/self/exe --child) once per environment:
// no override, MS_L2_ITEMS in {W/2, W, 2W, 4W, 6W}, MS_L1_ITEMS in {W, 2W} and
// two pairs, with W = Lanes(f32) computed at run time. W/2 is ONE f64/u64 block,
// W one f32/i32 block; a value below a type's lane count floors to one block
// (i16/u16 have 2W lanes). Every value is a block multiple for every type after
// that floor (hence 4W/6W, not 3W: 3W is 1.5 i16 blocks), so the test does not
// depend on F2's rounding of non-multiples. Each child, for
// i16/u16/i32/f32/f64/u64 and K in {17,33,48,64,65,100,128,129,200,256} (WAY
// 16/64/256 trees, full and partial, and DualTrees with WAY 16/64 halves),
// builds sorted runs shaped sparse (1..32 items dealt one by one onto random
// runs, the rest empty), spread (1..600 dealt), tiny (1..W per run), allW,
// heavy (one huge run, the rest < 2W) or rand (0..3000, ~1/3 empty) — every
// total but allW's bumped off a multiple of W — and checks against std::sort:
//   (1) VMM::merge(runs, dest) — prefix correct AND a canary tail past `total`;
//   (2) VMM::merge(runs) — returned vector;
//   (3) VMM::StreamW(runs, 3W+1) — concatenated pulls.
// A child that fails or dies by a signal (e.g. an ASan abort) fails the test.
// Prints "TOTAL: N pass, M fail".
//
// Build:  g++ -O3 -march=native -fpermissive -w -std=c++23 -I include \
//             tests/deep_tree_check.cpp -lhwy_contrib -lhwy -fopenmp -latomic \
//             -o deep_tree_check
// ASan :  g++ -O1 -g -fsanitize=address -march=native -fpermissive -w -std=c++23 \
//             -I include tests/deep_tree_check.cpp -lhwy_contrib -lhwy -fopenmp \
//             -latomic -o deep_tree_check_asan
//         ASAN_OPTIONS=detect_leaks=0 ./deep_tree_check_asan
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
    else return static_cast<T>(0xCAFEBABEDEADBEEFull);               // outside [0, 20000]
}

template <class T>
static T randomValue(std::mt19937_64& rng) {
    // [0, 20000]: fits every tested type (i16 included), plenty of ties.
    return static_cast<T>(rng() % 20001u);
}

enum Shape { Sparse, Spread, Tiny, AllW, Heavy, Rand, ShapeCount };
static const char* const kShapeName[ShapeCount] = {"sparse", "spread", "tiny", "allW",
                                                   "heavy", "rand"};

static std::vector<std::size_t> runSizes(std::size_t K, std::size_t W, Shape shape,
                                         std::mt19937_64& rng) {
    std::vector<std::size_t> s(K, 0);
    switch (shape) {
        case Sparse: for (std::size_t m = 1 + rng() % 32; m; --m) ++s[rng() % K]; break;
        case Spread: for (std::size_t m = 1 + rng() % 600; m; --m) ++s[rng() % K]; break;
        case Tiny:   for (std::size_t& v : s) v = 1 + rng() % W; break;
        case AllW:   for (std::size_t& v : s) v = W; break;
        case Heavy:
            for (std::size_t& v : s) v = rng() % (2 * W);
            s[rng() % K] = 20000 + rng() % 5000;
            break;
        default:
            for (std::size_t& v : s) v = (rng() % 3 == 0) ? 0 : rng() % 3000;
            break;
    }
    if (shape != AllW) {
        std::size_t total = 0;
        for (std::size_t v : s) total += v;
        if (total % W == 0) ++s[rng() % K];
    }
    return s;
}

template <class T>
static void checkCase(const char* tname, std::size_t W, std::size_t K, Shape shape,
                      std::mt19937_64& rng) {
    const std::vector<std::size_t> sizes = runSizes(K, W, shape, rng);
    std::size_t total = 0;
    for (std::size_t v : sizes) total += v;

    // Each run in its own allocation, so an over-read of one run is visible to
    // ASan instead of landing in a neighbour.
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
        if (++g_fail > 20) return;   // the count says the rest
        std::printf("  FAIL [%s %s] W=%zu K=%zu shape=%s total=%zu got=%zu\n",
                    tname, what, W, K, kShapeName[shape], total, got);
        std::fflush(stdout);         // survive a later crash of this child
    };

    // (1) caller buffer with a canary tail past `total`.
    {
        const T canary = canaryValue<T>();
        const std::size_t cap = total + 4 * W + 64;
        std::vector<T> dest(cap, canary);
        VMM::merge(runs, dest.data());
        const bool good = sameRange(ref.data(), dest.data(), total);
        std::size_t clobber = cap;
        for (std::size_t i = total; i < cap; ++i)
            if (!same(dest[i], canary)) { clobber = i; break; }
        report(good && clobber == cap, "merge(dest)+canary", clobber);
    }
    // (2) returned vector.
    {
        const std::vector<T> got = VMM::merge(runs);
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
    for (std::size_t K : {17, 33, 48, 64, 65, 100, 128, 129, 200, 256})
        for (int shape = 0; shape < ShapeCount; ++shape) {
            // The small shapes are where one-block batches happen: more draws.
            const int reps = (shape == Sparse || shape == Spread || shape == Tiny) ? 12 : 2;
            for (int rep = 0; rep < reps; ++rep)
                checkCase<T>(tname, W, K, static_cast<Shape>(shape), rng);
        }
}

static int child() {
    const char* l1 = std::getenv("MS_L1_ITEMS");
    const char* l2 = std::getenv("MS_L2_ITEMS");
    checkType<std::int16_t>("i16", 0x9E3779B97F4A7C15ull);
    checkType<std::uint16_t>("u16", 0xD1B54A32D192ED03ull);
    checkType<std::int32_t>("i32", 0x94D049BB133111EBull);
    checkType<float>("f32", 0xBF58476D1CE4E5B9ull);
    checkType<double>("f64", 0x2545F4914F6CDD1Dull);
    checkType<std::uint64_t>("u64", 0x853C49E6748FEA9Bull);
    std::printf("CHILD L1=%s L2=%s: %lld pass, %lld fail\n",
                l1 ? l1 : "-", l2 ? l2 : "-", g_pass, g_fail);
    std::fflush(stdout);
    return g_fail ? 1 : 0;
}

// Run this binary once with --child under `environ` minus any MS_L*_ITEMS plus the
// given overrides (empty string = unset); fold its "CHILD ...: N pass, M fail"
// line into the totals.
static void runChild(const std::string& l1, const std::string& l2) {
    const char* l1s = l1.empty() ? "-" : l1.c_str();
    const char* l2s = l2.empty() ? "-" : l2.c_str();
    std::vector<std::string> envs;
    for (char** e = environ; *e; ++e)
        if (std::strncmp(*e, "MS_L1_ITEMS=", 12) && std::strncmp(*e, "MS_L2_ITEMS=", 12))
            envs.emplace_back(*e);
    if (!l1.empty()) envs.push_back("MS_L1_ITEMS=" + l1);
    if (!l2.empty()) envs.push_back("MS_L2_ITEMS=" + l2);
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
        std::printf("  FAIL: child L1=%s L2=%s killed by signal %d\n", l1s, l2s,
                    WTERMSIG(status));
        ++g_fail;
    } else if (!parsed || WEXITSTATUS(status) != 0) {
        if (f == 0 || !parsed) {   // exit without reported failures (e.g. ASan abort)
            std::printf("  FAIL: child L1=%s L2=%s exit=%d%s\n", l1s, l2s,
                        WEXITSTATUS(status), parsed ? "" : " (no CHILD line)");
            ++g_fail;
        }
    }
    std::fflush(stdout);
}

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--child") == 0) return child();

    const std::size_t W = hn::Lanes(hn::ScalableTag<float>());
    std::printf("== deep_tree_check: carries seeded from non-empty buffers (W_f32=%zu) ==\n", W);
    std::fflush(stdout);
    auto items = [](std::size_t n) { return std::to_string(n ? n : 1); };
    const std::string wh = items(W / 2), w1 = items(W), w2 = items(2 * W),
                      w4 = items(4 * W), w6 = items(6 * W);
    const std::pair<std::string, std::string> combos[] = {   // {MS_L1_ITEMS, MS_L2_ITEMS}
        {"", ""},
        {"", wh}, {"", w1}, {"", w2}, {"", w4}, {"", w6},
        {w1, ""}, {w2, ""},
        {w1, w1}, {w2, w4},
    };
    for (const auto& [l1, l2] : combos) runChild(l1, l2);
    std::printf("TOTAL: %lld pass, %lld fail\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
