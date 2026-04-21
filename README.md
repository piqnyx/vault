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

#### Light Comparative Tables (snapshot)

Core scenarios (`int`, `complex_record_t`, `blob_32kb_t`):

| Scenario | Vault ns/op | Vault Mops/s | Mutex ns/op | Mutex Mops/s | Atomic ns/op | Atomic Mops/s | Speedup vs mutex | Speedup vs atomic |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| push_back bulk (`int`) | 35.023 | 28.553 | 87.183 | 11.470 | 373.957 | 2.674 | 2.489x | 10.678x |
| push_back bulk (`blob_32kb_t`) | 1656.409 | 0.604 | 8800.946 | 0.114 | 8448.651 | 0.118 | 5.313x | 5.101x |
| erase fair pair (`int`) | 40.701 | 24.569 | 1651.913 | 0.605 | 1818.790 | 0.550 | 40.587x | 44.687x |
| random read (`int`) | 2.410 | 414.874 | 59.968 | 16.675 | 345.396 | 2.895 | 24.879x | 143.296x |
| emplace(reuse) fair pair (`int`) | 17.040 | 58.686 | 96.664 | 10.345 | 281.521 | 3.552 | 5.673x | 16.521x |
| mixed all-ops (`complex_record_t`) | 50.379 | 19.850 | 386.706 | 2.586 | 738.112 | 1.355 | 7.676x | 14.651x |

Struct sweep profiles:

| Profile | Vault ns/op | Vault Mops/s | Mutex ns/op | Mutex Mops/s | Atomic ns/op | Atomic Mops/s | Speedup vs mutex | Speedup vs atomic |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `blob_4kb_t` | 216.933 | 4.610 | 1268.475 | 0.788 | 1450.708 | 0.689 | 5.847x | 6.687x |
| `blob_8kb_t` | 315.271 | 3.172 | 2950.708 | 0.339 | 3231.887 | 0.309 | 9.359x | 10.251x |
| `blob_16kb_t` | 618.318 | 1.617 | 4985.090 | 0.201 | 5757.604 | 0.174 | 8.062x | 9.312x |
| `blob_32kb_t` | 1080.252 | 0.926 | 9220.971 | 0.108 | 8060.003 | 0.124 | 8.536x | 7.461x |
| `blob_64kb_t` | 2638.790 | 0.379 | 16811.503 | 0.059 | 17809.754 | 0.056 | 6.371x | 6.749x |
| `blob_128kb_t` | 10678.777 | 0.094 | 27648.263 | 0.036 | 32709.190 | 0.031 | 2.589x | 3.063x |
| `blob_1mb_t` | 81172.440 | 0.012 | 278677.881 | 0.004 | 286482.643 | 0.003 | 3.433x | 3.529x |
| `packed_skewed_4kb_t` | 180.853 | 5.529 | 1364.705 | 0.733 | 1641.622 | 0.609 | 7.546x | 9.077x |
| `packed_skewed_16kb_t` | 468.022 | 2.137 | 4385.795 | 0.228 | 4513.977 | 0.222 | 9.371x | 9.645x |
| `non_trivial_blob_8kb_t` | 422.157 | 2.369 | 3357.169 | 0.298 | 3900.275 | 0.256 | 7.952x | 9.239x |
| `non_trivial_blob_32kb_t` | 1170.742 | 0.854 | 8663.423 | 0.115 | 9096.746 | 0.110 | 7.400x | 7.770x |

Memory-dynamics/reuse signal (light reruns):
- `emplace_total = 7914` on each run
- `reuse_hits = 7914`, `fallback_hits = 0`, `unexpected_fallback = 0`
- `reuse_density = 1.0000`

### Heavy Mode (snapshot)

| Run | Passed/Total | Operations | Total Time (ms) |
|---|---:|---:|---:|
| 1 | 5/5 | 86,056,331 | 25,700.351 |

Selected `vault` ns/op (heavy snapshot):
- push_back bulk (`int`): `34.616`
- erase fair pair (`int`): `41.545`
- random read (`int`): `1.887`
- emplace(reuse) fair pair (`int`): `18.095`
- mixed all-ops (`complex_record_t`): `31.824`

#### Heavy Comparative Tables (snapshot)

Core scenarios (`int`, `complex_record_t`, `blob_32kb_t`):

| Scenario | Vault ns/op | Vault Mops/s | Mutex ns/op | Mutex Mops/s | Atomic ns/op | Atomic Mops/s | Speedup vs mutex | Speedup vs atomic |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| push_back bulk (`int`) | 34.616 | 28.888 | 79.185 | 12.629 | 446.714 | 2.239 | 2.288x | 12.905x |
| push_back bulk (`blob_32kb_t`) | 1734.209 | 0.577 | 7841.175 | 0.128 | 7924.414 | 0.126 | 4.521x | 4.569x |
| erase fair pair (`int`) | 41.545 | 24.070 | 5045.061 | 0.198 | 5309.135 | 0.188 | 121.435x | 127.792x |
| random read (`int`) | 1.887 | 530.048 | 77.178 | 12.957 | 337.317 | 2.965 | 40.908x | 178.794x |
| emplace(reuse) fair pair (`int`) | 18.095 | 55.264 | 105.182 | 9.507 | 604.375 | 1.655 | 5.813x | 33.400x |
| mixed all-ops (`complex_record_t`) | 31.824 | 31.423 | 370.402 | 2.700 | 661.697 | 1.511 | 11.639x | 20.792x |

Struct sweep profiles:

| Profile | Vault ns/op | Vault Mops/s | Mutex ns/op | Mutex Mops/s | Atomic ns/op | Atomic Mops/s | Speedup vs mutex | Speedup vs atomic |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `blob_4kb_t` | 219.413 | 4.558 | 1263.751 | 0.791 | 1529.687 | 0.654 | 5.760x | 6.972x |
| `blob_8kb_t` | 236.386 | 4.230 | 2825.074 | 0.354 | 3034.859 | 0.330 | 11.951x | 12.839x |
| `blob_16kb_t` | 435.281 | 2.297 | 4786.187 | 0.209 | 5701.577 | 0.175 | 10.996x | 13.099x |
| `blob_32kb_t` | 1009.028 | 0.991 | 8718.291 | 0.115 | 8464.630 | 0.118 | 8.640x | 8.389x |
| `blob_64kb_t` | 3050.117 | 0.328 | 17071.834 | 0.059 | 14718.928 | 0.068 | 5.597x | 4.826x |
| `blob_128kb_t` | 6541.766 | 0.153 | 30556.691 | 0.033 | 32765.251 | 0.031 | 4.671x | 5.009x |
| `blob_1mb_t` | 77887.155 | 0.013 | 280043.759 | 0.004 | 351531.387 | 0.003 | 3.596x | 4.513x |
| `packed_skewed_4kb_t` | 108.108 | 9.250 | 1145.621 | 0.873 | 1635.747 | 0.611 | 10.597x | 15.131x |
| `packed_skewed_16kb_t` | 430.107 | 2.325 | 4755.560 | 0.210 | 4986.254 | 0.201 | 11.057x | 11.593x |
| `non_trivial_blob_8kb_t` | 267.676 | 3.736 | 2698.596 | 0.371 | 2963.605 | 0.337 | 10.082x | 11.072x |
| `non_trivial_blob_32kb_t` | 990.340 | 1.010 | 11098.904 | 0.090 | 9347.780 | 0.107 | 11.207x | 9.439x |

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
