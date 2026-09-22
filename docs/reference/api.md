---
title: API reference
tags: [reference]
---

# API reference

Everything is a template; `T` deduces from the pointer or spans. Supported keys:
`u8/i8` through `u64/i64`, and `f32/f64`. Floats may contain `±inf` (ordered as
usual); `NaN` is unsupported (no total order).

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
- `B` is a power of two; omit it for the channel-aware auto pick ([[05-choosing-B]]).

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

## Configure

- `-DPVSM_MEM_CHANNELS=N` (or `memChannels()` in `include/pvsm/Hardware.hpp`): kept for
  compatibility; the auto bucket count no longer reads it. See [[05-choosing-B]].

Where each piece lives: [[source-map]]. How it explains itself: [[03-how-the-sort-works]],
[[04-how-the-merge-works]].
