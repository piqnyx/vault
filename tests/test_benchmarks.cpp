#include <algorithm>
#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <include/thort/vault.hpp>
#include <numeric>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <tests/test_baselines.hpp>
#include <tests/test_support.hpp>
#include <tests/test_types.hpp>
#include <type_traits>
#include <utility>
#include <vector>

namespace thort::tests {

    namespace {

        struct memory_stats_t final {
            std::uint64_t payload_bytes = 0;
            std::uint64_t reserved_bytes = 0;
            std::uint64_t overhead_bytes = 0;
        };

        struct bench_with_memory_t final {
            bench_result_t perf;
            memory_stats_t memory;
        };

        template <typename T>
        class vault_adapter_t final {
        public:
            using value_type = T;
            using index_t = typename thort::vault<T>::index_t;

            static constexpr index_t invalid_index = thort::vault<T>::invalid_index;

            template <typename... Args>
            index_t push_back(Args&&... args) {
                return vault_.push_back(std::forward<Args>(args)...);
            }

            template <typename... Args>
            index_t emplace(Args&&... args) {
                return vault_.emplace(std::forward<Args>(args)...);
            }

            [[nodiscard]] bool erase(index_t index) {
                return vault_.erase(index);
            }

            [[nodiscard]] bool read(index_t index, T& out) {
                const auto& read_vault = vault_;
                auto guard = read_vault[index];
                if (!guard.valid()) {
                    return false;
                }
                const T* ptr = guard.get();
                if (!ptr) {
                    return false;
                }
                out = *ptr;
                return true;
            }

            template <typename Fn>
            [[nodiscard]] bool write(index_t index, Fn&& fn) {
                auto guard = vault_[index];
                if (!guard.valid()) {
                    return false;
                }
                fn(*guard);
                return true;
            }

        private:
            thort::vault<T> vault_;
        };

        template <typename Fn>
        void run_workers_synced(std::uint32_t workers, Fn&& fn) {
            const std::uint32_t threads = (workers == 0U) ? 1U : workers;

            std::atomic<std::uint32_t> ready{0U};
            std::atomic<bool> start{false};
            std::vector<std::thread> pool;
            pool.reserve(threads);

            for (std::uint32_t worker_id = 0U; worker_id < threads; ++worker_id) {
                pool.emplace_back([&fn, &ready, &start, worker_id]() {
                    ready.fetch_add(1U, std::memory_order_release);
                    while (!start.load(std::memory_order_acquire)) {
                        std::this_thread::yield();
                    }
                    fn(worker_id);
                });
            }

            while (ready.load(std::memory_order_acquire) < threads) {
                std::this_thread::yield();
            }
            start.store(true, std::memory_order_release);

            for (std::thread& worker : pool) {
                worker.join();
            }
        }

        [[nodiscard]] std::size_t random_index(std::mt19937_64& rng, std::size_t limit) {
            if (limit == 0U) {
                return 0U;
            }
            return rng() % limit;
        }

        inline void update_frontier(std::atomic<std::size_t>& frontier, std::size_t candidate) noexcept {
            std::size_t current = frontier.load(std::memory_order_relaxed);
            while (candidate > current &&
                   !frontier.compare_exchange_weak(
                       current,
                       candidate,
                       std::memory_order_relaxed,
                       std::memory_order_relaxed)) {
            }
        }

        template <typename T>
        [[nodiscard]] std::uint64_t cap_per_worker_by_memory(
            const runtime_limits_t& limits,
            std::uint32_t workers,
            std::uint64_t desired) {
            if (limits.mem_available_bytes == 0ULL || workers == 0U) {
                return std::max<std::uint64_t>(1ULL, desired);
            }

            const std::uint64_t bytes_per_value = sizeof(T) + 128ULL;
            const std::uint64_t budget = limits.mem_available_bytes / 16ULL;
            const std::uint64_t max_total =
                budget / std::max<std::uint64_t>(1ULL, bytes_per_value);
            const std::uint64_t max_per_worker =
                std::max<std::uint64_t>(1ULL, max_total / workers);

            return std::max<std::uint64_t>(1ULL, std::min<std::uint64_t>(desired, max_per_worker));
        }

        [[nodiscard]] std::uint64_t cap_per_worker_for_full_erase(
            const runtime_limits_t& limits,
            bool run_heavy,
            std::uint32_t workers) {
            const std::uint64_t desired = run_heavy ? 8000ULL : 2500ULL;
            return cap_per_worker_by_memory<int>(limits, workers, desired);
        }

        template <typename T>
        [[nodiscard]] T make_seeded_value(std::uint64_t seed) {
            if constexpr (std::is_integral_v<T>) {
                return static_cast<T>(seed & 0x7FFFFFFFULL);
            } else {
                return T(seed);
            }
        }

        template <typename T>
        [[nodiscard]] std::uint64_t value_checksum(const T& value) noexcept {
            if constexpr (requires(const T& v) {
                              { v.checksum() } -> std::convertible_to<std::uint64_t>;
                          }) {
                return value.checksum();
            } else if constexpr (std::is_integral_v<T>) {
                return static_cast<std::uint64_t>(value);
            } else {
                return 0ULL;
            }
        }

        template <typename T>
        void mutate_seeded_value(T& value, std::uint64_t seed) {
            if constexpr (std::is_integral_v<T>) {
                value ^= static_cast<T>(seed);
                return;
            }

            if constexpr (requires(T& v) { v.stamp; }) {
                value.stamp ^= seed;
            }

            if constexpr (requires(T& v) { v.id; }) {
                value.id ^= seed;
            }

            if constexpr (requires(T& v) {
                              v.payload.size();
                              v.payload[0];
                          }) {
                const std::size_t idx = seed % value.payload.size();
                value.payload[idx] ^= static_cast<std::uint8_t>(seed & 0xFFU);
            }

            if constexpr (requires(T& v) {
                              v.fixed.size();
                              v.fixed[0];
                          }) {
                const std::size_t idx = seed % value.fixed.size();
                value.fixed[idx] ^= static_cast<std::uint32_t>(seed & 0xFFFFFFFFULL);
            }

            if constexpr (requires(T& v) {
                              v.dynamic.empty();
                              v.dynamic[0];
                          }) {
                if (!value.dynamic.empty()) {
                    const std::size_t idx = seed % value.dynamic.size();
                    value.dynamic[idx] ^= static_cast<std::uint16_t>(seed & 0xFFFFU);
                }
            }

            if constexpr (requires(T& v) {
                              v.sidecar.empty();
                              v.sidecar[0];
                          }) {
                if (!value.sidecar.empty()) {
                    const std::size_t idx = seed % value.sidecar.size();
                    value.sidecar[idx] ^= static_cast<std::uint32_t>(seed & 0xFFFFFFFFULL);
                }
            }

            if constexpr (requires(T& v) {
                              v.title.empty();
                              v.title[0];
                          }) {
                if (!value.title.empty()) {
                    const std::size_t idx = seed % value.title.size();
                    value.title[idx] = static_cast<char>(value.title[idx] ^ 0x1);
                }
            }

            if constexpr (requires(T& v) {
                              v.tag.empty();
                              v.tag[0];
                          }) {
                if (!value.tag.empty()) {
                    const std::size_t idx = seed % value.tag.size();
                    value.tag[idx] = static_cast<char>(value.tag[idx] ^ 0x1);
                }
            }
        }

