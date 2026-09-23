# Code archaeology — measured facts stripped from `include/vmm/` comments

The third cleanup pass (branch `vmm-cleanup`, 2026-07-02) rewrote the header
comments under a strict policy: **a comment states an invariant or constraint
the code cannot show; measurements, bug history and tuning narratives live
here and in the design docs** ([04-how-the-merge-works](../04-how-the-merge-works.md),
[06-why-this-design](../06-why-this-design.md),
[07-weaknesses-and-mitigations](../07-weaknesses-and-mitigations.md)).
This ledger preserves every quantified fact that was trimmed, keyed by where
it used to live, so nothing measured is lost. Paths under `bench/` (e.g.
`bench/kernel_forms.cpp`) refer to the pvsm-bench repository since 0.1.0.

## kernel/LeafOps.hpp

- **File pin (`no-if-conversion`)**: GCC if-converts the predictable multi-term
  merge guards into a `setne+and` chain run every steady iteration; keeping them
  branchy was worth ~2% on the hot loop. History: the de-dup of the drain tail
  originally *cost* ~2% until the pin was found (`MS_KEEP_BRANCHY_GUARD`
  experiment). Measure interleaved — the effect hides otherwise.
- **routeHeads xor-mask**: under the TU pin, a ternary here stays a data branch
  that is ~50/50 on overlapped runs. Measured with perf (TopdownL1 +
  `br_misp_retired`): ~2.3× branch mispredicts, saturating bad-speculation on
  the deep 256-way tree — a real regression across the whole 256-way range,
  worst where the tree is deepest. The xor-mask folds back to `cmovle/cmovg`
  on both g++ and MinGW (verified in the `.isra` loop). Full story:
  `docs/refactor_channel_legibility.md`.
- **storeOutRoot (capped)**: origin = the TvsNT masked-store experiment.
  Replaced the O(BUCKETS²) head-repair pass; ≥ head-repair everywhere, −11 to
  −21% at B=256, both −10–20% vs the NT base. `StoreN` lowers to
  `vpmaskmov`/`vmovdqu{k}` — no read of unwritten lanes, race-safe at the seam
  where bucket b+1 is written concurrently. Validated on logen 2026-06-19
  (`bench/results/masked_vs_headrepair.md`).

## kernel/MergeCore.hpp

- **mergeLeafToInternal bounds hoist**: reading stream bounds through the
  `InputStream&` refs inside the loop forces GCC to reload all four pointers
  every iteration past the may_alias vector stores — measured ~5%.
- **mergeCore locals discipline**: lambdas take registers/cursors by ref
  *param*, never capture (capture re-materializes the closure past the stores).
- **mergeRootUnaligned**: load-at-top is what allows refill-on-exhaust to
  resume cleanly — the historical bug class was "stranded carry ⊗ retained
  block". The `<` output bound exists because `totalRealItems` need not be a
  W-multiple (the `!=` form walked past the end on non-W totals).

## kernel/Types.hpp

- **Source enum**: a *runtime* leaf/internal split in the pair loop once
  bloated the leaf hot loop 40→70 ops — hence the compile-time enum.
- **ExhaustState**: the paper's tree also uses explicit state; sentinel
  saturation only lives in Origami's standalone P2 merge, not its tree.

## kernel/OddWay8Branchy.hpp

- **Branchy vs cmov by depth**: 8-way subtree root with cmov routing = +1.7%
  insn / +2–3% wall vs base; branchy = −1.6% vs base. The optimum DEPENDS ON
  TREE DEPTH (deep → cmov, shallow buffered 8-way root → branch). The
  regression hid for sessions because only powers of 4 were benched — validate
  the full way range (barrido 2–256 ways × 512–1M runs, sexta pasada).

## tree/MergerNode.hpp

- **refillInputs gate caching**: the redundant struct re-reads (end + exhaust
  ×2, through the nested Merger layout, twice per call) were a measured
  load overhead at steady state — the refill path runs ~every 2 output blocks
  (L1 = 32 items = 2 SIMD blocks on AVX-512 i32).
- **HWY_FLATTEN on refillInputs**: without it GCC outlined the refill lambda —
  ~1 call per block at the fine levels. Lambda stays attribute-free; flatten on
  the container does the work (no-op on MSVC).
- **hoisted `e0..e3`**: same may_alias reload argument as the kernel (+5.6%
  variant measured when everything re-read through `this`).
- **Struct co-location (ab/cd/join in one node)**: when `join` drains `ab` and
  switches to refilling it, no other object is loaded — minimizes spills.

## tree/Tree.hpp

- **poolAlign**: an unaligned pool base split every W-block access across cache
  lines — measured ~480M line splits on the big bench before alignment.
- **DefaultInitAllocator**: `assign(n, T{})` zero-filled multi-MB pools per
  merge; default-init resize() removed that cost. The allocator is the one
  place a custom `construct` earns its keep; everything else is
  allocator_traits defaults.
- **L1 = max(2W, 32) items**: WAY64@4M grew 3.04→3.61 ns/elem when enlarged.
  Zanjado: do not scale up.
- **L2 = max(256·W, 4096) items**: tuned on the NT-direct route; wins or ties
  everywhere, up to −8% at N≥8M; saturates ~4096–8192; 16384 regresses. 4× the
  paper implementation's 1024. Full sweep: docs/notes2.md parte 7. A
  run-length-aware L2 (docs/merge_l2_buffer_runlength: fixed 4096 loses ~22%
  small-run, ~18% mid-run in cycle terms) is the lever if the >256-run range
  is ever pushed; wall-clock confirmation on a clean machine still pending.
- **fillCap**: without it, the per-call guard fill (scales with pool CAPACITY,
  not data) dwarfed small-bucket merges 5–10× on high-WAY trees
  (docs/smsort_integration.md). A per-level share cap re-triggered the WAY>64
  guard-leak edge — that is why the cap is GLOBAL and floored at l2/8
  (validated by mergeStepKernelTest suite_stress_small_runs).
- **Guard polarity history**: MAX guards on deep levels exist because
  load-at-bottom drains DO load guard slots as data with non-W-multiple runs; a
  LOW value sorted to the front (the old WAY≥64 bug).
- **Init-drives-the-steady-loop while**: found via WAY=256 with unequal runs —
  a one-shot fill handed an empty first batch up and the parent seeded its
  carry from a MIN guard.
