# thort::vault

`thort::vault<T>` is a header-first C++20 concurrent container with index-based access.

This README was verified against the current code in this repository:
- container: `include/thort/vault.hpp`
- runner entry point: `src/main.cpp`
- tests and benchmarks: `tests/*.cpp`, `tests/*.hpp`

## What Is In This Repository

- `include/thort/vault.hpp`: the container implementation (single header)
- `src/main.cpp`: runner entry (`thort::tests::run_all_tests`)
- `tests/test_core.cpp`: core correctness tests
- `tests/test_concurrency.cpp`: concurrency and stress tests
- `tests/test_permutations.cpp`: operation permutation tests
- `tests/test_benchmarks.cpp`: benchmark suites
- `tests/test_support.*`: CLI parsing, runner, helpers
- `CMakeLists.txt`, `CMakePresets.json`: build configuration

## Current Implementation Model

`vault` stores data in a radix-like tree with fixed fanout `64` (`bits_per_level_ = 6`):

- `branch`: internal node with `64` links
- `crate`: leaf node with `64` slots for values of `T`
- each slot has a compact atomic state byte:
  - `EMPTY` (`0x00`)
  - `READY` (`0x01`)
  - `READ` (`0x02`) + 6-bit reader count (max `63` concurrent readers)
  - `WRITE` (`0x03`)

Index allocation for `push_back` is performed by one global atomic counter:

- `push_auto_index_.fetch_add(1, memory_order_relaxed)`
- successful `push_back` returns dense monotonic indices `0..N-1`

Reuse path for `emplace`:

- if reusable slots exist (`reuse_map`), `emplace` tries to place into tombstones
- if no reusable slots are available, `emplace` falls back to `push_back`

## API (Actual)

From `include/thort/vault.hpp`:

- `static constexpr index_t invalid_index`
- `const index_t max_index`
- `index_t push_back(Args&&...)`
- `index_t emplace(Args&&...)`
- `bool erase(index_t index)`
- `read_guard operator[](index_t index) const`
- `write_guard operator[](index_t index)`

Guard behavior:

- `read_guard` and `write_guard` are move-only
- check `valid()` before dereference
- `read_guard` supports concurrent readers for a slot
- `write_guard` provides exclusive write access for a slot

Important: there is no `capacity()` method in the current implementation.

## Semantics and Notes

- `push_back`:
  - reserves a new global index
  - may return `invalid_index` on OOM/tree growth failure/max index overflow
- `emplace`:
  - may reuse erased slots
  - does not guarantee monotonic indices (reuse-first behavior)
- `erase`:
  - returns `false` only if index path does not exist
  - returns `true` for existing slot even if already empty

## Type Constraints

Compile-time and practical requirements:

- template has `requires(alignof(T) <= alignof(std::max_align_t))`
- container methods are mostly `noexcept`; throwing destructor for `T` is not suitable
- container is non-copyable and non-movable

## Integration In Your Own Project

This repository currently builds a runner executable target (`vault`) and does **not** export an installable CMake library target like `thort::vault`.

Recommended integration for consumers:

1. add `include` directory to your include paths
2. include header as:

```cpp
#include <thort/vault.hpp>
```

Example CMake snippet:

```cmake
target_include_directories(my_app PRIVATE /path/to/vault/include)
```

## Build

Prerequisites:

- CMake >= 3.22
- C++20 compiler
- OpenSSL development package (required by current top-level `CMakeLists.txt`)

Release build:

```bash
cmake --preset linux-release
cmake --build --preset linux-release -j
```

Debug build:

```bash
cmake --preset linux-debug
cmake --build --preset linux-debug -j
```

TSAN build:

```bash
cmake --preset linux-tsan
cmake --build --preset linux-tsan -j
```

## Runner CLI (Actual)

From `./build/linux-release/bin/vault --help`:

- `--light-only` run only light scenarios
- `--heavy-only` run only heavy scenarios
- `--no-heavy` disable heavy scenarios
- `--no-bench` disable benchmark suites
- `--bench-only` run only benchmark suites
- `--workers=N` cap worker threads (bounded by auto limit)
- `--help` print help

TSAN runtime control:

- env var: `THORT_TSAN_SCALE=N` where `N` in `[1..128]`
- higher `N` lowers TSAN runtime workload
- default TSAN divisor is `4`

Default runner mode:

- light scenarios enabled
- heavy scenarios disabled
- benchmarks enabled

Worker auto-limit rule:

- detected as `hardware_threads - 4`, with minimum `1`

## How To Run Benchmarks

Light release benchmark suite:

```bash
./build/linux-release/bin/vault --bench-only --light-only
```

