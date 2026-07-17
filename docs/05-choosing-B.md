---
title: Choosing B
tags: [sort, howto]
---

# 05 -- Choosing B

`B` is the bucket count: how many value-ordered parts the data is cut into, and so
how wide the parallelism is. It must be a power of two. You can set it explicitly or
let the library pick it.

```cpp
PVSM::sort<64>(in, out, n);   // explicit: 64 buckets
PVSM::sort(in, out, n);       // auto: B chosen for you
```

## The intuition first

Each bucket's work -- one block sort plus that bucket's merge -- has a working set.
If that working set fits a thread's share of cache, the block sort stays
**cache-resident** and you avoid round-trips to RAM. So the auto rule sizes a block
to a thread's slice of L3, and uses at least as many buckets as there are threads:

$$ B = \min\!\Big(\ \max\big(T,\ \lceil n \cdot \text{sizeof}(T) / \text{budget} \rceil\big),\ \text{MAX\_AUTO\_BUCKETS}\ \Big) $$

with `T` = thread count and `MAX_AUTO_BUCKETS = 512`. The only free part is `budget`
(bytes per block), and that depends on something the CPU will not tell you: memory
channels.

## Why memory channels matter

`budget = l3Total / share`, where `share` is how many threads effectively compete for
L3. It is driven by the channel count:

$$ \text{rich} = \text{clamp}\!\left(\frac{\text{channels} - 2}{6},\ 0,\ 1\right), \qquad \text{share} = \max(1,\ \text{round}(T \cdot \text{rich})) $$

- **Few channels** (e.g. a 2-channel laptop): `rich = 0`, `share = 1`, so `budget`
  is the whole L3 and blocks stay large -> `B` is about `T`. With little bandwidth to
  spare, splitting smaller would just hit the memory wall.
- **Many channels** (e.g. an 8-channel Zen3): `rich -> 1`, each thread gets its own
  `l3Total / T`, so blocks shrink and `B` grows past `T` (2x-4x). With bandwidth to
  spare, the smaller, cache-resident blocks make the block sort scale -- measured
  **~10-20% faster** at large `n` ($2^{27}$ to $2^{28}$).

`cpuinfo` cannot read the channel count (it is not in CPUID), so it is a **manual
knob**, defaulting to 2:

```cpp
// include/pvsm/Hardware.hpp -> memChannels()  (default 2)
// or at configure time:
cmake -S . -B build -DPVSM_MEM_CHANNELS=8
```

At the default 2 (and on any single-L3 part) the auto path is identical to the old
"block ~= L3" policy -- no regression on a laptop.

## Practical guidance

- **Just sorting?** Use auto (`PVSM::sort(in, out, n)`) and move on.
- **Multi-channel server?** Set `PVSM_MEM_CHANNELS` to your real channel count so auto
  can widen `B`, or pass `B` explicitly (2x-4x your thread count).
- **Reproducible benchmarks?** Pass `B` explicitly so the choice does not move with
  `omp_get_max_threads()`.

Reference: `autoBucketCount` in `include/PVSM.hpp`; the probes in
`include/pvsm/Hardware.hpp`. Background term: [[glossary]] (`B`).