- **Opposite-side symmetry** (closed WAY=256 unequal runs): symmetric loop
  guard + normalize-swap + symmetric flags + refill resetting the correct
  cursor. All no-ops for the paper's equal chunks.

## tree/Odd.hpp

- **Odd tree rationale**: even-tree padding at 8/32/128 wasted a whole binary
  level; the streaming halves keep the merge cache-resident (halves never
  materialized). Extension over the paper (its mtree assumes even powers).

## Entry.hpp / API

- 2-run inputs take the WAY=4 even tree since the dedicated 2-way path was
  removed (2026-07-01 re-architecture, byte-identical prod path); the capped
  root makes it safe for exact-size buffers.

## Masked-leaf OOB fix (2026-07-02) — cost attribution

The in-place masked-leaf tail load used `MaskedLoadOr`, which on targets where
masked ops may fault (`HWY_MEM_OPS_MIGHT_FAULT`: SSE2..AVX2, hwy 1.3.0) lowers
to a FULL-width `LoadU` + blend — a real hardware read of up to W-1 lanes past
the run's real end (UB over caller memory; found by ASan on logen/AVX2 while
gating Wave B; pre-existing since the masked-leaf feature; invisible on
AVX-512, where both forms are the same native masked load). Fix: `LoadNOr`,
the one Highway op whose CONTRACT forbids over-read on every target.

Measured cost on logen (AVX2, Zen3), interleaved 5x + three-way attribution
probe: **+0.9% wall on the deep shape** (B=256, T=1, 4M — many short runs →
frequent tail loads through hwy's piecewise AVX2 LoadN); prod shape (B=64,
T=32, 33.5M) and mid (B=16, T=1, 1M) neutral. AVX-512 targets pay ZERO
(LoadNOr lowers to the native masked-or load — byte-identical to before).
Recovery vehicle: upstream Highway — its AVX2 LoadN could use the
hardware-masked `vpmaskmov` for >=32-bit lanes; we verified that form is both
ASan-clean and 2 instructions (micro-test), but per-target forms in OUR code
are doctrine-banned (portability comes from API contracts).

## Alt 4 CLOSED (2026-07-03): third kill — the pin hypothesis and the masked probe

Final pre-close hypotheses, run detached on logen (spectrum ×5 rounds,
three-way interleaved, all sides rebuilt, 765/0 on every variant):