        template <typename T>
        [[nodiscard]] memory_stats_t estimate_vault_memory(std::uint64_t live_elements) {
            struct spot_shadow {
                std::atomic<std::uint64_t> reuse_map;
                std::atomic<void*> parent;
                std::uint8_t type;
                std::uint8_t index_in_parent;
            };

            struct branch_shadow final : public spot_shadow {
                std::atomic<void*> links[64];
                std::atomic_flag right_flags[64];
                std::atomic<std::uint8_t> right_results[16];
                std::atomic_flag left_flag;
                std::atomic<std::uint8_t> left_result;
                std::uint8_t depth;
            };

            struct crate_shadow final : public spot_shadow {
                void* data;
                std::atomic<std::uint64_t> alloc_map;
                std::atomic<std::uint8_t> slots_map[64];
            };

            const std::uint64_t slots = 64ULL;
            std::uint64_t crates = (live_elements + slots - 1ULL) / slots;
            if (crates == 0ULL) {
                crates = 1ULL;
            }

            std::uint64_t branches = 1ULL;
            std::uint64_t level_nodes = crates;
            while (level_nodes > slots) {
                level_nodes = (level_nodes + slots - 1ULL) / slots;
                branches += level_nodes;
            }

            memory_stats_t memory;
            memory.payload_bytes = live_elements * sizeof(T);
            memory.reserved_bytes =
                crates * sizeof(crate_shadow) +
                branches * sizeof(branch_shadow) +
                crates * slots * sizeof(T);
            memory.overhead_bytes =
                (memory.reserved_bytes > memory.payload_bytes)
                    ? (memory.reserved_bytes - memory.payload_bytes)
                    : 0ULL;
            return memory;
        }

        template <typename T, typename LockT>
        [[nodiscard]] memory_stats_t estimate_box_memory(const vector_lock_box_t<T, LockT>& box) {
            memory_stats_t memory;
            memory.payload_bytes =
                static_cast<std::uint64_t>(box.live_slots()) * sizeof(T);
            memory.reserved_bytes = box.estimate_reserved_bytes();
            memory.overhead_bytes =
                (memory.reserved_bytes > memory.payload_bytes)
                    ? (memory.reserved_bytes - memory.payload_bytes)
                    : 0ULL;
            return memory;
        }

        template <typename T, typename LockT>
        [[nodiscard]] memory_stats_t estimate_box_memory(const vector_full_erase_box_t<T, LockT>& box) {
            memory_stats_t memory;
            memory.payload_bytes =
                static_cast<std::uint64_t>(box.size_slots()) * sizeof(T);
            memory.reserved_bytes = box.estimate_reserved_bytes();
            memory.overhead_bytes =
                (memory.reserved_bytes > memory.payload_bytes)
                    ? (memory.reserved_bytes - memory.payload_bytes)
                    : 0ULL;
            return memory;
        }

        inline void append_matchup_tree(
            case_metrics_t& metrics,
            std::string_view title,
            const bench_result_t& vault_result,
            const bench_result_t& mutex_result,
            const bench_result_t& spin_result,
            const memory_stats_t* vault_mem = nullptr,
            const memory_stats_t* mutex_mem = nullptr,
            const memory_stats_t* spin_mem = nullptr) {
            std::array<const bench_result_t*, 3> ranked = {&vault_result, &mutex_result, &spin_result};
            std::sort(
                ranked.begin(),
                ranked.end(),
                [](const bench_result_t* left, const bench_result_t* right) {
                    return left->ns_per_op < right->ns_per_op;
                });

            const double speedup_mutex = (mutex_result.ns_per_op > 0.0)
                                             ? (mutex_result.ns_per_op / vault_result.ns_per_op)
                                             : 0.0;
            const double speedup_spin = (spin_result.ns_per_op > 0.0)
                                            ? (spin_result.ns_per_op / vault_result.ns_per_op)
                                            : 0.0;

            std::ostringstream out;
            out << title << '\n';
            out << "  winner: " << ranked.front()->implementation << '\n';
            out << "  implementations:\n";

            const auto append_impl = [&](const bench_result_t& result,
                                         const memory_stats_t* memory) {
                out << "    " << result.implementation << '\n';
                out << "      ns/op: " << format_double(result.ns_per_op, 3) << '\n';
                out << "      Mops/s: " << format_double(result.mops, 3) << '\n';
                out << "      ops: " << result.operations << '\n';
                out << "      time(ms): " << format_double(static_cast<double>(result.elapsed_ns) / 1'000'000.0, 3)
                    << '\n';
                if (memory) {
                    out << "      mem payload: " << format_bytes(memory->payload_bytes) << '\n';
                    out << "      mem reserved: " << format_bytes(memory->reserved_bytes) << '\n';
                    out << "      mem overhead: " << format_bytes(memory->overhead_bytes) << '\n';
                }
            };

            append_impl(vault_result, vault_mem);
            append_impl(mutex_result, mutex_mem);
            append_impl(spin_result, spin_mem);

            out << "  vault speedup:\n";
            out << "    vs mutex: " << format_double(speedup_mutex, 3) << "x\n";
            out << "    vs atomic_flag: " << format_double(speedup_spin, 3) << "x";

            metrics.add_note(out.str());
        }

