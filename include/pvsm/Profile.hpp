#pragma once

// ============================================================================
//  Profile — PVSM::Config, PVSM::Profile, PVSM::init and the auto bucket count
// ============================================================================
// init(config) resolves every input of the auto bucket count ONCE, each field from
// the first source that has it:
//   given     the Config field passed to init()
//   env       a PVSM_* environment variable (PVSM_THREADS, PVSM_BUCKETS,
//             PVSM_L3_BYTES, PVSM_L3_SHARERS, PVSM_L1D_BYTES; byte counts accept
//             a K/M/G suffix, e.g. PVSM_L3_BYTES=32M)
//   detected  OpenMP (threads) and the OS cache topology (Hardware.hpp)
//   default   an explicit fallback: L3 8 MiB, L3 sharers = threads, one L3
//             instance, L1d 32 KiB, buckets = auto
// A 0 (given or env) counts as unset. The resolved Profile keeps value + origin per
// field and prints itself (to_string(), operator<<, std::format). init() also sets
// OpenMP's thread count to Profile::threads and starts the thread pool, so the
// first sort does not pay for it.
//
// init() is idempotent: after the first call it returns the same Profile and
// ignores its argument, unless Config::force is set (then it re-resolves, re-reads
// the environment and re-applies the thread count; the detected cache topology is
// read once per process). Profiles are never freed, so a returned reference stays
// valid across a later forced init().
//
// sort() without init() — DECISION FOR REVIEW: the auto entry resolves the Profile
// lazily, ONCE, on its first call, as init() with an empty Config would (environment
// + static OS detection; no probes, no timing), including setting OpenMP's thread
// count to Profile::threads, but without the thread-pool warm-up. A later explicit
// init() still applies. Explicit sort<B> never reads the Profile.
//
// The auto bucket count reads Profile::threads, not omp_get_max_threads() at call
// time: after changing OpenMP's thread count, call init({.threads = T, .force = true})
// so the rule follows.

#include <atomic>
#include <deque>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <version>
#if __has_include(<format>)
#include <format>
#endif

namespace PVSM {

    // Where a Profile field's value came from.
    enum class Origin : std::uint8_t { Given, Env, Detected, Default };

    [[nodiscard]] constexpr std::string_view to_string(Origin origin) noexcept {
        switch (origin) {
            case Origin::Given:    return "given";
            case Origin::Env:      return "env";
            case Origin::Detected: return "detected";
            case Origin::Default:  return "default";
        }
        return "?";
    }

    template <class V>
    struct Field {
        V      value{};
        Origin origin = Origin::Default;
    };

    // What the caller pins. Unset fields come from the environment, then detection,
    // then the defaults (see the file header).
    struct Config {
        std::optional<std::size_t> threads{};     // OpenMP threads             (PVSM_THREADS)
        std::optional<std::size_t> buckets{};     // B for the auto entry: 1 = no merge, else
                                                  // rounded up to a power of two, max 256
                                                  // (PVSM_BUCKETS); unset = the auto rule
        std::optional<std::size_t> l3Bytes{};     // one L3 instance, bytes     (PVSM_L3_BYTES)
        std::optional<std::size_t> l3Sharers{};   // logical processors per L3  (PVSM_L3_SHARERS)
        std::optional<std::size_t> l1dBytes{};    // L1d, bytes                 (PVSM_L1D_BYTES)
        bool force = false;                       // re-resolve even if init() already ran
    };

    // The resolved inputs of the auto bucket count, each with its origin.
    struct Profile {
        Field<std::size_t> threads;        // OpenMP threads the sort runs with
        Field<std::size_t> buckets;        // pinned B; 0 = auto (bucketsFor's rule)
        Field<std::size_t> l3Bytes;        // one last-level instance, bytes
        Field<std::size_t> l3Sharers;      // logical processors sharing it
        Field<std::size_t> l3Instances;    // instances (informational)
        Field<std::size_t> l3TotalBytes;   // their sum (informational)
        Field<std::size_t> l1dBytes;       // L1d, bytes (informational)
        Field<unsigned>    l3Level;        // 3; 2 on machines without L3 (the l3*
                                           // fields then describe the L2)

        // The bucket count the auto entry sort(in, out, n) uses for n items of T:
        // 1 (base sort + copy, no merge) or a power of two in [2, 256].
        template <class T>
        [[nodiscard]] std::size_t bucketsFor(std::size_t n) const;

        // One line: "threads=12 (detected), buckets=auto (default), ...".
        [[nodiscard]] std::string to_string() const;
    };

}  // namespace PVSM

namespace PVSM { namespace internal {