- **E1 (pin)**: held tip vs carry-only route-first WITH the no-if-conversion
  pin (e1a) vs the same with ALL pins removed (e1b). The pin IS held-tuned:
  removing it returns ~1.1% on xshort (5/5 rounds below base's best-of) and
  the deep tie. But mid +0.5-0.8% and long +0.5-0.7% persist in BOTH
  variants, 5/5 rounds — the long-run regime, where merge time concentrates,
  never yields; prod ties inside its ±1% noise. Trading −1.1% xshort for
  +0.6-0.8% mid/long is a losing trade.
- **E2 (masked forms)**: kernel_forms extended with the masked-leaf path
  (non-W-multiple runs, `loadLeaf<true>`) — the real PVSM path the plain
  probe never exercised. held vs route-first: −0.0/−0.0/−0.0/−0.1%
  (u32/f64 × L1/DRAM). The masked path does not change the standalone
  verdict. Bonus: this session's PLAIN f64-DRAM run shows route +0.5%,
  rotated +0.6% — the earlier "rotated closes the f64-DRAM gap" reading was
  session noise (±0.5% between sessions); standalone, ALL forms tie at every
  cache tier. The cost difference lives only in the windowed tree.

**Verdict: closed.** No configuration of the carry-only form (rotated /
route-first / carry-hoist / with or without the pin) wins the run-length
spectrum; the held block's warm-resume value in the windowed tree stands as
the measured explanation. The remaining axes (E3 target dimension, E4
mechanism, E5 causal split) were then run to completion — next section.

## Alt 4 mechanism named (E3/E4/E5, 2026-07-03) — the complete epitaph

**E3 — the target dimension (Patagón, Zen4 EPYC 9534, AVX-512 W=16, 32 zmm;
gcc 16.1 + hwy 1.4 in the `pvsmbench` enroot container; shared node, 5
rounds interleaved, best-of).** First-ever 765/0 correctness pass of the
carry-only variants on AVX-512 (all three sides). In-tree spectrum: e1a/e1b
LOSE deep +1.1/+1.8%, mid +1.4/+1.9%, long +0.7/+2.0%, prod +0.9/+2.0%, and
win only xshort (−2.6/−3.9%) — the SAME shape as AVX2, more pronounced.
Standalone on the same silicon, the picture INVERTS: rotated wins u32 W=16
by **−7.5..−9.0%** (largest standalone divergence measured anywhere in this
campaign), route-first wins f64/masked by −0.7..−1.3%. With double the
vector registers and double the lane width, carry-only forms get BETTER
standalone and WORSE in-tree ⇒ "loses only where registers are scarce" is
REFUTED; register pressure is not the mechanism. The tree's activation
pattern dominates the kernel form on every target measured.

**E4 — the mechanism (windowed microbench, `kernel_forms.cpp` `win` mode).**
Noinline step + state round-tripped through a struct + window sweep — the
tree's activation pattern in isolation. On logen/Zen3 it reproduces the gap
and names it: route-first pays a FIXED **~20 cycles per activation**
(delta×WIN constant: 20.4/20.0/20.2/20.5 cyc at WIN=32/64/128/256, u32),
decaying exactly 1/WIN, and **tier-independent** (DRAM ≈ L1, so NOT a cold
re-fetch — the hw prefetcher covers sequential streams). It is the serial
resume chain: route (cmp+cmov) → address → L1 load → RSwapAD, versus held's
first RSwapAD firing immediately off store-to-load-forwarded `loaded`+`carry`.
On Zen4 the same probe shows route TIES or wins (−0.7..−2.5% across
windows): the deeper OOO hides the resume chain entirely, so the Zen4
in-tree loss arises in the full-cascade context (drains/guards/refills — not
modeled by the isolated window; recorded as such, not hand-waved).

**E5 — more work or worse scheduling? (WSL2 deterministic PMU counts,
`-march=znver3` = logen's exact ISA, deep shape, ±0.03% across reps).**
Carry-only e1a executes **19.8M FEWER dynamic instructions** than held and
still loses; branch-misses are equal (~200M ±0.5%). The in-tree loss is
pure latency/scheduling — not extra executed work, not prediction. (Side
finding: e1b runs +17M instructions vs e1a — that is if-conversion
re-materializing the guards as cmov/setcc once the pins come off.)

**The xshort paradox, resolved:** the L1 window is ALWAYS 32 items — run
length changes the steady-loop/boundary-code ratio, not the window. xshort
(runs of thousands) is boundary-dominated, so carry-only's leaner
seeds/drains (−11K static insns) win there; mid/long (runs of 10⁵..10⁶) are
window-dominated, so held's per-activation resume advantage compounds.
Trading −1..−4% xshort for +0.5..+2% everywhere else is a losing trade in
every production regime.

**Rotated coda:** its −9% standalone win on Zen4-u32 is real and the
sharpest standalone/in-tree divergence we measured. Initially recorded as
"not pursued" — REOPENED by user direction as Alt 4b (next section): what
died was rotated + a NAIVE resume, not the form; with the mechanism named,
the resume is a fixable order-of-operations problem.

## Alt 4b (2026-07-03): fix the resume, keep the form — hypothesis ladder

What we know entering: the in-tree loss is a fixed-per-activation resume
latency (E4: ~20 cyc for route-first on Zen3), not extra work (E5), not
register pressure (E3); rotated's steady loop is the best form measured on
Zen4 (−9% u32 standalone); held's resume is fast because its first RSwapAD
depends on NOTHING computed in the resuming activation (route only ever
feeds the load, never the swap). Ladder, safest → most aggressive:

- **H4 — pure statement rotation (e1c)**: keep held state, rotate the loop
  body from `{route; swap; store; load}` to `{end-checks; swap; store;
  route; load; room-check}`. SAME dependency DAG (route(i) decides load(i),
  consumed at i+1), SAME five guards per iteration (reordered: ends at top
  so the route never reads a head on a run's end; room at bottom; entry room
  hoisted per-activation), SAME pause states byte-for-byte (window pause:
  pending block + un-routed heads; end pause: pending block preserved for
  the drain pre-emit). What changes: the resumed activation's first swap
  leads the body, and route+load sit adjacent — the rotated scheduling
  shape. Verified against all three pause/entry cases before shipping to
  the gates. Variant tree: vmm-e1c (only MergeCore.hpp differs from base).
- **H1 — primed-cursor carry-only**: route at the bottom of the PREVIOUS
  activation; state pauses routed; resume pays load→swap only (~8 cyc
  predicted vs 20). Recovers Alt 4's code-size wins but needs the
  "every seam leaves heads routed" contract + guard-slot read audit
  (the bottom route can read a head sitting on an end — control only).
  Microbench first (stepRotatedWindow); in-tree only if it beats H4.
- **H6 — fused 4-way node**: activations per node instead of per merger
  (÷3 boundaries). Major surgery; only if the lower rungs stall.

Microbench forms added to kernel_forms.cpp: mergeRotatedHeld (standalone
form E), stepRotatedWindow (H1), stepRotatedHeldWindow (H4/e1c shape);
windowed harness now times 4 forms and carries +1 element of slack per run
(H1's bottom route may read an end slot — the tree's guard slots in
miniature).

**E6 results (2026-07-03, logen + Patagón job 89327): H4 WINS BOTH ISAs.**

- Windowed microbench, Zen3: the primed cursor doesn't just cut the ~20cyc
  resume — it BEATS held: rot −1.2/−1.4% u32 WIN=32, rotHeld −0.6/−0.8%;
  and on f64-DRAM windowed the rotated forms crush it: rot −13.4%, rotHeld
  −13.8% at WIN=32 (windowing costs held +1.4 tsc/elem, rotHeld only +0.5).
  Naive route stays +18%. On Zen4 all four forms tie windowed (±1%) — the
  deep OOO hides everything; the standalone story there is unchanged
  (rotated −7.7..−8.7% u32; decomposition: route-first ties held, rotHeld
  +0.5% — the −9% needs carry-only AND bottom-route TOGETHER, so H1's form
  is the only owner of that standalone prize).
- In-tree spectrum, e1c vs base, best-of: **logen ×6**: xshort −0.1%, deep
  −0.1%, mid −0.5% (6/6 rounds), long −0.4% on means, prod −1.1% best-of
  (noisy tie on means) — no regression anywhere, small wins. **Zen4 ×5**:
  xshort tie, deep −0.15%, mid −1.25%, long −0.30%, prod −0.94% — ≥ base on
  all five shapes. 765/0 on both ISAs. Note the inversion that validates
  the mechanism: rotHeld standalone is +0.5..+1.0% WORSE than held, yet
  e1c in-tree WINS — the rotation pays off exactly at the tree's activation
  resumes, not in an endless loop.
- **PROMOTED**: ASan+UBSan clean (765/0; logen has no static libasan — run
  the shared-runtime binary under `LD_PRELOAD=$(g++ -print-file-name=
  libasan.so)`, and note a failed -static-libasan link DELETES the previous
  binary). Full gate tally for the rotation: 765/0 plain on both ISAs,
  765/0 under ASan/UBSan, spectrum ≥ base in all 10 cells (2 ISAs × 5
  shapes). G1 fingerprint changes by design (perf-affecting, G2-validated).
  Amalgams remain stale (regeneration pending since the pass-3 tail).
- Next rung: e1d = full rotated carry-only in-tree (H1) — carries Alt 4's
  −11K insns AND is the sole owner of Zen4's −8% standalone; the 2026-07-02
  first-attempt "rotated" kill predates the pause-routed contract, so it
  does not condemn this variant. Surgery map (audited on e1a's sources):
  e1a's reseatPairHead and driveInitAsRoot ALREADY route at the seam (and
  reseat routes touch only pool guard slots — defined memory); the one
  dangerous seam is seedPairCarries on masked leaves (a sub-W run's
  opposite sits at blockEnd after the +W advance → an unguarded seam route
  would read user memory) — needs a GUARDED route; steady loop takes the
  safe rotated shape (end-checks between advance and route: no end-slot
  reads, unlike the microbench form which needed +1 slack); Odd.hpp audit
  came back clean (its head runs mergeToStream, untouched; recycleHalf
  already routes). Bar: e1d must beat e1c, judged three-way base/e1c/e1d.

## e1d results (E7, 2026-07-03): correct first try on both ISAs; wins 3
## shapes, concedes long by ~0.3%

Gates: 765/0 AVX2 + AVX-512 first try, ASan/UBSan clean — the primed-cursor
contract and the guarded seed route hold exactly as designed. Three-way
spectrum (best-of; e1d deltas):

| shape  | vs base Zen3 | vs e1c Zen3   | vs base Zen4 | vs e1c Zen4 |
|--------|--------------|---------------|--------------|-------------|
| xshort | −1.7% (6/6)  | −1.7% (6/6)   | −6.4%        | −6.3%       |
| deep   | −0.7% (6/6)  | −0.4% (6/6)   | −1.4% (5/5)  | −1.0% (5/5) |
| mid    | −0.3%        | tie           | −0.2%        | +0.6%       |
| long   | tie (−0.03%) | +0.36% (6/6)  | +0.2%        | +0.2%       |
| prod   | −1.2%        | tie (−0.2%)   | −1.0%        | −0.6%       |

Reading: e1d ≥ the ORIGINAL held base everywhere on both ISAs (worst cell
long Zen4 +0.2% ≈ noise), and vs e1c it wins xshort/deep decisively (every
round, both ISAs — the short-run regimes where B is large), ties mid/prod,
and concedes long (million-item runs, B=4 T=1) by a small but consistent
+0.3-0.4% on Zen3. Zen4's standalone rotated edge transfers where steady
windows are densest (deep −1.0..−1.4%, xshort −6%). Structural returns:
−11K insns / .text −12%, carry-only Merger (−1 Vec), 2-state exhaust, no
drain pre-emit — the paper's held block replaced by a measured design.
Open knob: e1d inherits the pins; E1 measured unpinning worth −1.1% xshort
on carry-only forms — an e1e pin-retune A/B is the obvious next probe.
User decision: pursue e1e, then the expressivity/syntax pass over the
carry-only surgery, then promote and resume the remaining waves.

## e1d syntax + dead-state pass (staged with E8, 2026-07-03)

The carry-only surgery is contained in MergeCore.hpp (54 lines) and
MergerNode.hpp (72 lines) — both already written under the expressivity
doctrine, needing only stale-comment fixes (the root kernel's "unlike the
internal kernel" pre-emit comparison; "load-at-top is what lets refill
resume" — no longer the distinguishing feature when EVERYTHING is
carry-only). The real finding: **Types.hpp was never touched, so the
Merger struct still carries `Vec loaded{}` with ZERO references (a dead
32/64-byte vector in the L1-resident register file, per merger) and
`ExhaustState::Draining` referenced only at its declaration** — the
carry-only drain re-derives a paused mid-drain on resume from the cursor
sitting on the drained end, so the two-state enum suffices. Removal is
staged as the "e1f" package (Types −loaded −Draining + polished
MergeCore/MergerNode): comment edits are G1-invisible, but the struct
SHRINKS → layout change → own G2 round before promotion. No consumer
outside the three files references either symbol (grepped).

**E8 (pin retune, logen ×6): unpinning does NOT help the rotated form** —
e1e ties or slightly trails e1d on every shape (xshort +0.2%, deep exact
tie, mid +0.35%, long tie, prod noisy tie). Contrast with route-first,
where E1 measured unpinning worth −1.1% xshort: the rotated body doesn't
suffer the if-conversion the pin protects against. Pins STAY (they also
still guard the original held-measured guard regression). Robustness note:
e1d's numbers replicate across independent sessions (xshort 13.34/13.31,
deep 42.88/42.84 — E7 vs E8).

**E9 (e1f layout gate, logen ×6): PROMOTED.** 765/0 plain + ASan/UBSan.
Spectrum vs e1d: every T=1 shape ties (xshort +0.17%, deep −0.06%, mid
+0.1%, long −0.09%); prod +0.6% best-of sits inside logen's historical
T=32 noise band for this very tree (18.05–18.66 across sessions) —
Patagón's queued E9 gives the second prod reading. **Final shipped form:
rotated carry-only with primed cursors, pinned, two-state exhaust,
one-vector Merger** — Alt 4b's full harvest: the paper's held block
replaced by a measured design that wins xshort/deep/prod on both ISAs,
plus −11K insns and a smaller register file. Patagón confirmations landed
(jobs 89333/89334, −c 32 backfill trick — runs immediately beside a 16-core
tenant): E8 Zen4 pin read is a mixed micro-trade (unpin −0.2..−0.7% on
xshort/mid/prod, +0.7% long) — does not flip the keep-pins call; E9 Zen4
REFUTES the logen prod concern: e1f wins prod −0.8% (4/5 rounds), ties long
exactly — the logen +0.6% was T=32 contention noise. 765/0 on both. The
promotion stands on complete cross-ISA evidence.

**Detached-run methodology notes (cost us three relaunches):** logen's zsh
HUPs background jobs on session exit — `setsid … & disown`, not bare
`nohup`; WSL2 terminates the whole VM seconds after the last console
detaches — `nohup` inside is useless, keep the `wsl.exe` process alive from
the Windows side; `pgrep -f script.sh` matches the ssh/bash command line
carrying the same string (false RUNNING). And in the microbench itself: a
generic `[](auto... xs)` lambda passed `WinState&` BY VALUE — the drive
never advanced and ran off the output buffer; function pointers restored the
real signature. Buffer stdout line-wise (`stdbuf -oL`) so partials survive.

## Kernel-form latency study (Alt 4 pre-work, 2026-07-02)

`bench/kernel_forms.cpp` (rdtscp, logen Zen3, taskset, interleaved best-of-7):
held-block (shipped, 1-iteration load pipeline) vs route-first load-at-top
(Alt 4 candidate) vs route-first + `_mm_prefetch(loadFrom + 4W, T0)`:

| type | tier | route vs held | +prefetch |
|---|---|---|---|
| u32 W=8 | L1 / L2 / DRAM | **+0.0% / +0.1% / −0.0%** | same |
| f64 W=4 | L1 / L2 | +0.0% / +0.0% | same |
| f64 W=4 | DRAM | **+0.6..1.1%** | **+0.6%** |

Reading: the loop-carried critical path is the CARRY's bitonic chain (~3 stages
W=8, ~2 stages W=4); the route's pointer chain (~8c/iter) runs ahead of it, so
the vector load hides behind the carry at every cache tier — the held block's
software pipeline is VESTIGIAL inside the tree for 32-bit lanes. The only
exposure is short-chain (W=4) + DRAM-latency loads (leaf pairs streaming
64-bit runs), bounded at ~+1% worst case. The absolute rate (~3.44 tsc/elem
u32, ~2x the chain bound) confirms the loop is throughput-bound, not
latency-bound — consistent with the PMU IPC 2.21 finding.

