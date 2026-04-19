#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <include/thort/vault.hpp>
#include <random>
#include <sstream>
#include <tests/test_support.hpp>
#include <tests/test_types.hpp>
#include <utility>
#include <vector>

namespace thort::tests {

    namespace {

        using int_vault_t = thort::vault<int>;
        using complex_vault_t = thort::vault<complex_record_t>;

        enum class operation_t : std::uint8_t {
            push_back = 0,
            emplace = 1,
            erase = 2,
            read = 3,
            write = 4,
        };

        void ensure_state_capacity(
            std::size_t idx,
            std::vector<int>& values,
            std::vector<std::uint8_t>& exists,
            std::vector<std::uint8_t>& live) {
            if (idx >= values.size()) {
                const std::size_t next_size = idx + 1U;
                values.resize(next_size, 0);
                exists.resize(next_size, 0U);
                live.resize(next_size, 0U);
            }
        }

        [[nodiscard]] std::size_t random_index(std::mt19937_64& rng, std::size_t span) {
            if (span == 0U) {
                return 0U;
            }
            return rng() % span;
        }

        [[nodiscard]] std::size_t pick_flagged_index(
            const std::vector<std::uint8_t>& flags,
            std::mt19937_64& rng) {
            if (flags.empty()) {
                return int_vault_t::invalid_index;
            }

            for (std::size_t attempt = 0; attempt < 32U; ++attempt) {
                const std::size_t idx = random_index(rng, flags.size());
                if (flags[idx] != 0U) {
                    return idx;
                }
            }

            for (std::size_t idx = 0; idx < flags.size(); ++idx) {
                if (flags[idx] != 0U) {
                    return idx;
                }
            }

            return int_vault_t::invalid_index;
        }

        void execute_operation(
            int_vault_t& vault,
            std::size_t index_base,
            operation_t operation,
            std::vector<int>& values,
            std::vector<std::uint8_t>& exists,
            std::vector<std::uint8_t>& live,
            std::mt19937_64& rng,
            case_metrics_t& metrics) {
            const int_vault_t& read_vault = vault;
            const auto to_physical = [index_base](std::size_t logical_index) noexcept {
                return index_base + logical_index;
            };

            if (operation == operation_t::push_back) {
                const int value = static_cast<int>(rng() & 0x7FFFFFFFU);
                const std::size_t idx = vault.push_back(value);
                ++metrics.operations;
                expect_true(metrics, idx != int_vault_t::invalid_index, "push_back вернул invalid_index");
                expect_true(metrics, idx >= index_base, "push_back вернул индекс ниже base");

                const std::size_t logical_idx = idx - index_base;
                ensure_state_capacity(logical_idx, values, exists, live);
                values[logical_idx] = value;
                exists[logical_idx] = 1U;
                live[logical_idx] = 1U;
                return;
            }

            if (operation == operation_t::emplace) {
                const int value = static_cast<int>((rng() ^ 0xA5A5A5A5ULL) & 0x7FFFFFFFU);
                const std::size_t idx = vault.emplace(value);
                ++metrics.operations;
                expect_true(metrics, idx != int_vault_t::invalid_index, "emplace вернул invalid_index");
                expect_true(metrics, idx >= index_base, "emplace вернул индекс ниже base");

                const std::size_t logical_idx = idx - index_base;
                ensure_state_capacity(logical_idx, values, exists, live);
                values[logical_idx] = value;
                exists[logical_idx] = 1U;
                live[logical_idx] = 1U;
                return;
            }

            if (operation == operation_t::erase) {
                const std::size_t logical_idx = pick_flagged_index(exists, rng);
                if (logical_idx == int_vault_t::invalid_index) {
                    const bool erased = vault.erase(index_base + values.size() + 64U);
                    ++metrics.operations;
                    expect_true(metrics, !erased, "erase не должен проходить на несуществующем индексе");
                    return;
                }

                const bool expected = (exists[logical_idx] != 0U);
                const bool erased = vault.erase(to_physical(logical_idx));
                ++metrics.operations;
                expect_equal(metrics, erased, expected, "erase вернул неожиданный результат");

                if (expected) {
                    live[logical_idx] = 0U;
                }
                return;
            }

            if (operation == operation_t::read) {
                std::size_t logical_idx = pick_flagged_index(live, rng);
                if (logical_idx == int_vault_t::invalid_index) {
                    const int seed_value = static_cast<int>(rng() & 0x7FFFFFFFU);
                    const std::size_t idx = vault.push_back(seed_value);
                    ++metrics.operations;
                    expect_true(metrics, idx != int_vault_t::invalid_index, "bootstrap read push_back invalid");
                    expect_true(metrics, idx >= index_base, "bootstrap read push_back вернул индекс ниже base");

                    logical_idx = idx - index_base;
                    ensure_state_capacity(logical_idx, values, exists, live);
                    values[logical_idx] = seed_value;
                    exists[logical_idx] = 1U;
                    live[logical_idx] = 1U;
                }

                auto guard = read_vault[to_physical(logical_idx)];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "read access должен быть валиден для live индекса");

                const int* ptr = guard.get();
                expect_true(metrics, ptr != nullptr, "read access должен вернуть указатель");
                expect_equal(metrics, *ptr, values[logical_idx], "read access значение не совпало");
                return;
            }

