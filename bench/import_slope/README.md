# External import marginal cost vs live import count

Independent installed-package consumer. It does not change the root build or
establish a product performance result.

## Method

For each background level (0 / 1024 / 16384 live external imports held in one
SYSTEM domain), the bench presets that many disjoint 64-byte fake external
regions through the real `mgmem_import_external_v1` API (fake storage plus
atomic retain/release callbacks), verifies the import snapshot, then times
one additional import at a time against a rotating pool of 32 disjoint probe
regions. The probe is borrowed and payload-checked, then released outside
the timed import interval; probe release time is recorded separately as a
diagnostic. The background stays live for the whole level, so every timed
import runs the full duplicate-identity / overlap check against all live
claims and succeeds (no early-exit rejection). Differences between levels
isolate the per-claim slope from the constant import cost.

Preset build time (importing the background into an empty domain) is also
recorded to cross-check scaling independently of the probe loop.

Timing is `std::chrono::steady_clock`; on hosts with a coarse 100 ns tick the
0-background median can sit on the tick floor. Defaults: 200 warmup probes,
then 5 rounds of 2000 probes per level (10000 samples per level).

```text
# Cross-platform (pass --config Release on multi-config generators):
cmake -S bench/import_slope -B build/import-slope-bin -DCMAKE_PREFIX_PATH=<INSTALL_PREFIX> -DCMAKE_BUILD_TYPE=Release
cmake --build build/import-slope-bin --config Release --parallel 2
<BIN>/mgmem_import_slope [--probes N] [--rounds N] [--warmup-probes N]
```

## Historical Snapshot (2026-11-18, pre-1.2.2, ABI 1.1, Windows)

> **Superseded**: The table and reading below record a historical pre-1.2.2
> ABI 1.1 Windows run captured before the linear `range_claims` list scan was
> replaced by indexed/sharded claim tracking (`range_claims` no longer exists
> in `src/`). Do **not** use the `~2.85 ns/claim` or `~47 us` figures as
> current `HEAD` behavior; run fresh benchmarks against an installed 1.2.2+
> prefix (per `bench/protocol.json`) for current scaling.

Three fresh processes, defaults (raw JSON files were kept locally only and
are not committed).

| background live imports | probe import p50 (ns) | probe import mean (ns) | preset build (ms) |
|---|---|---|---|
| 0 | 100 / 100 / 100 | 107 / 111 / 101 | 0 |
| 1024 | 3000 / 3000 / 2900 | 3006 / 3054 / 3042 | 1.38 / 1.38 / 1.27 |
| 16384 | 46900 / 47600 / 46200 | 51108 / 52777 / 50815 | 417 / 451 / 476 |

Slope of one added import, from p50 differences (ns per live claim):

| segment | run 1 | run 2 | run 3 |
|---|---|---|---|
| 0 -> 1024 | 2.83 | 2.83 | 2.73 |
| 1024 -> 16384 | 2.86 | 2.90 | 2.82 |
| 0 -> 16384 | 2.86 | 2.90 | 2.81 |

Probe release p50 stayed at the 100 ns tick floor at every level.

## Historical Reading (Superseded)

The earlier ABI 1.1 conclusion (`~0.11 us + ~2.85 ns` per live claim from the
linear `range_claims` scan, `~47 us` mutex hold at 16k imports, and the
proposal to add an address-keyed interval structure) is **obsolete** because
`src/` has already replaced `range_claims` with indexed/sharded claim
tracking. Re-measure against current `HEAD` before making optimization or
capacity decisions.

Not measured: overlap-rejection cost (early exit depends on hit position),
arena-mode imports, checked imports, concurrent importers contending on the
claim locks, and any Android/product shape. `performance_qualified` is
false; this is a synthetic scaling observation, not a qualification.