**Resolution — form D, "rotated" (route-at-bottom)**: pipeline the ADDRESS one
iteration ahead instead of the data block — the route moves to the loop
bottom (deciding the NEXT iteration's load), the guard runs BEFORE each route
so boundary slots are never read (in-place-leaf safe), state stays carry-only.
Measured: closes the f64-DRAM gap to +0.3-0.4% — equal to the prefetch
mitigation but with NO prefetch instruction, and inside held's own ±0.6%
run-to-run noise; identical everywhere else. Two stable runs. Alt 4's
candidate kernel form is D; fallbacks if the in-tree G2 disagrees:
(M1) leaf-only distance-4W prefetch (halves the raw exposure), (M2) held
block for Source::Leaf only. Note the seam already ends with a route
(refillInputs' trailing routeHeadsRoot) — the rotated form's entry route can
eventually trust that contract at the join level.

## Alt 4 second attempt (carry-hoist, 2026-07-02 late): also killed — and the
## unifying lesson

Retry per user direction ("hide the resume latency with a restructuring"),
judged across the FULL run-length spectrum (g2_bench now runs xshort ~4K/
bucket, deep ~16K, mid ~64K, long ~4M/bucket million-item runs, prod):
route-first carry-only kernels PLUS the carry registers owned by the produce-
loop ACTIVATION (checked out once, threaded by reference through every refill
and kernel call, committed once on exit — no memory round-trip between kernel
calls). Correct on first try again (765/0, ASan) and the smallest codegen yet
(-16.1K insns, .text -17.4% vs the held tip). G2 spectrum, 4 rounds, both
sides rebuilt: xshort TIES; deep +0.6% (4/4), mid +0.8%, long +0.3%, prod ~+1%.
KILLED.

**The unifying lesson of the whole register-residency axis** (this now
explains four independent kills: reseat early-read +924 insns, gates-hoist
+724 insns neutral-wall, driveJoin locals +0.6%, carry-hoist above): the
Merger struct behaves as an L1-RESIDENT REGISTER FILE on this uarch — its
line is hot, store-to-load forwarding covers the call-boundary round-trips,
and GCC's allocator handles the short live ranges well. Every attempt to
keep state in registers across activation boundaries either spills (same
cost, more instructions) or perturbs allocation in the inlined cascade
(small consistent wall regressions). Do NOT re-litigate register residency
here without a fundamentally different structure (e.g., a fused 4-way
node kernel — unexplored, much larger surgery).

## Alt 4 first attempt (2026-07-02): the held block is NOT vestigial in-tree

Full experiment (Fase 1a): batch kernels converted to carry-only (rotated and
route-first forms), seeds reduced to carry-only, drain pre-emit removed.
Correctness first try (765/0, ASan, pivot — the paper trace held), and the
codegen shrank -11.1K insns / .text -12%. But G2 (both sides rebuilt):

- rotated (route-at-bottom): +1.1% deep (4/4), +0.5% mid — KILLED
- route-first: +0.3% deep (3/3, clean separation) — KILLED on the no-regression bar
- L1 window retune probe (MS_L1_ITEMS=64/128 on the carry-only build): +6%/+11%
  — the L1=32 optimum is ROBUST to the kernel form; no rescue there.

Root cause (hypothesis consistent with all data): the standalone microbench
equality does NOT transfer because the tree pauses every L1 window (32 items
= 4 iterations at the fine levels). The held block's real in-tree value is
the WARM RESUME REGISTER: after every pause the held form's first RSwapAD
fires immediately, while carry-only pays a serial route->load->RSwapAD chain
on ~1/4 of all iterations. Invisible in long standalone loops; decisive in
the windowed tree. The paper's load-at-bottom choice inside the mtree is
thereby re-validated with our own numbers — it was inherited, now it is
measured. What dies with Alt 4: the seedJoinCarry-only init grid, the
pre-emit-free mirror drains, the 2-state exhaust, -1 Vec/merger footprint.
bench/kernel_forms.cpp stays as the standing probe of kernel-form latency.

## Full-sort regression check at scale (2026-07-03, Patagón Zen4)

The E-series judged the merge KERNEL (isolated B/T spectrum shapes). This
closes the loop on the WHOLE `PVSM::sort` pipeline (blocksort+pivots+
partition+merge, merge ~29%) at multi-thread scale, where a merge win could
dilute or hide a pipeline regression. Method: regenerated the held-block
amalgam from d4b931b (the commit before Alt 4b; verified driveTo=0), built
both single_includes into one driver, interleaved 5 rounds best-of on the
same node (rebuild-both discipline). Uniform i32/i64/f64 × {10M,30M} ×
{1,8,16,32} threads = 24 points.

Verdict: **no regression.** 23/24 points new ≤ held or tie; the 16-thread
row wins −3 to −9% across all six cells (merge compute-bound there — leaner
codegen + warm resume show most); 32T −1 to −7% (bandwidth régime dilutes);
1T ties ±0.6% (merge a small fraction, throughput-bound). The one flagged
point (i32 30M @8T, +2.9% best-of) is contention noise: held's five rounds
there span 9.5% (a 16-core tenant shared the node), best-of caught held's
lucky round; medians tie (+0.4%), and new wins the same dtype/N at 16T
(−9.1%) and 32T (−7.4%) — a real pipeline regression could not do that.
Regression driver: pvsmbench/regress/ (regress.cpp + regress_job.sbatch).

## Zero-cost abstraction pass (2026-07-03, post-cleanup pillar)

With encapsulation/ownership settled, a directed pass to replace hard-coded
checks with by-design behavior, gated idea by idea (G1 fingerprint, G2
spectrum when CHANGED):

- **do-while + named entry guard (59315d7) PROMOTED**: entry guard splits
  into roomToEmit + headsLive; for(;;)+bottom-break becomes
  do/while(out != outEnd); routed-cursor invariant named in ONE place
  (Types.hpp) with its four seams numbered. G1 surprise: −2968 insns /
  .text −3.1% — the named bools removed the setne+test+and chains the raw
  5-term guard induced under the pin (the OPPOSITE of the Wave-D fear; the
  difference: entry-if bools vs loop-guard bools). G2 ×6 neutral everywhere.
- **ExhaustState → bool exhausted PROMOTED**: at two states the enum earned
  nothing; ~35 sites shrink (`exhaustedA` vs `exhaustA ==
  ExhaustState::Exhausted`), Odd's exhaustOf() dies (the predicate IS the
  bool). G1 dirty (+0.6% .text, inliner churn in the pulls) → G2 ×6 WINS:
  xshort −0.91% (6/6), deep −0.93% (clean separation), mid −0.5% (6/6),
  long/prod tie — 1-byte loads + test beat the 4-byte enum compares.
  Zero-risk fallback never needed (C++20 `using enum` was staged).
- **Signature bundle for mergeStreamsToBatch (J) KILLED by analysis**: the
  8-param asymmetry vs the leaf kernel is REAL, not accidental — the join
  path feeds hoisted frontier/exhaust LOCALS (the measured may_alias seam),
  the leaf path feeds terminal InputStreams. Bundling forces either a dead
  realEnd field (a lie) or a near-duplicate 2-field type (fragmentation),
  and passing by reference would re-break the hoisting. The parameter list
  IS the documentation of the seam.
- **Heads cursor-pair type (C) REJECTED**: loadFrom/opposite is the
  established vocabulary; wrapping adds a reading level to save an
  argument — syntax, not semantics.
- Already-intrinsic inventory (for the thesis): Source/Sink compile-time
  strategies, sentinel-slot aliasing for empty runs, guard slots folding
  bounds checks into the merge compare, DrainPlan as value-returned policy,
  variant Strategy dispatch, Count<B> tag.
- **[[assume]] on the proven tail invariant + kernel-policy concepts
  PROMOTED (f609854)**: loadRunTail states 0 < liveLanes < W (provable:
  blockEnd = roundUp(realEnd) + shortTail && atLastBlock at every caller);
  GCC prunes LoadNOr's clamp arms (jbe/sub/je down). G2 neutral — the pruned
  branches were perfectly predicted, so the value is compiler-checked
  documentation, not wall-clock. mergeCore's policies are now BlockLoader<D>
  / DrainPolicyFor<D> concepts (constraints emit no code).
- **Cold round (level-view primeBottomUp + declarative aggregate
  initialize) KILLED by G2**: xshort +2.6% (6/6 clean separation), deep
  +0.7%. THE LESSON: **build is not cold at B=256** — deep constructs 256
  trees per sort, so initialize's aggregate re-zeroing of the carry vectors
  and the init-instantiation inliner churn are per-bucket costs. "Cold path"
  is a claim about the SHAPE DISTRIBUTION, not about the code — the
  spectrum's whole job is catching exactly this.
- **OOP survey verdict (data+behavior, not wrappers)**: two genuine
  unifications — OddTree's Half (parallel arrays sub[2]/frontier[2]/
  produced[2] + s-indexed methods → one struct owning exhausted()/recycle();
  G1: .text byte-EQUAL with −767 insns — the member-bound recycle
  specializes and inlines where the int-indexed one forced a standalone
  function) and MergerNode's PairChannel (merger + its two InputStreams;
  the ab↔in[0],in[1] pairing is restated at ~6 call sites; layout-locality
  hypothesis worth its own gated round). Named anti-candidate: kernels as
  Merger methods — the kernel layer is procedural-over-PODs BY DESIGN
  (paper algorithms over flat data; the namespace boundary is the mental
  model and the provenance story).