            // operation == write
            std::size_t logical_idx = pick_flagged_index(live, rng);
            if (logical_idx == int_vault_t::invalid_index) {
                const int seed_value = static_cast<int>((rng() ^ 0x1234ULL) & 0x7FFFFFFFU);
                const std::size_t idx = vault.push_back(seed_value);
                ++metrics.operations;
                expect_true(metrics, idx != int_vault_t::invalid_index, "bootstrap write push_back invalid");
                expect_true(metrics, idx >= index_base, "bootstrap write push_back вернул индекс ниже base");

                logical_idx = idx - index_base;
                ensure_state_capacity(logical_idx, values, exists, live);
                values[logical_idx] = seed_value;
                exists[logical_idx] = 1U;
                live[logical_idx] = 1U;
            }

            auto guard = vault[to_physical(logical_idx)];
            ++metrics.operations;
            expect_true(metrics, guard.valid(), "write access должен быть валиден для live индекса");

            int* ptr = guard.get();
            expect_true(metrics, ptr != nullptr, "write access должен вернуть указатель");
            const int next_value = static_cast<int>((rng() ^ 0x5A5A5A5AULL) & 0x7FFFFFFFU);
            *ptr = next_value;
            values[logical_idx] = next_value;
        }

        void ensure_complex_state_capacity(
            std::size_t idx,
            std::vector<std::uint64_t>& checksums,
            std::vector<std::uint8_t>& exists,
            std::vector<std::uint8_t>& live) {
            if (idx >= checksums.size()) {
                const std::size_t next_size = idx + 1U;
                checksums.resize(next_size, 0U);
                exists.resize(next_size, 0U);
                live.resize(next_size, 0U);
            }
        }

        void execute_complex_operation(
            complex_vault_t& vault,
            std::size_t index_base,
            operation_t operation,
            std::vector<std::uint64_t>& checksums,
            std::vector<std::uint8_t>& exists,
            std::vector<std::uint8_t>& live,
            std::mt19937_64& rng,
            case_metrics_t& metrics) {
            const complex_vault_t& read_vault = vault;
            const auto to_physical = [index_base](std::size_t logical_index) noexcept {
                return index_base + logical_index;
            };

            if (operation == operation_t::push_back) {
                const std::uint64_t seed = rng() ^ 0xD6E8FEB86659FD93ULL;
                const std::size_t dynamic_size =
                    20U + static_cast<std::size_t>(seed % 18ULL);
                const std::size_t idx =
                    vault.push_back(make_complex(seed, dynamic_size));
                ++metrics.operations;
                expect_true(metrics, idx != complex_vault_t::invalid_index, "complex push_back вернул invalid_index");
                expect_true(metrics, idx >= index_base, "complex push_back вернул индекс ниже base");

                const std::size_t logical_idx = idx - index_base;
                ensure_complex_state_capacity(logical_idx, checksums, exists, live);
                auto guard = read_vault[to_physical(logical_idx)];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "complex push_back: слот должен быть валиден");
                checksums[logical_idx] = guard->checksum();
                exists[logical_idx] = 1U;
                live[logical_idx] = 1U;
                return;
            }

