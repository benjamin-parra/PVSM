#pragma once

// ============================================================================
//  Hardware — cache-size getters (cpuinfo, probed once)
// ============================================================================
// Hardware getters: cache sizes for the running CPU, probed once via
// pytorch/cpuinfo — one call, no per-OS code. Required dependency: install with
// `pacman -S cpuinfo` (Arch/MSYS2), apt, or vcpkg; CMake links it.


namespace PVSM { namespace internal {

    // L3 bytes — the largest L3 instance, i.e. the L3 a single core sees. cpuinfo
    // reads the real topology, so the policy is architecture-independent.
    inline std::size_t l3Bytes() {
        static const std::size_t bytes = [] {
            [[maybe_unused]] const bool ok = cpuinfo_initialize();
            assert(ok && cpuinfo_get_l3_caches_count() > 0 && "cpuinfo: no L3 cache");
            std::size_t l3 = 0;
            for (std::uint32_t i = 0, n = cpuinfo_get_l3_caches_count(); i < n; ++i)
                l3 = std::max<std::size_t>(l3, cpuinfo_get_l3_cache(i)->size);
            return l3;
        }();
        return bytes;
    }

    // Aggregate L3 across ALL instances (sum). On a bandwidth-rich machine the T
    // worker threads share this, so each gets l3TotalBytes()/T — the per-thread
    // cache budget the auto bucket count sizes blocks to. Equals l3Bytes() on a
    // single-L3 part (e.g. a laptop), so the default policy there is unchanged.
    inline std::size_t l3TotalBytes() {
        static const std::size_t bytes = [] {
            [[maybe_unused]] const bool ok = cpuinfo_initialize();
            assert(ok && cpuinfo_get_l3_caches_count() > 0 && "cpuinfo: no L3 cache");
            std::size_t l3 = 0;
            for (std::uint32_t i = 0, n = cpuinfo_get_l3_caches_count(); i < n; ++i)
                l3 += cpuinfo_get_l3_cache(i)->size;
            return l3;
        }();
        return bytes;
    }

    // Logical processors sharing one L3 instance (the largest). With T threads bound
    // close, min(T, l3Sharers()) of them share an L3: the auto bucket count sizes
    // blocks to that per-thread share.
    inline std::size_t l3Sharers() {
        static const std::size_t count = [] {
            [[maybe_unused]] const bool ok = cpuinfo_initialize();
            assert(ok && cpuinfo_get_l3_caches_count() > 0 && "cpuinfo: no L3 cache");
            std::size_t best = 0, procs = 1;
            for (std::uint32_t i = 0, n = cpuinfo_get_l3_caches_count(); i < n; ++i) {
                const auto* c = cpuinfo_get_l3_cache(i);
                if (c->size > best) { best = c->size; procs = c->processor_count; }
            }
            return std::max<std::size_t>(1, procs);
        }();
        return count;
    }

    // Memory channels populated on this machine. cpuinfo CANNOT read this (it is
    // not in CPUID), so it is a MANUAL knob. The auto bucket count no longer uses it
    // (the per-thread L3 share predicted the best B on 2-, 8- and 12-channel machines
    // without it; see docs/05-choosing-B.md); kept for API/build compatibility.
    // Override at build time with -DPVSM_MEM_CHANNELS=N.
    #ifndef PVSM_MEM_CHANNELS
    #define PVSM_MEM_CHANNELS 2
    #endif
    inline int memChannels() { return PVSM_MEM_CHANNELS; }

    // L1 data cache bytes — the largest L1d instance, i.e. what one core sees.
    inline std::size_t l1dBytes() {
        static const std::size_t bytes = [] {
            [[maybe_unused]] const bool ok = cpuinfo_initialize();
            assert(ok && cpuinfo_get_l1d_caches_count() > 0 && "cpuinfo: no L1d cache");
            std::size_t l1 = 0;
            for (std::uint32_t i = 0, n = cpuinfo_get_l1d_caches_count(); i < n; ++i)
                l1 = std::max<std::size_t>(l1, cpuinfo_get_l1d_cache(i)->size);
            return l1;
        }();
        return bytes;
    }

} }  // namespace PVSM::internal