- **Unification round PROMOTED**: refillEmptyJoinInputs returns the fact it
  acts on ("any input empty-and-refillable"), so driveInitAsRoot's loop IS
  `while (refillEmptyJoinInputs(d))` — the verbatim-duplicated condition
  pair dies. MergeTree::outputCursor() seals Half's tree.root()
  reach-through and root() goes private. G1 −95 insns (everything shrank);
  G2 ×6 neutral (deep exact tie — the init-inliner churn that killed the
  cold round did NOT bite here). Unifications killed by analysis:
  merge()/select() dispatch (would add an allocation to the 0/1-run public
  path), Source-templated batch kernel (mergeCore already IS the
  unification; the two entries are the named policies), shared pull()
  (3 lines in common).
- **E10 Zen4 confirmation of the whole cycle** (tip 361d859 vs pre-cycle
  aee3321, −c 64, first AVX-512 765/0 of the cycle): xshort −1.6% (5/5),
  deep −2.3%, mid −0.8%, prod −1.0%, long tie. The zero-cost pass is a
  measured cross-ISA WIN, stronger on Zen4 than Zen3.
- **PairChannel KILLED by G2 — structural pairing was not free.** Full
  surgery implemented and 765/0 (nested PairChannel{Merger m; InputStream
  in[2]} owning seedCarry/routeIfLive/refill/reseatHead; call sites read
  `ab.refill(d)`; inSlot(slot) kept the parent's flat 0..3 protocol). The
  price: Vec-alignment padding between channels grew the node ~8% and .text
  +3.3% (+7.5K insns, larger displacements). G2 ×6: xshort **+0.89% with
  clean 6/6 separation** — exactly where trees are many and small (B=256) —
  deep/mid/long tie. Verdict: the node's TYPE-GROUPED layout (mergers
  together, streams together) beats channel-grouped AoS; the adjacency
  hypothesis lost to the footprint. The pairing invariant stays expressed at
  the call sites (seedPairCarries/refillPairs/reseatPairHead name it), and
  the expressivity gain of `ab.refill(d)` does not buy a measured
  regression. Reverted whole; the ledger keeps the design for the thesis
  (AoS-vs-SoA at register-file granularity, decided by measurement).

