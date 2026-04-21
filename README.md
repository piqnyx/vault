# thort::vault

`thort::vault<T>` is a header-first C++20 concurrent container with index-based access.

This README reflects the current repository state:
- implementation: `include/thort/vault.hpp`
- runner entry point: `src/main.cpp`
- tests and benchmarks: `tests/*.cpp`, `tests/*.hpp`

## Repository Layout

- `include/thort/vault.hpp`: container implementation (single header)
- `src/main.cpp`: runner entry (`thort::tests::run_all_tests`)
- `tests/test_core.cpp`: core correctness tests
- `tests/test_concurrency.cpp`: concurrency and stress tests
- `tests/test_permutations.cpp`: all-ops permutation tests
- `tests/test_benchmarks.cpp`: benchmark suites
- `tests/test_support.*`: CLI parsing, runner, utilities
- `CMakeLists.txt`, `CMakePresets.json`: build setup

## Current Data Model

`vault` stores values in a radix-like tree with fanout `64` (`bits_per_level_ = 6`):

- `branch`: internal node with 64 child links
- `crate`: leaf with 64 value slots
- each slot has an atomic state:
  - `EMPTY`
  - `READY`
  - `READ` (shared readers, up to 63)
  - `WRITE` (exclusive writer)

`push_back` uses a global atomic frontier (`push_auto_index_`) and returns dense monotonic indices while allocation succeeds.

`emplace` is reuse-first:
- if reusable slots are available, it targets tombstoned slots
- otherwise it falls back to frontier growth (`push_back` path)

## Memory Freeing and Recreate Behavior

This repo now validates and documents crate memory lifecycle behavior explicitly.

When `erase(index)` runs:
- slot state transitions to empty and reuse bits are updated
- when the last live slot in a crate is erased, a seal path triggers
- sealed crate releases its value buffer (`data_`) to free memory

When future access/emplace touches that crate:
- crate `access()` lazily recreates `data_` if it was freed
- the crate becomes writable/readable again without changing public API semantics
- reuse map and parent propagation keep reuse visibility consistent

Practical result:
- full-empty crates can return memory to the allocator
- subsequent writes can reuse the same logical indices safely
- neighboring crates must remain intact (covered by tests)

## API Surface (Current)

From `include/thort/vault.hpp`:

- `static constexpr index_t invalid_index`
- `const index_t max_index`
- `index_t push_back(Args&&...)`
- `index_t emplace(Args&&...)`
- `bool erase(index_t index)`
- `read_guard operator[](index_t index) const`
- `write_guard operator[](index_t index)`

Guard notes:
- guards are move-only
- always check `valid()` before dereference
- `read_guard`: shared read access
- `write_guard`: exclusive write access

## Build

Prerequisites:
- CMake `>= 3.22`
- C++20 compiler

No OpenSSL dependency is required by the current `CMakeLists.txt`.

### Release

```bash
cmake --preset linux-release
cmake --build --preset linux-release -j
```

### Debug

```bash
cmake --preset linux-debug
cmake --build --preset linux-debug -j
```

### TSAN

```bash
cmake --preset linux-tsan
cmake --build --preset linux-tsan -j
```

## Runner CLI

```text
--light-only     run only light scenarios
--heavy-only     run only heavy scenarios
--no-heavy       disable heavy scenarios
--no-bench       disable benchmark suites
--bench-only     run benchmarks only
--workers=N      cap worker threads (up to cores-4)
--help           show help
```

Defaults:
- light scenarios: enabled
- heavy scenarios: disabled
- benchmarks: enabled

TSAN runtime scaling:
- `THORT_TSAN_SCALE=N` where `N in [1..128]`
- higher `N` reduces TSAN workload more aggressively
- default divisor for TSAN builds: `4`

## Benchmark Suites

Current benchmark cases (`tests/test_benchmarks.cpp`):

1. `bench/push_back bulk: throughput + memory`
2. `bench/delete+read+write: fair pairs`
3. `bench/mixed: equal operation volume`
4. `bench/vault: memory dynamics and reuse efficiency`
5. `bench/structs: size and layout sweep (multi-thread)`

