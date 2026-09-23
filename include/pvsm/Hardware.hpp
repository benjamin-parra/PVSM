#pragma once

// ============================================================================
//  Hardware — cache topology read from the OS (static, detected once)
// ============================================================================
// What the auto bucket count needs from the machine: the size of one last-level
// cache instance, how many logical processors share it, how many instances there
// are, and the L1d size. Read once from the OS — no CPUID tables, no probes, no
// timing, no dependency:
//   Linux (x86, Arm, ...)  /sys/devices/system/cpu/cpu*/cache/index*/
//                          {level,type,size,shared_cpu_list}
//   Windows                GetLogicalProcessorInformationEx(RelationCache); the
//                          sharers are the bits of each cache's GroupMask
//   macOS                  sysctlbyname: hw.perflevel0.* (Apple silicon, the
//                          performance cores), else hw.*
// A machine without an L3 (Apple silicon, many Arm cores) reports its L2 as the
// last level: l3Level = 2 and the l3* values describe the L2. Anything the OS does
// not report stays 0 here; the Profile (Profile.hpp) then falls back to an explicit
// default and marks the field `default`. Nothing here asserts.

// Standard headers unconditionally (tools/amalgamate.py de-duplicates includes, so
// one inside a platform branch would be the only copy); OS headers per platform.
#include <charconv>
#include <fstream>
#include <string>
#include <string_view>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>        // same guards as Highway's hwy/timer.h
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/types.h>
#endif

namespace PVSM { namespace internal {

    // What the OS reports about the caches. 0 = not reported.
    struct CacheTopology {
        std::size_t l1dBytes     = 0;   // largest L1d instance
        std::size_t l3Bytes      = 0;   // largest last-level instance (L3; L2 if no L3)
        std::size_t l3Sharers    = 0;   // logical processors sharing that instance
        std::size_t l3Instances  = 0;   // instances of the last level
        std::size_t l3TotalBytes = 0;   // their sum
        unsigned    l3Level      = 0;   // 3, or 2 when there is no L3
    };

    // One data/unified cache instance, as the OS lists it.
    struct CacheInstance {
        unsigned    level;
        std::size_t bytes;
        std::size_t sharers;
    };

    // Reduce the instance list: the largest L1d; the largest instance of the last
    // level (L3, else L2) with ITS sharer count (first one on a size tie), the
    // instance count and the total of that level.
    inline CacheTopology summarizeCaches(const std::vector<CacheInstance>& caches) {
        CacheTopology t;
        for (const CacheInstance& c : caches)
            if (c.level == 1) t.l1dBytes = std::max(t.l1dBytes, c.bytes);
        for (unsigned level : {3u, 2u}) {
            for (const CacheInstance& c : caches) {
                if (c.level != level || c.bytes == 0) continue;
                if (c.bytes > t.l3Bytes) { t.l3Bytes = c.bytes; t.l3Sharers = c.sharers; }
                ++t.l3Instances;
                t.l3TotalBytes += c.bytes;
            }
            if (t.l3Instances) { t.l3Level = level; break; }
        }
        return t;
    }

#if defined(_WIN32)

    inline std::vector<CacheInstance> listCaches() {
        std::vector<CacheInstance> caches;
        DWORD len = 0;
        GetLogicalProcessorInformationEx(RelationCache, nullptr, &len);
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || len == 0) return caches;
        std::vector<std::uint64_t> buf((len + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t));
        auto* first = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data());
        if (!GetLogicalProcessorInformationEx(RelationCache, first, &len)) return caches;
        // One record per cache instance. GroupMask is the instance's processors in
        // its group (a cache spanning processor groups — > 64 logical processors on
        // one L3 — would be undercounted; no such part exists today).
        for (DWORD off = 0; off < len;) {
            const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
                reinterpret_cast<const char*>(first) + off);
            if (info->Relationship == RelationCache) {
                const CACHE_RELATIONSHIP& c = info->Cache;
                if (c.Type == CacheData || c.Type == CacheUnified)
                    caches.push_back({ c.Level, c.CacheSize,
                        static_cast<std::size_t>(std::popcount(
                            static_cast<std::uint64_t>(c.GroupMask.Mask))) });
            }
            off += info->Size;
        }
        return caches;
    }