## Syntactic-sugar pass (2026-07-04): views, activation vocabulary, bisects

The follow-up to the OOP survey, run as a serialized multi-lot workflow on
logen (lesson enforced: G2 excludes EVERYTHING, builds and 765 checks
included — a concurrent lot-gate garbaged one S11 spectrum before the rule
stuck; and Windows-worktree tars carry CRLF that kills gate scripts with
`pipefail\r` — ship via git archive or strip after).

- **S11 level-views PROMOTED (a2b3ae5)** after a bisected retest: G2
  neutral-to-better (deep −0.3%, ≤ base 6/6). The cold round's kill is now
  fully attributed to the declarative-init re-zeroing, not the iteration.
- **Lot A v1 (PairView + pairs() loops) KILLED**: xshort +0.52% clean 6/6
  despite .text −8%. Bisect: replacing the `for (PairView p : pairs())`
  loops with explicit abPair()/cdPair() calls made it G2-neutral. RULE:
  **views yes, collections-of-views no** — an iterated std::array of
  reference-views is the indirection the inliner cannot dissolve here.
- **Lot A' + B PROMOTED (879f494)**: PairView (references to a merger and
  ITS two streams — the association PairChannel wanted minus the padding
  that killed it) with seedCarry/routeIfLive/refill/reseatHead as view
  behavior; Merger::pause() names the activation writeback in both kernels;
  mergeStreamsToBatch's parameters go inputs-then-output like its siblings.
  G2 ×6 neutral (xshort separation gone, prod −1.0% best-of).