        template <typename T>
        [[nodiscard]] bench_with_memory_t benchmark_push_vault(
            const std::string& impl_name,
            std::uint32_t workers,
            std::uint64_t operations_per_worker) {
            vault_adapter_t<T> adapter;
            const std::uint64_t total_ops = workers * operations_per_worker;

            bench_result_t perf = run_benchmark(
                impl_name,
                "push_back_bulk",
                total_ops,
                [&]() -> std::uint64_t {
                    std::vector<std::uint64_t> checksums(workers, 0U);
                    run_workers_synced(workers, [&](std::uint32_t worker_id) {
                        std::uint64_t local = 0U;
                        for (std::uint64_t iter = 0; iter < operations_per_worker; ++iter) {
                            const std::uint64_t seed =
                                (static_cast<std::uint64_t>(worker_id) << 40U) ^ iter;
                            const auto idx = adapter.push_back(make_seeded_value<T>(seed));
                            local ^= (idx + 0x9E3779B97F4A7C15ULL * (iter + 1U));
                        }
                        checksums[worker_id] = local;
                    });
                    return std::accumulate(checksums.begin(), checksums.end(), std::uint64_t(0));
                });

            bench_with_memory_t out;
            out.perf = std::move(perf);
            out.memory = estimate_vault_memory<T>(total_ops);
            return out;
        }

        template <typename T, typename BoxT>
        [[nodiscard]] bench_with_memory_t benchmark_push_box(
            const std::string& impl_name,
            std::uint32_t workers,
            std::uint64_t operations_per_worker) {
            BoxT box;
            const std::uint64_t total_ops = workers * operations_per_worker;

            bench_result_t perf = run_benchmark(
                impl_name,
                "push_back_bulk",
                total_ops,
                [&]() -> std::uint64_t {
                    std::vector<std::uint64_t> checksums(workers, 0U);
                    run_workers_synced(workers, [&](std::uint32_t worker_id) {
                        std::uint64_t local = 0U;
                        for (std::uint64_t iter = 0; iter < operations_per_worker; ++iter) {
                            const std::uint64_t seed =
                                (static_cast<std::uint64_t>(worker_id) << 40U) ^ iter;
                            const auto idx = box.push_back(make_seeded_value<T>(seed));
                            local ^= (idx + 0x9E3779B97F4A7C15ULL * (iter + 1U));
                        }
                        checksums[worker_id] = local;
                    });
                    return std::accumulate(checksums.begin(), checksums.end(), std::uint64_t(0));
                });

            bench_with_memory_t out;
            out.perf = std::move(perf);
            out.memory = estimate_box_memory(box);
            return out;
        }

        template <typename T, typename Adapter>
        [[nodiscard]] bench_result_t benchmark_read_random(
            const std::string& impl_name,
            const std::string& scenario,
            std::uint32_t workers,
            std::uint64_t operations_per_worker,
            std::size_t prefill) {
            Adapter adapter;
            for (std::size_t idx = 0; idx < prefill; ++idx) {
                adapter.push_back(make_seeded_value<T>(idx * 11U + 7U));
            }

            const std::uint64_t total_ops = workers * operations_per_worker;
            return run_benchmark(impl_name, scenario, total_ops, [&]() -> std::uint64_t {
                std::vector<std::uint64_t> checksums(workers, 0U);
                run_workers_synced(workers, [&](std::uint32_t worker_id) {
                    std::mt19937_64 rng(0xA4093822299F31D0ULL + worker_id);
                    std::uint64_t local = 0U;
                    T out{};
                    for (std::uint64_t iter = 0; iter < operations_per_worker; ++iter) {
                        const std::size_t idx = random_index(rng, prefill);
                        if (adapter.read(idx, out)) {
                            local ^= value_checksum(out);
                        }
                    }
                    checksums[worker_id] = local;
                });
                return std::accumulate(checksums.begin(), checksums.end(), std::uint64_t(0));
            });
        }

        template <typename T>
        [[nodiscard]] bench_result_t benchmark_erase_vault_unique(
            const std::string& impl_name,
            std::uint32_t workers,
            std::uint64_t operations_per_worker) {
            vault_adapter_t<T> adapter;
            const std::uint64_t total_ops = workers * operations_per_worker;

            for (std::uint64_t idx = 0; idx < total_ops; ++idx) {
                adapter.push_back(make_seeded_value<T>(idx + 1ULL));
            }

            std::vector<std::size_t> order(static_cast<std::size_t>(total_ops));
            std::iota(order.begin(), order.end(), std::size_t(0));
            std::mt19937_64 shuffler(0x9E3779B97F4A7C15ULL);
            std::shuffle(order.begin(), order.end(), shuffler);
            std::atomic<std::uint64_t> cursor{0ULL};

            return run_benchmark(impl_name, "erase(full-vector-compare)", total_ops, [&]() -> std::uint64_t {
                std::vector<std::uint64_t> checksums(workers, 0U);
                run_workers_synced(workers, [&](std::uint32_t worker_id) {
                    std::uint64_t local = 0U;
                    while (true) {
                        const std::uint64_t pos = cursor.fetch_add(1ULL, std::memory_order_relaxed);
                        if (pos >= total_ops) {
                            break;
                        }
                        const std::size_t idx = order[static_cast<std::size_t>(pos)];
                        local += adapter.erase(idx) ? 1ULL : 0ULL;
                    }
                    checksums[worker_id] = local;
                });
                return std::accumulate(checksums.begin(), checksums.end(), std::uint64_t(0));
            });
        }

        template <typename T, typename BoxT>
        [[nodiscard]] bench_result_t benchmark_erase_box_full(
            const std::string& impl_name,
            std::uint32_t workers,
            std::uint64_t operations_per_worker) {
            BoxT box;
            const std::uint64_t total_ops = workers * operations_per_worker;

            for (std::uint64_t idx = 0; idx < total_ops; ++idx) {
                box.push_back(make_seeded_value<T>(idx + 1ULL));
            }

            return run_benchmark(impl_name, "erase(full-vector-compare)", total_ops, [&]() -> std::uint64_t {
                std::vector<std::uint64_t> checksums(workers, 0U);
                run_workers_synced(workers, [&](std::uint32_t worker_id) {
                    std::mt19937_64 rng(0xE7037ED1A0B428DBULL + worker_id);
                    std::uint64_t local = 0U;
                    for (std::uint64_t iter = 0; iter < operations_per_worker; ++iter) {
                        local += box.erase_random(rng()) ? 1ULL : 0ULL;
                    }
                    checksums[worker_id] = local;
                });
                return std::accumulate(checksums.begin(), checksums.end(), std::uint64_t(0));
            });
        }

