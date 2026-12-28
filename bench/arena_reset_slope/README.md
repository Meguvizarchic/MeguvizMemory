# Arena reset cost vs retained chunk count

Independent installed-package consumer. It does not change the root build or
establish a product performance result.

## Method

For each chunk level (1 / 64 / 1024 chunks of 4096 bytes) one ARENA domain
is created; every round prepares the level by allocating one chunk-sized
block per chunk, payload-checking the first and last blocks, and releasing
all owners, then times only `mgmem_arena_reset_v1`. Preparation
(allocate + release) is timed separately as context and never enters the
reset samples. Snapshots prove `provider_allocation_count` stays at the
level all run, i.e. reset rewinds retained chunks for reuse instead of
returning them.

One reset at 1-64 chunks is at or below the 100 ns `steady_clock` tick on
some hosts, so each round additionally batches 1000 consecutive resets
and reports the amortized per-reset cost. Slopes use the batched values.
Defaults: 5 warmup rounds, 30 measured rounds per level. One allocation
per chunk by construction; the probe measures `mgmem_arena_reset_v1`
directly after all owners are released.

```text
# Cross-platform (pass --config Release on multi-config generators):
cmake -S bench/arena_reset_slope -B build/arena-reset-slope-bin -DCMAKE_PREFIX_PATH=<INSTALL_PREFIX> -DCMAKE_BUILD_TYPE=Release
cmake --build build/arena-reset-slope-bin --config Release --parallel 2
<BIN>/mgmem_arena_reset_slope [--rounds N] [--warmup-rounds N] [--batch-resets N]
```

## Historical Snapshot (2026-11-18, pre-1.2.2, ABI 1.1, Windows)

> **Superseded**: The table and reading below record a historical pre-1.2.2
> ABI 1.1 Windows run (prior to generation-based $O(1)$ arena rewind). They do
> **not** represent current `HEAD` behavior; run fresh host benchmarks against
> an installed 1.2.2+ prefix (per `bench/protocol.json`) for current scaling.

Three fresh processes, defaults. Values are per-reset ns (raw JSON files were
kept locally only and are not committed).

| chunks (4096 B each) | batched p50 | single-shot p50 | prepare alloc+release p50 |
|---|---|---|---|
| 1 | 13.0 / 13.1 / 13.5 | 0 (tick floor) | 100 (tick floor) |
| 64 | 81.4 / 81.2 / 79.9 | 100 (one tick) | 3700 / 3700 / 3900 |
| 1024 | 3255 / 3347 / 3466 | 3300 / 3400 / 3500 | 75200 / 75900 / 82900 |

Slope from batched p50 differences (ns per chunk):

| segment | run 1 | run 2 | run 3 |
|---|---|---|---|
| 1 -> 64 | 1.09 | 1.08 | 1.05 |
| 64 -> 1024 | 3.31 | 3.40 | 3.53 |
| 1 -> 1024 | 3.17 | 3.26 | 3.37 |

## Historical Reading (Superseded)

The earlier ABI 1.1 implementation walked the backing list on every reset
(`~13 ns + 3.4 ns/chunk` affine model above). That $O(N)$ walk conclusion and
the associated `"Not worth optimizing"` note are **obsolete** as of the
generation-based rewind path in 1.2.2+; re-measure on your target build rather
than extrapolating the historical ABI 1.1 table above.

Not measured: reset after trim/reallocation churn, mixed external backings in
the same list, contention on the domain mutex, and any Android/product
shape. `performance_qualified` is false; this is a synthetic scaling
observation, not a qualification.