- **Lot C (owner predicates) DESCOPED with a finding**: `out == outEnd`
  carries PHASE-DEPENDENT meaning — "batch full" at kernel entry,
  "batch consumed/empty" at the refill seams. A named method would lie in
  one phase; the named LOCALS at each site (batchFull,
  abEmptyAndRefillable) are the honest form and already exist.
- Methodology additions: pgrep self-match struck twice more (the guard's
  own cmdline; bracket-classes fix the pattern but any literal path in the
  same command re-introduces it).
- **Lot F (BinaryHead) PROMOTED (7424f58)**: the odd head owns its merger
  AND the resume logic that recycles whichever half pins it; OddTree reads
  as the model says — Half half[2] + BinaryHead head — and the recycle
  selection is named (Half* pinned). 765/0; G1 .text byte-equal; odd A/B
  B=32 ×5 exact tie. The Wave-D inliner-flip fear did not materialize for
  the pointer-typed selection.
- **S9 (JoinGates return-struct) KILLED by its own criterion**: G1 grew
  +1295 insns / .text +1.1% (the gates struct materializes in the produce
  loops). The out-param seam is now TRIPLY measured optimal: driveJoin
  +0.6% wall, gates-hoist +724 insns, return-struct +1295 insns. Do not
  re-litigate without new structure.

- **Alt 3 (driveTo) LANDED** (e88ba98): `driveTo(bound)` is the one
  production primitive; run() = driveTo(outputBound()), pull() drives past
  the served frontier instead of duplicating the WAY4-vs-deep split.
  G1: IDENTICAL — same .text, same sha; GCC re-inlines the adapter back to
  byte-identical code. The ideal cleanup outcome.
