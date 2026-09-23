---
title: Quickstart
tags: [howto]
---

# 02 -- Quickstart

One header for the sort, or just the merge:

```cpp
#include "PVSM.hpp"   // the sort (also pulls in VMM)
#include "VMM.hpp"    // the merge only
```

`T` is deduced from your pointer. Supported keys: `u8/i8` (counting-sort base case)
through `u64/i64`, and `f32/f64`. Floats may contain `±inf` (ordered as
usual); `NaN` is unsupported (no total order).

## Sort an array

Return a sorted copy (the input is scratched):

```cpp
std::vector<std::uint32_t> data = make_data(n);
std::vector<std::uint32_t> sorted = PVSM::sort(data.data(), n);
// `data` is now scrambled; `sorted` holds the result.
```

Sort into your own buffer:

```cpp
std::vector<std::uint32_t> out(n);
PVSM::sort(in, out.data(), n);   // in is scratched; out gets the sorted result
```

> [!warning] Contract
> `in` is **always scratched** (the block-sort step sorts in place inside it).
> `out` must hold exactly `n` items; any alignment is fine.

Pick the bucket count yourself (a power of two) instead of auto:

```cpp
PVSM::sort<64>(in, out.data(), n);   // 64 buckets
```

When to set `B` by hand: see [[05-choosing-B]]. The default is auto.

## Configure (optional)

The auto `B` reads a `PVSM::Profile` -- thread count and L3 topology -- resolved once,
either by the first auto sort or explicitly (which also starts the OpenMP pool):

```cpp
const PVSM::Profile& p = PVSM::init();              // detect; print it to see every input
PVSM::init({.threads = 8, .force = true});          // pin fields; PVSM_THREADS=8 works too
std::size_t B = p.bucketsFor<std::uint32_t>(n);     // the B the auto sort will use
```

Fields and environment variables: [[api]].

## Merge already-sorted runs

```cpp
#include "VMM.hpp"

VMM::Runs<std::uint32_t> runs = { run_a, run_b, run_c };  // each a std::span, sorted asc
std::vector<std::uint32_t> merged = VMM::merge(runs);     // sized exactly to the total
```

Into your own buffer (must hold `VMM::totalItems(runs)`):

```cpp
VMM::merge(runs, out);
```

## Merge in chunks (streaming)

Pull at most `chunk` items at a time:

```cpp
VMM::Stream<std::uint32_t> s = VMM::StreamW(runs, chunk);
while (s) {
    std::span<std::uint32_t> got = s.pull(dst);  // up to `chunk` items; view over what it wrote
    consume(got.data(), got.size());
}
```

## Build and run the tests

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./bin/pvsm_check      # prints: TOTAL: N pass, 0 fail
```

Next: [[03-how-the-sort-works]].