    // Largest bucket count the auto entry will choose. The merge kernel itself has
    // NO hard run-count limit, but sort<B> keeps its B x B tables (runs, pivot
    // candidates) on the calling thread's stack: sort<512, int64_t> needs ~8.4 MB,
    // more than the default 8 MB main-thread stack, sort<256, int64_t> ~2.1 MB. In
    // the full B sweep 512 was never the best B (7% to 2x slower than 256), so the
    // auto path stops at 256. Explicit sort<512> needs a larger stack.
    inline constexpr std::size_t MAX_AUTO_BUCKETS = 256;

    // Bucket count for the auto entry (B is parallelism; oversplitting only pays when
    // it keeps the per-thread block sort cache-resident). Measured on a 2-ch 6c/12t
    // Zen3, a 32-core 8-ch Zen3 and a 64-core 12-ch Zen4 (full B sweeps):
    //   * 1 thread: 1 — no merge (base sort + copy was 10-27% faster than any B >= 2).
    //   * Balance: the block sort is a static schedule of B blocks over T threads, so B
    //     is the smallest power of two >= max(4, T) whose rounds are within 1/8 of even
    //     (T=6 -> 16, T=12 -> 32; B = 8 blocks on 6 threads cost 29-62%).
    //   * T > 2: blocks of ~2x a thread's share of its L3 — share = L3 / (threads on
    //     that L3), threads = min(T, logical processors per L3) — never fewer buckets
    //     than the balance term. Two threads do not saturate memory: bigger blocks win.
    // Worst loss vs the per-point best B: 8.4% / 4.8% / 1.5% on the three machines. No
    // memory-channel input: the per-thread L3 share already captures it. Returns the
    // raw count; bucketsFor rounds it up to the power of two sort dispatches to.
    template <typename T>
    inline std::size_t autoBucketCount(std::size_t size, const Profile& profile) {
        const std::size_t threads = profile.threads.value;
        if (threads <= 1) return 1;

        std::size_t buckets = std::bit_ceil(std::max<std::size_t>(4, threads));
        while ((buckets + threads - 1) / threads * threads * 8 > buckets * 9) buckets *= 2;

        if (threads > 2) {
            const std::size_t onL3   = std::min(threads, profile.l3Sharers.value);
            const std::size_t budget =
                std::max<std::size_t>(2 * profile.l3Bytes.value / onL3, sizeof(T));  // bytes/block
            buckets = std::max(buckets, (size * sizeof(T) + budget - 1) / budget);
        }
        return std::min(buckets, MAX_AUTO_BUCKETS);
    }

    // A pinned B: 1 stays 1 (no merge), anything else rounds up to a power of two,
    // capped at MAX_AUTO_BUCKETS (the auto entry dispatches to 2..256 only).
    inline std::size_t normalizeBuckets(std::size_t b) {
        return b <= 1 ? b : std::min(std::bit_ceil(b), MAX_AUTO_BUCKETS);
    }

    // PVSM_* environment value: a positive integer with an optional K/M/G (x1024)
    // suffix; nullopt when unset, 0 or unparsable.
    inline std::optional<std::size_t> envValue(const char* name) {
        const char* text = std::getenv(name);
        if (!text || !*text) return std::nullopt;
        char* end = nullptr;
        std::size_t v = static_cast<std::size_t>(std::strtoull(text, &end, 10));
        if (end == text) return std::nullopt;
        switch (*end) {
            case 'K': case 'k': v <<= 10; ++end; break;
            case 'M': case 'm': v <<= 20; ++end; break;
            case 'G': case 'g': v <<= 30; ++end; break;
            default: break;
        }
        if (*end != '\0' || v == 0) return std::nullopt;
        return v;
    }

    // given > env > detected > default, for one field (env == nullptr: no variable).
    inline Field<std::size_t> resolveField(std::optional<std::size_t> given, const char* env,
                                           std::size_t detected, std::size_t fallback) {
        if (given && *given) return { *given, Origin::Given };
        if (env)
            if (const auto e = envValue(env)) return { *e, Origin::Env };
        if (detected) return { detected, Origin::Detected };
        return { fallback, Origin::Default };
    }