        template <typename T>
        [[nodiscard]] bench_result_t benchmark_emplace_vault_reuse(
            const std::string& impl_name,
            std::uint32_t workers,
            std::uint64_t operations_per_worker) {
            vault_adapter_t<T> adapter;
            const std::uint64_t total_ops = workers * operations_per_worker;
            const std::size_t prefill = static_cast<std::size_t>(total_ops + 4096ULL);

            for (std::size_t idx = 0; idx < prefill; ++idx) {
                adapter.push_back(make_seeded_value<T>(idx + 3U));
            }
            for (std::size_t idx = 0; idx < prefill; idx += 2U) {
                (void)adapter.erase(idx);
            }

            return run_benchmark(impl_name, "emplace_reuse", total_ops, [&]() -> std::uint64_t {
                std::vector<std::uint64_t> checksums(workers, 0U);
                run_workers_synced(workers, [&](std::uint32_t worker_id) {
                    std::uint64_t local = 0U;
                    for (std::uint64_t iter = 0; iter < operations_per_worker; ++iter) {
                        const std::uint64_t seed =
                            (static_cast<std::uint64_t>(worker_id) << 36U) ^ (iter * 5ULL);
                        const auto idx = adapter.emplace(make_seeded_value<T>(seed));
                        local ^= static_cast<std::uint64_t>(idx);
                    }
                    checksums[worker_id] = local;
                });
                return std::accumulate(checksums.begin(), checksums.end(), std::uint64_t(0));
            });
        }

        template <typename T, typename BoxT>
        [[nodiscard]] bench_result_t benchmark_emplace_box_reuse(
            const std::string& impl_name,
            std::uint32_t workers,
            std::uint64_t operations_per_worker) {
            BoxT box;
            const std::uint64_t total_ops = workers * operations_per_worker;
            const std::size_t prefill = static_cast<std::size_t>(total_ops + 4096ULL);

            for (std::size_t idx = 0; idx < prefill; ++idx) {
                box.push_back(make_seeded_value<T>(idx + 3U));
            }
            for (std::size_t idx = 0; idx < prefill; idx += 2U) {
                (void)box.erase(idx);
            }

            return run_benchmark(impl_name, "emplace_reuse", total_ops, [&]() -> std::uint64_t {
                std::vector<std::uint64_t> checksums(workers, 0U);
                run_workers_synced(workers, [&](std::uint32_t worker_id) {
                    std::uint64_t local = 0U;
                    for (std::uint64_t iter = 0; iter < operations_per_worker; ++iter) {
                        const std::uint64_t seed =
                            (static_cast<std::uint64_t>(worker_id) << 36U) ^ (iter * 5ULL);
                        const auto idx = box.emplace(make_seeded_value<T>(seed));
                        local ^= static_cast<std::uint64_t>(idx);
                    }
                    checksums[worker_id] = local;
                });
                return std::accumulate(checksums.begin(), checksums.end(), std::uint64_t(0));
            });
        }

        template <typename T, typename BoxT>
        [[nodiscard]] bench_result_t benchmark_overwrite_box(
            const std::string& impl_name,
            std::uint32_t workers,
            std::uint64_t operations_per_worker) {
            BoxT box;
            const std::uint64_t total_ops = workers * operations_per_worker;
            const std::size_t prefill = static_cast<std::size_t>(total_ops + 4096ULL);

            for (std::size_t idx = 0; idx < prefill; ++idx) {
                box.push_back(make_seeded_value<T>(idx + 5U));
            }

            return run_benchmark(impl_name, "overwrite(existing-slot)", total_ops, [&]() -> std::uint64_t {
                std::vector<std::uint64_t> checksums(workers, 0U);
                run_workers_synced(workers, [&](std::uint32_t worker_id) {
                    std::mt19937_64 rng(0x082EFA98EC4E6C89ULL + worker_id);
                    std::uint64_t local = 0U;
                    for (std::uint64_t iter = 0; iter < operations_per_worker; ++iter) {
                        const std::size_t idx = random_index(rng, prefill);
                        const bool ok = box.write(idx, [&](T& value) {
                            mutate_seeded_value(value, rng());
                        });
                        local += ok ? 1ULL : 0ULL;
                    }
                    checksums[worker_id] = local;
                });
                return std::accumulate(checksums.begin(), checksums.end(), std::uint64_t(0));
            });
        }

        template <typename Adapter>
        [[nodiscard]] bench_result_t benchmark_mixed_fair(
            const std::string& impl_name,
            std::uint32_t workers,
            std::uint64_t operations_per_worker) {
            using value_t = typename Adapter::value_type;
            Adapter adapter;

            const std::size_t initial = workers * 2048U;
            for (std::size_t idx = 0; idx < initial; ++idx) {
                adapter.push_back(make_seeded_value<value_t>(idx + 1U));
            }
            std::atomic<std::size_t> frontier{initial};

            const std::uint64_t total_ops = workers * operations_per_worker;
            return run_benchmark(impl_name, "mixed(all-ops,fair)", total_ops, [&]() -> std::uint64_t {
                std::vector<std::uint64_t> checksums(workers, 0U);

                run_workers_synced(workers, [&](std::uint32_t worker_id) {
                    std::mt19937_64 rng(0xD1310BA698DFB5ACULL + worker_id * 17U);
                    std::uint64_t local = 0U;

                    for (std::uint64_t iter = 0; iter < operations_per_worker; ++iter) {
                        const std::uint32_t op = static_cast<std::uint32_t>(rng() % 5U);
                        const std::size_t snapshot = frontier.load(std::memory_order_relaxed);
                        const std::size_t idx = random_index(rng, snapshot + 64U);

                        if (op == 0U) {
                            const auto new_idx = adapter.push_back(make_seeded_value<value_t>(rng()));
                            update_frontier(frontier, new_idx + 1U);
                            local ^= static_cast<std::uint64_t>(new_idx);
                            continue;
                        }

                        if (op == 1U) {
                            const auto new_idx = adapter.emplace(make_seeded_value<value_t>(rng() ^ 0x12345ULL));
                            update_frontier(frontier, new_idx + 1U);
                            local += static_cast<std::uint64_t>(new_idx);
                            continue;
                        }

                        if (op == 2U) {
                            local += adapter.erase(idx) ? 1ULL : 0ULL;
                            continue;
                        }

                        if (op == 3U) {
                            value_t out{};
                            if (adapter.read(idx, out)) {
                                local ^= value_checksum(out);
                            }
                            continue;
                        }

                        const bool ok = adapter.write(idx, [&](value_t& value) {
                            mutate_seeded_value(value, rng());
                        });
                        local += ok ? 3ULL : 0ULL;
                    }

                    checksums[worker_id] = local;
                });

                return std::accumulate(checksums.begin(), checksums.end(), std::uint64_t(0));
            });
        }