## Fresh Benchmark Runs

All runs below were executed on the current code in this repository using:

```bash
./build/linux-release/bin/vault --bench-only --light-only
./build/linux-release/bin/vault --bench-only --heavy-only
```

Environment from runner output:
- logical CPUs: `32`
- worker threads used: `28`
- total RAM: `62.51 GiB`
- TSAN build: `no`

### Light Mode (3 reruns)

| Run | Passed/Total | Operations | Total Time (ms) |
|---|---:|---:|---:|
| 1 | 5/5 | 46,654,236 | 13,020.957 |
| 2 | 5/5 | 46,654,236 | 8,277.264 |
| 3 | 5/5 | 46,654,236 | 11,916.843 |

Light run time summary:
- min: `8,277.264 ms`
- median: `11,916.843 ms`
- max: `13,020.957 ms`
- mean: `11,071.688 ms`

Selected `vault` ns/op across light reruns:
- push_back bulk (`int`): `33.216 .. 34.637`
- erase fair pair (`int`): `39.278 .. 42.833`
- random read (`int`): `2.385 .. 2.424`
- emplace(reuse) fair pair (`int`): `16.861 .. 17.781`
- mixed all-ops (`complex_record_t`): `47.801 .. 52.189`

Memory-dynamics/reuse signal (light reruns):
- `emplace_total = 7914` on each run
- `reuse_hits = 7914`, `fallback_hits = 0`, `unexpected_fallback = 0`
- `reuse_density = 1.0000`

### Heavy Mode (snapshot)

| Run | Passed/Total | Operations | Total Time (ms) |
|---|---:|---:|---:|
| 1 | 5/5 | 86,056,331 | 25,700.351 |

Selected `vault` ns/op (heavy snapshot):
- push_back bulk (`int`): `34.565`
- erase fair pair (`int`): `37.216`
- random read (`int`): `1.946`
- emplace(reuse) fair pair (`int`): `17.094`
- mixed all-ops (`complex_record_t`): `29.720`

Heavy memory-dynamics/reuse signal:
- `emplace_total = 41,548`
- `reuse_hits = 40,565`
- `fallback_hits = 983`
- `unexpected_fallback = 0`
- `reuse_density = 0.9763`

### Memory Dynamics Histogram Snapshot (light run)

```text
phase=bootstrap       frontier=4608 live=4608 free=0    crates=72/72  live_density=1.000 crate_fill=1.000
phase=erase_full_wave frontier=4608 live=3072 free=1536 crates=48/72  live_density=0.667 crate_fill=1.000
phase=erase_partial   frontier=4608 live=2918 free=1690 crates=48/72  live_density=0.633 crate_fill=0.950
phase=refill_all_free frontier=4608 live=4608 free=0    crates=72/72  live_density=1.000 crate_fill=1.000
phase=reclaim_wave_2  frontier=4608 live=3456 free=1152 crates=54/72  live_density=0.750 crate_fill=1.000
phase=steady_churn    frontier=4608 live=4573 free=35   crates=72/72  live_density=0.992 crate_fill=0.992
```

Interpretation:
- full crate waves reduce allocated data blocks (`non_empty_crates` drops)
- refill restores live density to 1.0
- steady churn keeps high density while reuse remains dominant

## Quick Usage Example

```cpp
#include <cstddef>
#include <iostream>
#include <thort/vault.hpp>

int main() {
    thort::vault<int> v;

    const std::size_t idx = v.push_back(42);
    if (idx == thort::vault<int>::invalid_index) {
        std::cerr << "push_back failed\n";
        return 1;
    }

    {
        const auto& cv = static_cast<const thort::vault<int>&>(v);
        auto rg = cv[idx];
        if (rg.valid()) {
            std::cout << "read: " << *rg << "\n";
        }
    }

    {
        auto wg = v[idx];
        if (wg.valid()) {
            *wg = 100;
        }
    }

    (void)v.erase(idx);
    return 0;
}
```

## Notes

- Unknown CLI flags are reported as warnings and ignored.
- Benchmark values are machine and load dependent.
- Use the rerun tables above as a reproducible baseline for this host, not a universal guarantee.