#elif defined(__APPLE__)

    // A sysctl integer (32- or 64-bit), 0 when the name does not exist.
    inline std::uint64_t sysctlValue(const char* name) {
        std::uint64_t v = 0;
        std::size_t len = sizeof v;
        if (sysctlbyname(name, &v, &len, nullptr, 0) != 0) return 0;
        if (len == sizeof(std::uint32_t)) {
            std::uint32_t w;
            std::memcpy(&w, &v, sizeof w);
            return w;
        }
        return len == sizeof v ? v : 0;
    }
    inline std::uint64_t sysctlFirst(const char* a, const char* b) {
        const std::uint64_t v = sysctlValue(a);
        return v ? v : sysctlValue(b);
    }

    // macOS reports sizes per level, not instances: one instance per `sharers`
    // logical processors of the performance level (efficiency clusters ignored).
    inline std::vector<CacheInstance> listCaches() {
        std::vector<CacheInstance> caches;
        std::uint64_t config[16] = {};   // hw.cacheconfig[k] = sharers of level k
        std::size_t len = sizeof config;
        if (sysctlbyname("hw.cacheconfig", config, &len, nullptr, 0) != 0) len = 0;
        const std::uint64_t cpus = sysctlFirst("hw.perflevel0.logicalcpu", "hw.logicalcpu");

        const std::uint64_t l1d = sysctlFirst("hw.perflevel0.l1dcachesize", "hw.l1dcachesize");
        if (l1d) caches.push_back({ 1, l1d, 1 });

        auto addLevel = [&](unsigned level, const char* size0, const char* size,
                            const char* sharers0) {
            const std::uint64_t bytes = sysctlFirst(size0, size);
            std::uint64_t sharers = sysctlValue(sharers0);
            if (!sharers && len > level * sizeof(std::uint64_t)) sharers = config[level];
            if (!bytes || !sharers) return;
            const std::uint64_t instances = cpus ? (cpus + sharers - 1) / sharers : 1;
            for (std::uint64_t i = 0; i < instances; ++i) caches.push_back({ level, bytes, sharers });
        };
        addLevel(2, "hw.perflevel0.l2cachesize", "hw.l2cachesize", "hw.perflevel0.cpusperl2");
        addLevel(3, "hw.perflevel0.l3cachesize", "hw.l3cachesize", "hw.perflevel0.cpusperl3");
        return caches;
    }

#else

    namespace sysfs {
        inline std::string readLine(const std::string& path) {
            std::ifstream f(path);
            std::string line;
            std::getline(f, line);
            return line;
        }

        // "32768K" -> 33554432 (K/M/G suffixes); 0 when unparsable.
        inline std::size_t parseBytes(std::string_view s) {
            std::size_t v = 0;
            const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
            if (ec != std::errc{}) return 0;
            switch (end == s.data() + s.size() ? '\0' : *end) {
                case 'K': return v << 10;
                case 'M': return v << 20;
                case 'G': return v << 30;
                default:  return v;
            }
        }

        // Calls f(cpu) for every CPU of a list like "0-5,12-17"; returns the count.
        template <class F>
        inline std::size_t forEachCpu(std::string_view list, F&& f) {
            std::size_t count = 0;
            while (!list.empty()) {
                const std::size_t comma = list.find(',');
                const std::string_view item = list.substr(0, comma);
                list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
                unsigned lo = 0, hi = 0;
                const char* const end = item.data() + item.size();
                const auto first = std::from_chars(item.data(), end, lo);
                if (first.ec != std::errc{}) break;
                hi = lo;
                if (first.ptr != end && *first.ptr == '-'
                    && std::from_chars(first.ptr + 1, end, hi).ec != std::errc{}) break;
                for (unsigned cpu = lo; cpu <= hi; ++cpu, ++count) f(cpu);
            }
            return count;
        }
    }  // namespace sysfs

    // Every online CPU lists its caches; one instance per distinct
    // (level, shared_cpu_list) of the data/unified caches.
    inline std::vector<CacheInstance> listCaches() {
        struct Seen { unsigned level; std::string cpus; };
        std::vector<CacheInstance> caches;
        std::vector<Seen> seen;
        const std::string root = "/sys/devices/system/cpu/";
        sysfs::forEachCpu(sysfs::readLine(root + "online"), [&](unsigned cpu) {
            const std::string cpuDir = root + "cpu" + std::to_string(cpu) + "/cache/index";
            for (unsigned idx = 0;; ++idx) {
                const std::string dir = cpuDir + std::to_string(idx) + "/";
                const std::string levelText = sysfs::readLine(dir + "level");
                if (levelText.empty()) break;
                const std::string type = sysfs::readLine(dir + "type");
                if (type != "Data" && type != "Unified") continue;
                const unsigned level = static_cast<unsigned>(std::strtoul(levelText.c_str(), nullptr, 10));
                std::string cpus = sysfs::readLine(dir + "shared_cpu_list");
                const bool known = std::ranges::any_of(seen, [&](const Seen& s) {
                    return s.level == level && s.cpus == cpus;
                });
                if (known) continue;
                caches.push_back({ level, sysfs::parseBytes(sysfs::readLine(dir + "size")),
                                   std::max<std::size_t>(1, sysfs::forEachCpu(cpus, [](unsigned) {})) });
                seen.push_back({ level, std::move(cpus) });
            }
        });
        return caches;
    }

#endif

    // The machine's cache topology, read once per process (thread-safe).
    inline const CacheTopology& cacheTopology() {
        static const CacheTopology topology = summarizeCaches(listCaches());
        return topology;
    }

} }  // namespace PVSM::internal