        template <typename T>
        void run_push_profile(
            case_metrics_t& metrics,
            const runtime_limits_t& limits,
            const run_config_t& config,
            std::uint32_t workers,
            std::string_view label,
            std::uint64_t per_worker_light,
            std::uint64_t per_worker_heavy) {
            const std::uint64_t desired = config.run_heavy ? per_worker_heavy : per_worker_light;
            const std::uint64_t per_worker = cap_per_worker_by_memory<T>(limits, workers, desired);

            const bench_with_memory_t vault_result =
                benchmark_push_vault<T>(std::string("vault<") + std::string(label) + ">", workers, per_worker);
            const bench_with_memory_t mutex_result =
                benchmark_push_box<T, vector_mutex_box_t<T>>(
                    std::string("vector<") + std::string(label) + ">+mutex",
                    workers,
                    per_worker);
            const bench_with_memory_t spin_result =
                benchmark_push_box<T, vector_spin_box_t<T>>(
                    std::string("vector<") + std::string(label) + ">+atomic_flag",
                    workers,
                    per_worker);

            std::ostringstream title;
            title << "profile=" << label
                  << " | push_back_bulk"
                  << " | sizeof=" << sizeof(T)
                  << " B | workers=" << workers
                  << " | ops/worker=" << per_worker;

            append_matchup_tree(
                metrics,
                title.str(),
                vault_result.perf,
                mutex_result.perf,
                spin_result.perf,
                &vault_result.memory,
                &mutex_result.memory,
                &spin_result.memory);

            metrics.operations +=
                vault_result.perf.operations + mutex_result.perf.operations + spin_result.perf.operations;
            ++metrics.checks;
        }

        struct reuse_memory_snapshot_t final {
            std::string phase;
            std::uint64_t frontier_slots = 0ULL;
            std::uint64_t live_slots = 0ULL;
            std::uint64_t free_slots = 0ULL;
            std::uint64_t created_crates = 0ULL;
            std::uint64_t non_empty_crates = 0ULL;
            std::uint64_t allocated_data_bytes = 0ULL;
            memory_stats_t memory{};
            double live_density = 0.0;
            double crate_fill_density = 0.0;
        };

        template <typename T>
        [[nodiscard]] memory_stats_t estimate_vault_memory_layout(
            std::uint64_t frontier_slots,
            std::uint64_t live_slots,
            std::uint64_t non_empty_crates) {
            struct spot_shadow {
                std::atomic<std::uint64_t> reuse_map;
                std::atomic<void*> parent;
                std::uint8_t type;
                std::uint8_t index_in_parent;
            };

            struct branch_shadow final : public spot_shadow {
                std::atomic<void*> links[64];
                std::uint8_t depth;
                std::atomic_flag right_flags[64];
                std::atomic<std::uint8_t> right_results[16];
                std::atomic_flag left_flag;
                std::atomic<std::uint8_t> left_result;
            };

            struct crate_shadow final : public spot_shadow {
                std::atomic<std::uint8_t> slots_map[64];
                std::atomic<void*> data;
                std::atomic<std::uint64_t> alloc_map;
                std::atomic_flag realloc_flag;
                std::atomic<std::uint8_t> realloc_result;
            };

            constexpr std::uint64_t slots = 64ULL;

            std::uint64_t created_crates = (frontier_slots + slots - 1ULL) / slots;
            if (created_crates == 0ULL) {
                created_crates = 1ULL;
            }
            if (non_empty_crates > created_crates) {
                non_empty_crates = created_crates;
            }

            std::uint64_t branches = 1ULL;
            std::uint64_t level_nodes = created_crates;
            while (level_nodes > slots) {
                level_nodes = (level_nodes + slots - 1ULL) / slots;
                branches += level_nodes;
            }

            memory_stats_t memory;
            memory.payload_bytes = live_slots * sizeof(T);
            memory.reserved_bytes =
                created_crates * sizeof(crate_shadow) +
                branches * sizeof(branch_shadow) +
                non_empty_crates * slots * sizeof(T);
            memory.overhead_bytes =
                (memory.reserved_bytes > memory.payload_bytes)
                    ? (memory.reserved_bytes - memory.payload_bytes)
                    : 0ULL;
            return memory;
        }

        template <typename T>
        [[nodiscard]] reuse_memory_snapshot_t capture_reuse_snapshot(
            std::string phase,
            const std::vector<std::uint8_t>& live,
            std::size_t frontier,
            std::size_t live_count) {
            constexpr std::size_t slots = 64U;

            reuse_memory_snapshot_t snapshot;
            snapshot.phase = std::move(phase);
            snapshot.frontier_slots = static_cast<std::uint64_t>(frontier);
            snapshot.live_slots = static_cast<std::uint64_t>(live_count);
            snapshot.free_slots = snapshot.frontier_slots - snapshot.live_slots;
            snapshot.created_crates =
                (snapshot.frontier_slots == 0ULL)
                    ? 1ULL
                    : ((snapshot.frontier_slots + slots - 1ULL) / slots);

            std::uint64_t non_empty_crates = 0ULL;
            for (std::size_t crate = 0; crate < snapshot.created_crates; ++crate) {
                const std::size_t begin = crate * slots;
                const std::size_t end = std::min(frontier, begin + slots);
                bool has_live = false;
                for (std::size_t idx = begin; idx < end; ++idx) {
                    if (idx < live.size() && live[idx] != 0U) {
                        has_live = true;
                        break;
                    }
                }
                if (has_live) {
                    ++non_empty_crates;
                }
            }

            snapshot.non_empty_crates = non_empty_crates;
            snapshot.allocated_data_bytes =
                snapshot.non_empty_crates * static_cast<std::uint64_t>(slots) * sizeof(T);
            snapshot.memory = estimate_vault_memory_layout<T>(
                snapshot.frontier_slots,
                snapshot.live_slots,
                snapshot.non_empty_crates);

            snapshot.live_density =
                (snapshot.frontier_slots == 0ULL)
                    ? 0.0
                    : static_cast<double>(snapshot.live_slots) /
                          static_cast<double>(snapshot.frontier_slots);

            const std::uint64_t non_empty_capacity =
                snapshot.non_empty_crates * static_cast<std::uint64_t>(slots);
            snapshot.crate_fill_density =
                (non_empty_capacity == 0ULL)
                    ? 0.0
                    : static_cast<double>(snapshot.live_slots) /
                          static_cast<double>(non_empty_capacity);
            return snapshot;
        }

