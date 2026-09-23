// profile_check.cpp — PVSM::Config / PVSM::Profile / PVSM::init.
//
//   * lazy resolution by the first auto sort, then an explicit init() still applies;
//   * init() idempotent without force, re-resolved with force (old references stay
//     valid), OpenMP's thread count follows Profile::threads;
//   * origins: given > env (PVSM_*) > detected > default; 0 and garbage are unset;
//   * an empty cache topology (nothing reported) resolves every field to an
//     explicit default instead of asserting;
//   * the auto rule (Profile::bucketsFor) on machine-independent profiles, the
//     pinned B, and sorting with a pinned B;
//   * the OS-topology reduction and (Linux) the sysfs parsers;
//   * to_string / operator<< / std::format.
// Exits nonzero on failure; "TOTAL: N pass, M fail".
#include "PVSM.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include <omp.h>

static int g_pass = 0, g_fail = 0;

static void ok(bool cond, const char* what) {
    if (cond) { ++g_pass; return; }
    ++g_fail;
    std::printf("  FAIL: %s\n", what);
}

static bool contains(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

template <class T>
static bool sortsCorrectly(std::size_t n) {
    std::mt19937_64 rng(7);
    std::vector<T> in(n), out(n);
    for (auto& x : in) x = static_cast<T>(rng());
    std::vector<T> ref = in;
    std::sort(ref.begin(), ref.end());
    PVSM::sort(in.data(), out.data(), n);
    return out == ref;
}

// A profile with every rule input given (machine-independent).
static PVSM::Profile given(std::size_t threads, std::size_t l3, std::size_t sharers) {
    return PVSM::internal::resolveProfile(
        { .threads = threads, .l3Bytes = l3, .l3Sharers = sharers }, PVSM::internal::CacheTopology{});
}

int main() {
    using PVSM::Origin;
    namespace pi = PVSM::internal;
    constexpr std::size_t MiB = std::size_t{1} << 20;
    for (const char* v : {"PVSM_THREADS", "PVSM_BUCKETS", "PVSM_L3_BYTES", "PVSM_L3_SHARERS", "PVSM_L1D_BYTES"})
        unsetenv(v);

    // ---- lazy: the first auto sort resolves the Profile; init() then still applies.
    ok(sortsCorrectly<std::uint32_t>(1 << 20), "lazy: auto sort before init()");
    const PVSM::Profile* lazy = pi::profileState().current.load();
    ok(lazy != nullptr, "lazy: the first auto sort resolved a Profile");
    ok(lazy && lazy->threads.origin == Origin::Detected, "lazy: threads detected");

    const PVSM::Profile& a = PVSM::init({ .threads = 3 });
    ok(&a != lazy, "init after lazy: resolves anew");
    ok(a.threads.value == 3 && a.threads.origin == Origin::Given, "init: threads given");
    ok(omp_get_max_threads() == 3, "init: OpenMP thread count follows");

    // ---- idempotent unless force.
    const PVSM::Profile& b = PVSM::init({ .threads = 5 });
    ok(&b == &a && b.threads.value == 3, "init: idempotent without force");
    const PVSM::Profile& c = PVSM::init({ .threads = 5, .force = true });
    ok(&c != &a && c.threads.value == 5 && omp_get_max_threads() == 5, "init: force re-resolves");
    ok(a.threads.value == 3, "init: an older Profile stays valid");
    ok(&PVSM::init() == &c, "init(): returns the current Profile");

    // ---- origins: given > env > detected > default.
    setenv("PVSM_L3_BYTES", "16M", 1);
    setenv("PVSM_L3_SHARERS", "abc", 1);
    setenv("PVSM_L1D_BYTES", "0", 1);
    const PVSM::Profile& e = PVSM::init({ .force = true });
    ok(e.l3Bytes.value == 16 * MiB && e.l3Bytes.origin == Origin::Env, "env: PVSM_L3_BYTES=16M");
    ok(e.l3Sharers.origin != Origin::Env, "env: garbage is unset");
    ok(e.l1dBytes.origin != Origin::Env, "env: 0 is unset");
    const PVSM::Profile& g = PVSM::init({ .l3Bytes = 4 * MiB, .force = true });
    ok(g.l3Bytes.value == 4 * MiB && g.l3Bytes.origin == Origin::Given, "given beats env");
    const PVSM::Profile& z = PVSM::init({ .threads = 0, .force = true });
    ok(z.threads.origin != Origin::Given, "given 0 is unset");
    unsetenv("PVSM_L3_BYTES");
    unsetenv("PVSM_L3_SHARERS");
    unsetenv("PVSM_L1D_BYTES");

    // ---- nothing reported by the OS: explicit defaults, marked `default` (C5).
    const PVSM::Profile d = pi::resolveProfile({ .threads = 6 }, pi::CacheTopology{});
    ok(d.l3Bytes.value == 8 * MiB && d.l3Bytes.origin == Origin::Default, "default: L3 8 MiB");
    ok(d.l3Sharers.value == 6 && d.l3Sharers.origin == Origin::Default, "default: sharers = threads");
    ok(d.l3Instances.value == 1 && d.l3TotalBytes.value == 8 * MiB, "default: one instance");
    ok(d.l1dBytes.value == 32 * 1024 && d.l1dBytes.origin == Origin::Default, "default: L1d 32 KiB");
    ok(d.l3Level.value == 3 && d.l3Level.origin == Origin::Default, "default: level 3");
    ok(d.buckets.value == 0 && d.buckets.origin == Origin::Default, "default: buckets auto");
    const std::size_t db = d.bucketsFor<std::int64_t>(std::size_t{1} << 26);
    ok(db >= 16 && db <= 256 && std::has_single_bit(db), "default: a sane auto B");

    // ---- the auto rule, machine-independent.
    ok(given(1, 32 * MiB, 12).bucketsFor<std::int32_t>(std::size_t{1} << 28) == 1, "rule: T=1 -> 1");
    ok(given(2, 32 * MiB, 12).bucketsFor<std::int32_t>(std::size_t{1} << 28) == 4, "rule: T=2 -> 4");
    ok(given(6, 32 * MiB, 12).bucketsFor<std::int32_t>(std::size_t{1} << 20) == 16, "rule: bal(6) = 16");
    ok(given(6, 32 * MiB, 12).bucketsFor<std::int32_t>(std::size_t{1} << 26) == 32, "rule: T=6 2^26 i32 -> 32");
    ok(given(12, 32 * MiB, 12).bucketsFor<std::int32_t>(std::size_t{1} << 20) == 32, "rule: bal(12) = 32");
    ok(given(32, 32 * MiB, 8).bucketsFor<std::int64_t>(std::size_t{1} << 28) == 256, "rule: T=32 2^28 i64 -> 256");
    ok(given(64, 32 * MiB, 16).bucketsFor<std::int64_t>(std::size_t{1} << 30) == 256, "rule: capped at 256");

    // ---- pinned B.
    const PVSM::Profile& p = PVSM::init({ .threads = 4, .buckets = 100, .force = true });
    ok(p.buckets.value == 128 && p.bucketsFor<float>(10) == 128, "pinned: 100 -> 128");
    ok(sortsCorrectly<float>(3'000'017), "pinned: sort with B=128");
    ok(PVSM::init({ .buckets = 1000, .force = true }).buckets.value == 256, "pinned: capped at 256");
    ok(PVSM::init({ .buckets = 1, .force = true }).bucketsFor<int>(1 << 24) == 1, "pinned: 1 = no merge");
    ok(sortsCorrectly<std::int64_t>(1'000'003), "pinned: sort with B=1");
    setenv("PVSM_BUCKETS", "3", 1);
    const PVSM::Profile& pe = PVSM::init({ .force = true });
    ok(pe.buckets.value == 4 && pe.buckets.origin == Origin::Env, "pinned: PVSM_BUCKETS=3 -> 4");
    unsetenv("PVSM_BUCKETS");

    // ---- topology reduction.
    const auto l3 = pi::summarizeCaches({ {1, 48 << 10, 2}, {2, 2 * MiB, 2}, {3, 32 * MiB, 16},
                                          {3, 32 * MiB, 16}, {3, 16 * MiB, 8} });
    ok(l3.l3Level == 3 && l3.l3Bytes == 32 * MiB && l3.l3Sharers == 16, "summary: largest L3 + its sharers");
    ok(l3.l3Instances == 3 && l3.l3TotalBytes == 80 * MiB && l3.l1dBytes == 48 << 10, "summary: count + total");
    const auto l2 = pi::summarizeCaches({ {1, 128 << 10, 1}, {2, 16 * MiB, 4}, {2, 4 * MiB, 4} });
    ok(l2.l3Level == 2 && l2.l3Bytes == 16 * MiB && l2.l3Instances == 2, "summary: no L3 -> L2");
    ok(pi::summarizeCaches({}).l3Level == 0, "summary: nothing reported");
#if !defined(_WIN32) && !defined(__APPLE__)
    ok(pi::sysfs::parseBytes("32768K") == 32 * MiB && pi::sysfs::parseBytes("1M") == MiB
       && pi::sysfs::parseBytes("512") == 512 && pi::sysfs::parseBytes("x") == 0, "sysfs: sizes");
    ok(pi::sysfs::forEachCpu("0-5,12-17", [](unsigned) {}) == 12
       && pi::sysfs::forEachCpu("3", [](unsigned) {}) == 1
       && pi::sysfs::forEachCpu("", [](unsigned) {}) == 0, "sysfs: cpu lists");
#endif

    // ---- printing.
    const PVSM::Profile& s = PVSM::init({ .threads = 2, .l3Bytes = 3 * MiB, .force = true });
    const std::string text = s.to_string();
    ok(contains(text, "threads=2 (given)") && contains(text, "l3Bytes=3 MiB (given)")
       && contains(text, "buckets=auto (default)"), "to_string");
    std::ostringstream os;
    os << s;
    ok(os.str() == text, "operator<<");
#if defined(__cpp_lib_format)
    ok(std::format("{}", s) == text, "std::format");
#endif
    std::printf("  profile: %s\n", PVSM::init({ .force = true }).to_string().c_str());

    std::printf("TOTAL: %d pass, %d fail\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