    inline Profile resolveProfile(const Config& config, const CacheTopology& hw = cacheTopology()) {
        Profile p;
        p.threads = resolveField(config.threads, "PVSM_THREADS",
                                 static_cast<std::size_t>(omp_get_max_threads()), 1);
        p.buckets = resolveField(config.buckets, "PVSM_BUCKETS", 0, 0);
        p.buckets.value = normalizeBuckets(p.buckets.value);
        p.l3Bytes   = resolveField(config.l3Bytes, "PVSM_L3_BYTES", hw.l3Bytes, std::size_t{8} << 20);
        p.l3Sharers = resolveField(config.l3Sharers, "PVSM_L3_SHARERS", hw.l3Sharers, p.threads.value);
        p.l3Instances  = resolveField(std::nullopt, nullptr, hw.l3Instances, 1);
        p.l3TotalBytes = resolveField(std::nullopt, nullptr, hw.l3TotalBytes,
                                      p.l3Bytes.value * p.l3Instances.value);
        p.l1dBytes  = resolveField(config.l1dBytes, "PVSM_L1D_BYTES", hw.l1dBytes, std::size_t{32} << 10);
        p.l3Level   = hw.l3Level ? Field<unsigned>{ hw.l3Level, Origin::Detected }
                                 : Field<unsigned>{ 3, Origin::Default };
        return p;
    }

    // Every Profile ever resolved (never freed: returned references stay valid) and
    // the current one.
    struct ProfileState {
        std::mutex                  mutex;
        std::deque<Profile>         profiles;
        std::atomic<const Profile*> current{ nullptr };
        bool                        initialized = false;   // an explicit init() ran
    };
    inline ProfileState& profileState() {
        static ProfileState state;
        return state;
    }

    // Resolve, publish and apply a Profile (caller holds the mutex).
    inline const Profile& publishProfile(ProfileState& s, const Config& config) {
        const Profile& p = s.profiles.emplace_back(resolveProfile(config));
        omp_set_num_threads(static_cast<int>(p.threads.value));
        s.current.store(&p, std::memory_order_release);
        return p;
    }

    // The Profile the auto entry reads: the current one, or — first sort before any
    // init() — a lazy resolution with an empty Config (see the file header).
    inline const Profile& activeProfile() {
        ProfileState& s = profileState();
        if (const Profile* p = s.current.load(std::memory_order_acquire)) return *p;
        std::lock_guard<std::mutex> lock(s.mutex);
        if (const Profile* p = s.current.load(std::memory_order_acquire)) return *p;
        return publishProfile(s, Config{});
    }

    inline std::string formatBytes(std::size_t bytes) {
        if (bytes && bytes % (std::size_t{1} << 20) == 0) return std::to_string(bytes >> 20) + " MiB";
        if (bytes && bytes % (std::size_t{1} << 10) == 0) return std::to_string(bytes >> 10) + " KiB";
        return std::to_string(bytes) + " B";
    }

} }  // namespace PVSM::internal

namespace PVSM {

    template <class T>
    std::size_t Profile::bucketsFor(std::size_t n) const {
        const std::size_t want = buckets.value ? buckets.value : internal::autoBucketCount<T>(n, *this);
        return want <= 1 ? 1 : std::bit_ceil(want);
    }

    inline std::string Profile::to_string() const {
        std::string s;
        auto add = [&](std::string_view name, const std::string& value, Origin origin) {
            if (!s.empty()) s += ", ";
            s.append(name).append("=").append(value).append(" (")
             .append(PVSM::to_string(origin)).append(")");
        };
        add("threads", std::to_string(threads.value), threads.origin);
        add("buckets", buckets.value ? std::to_string(buckets.value) : "auto", buckets.origin);
        add("l3Bytes", internal::formatBytes(l3Bytes.value), l3Bytes.origin);
        add("l3Sharers", std::to_string(l3Sharers.value), l3Sharers.origin);
        add("l3Instances", std::to_string(l3Instances.value), l3Instances.origin);
        add("l3TotalBytes", internal::formatBytes(l3TotalBytes.value), l3TotalBytes.origin);
        add("l1dBytes", internal::formatBytes(l1dBytes.value), l1dBytes.origin);
        add("l3Level", std::to_string(l3Level.value), l3Level.origin);
        return s;
    }

    inline std::ostream& operator<<(std::ostream& os, const Profile& profile) {
        return os << profile.to_string();
    }

    // Resolve the Profile (see the file header), set OpenMP's thread count to
    // Profile::threads and start the thread pool. Idempotent unless config.force.
    // Config by value: a const& parameter makes GCC's -Wdangling-reference flag
    // every `const Profile& p = init({...});`.
    inline const Profile& init(Config config = {}) {
        internal::ProfileState& s = internal::profileState();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (s.initialized && !config.force) return *s.current.load(std::memory_order_acquire);
        const Profile& p = internal::publishProfile(s, config);
        s.initialized = true;
        #pragma omp parallel
        { }   // empty region: creates the pool now, not inside the first sort
        return p;
    }

}  // namespace PVSM

#if defined(__cpp_lib_format)
template <>
struct std::formatter<PVSM::Profile, char> : std::formatter<std::string_view, char> {
    auto format(const PVSM::Profile& profile, std::format_context& ctx) const {
        return std::formatter<std::string_view, char>::format(profile.to_string(), ctx);
    }
};
#endif