        [[nodiscard]] std::string make_hist_bar(
            std::uint64_t value,
            std::uint64_t max_value,
            std::size_t width,
            char fill_char) {
            if (width == 0U) {
                return {};
            }

            if (max_value == 0ULL) {
                max_value = 1ULL;
            }

            std::size_t filled = static_cast<std::size_t>(
                (static_cast<long double>(value) * static_cast<long double>(width)) /
                static_cast<long double>(max_value));

            if (value > 0ULL && filled == 0U) {
                filled = 1U;
            }
            if (filled > width) {
                filled = width;
            }

            std::string bar(width, '.');
            for (std::size_t idx = 0; idx < filled; ++idx) {
                bar[idx] = fill_char;
            }
            return bar;
        }

        inline void append_memory_dynamics_histogram(
            case_metrics_t& metrics,
            const std::vector<reuse_memory_snapshot_t>& snapshots) {
            if (snapshots.empty()) {
                return;
            }

            std::uint64_t max_reserved = 1ULL;
            std::uint64_t max_payload = 1ULL;
            std::uint64_t max_data = 1ULL;
            for (const reuse_memory_snapshot_t& snapshot : snapshots) {
                max_reserved = std::max(max_reserved, snapshot.memory.reserved_bytes);
                max_payload = std::max(max_payload, snapshot.memory.payload_bytes);
                max_data = std::max(max_data, snapshot.allocated_data_bytes);
            }

            std::ostringstream out;
            out << "memory dynamics histogram (bootstrap -> churn -> reclaim)\n";
            for (const reuse_memory_snapshot_t& snapshot : snapshots) {
                out << "phase=" << snapshot.phase
                    << " | frontier=" << snapshot.frontier_slots
                    << " | live=" << snapshot.live_slots
                    << " | free=" << snapshot.free_slots
                    << " | crates=" << snapshot.non_empty_crates << "/" << snapshot.created_crates
                    << " | live_density=" << format_double(snapshot.live_density, 3)
                    << " | crate_fill=" << format_double(snapshot.crate_fill_density, 3)
                    << "\n";

                out << "  reserved |"
                    << make_hist_bar(snapshot.memory.reserved_bytes, max_reserved, 30U, '#')
                    << "| " << format_bytes(snapshot.memory.reserved_bytes) << "\n";

                out << "  payload  |"
                    << make_hist_bar(snapshot.memory.payload_bytes, max_payload, 30U, '=')
                    << "| " << format_bytes(snapshot.memory.payload_bytes) << "\n";

                out << "  data_blk |"
                    << make_hist_bar(snapshot.allocated_data_bytes, max_data, 30U, '+')
                    << "| " << format_bytes(snapshot.allocated_data_bytes) << "\n";
            }

            metrics.add_note(out.str());
        }

    }  // namespace