- **Wave D (expressive guards) CLOSED — REJECTED by its own criterion.**
  The one remaining unnamed guard (Odd::run's recycle-side ternary) was
  tried as named bools + early-break: G1 CHANGED massively (−2444 insns,
  inliner flips in 3 of 4 merge instantiations — that loop inlines the head
  kernel). The criterion was binary (identical or reject); reverted. After
  waves A-C + the carry-only pass, every other condition already names its
  intent or is a doctrine-exception raw hot guard.
- **Alt 1 (binary crown absorbs OddTree) KILLED by design analysis.**
  OddTree after the passes is a clean COMPOSITION: two MergeTrees + one
  bare-Merger head + the recycle bookkeeping that is genuinely its own
  (frontier/produced/MIN-guard write have no 4-way analogue). Absorbing it
  into Tree/MergerNode would trade a composition for a mode flag and a
  special case inside the node — the exact "one merged file at half-fit"
  mistake the 2-way path already taught (ledger, 2026-06-14). No bench
  needed: never a perf idea, and the mental map is now Merger/MergerNode/
  Tree + OddTree-as-composition + Entry.
- **Alt 2 (named Feeders) / Alt 5-safe (Port naming) SUBSUMED**: the
  InputStream vocabulary (blockEnd/realEnd/exhaust, attachChild,
  reseatPairHead) and the Sink access-pattern enum already carry the intent
  those alternatives wanted; adding another naming layer would be a
  cross-layer wrapper (doctrine-banned).

## Exploration verdicts (cleanup pass 3)

- **maskDispatch helper** (collapse the produceBatch/produceRoot runtime→
  compile-time wrappers into one generic dispatcher): KILLED. The tag-type
  lambda form is *longer* than the two 6-line wrappers and adds indirection;
  the `if constexpr` guard also prevents instantiating the never-used
  `<Internal, mask=true>` loops, which a naive ternary dispatch would emit.
  The wrappers are already the minimal expression.
- **METHODOLOGY LESSON (Wave C)**: a stale baseline BINARY (sources refreshed,
  bench not rebuilt) mis-attributed the known Wave B +0.9% offset to three
  innocent Wave C variants across four G2 sessions. Every G2 must rebuild BOTH
  sides — institutionalized in `tools/g2_bench.sh`. Re-trials with clean
  methodology re-decided everything below.
- **driveJoin<Sink> unification** (one drive loop owning both destinations,
  gates as body locals, refill as local lambda — kills the refillInputs seam
  and the two near-duplicate loops): KILLED on re-trial, honestly this time:
  +0.6% wall deep (6/6 interleaved rounds, min ≥ others' max, both sides
  rebuilt). The seam's reference out-params give the allocator a better
  coloring than body locals across the inlined kernels.
- **split-loops with per-loop refill lambdas**: not re-tried after the
  methodology fix — even if wall-neutral it duplicates the refill body; the
  member seam is the legitimate local wrapping (method on the owning struct).
- **hoisted gates across iterations** (user's Option 4: init once before the
  do-while, refills maintain them — saves 4 loads/iteration): wall-NEUTRAL
  (deep medians tie) but +724 static insns of spill traffic (liveness across
  the inlined kernel, same axis as the reseat kill). KILLED on the
  fewer-instructions criterion; the per-call re-read seam stays.
- **Sink vocabulary** (Dest{Internal,Root} → Sink{Batch,Stream};
  mergeLeafToInternal/mergeInternalToInternal/mergeRootUnaligned →
  mergeRunsToBatch/mergeStreamsToBatch/mergeToStream; produceRoot →
  produceStream): pure rename, .text and insn totals byte-identical. The axis
  is the output ACCESS PATTERN, not tree position — the odd tree's subtree
  roots already stream into recycled batch windows, proving the pattern is not
  a node-type trait (user's insight, 2026-07-02).
- **reseatPairHead early-read variant** (hoist `oldEnd = in[slot].end` BEFORE
  `children[slot].refill()`): KILLED by G1 — holding the value live across the
  recursive refill call cost a register at every inlined cascade site
  (+28..+81 mov per function, +924 insns net). The accepted form passes
  `in[slot].end` as the `oldEnd` argument read AFTER the refill (still the
  pre-refill frontier until attachChild republishes): same expressive
  signature, load stays where it was — G1 came out 48 insns SMALLER than
  baseline (mov churn in the merge drivers), G2 neutral-to-favorable.
  Lesson: value liveness across calls in the cascade is the expensive axis;
  express dataflow at call sites, never by pre-reading.

## Tree / DualTree rename — the odd/even split leaves the tree (2026-07-04)

User's expressivity pass on the tree-layer names. Two observations drove it:
(1) `Half` names a proportion, not the entity — it is a power-of-4 tree plus the
cross-batch cursor the head reads off it; renamed `Subtree` (kept as a wrapper,
NOT folded into the tree: `produced` is cumulative output the tree's rewinding
batch buffer erases from its own cursor, so the half legitimately holds it —
user chose the wrapper over giving Tree a recycled-batch mode). (2) `OddTree`
names a derived arithmetic property (odd exponent of the power-of-two ceiling),
not the structure. Renamed to say the shape: `MergeTree` → `Tree` (the 4-way
tree, general case), `OddTree` → `DualTree` (two `Tree`s under a `BinaryHead`,
the special case), and the parity predicate moved OUT of the type to the entry
as `useDualTree(runs)` — the 4-way `Tree` carries no odd/even logic, the entry
recognizes the special case. `Odd.hpp` → `DualTree.hpp`. "odd" survives only as
the arithmetic explanation in `useDualTree`'s comment, never as an identity.

- **Type renames alone: BYTE-IDENTICAL** (isolated on logen: base + sed-rename
  of the 3 types, `applies` left a static member → .text 332487 / 120849 insns,
  mnemonic multiset identical to base). Renames cannot change codegen, confirmed.
- **The `applies` MOVE is NOT free.** Turning `OddTree<D>::applies` (a static
  member of the class template) into `useDualTree<D>` (a free function template
  of identical body) shifted the WHOLE-TU codegen: .text 332487→336135,
  120849→119844 insns, +11 `call`, mnemonic histogram spread. GCC integrates a
  class-member function-template into its IPA differently from an equivalent
  free function-template. Isolated exhaustively:
  | variant | .text | insns | vs base |
  |---|---|---|---|
  | base (`OddTree::applies` member) | 332487 | 120849 | — |
  | renames only (applies stays member) | 332487 | 120849 | IDENTICAL |
  | `useDualTree` free, in Entry.hpp | 336135 | 119844 | CHANGED |
  | `useDualTree` free, in DualTree.hpp | 336135 | 119844 | CHANGED (not location) |
  | `useDualTree` free + `HWY_INLINE` | 332487 | 119966 | CHANGED (stream, not size) |
  `HWY_INLINE` recovers .text SIZE but not the instruction stream; location of
  the free function is irrelevant — it is intrinsic to member-vs-free.
- **G1 (byte-fingerprint) is INSUFFICIENT for a member↔free move.** It read
  CHANGED; the question "does the shift help or hurt?" is empirical. Ran the G2
  spectrum (xshort/deep/mid/long/prod, even path — the common case, since the
  whole-TU shift touched it) + the dual B=32 A/B (odd path), 6 rounds each,
  both sides rebuilt. Every shape within noise: base↔clean best-of gap smaller
  than each side's own run-to-run spread, sign inconsistent (clean wins `long`
  −0.11%, loses `xshort`/`deep`/`prod` +0.3..0.6%, ties `mid`/B=32). VERDICT:
  perf-NEUTRAL. Shipped the `HWY_INLINE useDualTree` free form (user's call:
  keep the predicate at the entry; the neutral measurement licenses it).
- **Lesson**: "moving a predicate out of a class" reads like sugar but a member
  function-template and a free function-template are NOT codegen-equivalent
  under GCC IPA — the byte-fingerprint (G1) will flag it CHANGED, so it needs
  the empirical G2, not the fingerprint alone. Here G2 said neutral; the sugar
  prediction ("byte-identical") was wrong for the move and right for the renames.

## bucketOffsetsPhase — the output layout is a 4th named phase (2026-07-07)

The pipeline computed bucket sizes + offsets inline in `PVSM::sort` (a
`bucketSizes` array + `exclusive_scan`), the one pipeline stage that was NOT a
swappable named lambda. Lifted to `bucketOffsetsPhase(runs)` in `Phases.hpp`,
alongside blockSort/pivotSelection/partitioning.

- **Why a phase, not driver glue** (user's argument, which overrode the first
  "a prefix sum has one correct answer" reading): the offset computation is where
  the **output-LAYOUT policy** lives. Default is contiguous (`out` holds exactly
  n); swap the lambda to pad/align bucket slices — and alignment padding is
  type-dependent (`64/sizeof(T)` items), so it is a real degree of freedom, not
  symmetry theater. A padded layout changes the caller contract (`out` needs the
  gaps) — the phase is the honest place that decision is visible.
- **Folded the intermediate away**: bucket-major loop materializes only
  `offsets`, computing each size inline (`acc += runs[block][bucket].size()`) —
  the "views-not-collections" lesson applied to the `bucketSizes` array that was
  only ever an intermediate.
- **Offsets stay a materialized array on purpose**: the per-bucket merge is a
  `parallel for` that random-accesses `offsets[b]`, so a lazy prefix-sum view
  would recompute O(BUCKETS) per bucket (and there is no `std::views` scan
  anyway). The views-lesson applies to the intermediate, not the parallel-read
  result.
- **baseSort reframed** as a first-class swappable base-case primitive (same
  swap-one-lambda contract as the phases; comment only, code unchanged). It
  already routed all four base-sort sites (block sort, the two pivot layers,
  small-input short-circuit).
- **Verification**: off the hot path (runs once over BUCKETS≤512 counts), so no
  perf gate — `pvsm_check` 765 pass / 0 fail (layer A merge + layer B sort, 1 and
  8 threads), and `check_equiv` IDENTICAL ×2 after regenerating both amalgams.
  Codegen not byte-identical (row-major inline → bucket-major fold) but irrelevant
  off the hot path.
