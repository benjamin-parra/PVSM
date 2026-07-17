# Masked-store vs head-repair vs NT — recovered A/B

Out-of-place ("T") sample sort: the per-bucket merge writes cached into a
contiguous output. Three ways to handle the merge overshoot at the bucket seam
were compared before the redundant ones were removed from the library:

- **NT** — in-place, NT stores into a padded pool, then copyback (`PVSM::detail::smsort`).
- **head-repair** — cached contiguous + a scalar O(B²) pass repairing each clobbered
  bucket head (`PVSM::detail::smsortT_oop_headrepair`).
- **masked** — cached contiguous, the final root store is masked/capped so there is
  zero overshoot and no repair pass (`PVSM::detail::smsortT_oop`). **This is the
  shipped path** behind `PVSM::sort`.

Measured on the **Zen3 workstation** (AMD Threadripper PRO 5975WX, 32C/32T no-SMT,
AVX2, 128 MiB L3, 8-channel DDR4, single NUMA — full specs in
`docs/reference/test-machines.md`), clean floor: u32, T=32, best-of-30,
`OMP_WAIT_POLICY=passive OMP_PROC_BIND=close OMP_PLACES=cores`, each variant in its
own rep loop (no cross-variant coupling).
Times in ns/element (lower is better).

| B | n | std::sort | NT | head-repair | masked | masked vs HR | masked vs NT |
|---|---|---|---|---|---|---|---|
| 16 | 65536    | 37.63 | 2.810 | 2.709 | 2.204 | **−18.7%** | −21.6% |
| 16 | 262144   | 42.37 | 1.359 | 1.228 | 1.125 | **−8.4%**  | −17.2% |
| 16 | 1048576  | 46.85 | 1.081 | 0.876 | 0.884 | +1.0%      | −18.2% |
| 16 | 8388608  | 53.18 | 0.979 | 0.770 | 0.756 | −1.8%      | −22.7% |
| 64 | 65536    | 40.85 | 3.348 | 3.337 | 2.731 | **−18.2%** | −18.4% |
| 64 | 262144   | 43.05 | 1.278 | 1.168 | 1.028 | **−12.0%** | −19.5% |
| 64 | 1048576  | 46.50 | 0.819 | 0.681 | 0.634 | **−6.9%**  | −22.5% |
| 64 | 8388608  | 53.85 | 0.681 | 0.501 | 0.510 | +1.9%      | −25.1% |
| 256| 65536    | 40.21 | 11.17 | 13.95 | 10.58 | **−24.1%** | −5.3%  |
| 256| 262144   | 42.75 | 3.766 | 4.165 | 3.451 | **−17.2%** | −8.4%  |
| 256| 1048576  | 46.09 | 2.076 | 1.761 | 1.562 | **−11.3%** | −24.8% |
| 256| 8388608  | 53.03 | 0.841 | 0.732 | 0.700 | −4.4%      | −16.8% |

## Takeaways

- **masked ≥ head-repair everywhere.** It wins decisively where head-repair's
  O(B²) repair bites (large B / small buckets: B=256 small n, −11…−24%), and ties
  within ±2% (noise) at large n where the repair is already negligible.
- At **B=256 small n** head-repair is even **slower than NT** (n=65536: 13.95 vs
  11.17 ns/e) — the O(B²) pass costing more than NT's whole copyback. masked avoids it.
- **masked beats the NT base by 5–25%** across the board (no copyback, no padded pool).
- No false sharing at the contiguous seam (verified separately by a cache-line-
  aligned control: aligning the bucket offsets gives no consistent gain, no
  thread-scaling, no bucket-size trend).

This is why `PVSM::sort` uses the masked path and the NT / head-repair variants
are removed from the library.