            if (operation == operation_t::emplace) {
                const std::uint64_t seed = rng() ^ 0xA0761D6478BD642FULL;
                const std::size_t dynamic_size =
                    16U + static_cast<std::size_t>(seed % 22ULL);
                const std::size_t idx =
                    vault.emplace(make_complex(seed, dynamic_size));
                ++metrics.operations;
                expect_true(metrics, idx != complex_vault_t::invalid_index, "complex emplace вернул invalid_index");
                expect_true(metrics, idx >= index_base, "complex emplace вернул индекс ниже base");

                const std::size_t logical_idx = idx - index_base;
                ensure_complex_state_capacity(logical_idx, checksums, exists, live);
                auto guard = read_vault[to_physical(logical_idx)];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "complex emplace: слот должен быть валиден");
                checksums[logical_idx] = guard->checksum();
                exists[logical_idx] = 1U;
                live[logical_idx] = 1U;
                return;
            }

            if (operation == operation_t::erase) {
                const std::size_t logical_idx = pick_flagged_index(exists, rng);
                if (logical_idx == complex_vault_t::invalid_index) {
                    const bool erased = vault.erase(index_base + checksums.size() + 64U);
                    ++metrics.operations;
                    expect_true(metrics, !erased, "complex erase не должен проходить на несуществующем индексе");
                    return;
                }

                const bool expected = (exists[logical_idx] != 0U);
                const bool erased = vault.erase(to_physical(logical_idx));
                ++metrics.operations;
                expect_equal(metrics, erased, expected, "complex erase вернул неожиданный результат");

                if (expected) {
                    live[logical_idx] = 0U;
                }
                return;
            }

            if (operation == operation_t::read) {
                std::size_t logical_idx = pick_flagged_index(live, rng);
                if (logical_idx == complex_vault_t::invalid_index) {
                    const std::uint64_t seed = rng() ^ 0xE7037ED1A0B428DBULL;
                    const std::size_t dynamic_size =
                        18U + static_cast<std::size_t>(seed % 14ULL);
                    const std::size_t idx = vault.push_back(make_complex(seed, dynamic_size));
                    ++metrics.operations;
                    expect_true(metrics, idx != complex_vault_t::invalid_index, "complex bootstrap read push_back invalid");
                    expect_true(metrics, idx >= index_base, "complex bootstrap read push_back вернул индекс ниже base");

                    logical_idx = idx - index_base;
                    ensure_complex_state_capacity(logical_idx, checksums, exists, live);
                    auto boot_guard = read_vault[to_physical(logical_idx)];
                    ++metrics.operations;
                    expect_true(metrics, boot_guard.valid(), "complex bootstrap read: слот должен быть валиден");
                    checksums[logical_idx] = boot_guard->checksum();
                    exists[logical_idx] = 1U;
                    live[logical_idx] = 1U;
                }

                auto guard = read_vault[to_physical(logical_idx)];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "complex read должен быть валиден для live индекса");
                expect_true(metrics, !guard->title.empty(), "complex read вернул пустой title");
                expect_equal(metrics, guard->checksum(), checksums[logical_idx], "complex read checksum не совпал");
                return;
            }

            // operation == write
            std::size_t logical_idx = pick_flagged_index(live, rng);
            if (logical_idx == complex_vault_t::invalid_index) {
                const std::uint64_t seed = rng() ^ 0x8EBC6AF09C88C6E3ULL;
                const std::size_t dynamic_size =
                    18U + static_cast<std::size_t>(seed % 20ULL);
                const std::size_t idx = vault.push_back(make_complex(seed, dynamic_size));
                ++metrics.operations;
                expect_true(metrics, idx != complex_vault_t::invalid_index, "complex bootstrap write push_back invalid");
                expect_true(metrics, idx >= index_base, "complex bootstrap write push_back вернул индекс ниже base");

                logical_idx = idx - index_base;
                ensure_complex_state_capacity(logical_idx, checksums, exists, live);
                auto boot_guard = read_vault[to_physical(logical_idx)];
                ++metrics.operations;
                expect_true(metrics, boot_guard.valid(), "complex bootstrap write: слот должен быть валиден");
                checksums[logical_idx] = boot_guard->checksum();
                exists[logical_idx] = 1U;
                live[logical_idx] = 1U;
            }

            auto guard = vault[to_physical(logical_idx)];
            ++metrics.operations;
            expect_true(metrics, guard.valid(), "complex write должен быть валиден для live индекса");

            const std::uint64_t seed = rng() ^ 0xBF58476D1CE4E5B9ULL;
            const std::size_t dynamic_size =
                22U + static_cast<std::size_t>(seed % 18ULL);
            complex_record_t next = make_complex(seed, dynamic_size);
            const std::uint64_t next_checksum = next.checksum();
            *guard = std::move(next);
            checksums[logical_idx] = next_checksum;
        }

        template <std::size_t N>
        void run_mix_scenario(
            const std::array<operation_t, N>& order,
            std::uint32_t rounds,
            std::uint64_t seed,
            case_metrics_t& metrics) {
            int_vault_t vault;
            std::vector<int> values;
            std::vector<std::uint8_t> exists;
            std::vector<std::uint8_t> live;
            std::size_t index_base = int_vault_t::invalid_index;

            std::vector<std::pair<std::size_t, int>> bootstrap;
            bootstrap.reserve(256U);

            values.reserve(4096);
            exists.reserve(4096);
            live.reserve(4096);

            // Базовое заполнение, чтобы сразу были валидные индексы для read/write/erase.
            for (std::size_t idx = 0; idx < 256U; ++idx) {
                const int value = static_cast<int>(idx + 10U);
                const std::size_t inserted = vault.push_back(value);
                ++metrics.operations;
                expect_true(metrics, inserted != int_vault_t::invalid_index, "bootstrap push_back вернул invalid_index");
                index_base = std::min(index_base, inserted);
                bootstrap.emplace_back(inserted, value);
            }

            for (const auto& [physical_idx, value] : bootstrap) {
                const std::size_t logical_idx = physical_idx - index_base;
                ensure_state_capacity(logical_idx, values, exists, live);
                values[logical_idx] = value;
                exists[logical_idx] = 1U;
                live[logical_idx] = 1U;
            }

            std::mt19937_64 rng(seed);
            for (std::uint32_t round = 0; round < rounds; ++round) {
                for (operation_t operation : order) {
                    execute_operation(vault, index_base, operation, values, exists, live, rng, metrics);
                }
            }
        }

        template <std::size_t N>
        void run_mix_scenario_complex(
            const std::array<operation_t, N>& order,
            std::uint32_t rounds,
            std::uint64_t seed,
            case_metrics_t& metrics) {
            complex_vault_t vault;
            std::vector<std::uint64_t> checksums;
            std::vector<std::uint8_t> exists;
            std::vector<std::uint8_t> live;
            std::size_t index_base = complex_vault_t::invalid_index;
            std::vector<std::size_t> bootstrap_indices;
            bootstrap_indices.reserve(96U);

            checksums.reserve(1024);
            exists.reserve(1024);
            live.reserve(1024);

            const complex_vault_t& read_vault = vault;

            // Базовое заполнение complex-типом, чтобы с первого раунда
            // были валидные индексы для read/write/erase.
            for (std::size_t idx = 0; idx < 96U; ++idx) {
                const std::uint64_t item_seed = seed + static_cast<std::uint64_t>(idx) * 17ULL;
                const std::size_t dynamic_size = 16U + (idx % 12U);
                const std::size_t inserted =
                    vault.push_back(make_complex(item_seed, dynamic_size));
                ++metrics.operations;
                expect_true(metrics, inserted != complex_vault_t::invalid_index, "complex bootstrap push_back вернул invalid_index");
                index_base = std::min(index_base, inserted);
                bootstrap_indices.push_back(inserted);
            }

            for (const std::size_t physical_idx : bootstrap_indices) {
                const std::size_t logical_idx = physical_idx - index_base;
                ensure_complex_state_capacity(logical_idx, checksums, exists, live);
                auto guard = read_vault[physical_idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "complex bootstrap slot должен быть валиден");
                checksums[logical_idx] = guard->checksum();
                exists[logical_idx] = 1U;
                live[logical_idx] = 1U;
            }

            std::mt19937_64 rng(seed ^ 0x9E3779B97F4A7C15ULL);
            for (std::uint32_t round = 0; round < rounds; ++round) {
                for (operation_t operation : order) {
                    execute_complex_operation(vault, index_base, operation, checksums, exists, live, rng, metrics);
                }
            }
        }

    }  // namespace

    void register_permutation_tests(runner_t& runner) {
        runner.run_case("mix/permutations: все перестановки 5 операций", [&](case_metrics_t& metrics) {
            std::array<operation_t, 5> ops = {
                operation_t::push_back,
                operation_t::emplace,
                operation_t::erase,
                operation_t::read,
                operation_t::write,
            };

            const std::uint32_t rounds = profile_value<std::uint32_t>(
                runner.config(),
                60U,
                220U,
                6U,
                10U);
            std::uint64_t scenarios = 0;

            do {
                run_mix_scenario(ops, rounds, 0x9E3779B97F4A7C15ULL + scenarios, metrics);
                ++scenarios;
            } while (std::next_permutation(
                ops.begin(),
                ops.end(),
                [](operation_t left, operation_t right) {
                    return static_cast<std::uint8_t>(left) < static_cast<std::uint8_t>(right);
                }));

            std::ostringstream note;
            note << "Проверено перестановок=" << scenarios << ", раундов на перестановку=" << rounds;
            metrics.add_note(note.str());
        });

        runner.run_case("mix/permutations: комбинации длины 3 с повторениями", [&](case_metrics_t& metrics) {
            constexpr std::array<operation_t, 5> ops = {
                operation_t::push_back,
                operation_t::emplace,
                operation_t::erase,
                operation_t::read,
                operation_t::write,
            };

            const std::uint32_t rounds = profile_value<std::uint32_t>(
                runner.config(),
                45U,
                140U,
                6U,
                8U);
            std::uint64_t scenarios = 0;

            for (operation_t first : ops) {
                for (operation_t second : ops) {
                    for (operation_t third : ops) {
                        const std::array<operation_t, 3> order = {first, second, third};
                        run_mix_scenario(order, rounds, 0x123456789ABCDEF0ULL + scenarios, metrics);
                        ++scenarios;
                    }
                }
            }

            std::ostringstream note;
            note << "Проверено комбинаций=" << scenarios << ", раундов на комбинацию=" << rounds;
            metrics.add_note(note.str());
        });

        runner.run_case("mix/permutations: комбинации длины 4 с повторениями", [&](case_metrics_t& metrics) {
            constexpr std::array<operation_t, 5> ops = {
                operation_t::push_back,
                operation_t::emplace,
                operation_t::erase,
                operation_t::read,
                operation_t::write,
            };

            const std::uint32_t rounds = profile_value<std::uint32_t>(
                runner.config(),
                20U,
                70U,
                6U,
                6U);
            std::uint64_t scenarios = 0;

            for (operation_t first : ops) {
                for (operation_t second : ops) {
                    for (operation_t third : ops) {
                        for (operation_t fourth : ops) {
                            const std::array<operation_t, 4> order = {
                                first,
                                second,
                                third,
                                fourth,
                            };
                            run_mix_scenario(order, rounds, 0x6A09E667F3BCC909ULL + scenarios, metrics);
                            ++scenarios;
                        }
                    }
                }
            }

            std::ostringstream note;
            note << "Проверено комбинаций=" << scenarios << ", раундов на комбинацию=" << rounds;
            metrics.add_note(note.str());
        });

        runner.run_case("mix/permutations/complex: комбинации длины 3 с повторениями", [&](case_metrics_t& metrics) {
            constexpr std::array<operation_t, 5> ops = {
                operation_t::push_back,
                operation_t::emplace,
                operation_t::erase,
                operation_t::read,
                operation_t::write,
            };

            const std::uint32_t rounds = profile_value<std::uint32_t>(
                runner.config(),
                10U,
                28U,
                6U,
                4U);
            std::uint64_t scenarios = 0;

            for (operation_t first : ops) {
                for (operation_t second : ops) {
                    for (operation_t third : ops) {
                        const std::array<operation_t, 3> order = {
                            first,
                            second,
                            third,
                        };
                        run_mix_scenario_complex(order, rounds, 0x510E527FADE682D1ULL + scenarios, metrics);
                        ++scenarios;
                    }
                }
            }

            std::ostringstream note;
            note << "Проверено комбинаций=" << scenarios << ", раундов на комбинацию=" << rounds;
            metrics.add_note(note.str());
        });
    }

}  // namespace thort::tests
