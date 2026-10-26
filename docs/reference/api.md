---
title: API reference
tags: [reference]
---

# API reference

Everything is a template; `T` deduces from the pointer or spans. Supported keys:
`u8/i8` through `u64/i64`, and `f32/f64`. Floats may contain `±inf` (ordered as
usual), `NaN` is unsupported (no total order): with a `NaN` in the input the result
is undefined.

## PVSM -- the sort

```cpp
#include "PVSM.hpp"

// into a caller buffer
template <std::size_t B, class T> void sort(T* in, T* out, std::size_t n);
template <class T>                void sort(T* in, T* out, std::size_t n);  // auto B

// allocate + return
template <std::size_t B, class T> std::vector<T> sort(T* in, std::size_t n);
template <class T>                std::vector<T> sort(T* in, std::size_t n); // auto B
```

- `in` is **scratched** (the block sort runs in place inside it).
- `out` holds **exactly `n`** items, at **any alignment**.
- **Stack:** `sort<B>` keeps its `B x B` tables (runs, pivot candidates) on the calling
  thread's stack: ~2.1 MB for `sort<256, int64_t>`, **~8.4 MB for `sort<512, int64_t>`**,
  which overflows the default 8 MB main-thread stack. The auto entry never picks more
  than 256; call an explicit `sort<512>` only from a thread with a large enough stack.
- Not stable, and for floats not bit-exact: the output is a permutation of the input
  under `==`. When both `-0.0` and `+0.0` occur, zeros may change sign (the count of
  each may change), integer keys, and floats with a single zero sign, come out
  bit-exact. If zero bits matter, canonicalize first (`if (x == 0) x = 0;`).
- `B` is a power of two; omit it for the auto pick ([[05-choosing-B]]), which reads the
  `Profile` below.

## VMM -- the merge

```cpp
#include "VMM.hpp"

template <class T> using Runs = std::vector<std::span<T>>;  // each span sorted ascending
template <class T> std::size_t totalItems(const Runs<T>& runs);

// merge (capped: writes exactly totalItems(runs), no overshoot)
template <class T> std::vector<T> merge(const Runs<T>& runs);          // allocate + return
template <class T> void           merge(const Runs<T>& runs, T* out);  // into your buffer

// streaming: at most `n` items per pull
template <class T> Stream<T> StreamW(const Runs<T>& runs, std::size_t n);
```

`Stream<T>`:

```cpp
std::span<T> got = s.pull(dst); // write up to n items into dst; view spans what it wrote
std::size_t tot = s.total();    // total it will produce overall
bool more = bool(s);            // true while not drained (== !s.done())
```

- `merge(runs, out)`: `out` must hold `totalItems(runs)`; any alignment.
- Runs may live anywhere in memory (separate buffers, any order, any alignment) but must
  be pairwise disjoint or identical; partially overlapping runs are unsupported.
- Concatenating every `StreamW` chunk equals `merge(runs)`.
- Same key rules as the sort: not stable, floats come out as a permutation under `==`
  (zeros may change sign when both signs occur), no `NaN` in the runs.

## PVSM -- configuration (`Config`, `Profile`, `init`)

```cpp
#include "PVSM.hpp"

enum class Origin { Given, Env, Detected, Default };      // to_string(Origin) -> "given", ...
template <class V> struct Field { V value; Origin origin; };

struct Config {                                  // what you pin; unset = not pinned
    std::optional<std::size_t> threads;          // OpenMP threads              PVSM_THREADS
    std::optional<std::size_t> buckets;          // B for the auto entry        PVSM_BUCKETS
    std::optional<std::size_t> l3Bytes;          // one L3 instance, bytes      PVSM_L3_BYTES
    std::optional<std::size_t> l3Sharers;        // logical CPUs per L3         PVSM_L3_SHARERS
    std::optional<std::size_t> l1dBytes;         // L1d, bytes                  PVSM_L1D_BYTES
    bool force = false;                          // re-resolve after a previous init()
};

struct Profile {                                 // every field: value + origin
    Field<std::size_t> threads, buckets, l3Bytes, l3Sharers,
                       l3Instances, l3TotalBytes, l1dBytes;
    Field<unsigned>    l3Level;                  // 3; 2 = no L3, the l3* fields describe the L2
    template <class T> std::size_t bucketsFor(std::size_t n) const;  // the B sort(in, out, n) uses
    std::string to_string() const;               // also operator<< and std::format("{}", p)
};

const Profile& init(Config config = {});
```

- Each field resolves from the first source that has it: **given** (the `Config`),
  **env** (the `PVSM_*` variable; byte counts accept `K`/`M`/`G`, e.g. `PVSM_L3_BYTES=32M`),
  **detected** (OpenMP's thread count; the OS cache topology: Linux sysfs, Windows
  `GetLogicalProcessorInformationEx`, macOS `sysctl`), **default** (L3 8 MiB, L3 sharers =
  threads, one instance, L1d 32 KiB, buckets auto). `0` counts as unset. Nothing asserts: a
  value the OS does not report becomes its default, marked `default`.
- `init()` also calls `omp_set_num_threads(threads)` and starts the OpenMP pool. It is
  idempotent: later calls return the same `Profile` and ignore their argument unless
  `force` is set. Returned references stay valid (profiles are never freed).
- Without `init()`, the first auto `sort` resolves the Profile lazily, once, as `init()`
  with an empty `Config` would (without the pool warm-up). Explicit `sort<B>` never reads it.
- The auto rule reads `Profile::threads`, not OpenMP's current setting: after changing the
  thread count yourself, call `init({.threads = T, .force = true})`.
- A pinned `buckets` of 1 means no merge; anything else rounds up to a power of two, at
  most 256. `l3Instances`, `l3TotalBytes` and `l1dBytes` are informational.

## Version

```cpp
PVSM_VERSION_MAJOR  PVSM_VERSION_MINOR  PVSM_VERSION_PATCH   // 0 1 0
PVSM_VERSION_STRING                                         // "0.1.0"
```

Defined by both `PVSM.hpp` and `VMM.hpp` (`include/pvsm/Version.hpp`). While the major
version is 0 the API may change between minor versions; see `CHANGELOG.md` for the
changes and the known limitations.

Where each piece lives: [[source-map]]. How it explains itself: [[03-how-the-sort-works]],
[[04-how-the-merge-works]].