Heavy release benchmark suite:

```bash
./build/linux-release/bin/vault --bench-only --heavy-only
```

Custom worker count (example):

```bash
./build/linux-release/bin/vault --bench-only --light-only --workers=16
```

Run full correctness suites without benchmarks:

```bash
./build/linux-release/bin/vault --light-only --no-bench
```

## Benchmark Suites In This Repo

Benchmark cases currently registered in `tests/test_benchmarks.cpp`:

1. `bench/push_back bulk: скорость + память`
   - compares `vault` vs `vector+mutex` vs `vector+atomic_flag`
   - includes memory model notes (`payload/reserved/overhead`)
2. `bench/delete+read+write: честные пары`
   - erase fairness case
   - random read case
   - reuse write case (`emplace(reuse)`)
3. `bench/mixed: одинаковый объем операций`
   - mixed push/emplace/erase/read/write profile
4. `bench/structs: sweep размеров и layout (multi-thread)`
   - multiple object sizes and layouts (`4 KiB` to `1 MiB`, packed, non-trivial)

## Latest Release Benchmark Results

Measured on: 2026-04-19

Command used:

```bash
./build/linux-release/bin/vault --bench-only --light-only
```

Runner environment from output:

- logical CPUs: `32`
- worker threads used: `28`
- TSAN build: `no`
- total benchmark run summary: `passed=4 failed=0 skipped=0 total=4`
- total benchmark operations: `46,633,020`
- total benchmark wall time: `7297.501 ms`

### Key Scenarios

| Scenario | vault ns/op | vector+mutex ns/op | vector+atomic_flag ns/op | vault speedup vs mutex | vault speedup vs atomic_flag |
|---|---:|---:|---:|---:|---:|
| push_back bulk (`int`) | 32.394 | 92.858 | 294.499 | 2.867x | 9.091x |
| push_back bulk (`blob_32kb_t`) | 1667.686 | 9081.942 | 8485.310 | 5.446x | 5.088x |
| erase full-vector-compare (`int`) | 39.486 | 1933.147 | 1899.385 | 48.958x | 48.103x |
| random read (`int`) | 2.486 | 68.632 | 293.178 | 27.612x | 117.949x |
| emplace(reuse) (`int`) | 29.860 | 82.431 | 360.300 | 2.761x | 12.066x |
| mixed all-ops (`complex_record_t`) | 53.882 | 418.901 | 733.883 | 7.774x | 13.620x |

### Struct Sweep Summary

In `bench/structs: sweep sizes/layout`:

- vault won all `11/11` profiles
- speedup vs `vector+mutex`: from `3.364x` to `10.110x`
- speedup vs `vector+atomic_flag`: from `3.203x` to `12.237x`

## Heavy Release Benchmark Snapshot

Measured on: 2026-04-19

Command used:

```bash
./build/linux-release/bin/vault --bench-only --heavy-only
```

Runner environment from output:

- logical CPUs: `32`
- worker threads used: `28`
- TSAN build: `no`
- total benchmark run summary: `passed=4 failed=0 skipped=0 total=4`
- total benchmark operations: `87,654,588`
- total benchmark wall time: `19581.009 ms`

### Key Scenarios (Heavy)

| Scenario | vault ns/op | vector+mutex ns/op | vector+atomic_flag ns/op | vault speedup vs mutex | vault speedup vs atomic_flag |
|---|---:|---:|---:|---:|---:|
| push_back bulk (`int`) | 31.399 | 95.209 | 452.870 | 3.032x | 14.423x |
| push_back bulk (`blob_32kb_t`) | 1790.526 | 8114.267 | 8070.632 | 4.532x | 4.507x |
| erase full-vector-compare (`int`) | 36.218 | 5264.083 | 4992.000 | 145.344x | 137.831x |
| random read (`int`) | 1.950 | 71.917 | 332.463 | 36.878x | 170.484x |
| emplace(reuse) (`int`) | 32.602 | 101.604 | 244.659 | 3.116x | 7.504x |
| mixed all-ops (`complex_record_t`) | 29.117 | 363.261 | 664.913 | 12.476x | 22.836x |

### Struct Sweep Summary (Heavy)

In heavy `bench/structs: sweep sizes/layout`:

- vault won all `11/11` profiles
- speedup vs `vector+mutex`: from `4.025x` to `12.282x`
- speedup vs `vector+atomic_flag`: from `4.335x` to `15.661x`

## Practical Usage Example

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

- Runner output language is currently Russian.
- Unknown CLI flags are reported as warnings and ignored.
- Benchmark values are machine and load dependent; use this README section as a reproducible baseline, not an absolute promise.