    void register_benchmark_tests(runner_t& runner) {
        runner.run_case("bench/push_back bulk: throughput + memory", [&](case_metrics_t& metrics) {
            const std::uint32_t workers = runner.limits().worker_threads;

            run_push_profile<int>(metrics, runner.limits(), runner.config(), workers, "int", 500000ULL, 1800000ULL);
            run_push_profile<blob_32kb_t>(metrics, runner.limits(), runner.config(), workers, "blob_32kb_t", 64ULL, 256ULL);

            metrics.add_note("push_back_bulk scenario: equal operation volume per worker, synchronized start, throughput, and payload/reserved/overhead memory model.");
        });

        runner.run_case("bench/delete+read+write: fair pairs", [&](case_metrics_t& metrics) {
            const std::uint32_t workers = runner.limits().worker_threads;
            const std::uint64_t base_ops = runner.config().run_heavy ? 120000ULL : 24000ULL;
            const std::uint64_t rw_per_worker = cap_per_worker_by_memory<int>(runner.limits(), workers, base_ops);
            const std::uint64_t erase_per_worker =
                cap_per_worker_for_full_erase(runner.limits(), runner.config().run_heavy, workers);

            const bench_result_t erase_vault =
                benchmark_erase_vault_unique<int>("vault<int>", workers, erase_per_worker);
            const bench_result_t erase_mutex =
                benchmark_erase_box_full<int, vector_mutex_full_erase_box_t<int>>(
                    "vector<int>.erase(begin+idx)+mutex",
                    workers,
                    erase_per_worker);
            const bench_result_t erase_spin =
                benchmark_erase_box_full<int, vector_spin_full_erase_box_t<int>>(
                    "vector<int>.erase(begin+idx)+atomic_flag",
                    workers,
                    erase_per_worker);

            append_matchup_tree(
                metrics,
                "erase: vault::erase vs full vector::erase(begin+idx)",
                erase_vault,
                erase_mutex,
                erase_spin);
            metrics.operations += erase_vault.operations + erase_mutex.operations + erase_spin.operations;
            ++metrics.checks;

            const std::size_t read_prefill = static_cast<std::size_t>(workers * rw_per_worker / 2ULL + 8192ULL);
            const bench_result_t read_vault =
                benchmark_read_random<int, vault_adapter_t<int>>(
                    "vault<int>",
                    "read(random)",
                    workers,
                    rw_per_worker,
                    read_prefill);
            const bench_result_t read_mutex =
                benchmark_read_random<int, vector_mutex_box_t<int>>(
                    "vector<int>+mutex",
                    "read(random)",
                    workers,
                    rw_per_worker,
                    read_prefill);
            const bench_result_t read_spin =
                benchmark_read_random<int, vector_spin_box_t<int>>(
                    "vector<int>+atomic_flag",
                    "read(random)",
                    workers,
                    rw_per_worker,
                    read_prefill);

            append_matchup_tree(metrics, "read: random read with identical prefill", read_vault, read_mutex, read_spin);
            metrics.operations += read_vault.operations + read_mutex.operations + read_spin.operations;
            ++metrics.checks;

            const bench_result_t write_vault =
                benchmark_emplace_vault_reuse<int>("vault<int>.emplace(reuse)", workers, rw_per_worker);
            const bench_result_t write_mutex =
                benchmark_emplace_box_reuse<int, vector_mutex_box_t<int>>(
                    "vector<int>.emplace(reuse)+mutex",
                    workers,
                    rw_per_worker);
            const bench_result_t write_spin =
                benchmark_emplace_box_reuse<int, vector_spin_box_t<int>>(
                    "vector<int>.emplace(reuse)+atomic_flag",
                    workers,
                    rw_per_worker);

            append_matchup_tree(
                metrics,
                "write: emplace(reuse) parity for vault and vector",
                write_vault,
                write_mutex,
                write_spin);
            metrics.operations += write_vault.operations + write_mutex.operations + write_spin.operations;
            ++metrics.checks;

            metrics.add_note("All pairs use the same worker_count and synchronized worker start.");
            metrics.add_note("The erase pair uses a dedicated cap because full vector::erase(begin+idx) is O(n^2) at large n; comparison remains fair since erase volume is equal across implementations.");
        });

        runner.run_case("bench/mixed: equal operation volume", [&](case_metrics_t& metrics) {
            const std::uint32_t workers = runner.limits().worker_threads;
            const std::uint64_t desired = runner.config().run_heavy ? 12000ULL : 3500ULL;
            const std::uint64_t per_worker =
                cap_per_worker_by_memory<complex_record_t>(runner.limits(), workers, desired);

            const bench_result_t vault_result =
                benchmark_mixed_fair<vault_adapter_t<complex_record_t>>(
                    "vault<complex_record_t>",
                    workers,
                    per_worker);
            const bench_result_t mutex_result =
                benchmark_mixed_fair<vector_mutex_box_t<complex_record_t>>(
                    "vector<complex_record_t>+mutex",
                    workers,
                    per_worker);
            const bench_result_t spin_result =
                benchmark_mixed_fair<vector_spin_box_t<complex_record_t>>(
                    "vector<complex_record_t>+atomic_flag",
                    workers,
                    per_worker);

            append_matchup_tree(
                metrics,
                "mixed(all-ops): push/emplace/erase/read/write with identical RNG profile and volume",
                vault_result,
                mutex_result,
                spin_result);

            metrics.operations += vault_result.operations + mutex_result.operations + spin_result.operations;
            ++metrics.checks;
            metrics.add_note("Mixed case is intentionally equivalent: same RNG seeds per worker_id, same operation mix, and same step count.");
        });

        runner.run_case("bench/vault: memory dynamics and reuse efficiency", [&](case_metrics_t& metrics) {
            using value_t = blob_4kb_t;
            using adapter_t = vault_adapter_t<value_t>;

            adapter_t adapter;
            constexpr std::size_t crate_slots = 64U;

            const std::size_t initial_crates = profile_value<std::size_t>(
                runner.config(),
                72U,
                224U,
                4U,
                24U);
            const std::size_t initial_slots = initial_crates * crate_slots;
            const std::size_t churn_iters = profile_value<std::size_t>(
                runner.config(),
                12000U,
                70000U,
                8U,
                2000U);

            std::vector<std::uint8_t> live(initial_slots, 0U);
            std::size_t frontier = 0U;
            std::size_t live_count = 0U;

            std::uint64_t operations_done = 0ULL;
            std::uint64_t emplace_total = 0ULL;
            std::uint64_t reuse_hits = 0ULL;
            std::uint64_t fallback_hits = 0ULL;
            std::uint64_t unexpected_fallback_hits = 0ULL;
            std::uint64_t overwrite_hits = 0ULL;
            std::uint64_t erase_live_hits = 0ULL;

            std::vector<reuse_memory_snapshot_t> snapshots;
            snapshots.reserve(8U);

            const auto take_snapshot = [&](std::string phase) {
                snapshots.push_back(capture_reuse_snapshot<value_t>(
                    std::move(phase),
                    live,
                    frontier,
                    live_count));
            };

            for (std::size_t idx = 0; idx < initial_slots; ++idx) {
                const std::size_t inserted = adapter.push_back(make_seeded_value<value_t>(idx + 1U));
                ++operations_done;
                expect_equal(metrics, inserted, idx, "memory-dynamics bootstrap push_back must be sequential");
                live[idx] = 1U;
            }
            frontier = initial_slots;
            live_count = initial_slots;
            take_snapshot("bootstrap");

            for (std::size_t crate = 1U; crate < initial_crates; crate += 3U) {
                const std::size_t begin = crate * crate_slots;
                const std::size_t end = std::min(frontier, begin + crate_slots);
                for (std::size_t idx = begin; idx < end; ++idx) {
                    const bool erased = adapter.erase(idx);
                    ++operations_done;
                    expect_true(metrics, erased, "memory-dynamics full-wave erase must succeed");
                    if (live[idx] != 0U) {
                        live[idx] = 0U;
                        --live_count;
                        ++erase_live_hits;
                    }
                }
            }
            take_snapshot("erase_full_wave");

            for (std::size_t idx = 0; idx < frontier; idx += 5U) {
                if (((idx / crate_slots) % 4U) != 0U) {
                    continue;
                }
                const bool erased = adapter.erase(idx);
                ++operations_done;
                expect_true(metrics, erased, "memory-dynamics partial-wave erase must succeed");
                if (live[idx] != 0U) {
                    live[idx] = 0U;
                    --live_count;
                    ++erase_live_hits;
                }
            }
            take_snapshot("erase_partial_wave");

            const auto do_emplace = [&](std::uint64_t seed) {
                const std::size_t frontier_before = frontier;
                const std::size_t free_before = frontier_before - live_count;

                const std::size_t idx = adapter.emplace(make_seeded_value<value_t>(seed));
                ++operations_done;
                ++emplace_total;
                expect_true(metrics, idx != adapter_t::invalid_index, "memory-dynamics emplace returned invalid_index");

                if (idx >= live.size()) {
                    live.resize(idx + 1U, 0U);
                }

                if (idx >= frontier_before) {
                    ++fallback_hits;
                    frontier = idx + 1U;
                    if (free_before > 0U) {
                        ++unexpected_fallback_hits;
                    }
                } else {
                    ++reuse_hits;
                    if (live[idx] != 0U) {
                        ++overwrite_hits;
                    }
                }

                if (live[idx] == 0U) {
                    live[idx] = 1U;
                    ++live_count;
                }

                return idx;
            };

            const std::size_t refill_ops = frontier - live_count;
            const bench_result_t refill_perf = run_benchmark(
                "vault<blob_4kb_t>",
                "refill_after_mass_erase",
                static_cast<std::uint64_t>(refill_ops),
                [&]() -> std::uint64_t {
                    std::uint64_t checksum = 0ULL;
                    for (std::size_t iter = 0; iter < refill_ops; ++iter) {
                        checksum ^= do_emplace(0xA5000000ULL + iter);
                    }
                    return checksum;
                });
            take_snapshot("refill_all_free");

            const std::size_t crates_after_refill =
                (frontier == 0U) ? 0U : ((frontier + crate_slots - 1U) / crate_slots);
            for (std::size_t crate = 0; crate < crates_after_refill; crate += 4U) {
                const std::size_t begin = crate * crate_slots;
                const std::size_t end = std::min(frontier, begin + crate_slots);
                for (std::size_t idx = begin; idx < end; ++idx) {
                    const bool erased = adapter.erase(idx);
                    ++operations_done;
                    expect_true(metrics, erased, "memory-dynamics reclaim-wave erase must succeed");
                    if (idx < live.size() && live[idx] != 0U) {
                        live[idx] = 0U;
                        --live_count;
                        ++erase_live_hits;
                    }
                }
            }
            take_snapshot("reclaim_wave_2");

            std::mt19937_64 churn_rng(0xE7037ED1A0B428DBULL);
            const bench_result_t churn_perf = run_benchmark(
                "vault<blob_4kb_t>",
                "steady_erase_emplace_churn",
                static_cast<std::uint64_t>(churn_iters),
                [&]() -> std::uint64_t {
                    std::uint64_t checksum = 0ULL;
                    for (std::size_t iter = 0; iter < churn_iters; ++iter) {
                        const std::uint32_t op = static_cast<std::uint32_t>(churn_rng() % 100U);

                        if (op < 48U && frontier > 0U) {
                            const std::size_t idx = churn_rng() % frontier;
                            const bool erased = adapter.erase(idx);
                            ++operations_done;
                            if (idx < live.size() && live[idx] != 0U) {
                                expect_true(metrics, erased, "memory-dynamics churn erase on live slot must succeed");
                                live[idx] = 0U;
                                --live_count;
                                ++erase_live_hits;
                                checksum ^= (idx + 1U);
                            }
                            continue;
                        }

                        checksum ^= do_emplace((churn_rng() ^ (static_cast<std::uint64_t>(iter) << 17U)) & 0x7FFFFFFFFFFFFFFFULL);
                    }
                    return checksum;
                });
            take_snapshot("steady_churn");

            expect_true(metrics, emplace_total > 0ULL, "memory-dynamics: expected at least one emplace");
            expect_true(metrics, reuse_hits > 0ULL, "memory-dynamics: expected reuse of freed slots");
            expect_equal(metrics, overwrite_hits, std::uint64_t(0), "memory-dynamics: emplace must not hit an already occupied slot");

            const double reuse_density =
                static_cast<double>(reuse_hits) /
                static_cast<double>(std::max<std::uint64_t>(1ULL, emplace_total));
            const double fallback_ratio =
                static_cast<double>(fallback_hits) /
                static_cast<double>(std::max<std::uint64_t>(1ULL, emplace_total));
            const double unexpected_fallback_ratio =
                static_cast<double>(unexpected_fallback_hits) /
                static_cast<double>(std::max<std::uint64_t>(1ULL, emplace_total));

            metrics.operations += operations_done;
            ++metrics.checks;

            std::ostringstream summary;
            summary << "reuse metrics: emplace_total=" << emplace_total
                    << ", reuse_hits=" << reuse_hits
                    << ", fallback_hits=" << fallback_hits
                    << ", unexpected_fallback=" << unexpected_fallback_hits
                    << ", erase_live_hits=" << erase_live_hits
                    << ", reuse_density=" << format_double(reuse_density, 4)
                    << ", fallback_ratio=" << format_double(fallback_ratio, 4)
                    << ", unexpected_fallback_ratio=" << format_double(unexpected_fallback_ratio, 6);
            metrics.add_note(summary.str());

            std::ostringstream perf;
            perf << "perf refill: ns/op=" << format_double(refill_perf.ns_per_op, 3)
                 << ", mops=" << format_double(refill_perf.mops, 3)
                 << " | perf churn: ns/op=" << format_double(churn_perf.ns_per_op, 3)
                 << ", mops=" << format_double(churn_perf.mops, 3);
            metrics.add_note(perf.str());

            append_memory_dynamics_histogram(metrics, snapshots);
            metrics.add_note("This case shows memory dynamics after bootstrap, erase waves, refill, and repeated whole-crate reclaim.");
        });

        runner.run_case("bench/structs: size and layout sweep (multi-thread)", [&](case_metrics_t& metrics) {
            const std::uint32_t workers = runner.limits().worker_threads;

            run_push_profile<blob_4kb_t>(metrics, runner.limits(), runner.config(), workers, "blob_4kb_t", 256ULL, 1024ULL);
            run_push_profile<blob_8kb_t>(metrics, runner.limits(), runner.config(), workers, "blob_8kb_t", 160ULL, 640ULL);
            run_push_profile<blob_16kb_t>(metrics, runner.limits(), runner.config(), workers, "blob_16kb_t", 96ULL, 384ULL);
            run_push_profile<blob_32kb_t>(metrics, runner.limits(), runner.config(), workers, "blob_32kb_t", 64ULL, 256ULL);
            run_push_profile<blob_64kb_t>(metrics, runner.limits(), runner.config(), workers, "blob_64kb_t", 32ULL, 128ULL);
            run_push_profile<blob_128kb_t>(metrics, runner.limits(), runner.config(), workers, "blob_128kb_t", 16ULL, 72ULL);
            run_push_profile<blob_1mb_t>(metrics, runner.limits(), runner.config(), workers, "blob_1mb_t", 3ULL, 12ULL);

            run_push_profile<packed_skewed_4kb_t>(metrics, runner.limits(), runner.config(), workers, "packed_skewed_4kb_t", 256ULL, 1024ULL);
            run_push_profile<packed_skewed_16kb_t>(metrics, runner.limits(), runner.config(), workers, "packed_skewed_16kb_t", 96ULL, 384ULL);

            run_push_profile<non_trivial_blob_8kb_t>(metrics, runner.limits(), runner.config(), workers, "non_trivial_blob_8kb_t", 80ULL, 256ULL);
            run_push_profile<non_trivial_blob_32kb_t>(metrics, runner.limits(), runner.config(), workers, "non_trivial_blob_32kb_t", 32ULL, 96ULL);

            metrics.add_note("Sweep covers 4/8/16/32/64/128 KiB and 1 MiB, including packed and non-trivial destructible structures.");
        });
    }

}  // namespace thort::tests
