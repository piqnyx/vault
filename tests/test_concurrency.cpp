#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <include/thort/vault.hpp>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <tests/test_support.hpp>
#include <tests/test_types.hpp>
#include <thread>
#include <vector>

namespace thort::tests {

    namespace {

        using int_vault_t = thort::vault<int>;

        [[nodiscard]] std::size_t random_index(std::mt19937_64& rng, std::size_t limit) {
            if (limit == 0U) {
                return 0U;
            }
            return rng() % limit;
        }

        inline void update_frontier(
            std::atomic<std::size_t>& frontier,
            std::size_t candidate) noexcept {
            std::size_t current = frontier.load(std::memory_order_relaxed);
            while (candidate > current &&
                   !frontier.compare_exchange_weak(
                       current,
                       candidate,
                       std::memory_order_relaxed,
                       std::memory_order_relaxed)) {
            }
        }

        [[nodiscard]] bool wait_until(
            const std::function<bool()>& predicate,
            std::chrono::milliseconds timeout) {
            const auto deadline = std::chrono::steady_clock::now() + timeout;
            while (std::chrono::steady_clock::now() < deadline) {
                if (predicate()) {
                    return true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return predicate();
        }

        inline void join_threads(std::vector<std::thread>& threads) noexcept {
            for (std::thread& thread : threads) {
                if (thread.joinable()) {
                    thread.join();
                }
            }
        }

        inline void set_error_once(
            std::atomic<bool>& has_error,
            std::mutex& mutex,
            std::string& error,
            const std::string& value) {
            if (!has_error.exchange(true, std::memory_order_acq_rel)) {
                std::lock_guard<std::mutex> lock(mutex);
                error = value;
            }
        }

    }  // namespace

    void register_concurrency_tests(runner_t& runner) {
        runner.run_case("concurrency/int: parallel push_back", [&](case_metrics_t& metrics) {
            int_vault_t vault;

            const std::uint32_t workers = runner.limits().worker_threads;
            const std::size_t per_worker = profile_value<std::size_t>(
                runner.config(),
                4000U,
                30000U,
                8U,
                500U);
            const std::size_t total_ops = static_cast<std::size_t>(workers) * per_worker;

            std::vector<std::vector<std::size_t>> all_indices(workers);
            std::vector<std::string> errors(workers);

            run_workers(workers, [&](std::uint32_t worker_id) {
                std::vector<std::size_t>& local = all_indices[worker_id];
                local.reserve(per_worker);

                for (std::size_t iter = 0; iter < per_worker; ++iter) {
                    const int value = static_cast<int>((worker_id << 24U) ^ static_cast<std::uint32_t>(iter));
                    const std::size_t idx = vault.push_back(value);
                    if (idx == int_vault_t::invalid_index) {
                        std::ostringstream out;
                        out << "worker=" << worker_id << ": push_back вернул invalid_index";
                        errors[worker_id] = out.str();
                        return;
                    }
                    local.push_back(idx);
                }
            });

            metrics.operations += total_ops;

            for (const std::string& err : errors) {
                ++metrics.checks;
                expect_true(metrics, err.empty(), err.empty() ? "ok" : err);
            }

            std::vector<std::size_t> flat;
            flat.reserve(total_ops);
            for (const std::vector<std::size_t>& indices : all_indices) {
                flat.insert(flat.end(), indices.begin(), indices.end());
            }

            expect_equal(metrics, flat.size(), total_ops, "неполный набор индексов после parallel push_back");

            std::sort(flat.begin(), flat.end());
            for (std::size_t pos = 1; pos < flat.size(); ++pos) {
                ++metrics.checks;
                expect_true(metrics, flat[pos] != flat[pos - 1], "индекс должен быть выдан ровно один раз");
            }

            const int_vault_t& read_vault = vault;
            std::size_t verified_values = 0U;
            for (std::uint32_t worker_id = 0; worker_id < workers; ++worker_id) {
                const std::vector<std::size_t>& local = all_indices[worker_id];
                for (std::size_t iter = 0; iter < local.size(); ++iter) {
                    const std::size_t idx = local[iter];
                    auto guard = read_vault[idx];
                    ++metrics.operations;
                    expect_true(metrics, guard.valid(), "индекс после push_back должен быть валиден");

                    const int expected =
                        static_cast<int>((worker_id << 24U) ^ static_cast<std::uint32_t>(iter));
                    expect_equal(metrics, *guard, expected, "значение по выданному индексу не соответствует записанному");
                    ++verified_values;
                }
            }

            std::ostringstream note;
            note << "Потоков=" << workers << ", операций/поток=" << per_worker
                 << ", всего push_back=" << total_ops
                 << ", проверено значений=" << verified_values;
            metrics.add_note(note.str());
        });

        runner.run_case("concurrency/int: read/write hotspot", [&](case_metrics_t& metrics) {
            int_vault_t vault;
            const std::size_t idx = vault.push_back(0);
            ++metrics.operations;
            expect_true(metrics, idx != int_vault_t::invalid_index, "hotspot должен начинаться с валидного индекса");

            const std::uint32_t workers_total = runner.limits().worker_threads;
            const std::uint32_t writers = std::max<std::uint32_t>(1U, workers_total / 2U);
            const std::uint32_t readers = std::max<std::uint32_t>(1U, workers_total - writers);
            const std::uint32_t participants = writers + readers;

            const std::size_t writer_iterations = profile_value<std::size_t>(
                runner.config(),
                30000U,
                220000U,
                8U,
                2500U);
            const std::size_t reader_iterations = profile_value<std::size_t>(
                runner.config(),
                45000U,
                280000U,
                8U,
                3000U);
            const int_vault_t& read_vault = vault;

            std::vector<std::string> errors(participants);
            std::vector<std::uint64_t> reader_checksums(participants, 0U);

            run_workers(participants, [&](std::uint32_t worker_id) {
                if (worker_id < writers) {
                    for (std::size_t iter = 0; iter < writer_iterations; ++iter) {
                        auto guard = vault[idx];
                        if (!guard.valid()) {
                            std::ostringstream out;
                            out << "writer=" << worker_id << ": write_guard invalid";
                            errors[worker_id] = out.str();
                            return;
                        }
                        ++(*guard);
                    }
                    return;
                }

                std::uint64_t local_checksum = 0;
                for (std::size_t iter = 0; iter < reader_iterations; ++iter) {
                    auto guard = read_vault[idx];
                    if (!guard.valid()) {
                        std::ostringstream out;
                        out << "reader=" << worker_id << ": read_guard invalid";
                        errors[worker_id] = out.str();
                        return;
                    }
                    local_checksum ^= static_cast<std::uint64_t>(*guard);
                }
                reader_checksums[worker_id] = local_checksum;
            });

            metrics.operations += static_cast<std::uint64_t>(writers) * writer_iterations;
            metrics.operations += static_cast<std::uint64_t>(readers) * reader_iterations;

            for (const std::string& err : errors) {
                ++metrics.checks;
                expect_true(metrics, err.empty(), err.empty() ? "ok" : err);
            }

            auto final_guard = read_vault[idx];
            ++metrics.operations;
            expect_true(metrics, final_guard.valid(), "финальное чтение hotspot должно быть валидным");

            const int expected = static_cast<int>(writers * writer_iterations);
            expect_equal(metrics, *final_guard, expected, "итоговое значение hotspot не совпало с числом инкрементов");

            std::uint64_t checksum_total = 0;
            for (std::uint64_t value : reader_checksums) {
                checksum_total ^= value;
            }

            std::ostringstream note;
            note << "writers=" << writers << ", readers=" << readers
                 << ", writer_iters=" << writer_iterations
                 << ", reader_iters=" << reader_iterations
                 << ", checksum=" << checksum_total;
            metrics.add_note(note.str());
        });

        runner.run_case("concurrency/int: parallel erase + emplace reuse", [&](case_metrics_t& metrics) {
            int_vault_t vault;
            const int_vault_t& read_vault = vault;

            const std::uint32_t workers = runner.limits().worker_threads;
            const std::size_t initial = profile_value<std::size_t>(
                runner.config(),
                16384U,
                131072U,
                8U,
                2048U);

            for (std::size_t idx = 0; idx < initial; ++idx) {
                const std::size_t inserted = vault.push_back(static_cast<int>(idx + 1U));
                ++metrics.operations;
                expect_equal(metrics, inserted, idx, "предзаполнение push_back должно быть последовательным");
            }

            std::vector<std::size_t> erased_indices;
            erased_indices.reserve(initial / 2U);
            std::vector<std::uint8_t> erased_flags(initial, 0U);
            for (std::size_t idx = 0; idx < initial; idx += 2U) {
                erased_indices.push_back(idx);
                erased_flags[idx] = 1U;
            }

            std::vector<std::string> erase_errors(workers);
            run_workers(workers, [&](std::uint32_t worker_id) {
                for (std::size_t pos = worker_id; pos < erased_indices.size(); pos += workers) {
                    const std::size_t index = erased_indices[pos];
                    if (!vault.erase(index)) {
                        std::ostringstream out;
                        out << "erase failed for index=" << index << ", worker=" << worker_id;
                        erase_errors[worker_id] = out.str();
                        return;
                    }
                }
            });

            metrics.operations += erased_indices.size();
            for (const std::string& err : erase_errors) {
                ++metrics.checks;
                expect_true(metrics, err.empty(), err.empty() ? "ok" : err);
            }

            std::vector<std::size_t> reused_indices(erased_indices.size(), int_vault_t::invalid_index);
            std::atomic<std::size_t> cursor{0};
            std::vector<std::string> emplace_errors(workers);

            run_workers(workers, [&](std::uint32_t worker_id) {
                while (true) {
                    const std::size_t pos = cursor.fetch_add(1, std::memory_order_relaxed);
                    if (pos >= reused_indices.size()) {
                        return;
                    }

                    const std::size_t idx = vault.emplace(static_cast<int>(900000U + pos));
                    if (idx == int_vault_t::invalid_index) {
                        std::ostringstream out;
                        out << "emplace вернул invalid_index, worker=" << worker_id;
                        emplace_errors[worker_id] = out.str();
                        return;
                    }
                    reused_indices[pos] = idx;
                }
            });

            metrics.operations += reused_indices.size();
            for (const std::string& err : emplace_errors) {
                ++metrics.checks;
                expect_true(metrics, err.empty(), err.empty() ? "ok" : err);
            }

            std::vector<std::uint8_t> seen(initial, 0U);
            for (std::size_t idx : reused_indices) {
                ++metrics.checks;
                expect_true(metrics, idx < initial, "reuse должен попадать в существующий диапазон");
                expect_true(metrics, erased_flags[idx] != 0U, "reuse должен выбирать только ранее стертые индексы");
                expect_true(metrics, seen[idx] == 0U, "reuse не должен повторять индекс");
                seen[idx] = 1U;
            }

            std::size_t restored = 0;
            for (std::size_t idx : erased_indices) {
                if (seen[idx] != 0U) {
                    ++restored;
                }
            }
            expect_equal(metrics, restored, erased_indices.size(), "не все стертые индексы были восстановлены через emplace");

            std::vector<std::uint8_t> seen_reuse_values(reused_indices.size(), 0U);
            std::size_t seen_reuse_total = 0U;
            std::size_t survivors_verified = 0U;

            for (std::size_t idx = 0; idx < initial; ++idx) {
                auto guard = read_vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "после refill каждый индекс из начального диапазона должен быть валиден");

                if (erased_flags[idx] == 0U) {
                    const int expected = static_cast<int>(idx + 1U);
                    expect_equal(metrics, *guard, expected, "survivor-слот изменился после конкурентного reuse");
                    ++survivors_verified;
                    continue;
                }

                const int value = *guard;
                expect_true(metrics, value >= 900000, "reused слот содержит значение ниже диапазона refill");
                expect_true(
                    metrics,
                    value < static_cast<int>(900000U + reused_indices.size()),
                    "reused слот содержит значение выше диапазона refill");

                const std::size_t token = static_cast<std::size_t>(value - 900000);
                expect_true(metrics, seen_reuse_values[token] == 0U, "reused refill-токен не должен дублироваться");
                seen_reuse_values[token] = 1U;
                ++seen_reuse_total;
            }

            expect_equal(metrics, survivors_verified, initial - erased_indices.size(), "не все survivor-слоты были проверены");
            expect_equal(metrics, seen_reuse_total, erased_indices.size(), "не все refill-токены представлены после concurrent reuse");

            std::ostringstream note;
            note << "Потоков=" << workers << ", начальный объем=" << initial
                 << ", reuse-слотов=" << erased_indices.size()
                 << ", проверено survivor=" << survivors_verified;
            metrics.add_note(note.str());
        });

        runner.run_case("concurrency/int: разные сценарии по потокам", [&](case_metrics_t& metrics) {
            int_vault_t vault;

            const std::uint32_t workers = runner.limits().worker_threads;
            const std::size_t initial = profile_value<std::size_t>(
                runner.config(),
                12000U,
                500000U,
                16U,
                6000U);

            for (std::size_t idx = 0; idx < initial; ++idx) {
                const std::size_t inserted = vault.push_back(static_cast<int>(idx + 1U));
                ++metrics.operations;
                expect_equal(metrics, inserted, idx, "предзаполнение должно быть последовательным");
            }

            std::atomic<std::size_t> frontier{initial};
            const std::size_t iterations = profile_value<std::size_t>(
                runner.config(),
                3500U,
                220000U,
                16U,
                1500U);
            const int_vault_t& read_vault = vault;

            std::vector<std::string> errors(workers);
            std::vector<std::uint64_t> done_per_worker(workers, 0U);

            run_workers(workers, [&](std::uint32_t worker_id) {
                std::mt19937_64 rng(0x9E3779B97F4A7C15ULL + static_cast<std::uint64_t>(worker_id) * 17ULL);
                std::uint64_t done = 0U;

                const std::uint32_t mode = worker_id % 6U;
                for (std::size_t iter = 0; iter < iterations; ++iter) {
                    const std::size_t snapshot = frontier.load(std::memory_order_relaxed);
                    const std::size_t idx = random_index(rng, snapshot + 1U);

                    if (mode == 0U) {
                        auto guard = read_vault[idx];
                        if (guard.valid()) {
                            volatile int value = *guard;
                            (void)value;
                            ++done;
                        }
                        if ((iter & 63U) == 0U) {
                            const std::size_t appended = vault.push_back(static_cast<int>(rng() & 0x7FFFFFFFU));
                            if (appended == int_vault_t::invalid_index) {
                                std::ostringstream out;
                                out << "mode0 push_back invalid_index, worker=" << worker_id;
                                errors[worker_id] = out.str();
                                return;
                            }
                            update_frontier(frontier, appended + 1U);
                            ++done;
                        }
                        continue;
                    }

                    if (mode == 1U) {
                        {
                            auto guard = vault[idx];
                            if (guard.valid()) {
                                *guard ^= static_cast<int>((worker_id + 1U) << 4U);
                                ++done;
                            }
                        }
                        if ((iter & 255U) == 0U) {
                            const bool erased = vault.erase(idx);
                            if (erased) {
                                ++done;
                                const std::size_t emplaced = vault.emplace(static_cast<int>(rng() & 0x7FFFFFFFU));
                                if (emplaced == int_vault_t::invalid_index) {
                                    std::ostringstream out;
                                    out << "mode1 emplace invalid_index, worker=" << worker_id;
                                    errors[worker_id] = out.str();
                                    return;
                                }
                                update_frontier(frontier, emplaced + 1U);
                                ++done;
                            }
                        }
                        continue;
                    }

                    if (mode == 2U) {
                        const bool erased = vault.erase(idx);
                        if (erased) {
                            ++done;
                            const std::size_t emplaced = vault.emplace(static_cast<int>((rng() ^ 0xA5A5A5A5ULL) & 0x7FFFFFFFU));
                            if (emplaced == int_vault_t::invalid_index) {
                                std::ostringstream out;
                                out << "mode2 emplace invalid_index, worker=" << worker_id;
                                errors[worker_id] = out.str();
                                return;
                            }
                            update_frontier(frontier, emplaced + 1U);
                            ++done;
                        }
                        continue;
                    }

                    if (mode == 3U) {
                        const std::size_t appended = vault.push_back(static_cast<int>((rng() ^ 0xC3C3C3C3ULL) & 0x7FFFFFFFU));
                        if (appended == int_vault_t::invalid_index) {
                            std::ostringstream out;
                            out << "mode3 push_back invalid_index, worker=" << worker_id;
                            errors[worker_id] = out.str();
                            return;
                        }
                        update_frontier(frontier, appended + 1U);
                        ++done;

                        if ((iter & 7U) == 0U) {
                            auto guard = read_vault[appended];
                            if (guard.valid()) {
                                ++done;
                            }
                        }
                        continue;
                    }

                    if (mode == 4U) {
                        const std::uint32_t op = static_cast<std::uint32_t>(rng() % 100U);
                        if (op < 45U) {
                            auto guard = read_vault[idx];
                            if (guard.valid()) {
                                volatile int value = *guard;
                                (void)value;
                                ++done;
                            }
                        } else if (op < 75U) {
                            auto guard = vault[idx];
                            if (guard.valid()) {
                                *guard += 1;
                                ++done;
                            }
                        } else if (op < 90U) {
                            if (vault.erase(idx)) {
                                ++done;
                            }
                        } else {
                            const std::size_t appended = vault.push_back(static_cast<int>(rng() & 0x7FFFFFFFU));
                            if (appended == int_vault_t::invalid_index) {
                                std::ostringstream out;
                                out << "mode4 push_back invalid_index, worker=" << worker_id;
                                errors[worker_id] = out.str();
                                return;
                            }
                            update_frontier(frontier, appended + 1U);
                            ++done;
                        }
                        continue;
                    }

                    auto guard = vault[idx];
                    if (guard.valid()) {
                        const int snapshot_value = *guard;
                        if ((iter & 15U) == 0U) {
                            *guard = snapshot_value ^ static_cast<int>(0x55AA55AAU);
                        }
                        ++done;
                    }

                    if ((iter & 127U) == 0U) {
                        const std::size_t emplaced = vault.emplace(static_cast<int>((rng() ^ 0x5A5A5A5AULL) & 0x7FFFFFFFU));
                        if (emplaced == int_vault_t::invalid_index) {
                            std::ostringstream out;
                            out << "mode5 emplace invalid_index, worker=" << worker_id;
                            errors[worker_id] = out.str();
                            return;
                        }
                        update_frontier(frontier, emplaced + 1U);
                        ++done;
                    }
                }

                done_per_worker[worker_id] = done;
            });

            for (const std::string& err : errors) {
                ++metrics.checks;
                expect_true(metrics, err.empty(), err.empty() ? "ok" : err);
            }

            std::uint64_t total_done = 0U;
            for (std::uint64_t done : done_per_worker) {
                ++metrics.checks;
                expect_true(metrics, done > 0U, "поток не выполнил ни одной успешной операции");
                total_done += done;
            }
            metrics.operations += total_done;

            const std::size_t frontier_final = frontier.load(std::memory_order_relaxed);
            const std::size_t sample_step = std::max<std::size_t>(1U, frontier_final / 16000U);
            std::size_t valid_samples = 0U;
            for (std::size_t idx = 0; idx < frontier_final; idx += sample_step) {
                auto guard = read_vault[idx];
                ++metrics.operations;
                if (guard.valid()) {
                    ++valid_samples;
                }
            }
            expect_true(metrics, valid_samples > 0U, "после сценариев не найдено ни одного валидного слота");

            std::ostringstream note;
            note << "Потоков=" << workers
                 << ", сценариев=" << 6
                 << ", итераций/поток=" << iterations
                 << ", успешных операций=" << total_done
                 << ", итоговый frontier=" << frontier_final;
            metrics.add_note(note.str());
        });

        runner.run_case("concurrency/int: экстремальное давление на один слот", [&](case_metrics_t& metrics) {
            int_vault_t vault;
            const std::size_t hot_slot = vault.push_back(1);
            ++metrics.operations;
            expect_true(metrics, hot_slot != int_vault_t::invalid_index, "hot slot должен иметь валидный индекс");

            const std::uint32_t workers = runner.limits().worker_threads;
            const std::uint32_t participants = std::max<std::uint32_t>(3U, workers);
            const std::size_t iterations = profile_value<std::size_t>(
                runner.config(),
                6000U,
                280000U,
                16U,
                1200U);
            const int_vault_t& read_vault = vault;

            std::vector<std::string> errors(participants);
            std::atomic<std::uint64_t> read_ok{0U};
            std::atomic<std::uint64_t> write_ok{0U};
            std::atomic<std::uint64_t> erase_ok{0U};
            std::atomic<std::uint64_t> emplace_ok{0U};
            std::atomic<std::uint64_t> unexpected_emplace_index{0U};

            run_workers(participants, [&](std::uint32_t worker_id) {
                std::mt19937_64 rng(0xD1B54A32D192ED03ULL + static_cast<std::uint64_t>(worker_id) * 31ULL);
                const bool eraser = (worker_id == 0U);
                const bool writer = (!eraser && ((worker_id % 2U) == 0U));

                for (std::size_t iter = 0; iter < iterations; ++iter) {
                    if (!eraser && !writer) {
                        auto guard = read_vault[hot_slot];
                        if (guard.valid()) {
                            volatile int value = *guard;
                            (void)value;
                            read_ok.fetch_add(1U, std::memory_order_relaxed);
                        }
                        continue;
                    }

                    if (writer) {
                        auto guard = vault[hot_slot];
                        if (guard.valid()) {
                            *guard += static_cast<int>((worker_id & 3U) + 1U);
                            write_ok.fetch_add(1U, std::memory_order_relaxed);
                        }
                        continue;
                    }

                    const bool erased = vault.erase(hot_slot);
                    if (erased) {
                        erase_ok.fetch_add(1U, std::memory_order_relaxed);
                        const std::size_t new_idx = vault.emplace(static_cast<int>((rng() ^ 0xABCDEFULL) & 0x7FFFFFFFU));
                        if (new_idx == int_vault_t::invalid_index) {
                            std::ostringstream out;
                            out << "emplace invalid_index, worker=" << worker_id;
                            errors[worker_id] = out.str();
                            return;
                        }
                        if (new_idx != hot_slot) {
                            unexpected_emplace_index.fetch_add(1U, std::memory_order_relaxed);
                        }
                        emplace_ok.fetch_add(1U, std::memory_order_relaxed);
                    }
                }
            });

            for (const std::string& err : errors) {
                ++metrics.checks;
                expect_true(metrics, err.empty(), err.empty() ? "ok" : err);
            }

            const std::uint64_t reads = read_ok.load(std::memory_order_relaxed);
            const std::uint64_t writes = write_ok.load(std::memory_order_relaxed);
            const std::uint64_t erases = erase_ok.load(std::memory_order_relaxed);
            const std::uint64_t emplaces = emplace_ok.load(std::memory_order_relaxed);

            metrics.operations += reads + writes + erases + emplaces;
            expect_true(metrics, reads > 0U, "нет успешных read-операций под давлением на один слот");
            expect_true(metrics, writes > 0U, "нет успешных write-операций под давлением на один слот");
            expect_true(metrics, erases > 0U, "нет успешных erase-операций под давлением на один слот");
            expect_true(metrics, emplaces > 0U, "нет успешных emplace-операций под давлением на один слот");

            const std::uint64_t moved = unexpected_emplace_index.load(std::memory_order_relaxed);
            expect_equal(metrics, moved, std::uint64_t(0), "после erase/emplace объект ушел с hot slot индекса");

            auto final_guard = read_vault[hot_slot];
            ++metrics.operations;
            if (!final_guard.valid()) {
                const std::size_t refill = vault.emplace(777);
                ++metrics.operations;
                expect_equal(metrics, refill, hot_slot, "восстановление hot slot после теста вернуло другой индекс");
            }

            std::ostringstream note;
            note << "Потоков=" << participants
                 << ", итераций/поток=" << iterations
                 << ", read=" << reads
                 << ", write=" << writes
                 << ", erase=" << erases
                 << ", emplace=" << emplaces;
            metrics.add_note(note.str());
        });

        runner.run_case("concurrency/int: очередь readers/writers на одном слоте", [&](case_metrics_t& metrics) {
            struct scenario_t final {
                const char* name;
                std::uint32_t writers;
                std::uint32_t primary_readers;
                std::uint32_t queued_readers;
                std::uint32_t hold_ms;
            };

            const std::array<scenario_t, 3> scenarios = {{
                {"2W + 64R + 54R",
                 scale_for_tsan<std::uint32_t>(2U, 1U, 1U),
                 scale_for_tsan<std::uint32_t>(64U, 4U, 12U),
                 scale_for_tsan<std::uint32_t>(54U, 4U, 10U),
                 scale_for_tsan<std::uint32_t>(160U, 2U, 40U)},
                {"4W + 63R + 32R",
                 scale_for_tsan<std::uint32_t>(4U, 1U, 1U),
                 scale_for_tsan<std::uint32_t>(63U, 4U, 12U),
                 scale_for_tsan<std::uint32_t>(32U, 4U, 8U),
                 scale_for_tsan<std::uint32_t>(140U, 2U, 35U)},
                {"1W + 48R + 24R",
                 scale_for_tsan<std::uint32_t>(1U, 1U, 1U),
                 scale_for_tsan<std::uint32_t>(48U, 4U, 10U),
                 scale_for_tsan<std::uint32_t>(24U, 4U, 6U),
                 scale_for_tsan<std::uint32_t>(120U, 2U, 30U)},
            }};

            for (const scenario_t& scenario : scenarios) {
                int_vault_t vault;
                const std::size_t idx = vault.push_back(100);
                ++metrics.operations;
                expect_true(metrics, idx != int_vault_t::invalid_index, "scenario setup должен создать валидный hot slot");
                const int_vault_t& read_vault = vault;

                std::atomic<bool> start_primary{false};
                std::atomic<bool> start_queued{false};
                std::atomic<bool> release_primary{false};

                std::atomic<std::uint32_t> primary_acquired{0U};
                std::atomic<std::uint32_t> queued_acquired{0U};
                std::atomic<std::uint32_t> queued_before_release{0U};
                std::atomic<std::uint32_t> writers_done{0U};

                std::atomic<bool> has_error{false};
                std::mutex error_mutex;
                std::string error_message;

                std::vector<std::thread> primary_threads;
                primary_threads.reserve(scenario.primary_readers);
                for (std::uint32_t r = 0; r < scenario.primary_readers; ++r) {
                    primary_threads.emplace_back([&, r]() {
                        while (!start_primary.load(std::memory_order_acquire)) {
                            std::this_thread::yield();
                        }

                        auto guard = read_vault[idx];
                        if (!guard.valid()) {
                            std::ostringstream out;
                            out << "primary reader invalid, scenario=" << scenario.name << ", reader=" << r;
                            set_error_once(has_error, error_mutex, error_message, out.str());
                            return;
                        }

                        primary_acquired.fetch_add(1U, std::memory_order_release);
                        while (!release_primary.load(std::memory_order_acquire)) {
                            std::this_thread::yield();
                        }
                    });
                }

                start_primary.store(true, std::memory_order_release);

                const std::uint32_t expected_while_held =
                    std::min<std::uint32_t>(scenario.primary_readers, 63U);
                const bool primary_ready = wait_until(
                    [&]() {
                        return primary_acquired.load(std::memory_order_acquire) >= expected_while_held;
                    },
                    std::chrono::milliseconds(5000));

                const std::uint32_t held_primary = primary_acquired.load(std::memory_order_acquire);

                std::vector<std::thread> queued_threads;
                queued_threads.reserve(scenario.queued_readers + scenario.writers);

                for (std::uint32_t r = 0; r < scenario.queued_readers; ++r) {
                    queued_threads.emplace_back([&, r]() {
                        while (!start_queued.load(std::memory_order_acquire)) {
                            std::this_thread::yield();
                        }

                        auto guard = read_vault[idx];
                        if (!guard.valid()) {
                            std::ostringstream out;
                            out << "queued reader invalid, scenario=" << scenario.name << ", reader=" << r;
                            set_error_once(has_error, error_mutex, error_message, out.str());
                            return;
                        }

                        if (!release_primary.load(std::memory_order_acquire)) {
                            queued_before_release.fetch_add(1U, std::memory_order_relaxed);
                        }
                        queued_acquired.fetch_add(1U, std::memory_order_relaxed);
                    });
                }

                for (std::uint32_t w = 0; w < scenario.writers; ++w) {
                    queued_threads.emplace_back([&, w]() {
                        while (!start_queued.load(std::memory_order_acquire)) {
                            std::this_thread::yield();
                        }

                        auto guard = vault[idx];
                        if (!guard.valid()) {
                            std::ostringstream out;
                            out << "writer invalid, scenario=" << scenario.name << ", writer=" << w;
                            set_error_once(has_error, error_mutex, error_message, out.str());
                            return;
                        }

                        *guard += 1;
                        writers_done.fetch_add(1U, std::memory_order_relaxed);
                    });
                }

                start_queued.store(true, std::memory_order_release);
                std::this_thread::sleep_for(std::chrono::milliseconds(scenario.hold_ms));

                const std::uint32_t queued_during_hold = queued_acquired.load(std::memory_order_acquire);
                const std::uint32_t writers_during_hold = writers_done.load(std::memory_order_acquire);

                release_primary.store(true, std::memory_order_release);

                join_threads(primary_threads);
                join_threads(queued_threads);

                ++metrics.checks;
                expect_true(metrics, primary_ready, "первичная группа readers не набрала ожидаемую емкость");

                if (has_error.load(std::memory_order_acquire)) {
                    fail(error_message);
                }

                const std::uint32_t writers_final = writers_done.load(std::memory_order_acquire);
                const std::uint32_t queued_final = queued_acquired.load(std::memory_order_acquire);
                const std::uint32_t queued_before = queued_before_release.load(std::memory_order_acquire);

                expect_equal(metrics, writers_final, scenario.writers, "не все writers завершились");
                expect_equal(metrics, queued_final, scenario.queued_readers, "не все queued readers завершились");
                expect_equal(metrics, writers_during_hold, std::uint32_t(0), "writer смог пройти пока удерживались первичные readers");

                if (held_primary >= 63U) {
                    expect_equal(metrics, queued_during_hold, std::uint32_t(0), "queued readers не должны проходить до release при заполненном лимите");
                    expect_equal(metrics, queued_before, std::uint32_t(0), "часть queued readers прошла до release_primary");
                }

                auto guard = read_vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "hot slot должен быть валиден после reader/writer очереди");
                expect_equal(metrics, *guard, 100 + static_cast<int>(scenario.writers), "финальное значение после writers неверно");

                std::ostringstream note;
                note << "scenario=" << scenario.name
                     << ", held_primary=" << held_primary
                     << ", queued_during_hold=" << queued_during_hold
                     << ", writers_during_hold=" << writers_during_hold
                     << ", queued_after_release=" << queued_final;
                metrics.add_note(note.str());

                metrics.operations += static_cast<std::uint64_t>(scenario.primary_readers) +
                                      static_cast<std::uint64_t>(scenario.queued_readers) +
                                      static_cast<std::uint64_t>(scenario.writers);
            }
        });

        runner.run_case("concurrency/int: сериализация R-W-R + swarm readers", [&](case_metrics_t& metrics) {
            int_vault_t vault;
            const int_vault_t& read_vault = vault;

            const std::size_t slots = profile_value<std::size_t>(
                runner.config(),
                6U,
                12U,
                2U,
                4U);
            const std::uint32_t readers_per_slot = profile_value<std::uint32_t>(
                runner.config(),
                6U,
                10U,
                2U,
                3U);
            const std::size_t writer_iters = profile_value<std::size_t>(
                runner.config(),
                5000U,
                30000U,
                8U,
                800U);
            const std::size_t reader_iters = profile_value<std::size_t>(
                runner.config(),
                8000U,
                50000U,
                8U,
                1200U);

            for (std::size_t slot = 0; slot < slots; ++slot) {
                const std::uint32_t tagged =
                    (static_cast<std::uint32_t>(slot + 1U) << 24U) | 1U;
                const std::size_t idx = vault.push_back(static_cast<int>(tagged));
                ++metrics.operations;
                expect_equal(metrics, idx, slot, "индексы для R-W-R слотов должны быть последовательными");
            }

            const std::uint32_t writer_threads = static_cast<std::uint32_t>(slots);
            const std::uint32_t total_threads =
                writer_threads + static_cast<std::uint32_t>(slots) * readers_per_slot;

            std::vector<std::string> errors(total_threads);
            std::vector<std::atomic<std::uint64_t>> write_commits(slots);
            std::vector<std::atomic<std::uint64_t>> read_samples(slots);
            for (std::size_t slot = 0; slot < slots; ++slot) {
                write_commits[slot].store(0U, std::memory_order_relaxed);
                read_samples[slot].store(0U, std::memory_order_relaxed);
            }

            run_workers(total_threads, [&](std::uint32_t worker_id) {
                if (worker_id < writer_threads) {
                    const std::size_t slot = static_cast<std::size_t>(worker_id);
                    const std::uint32_t tag = static_cast<std::uint32_t>(slot + 1U) << 24U;

                    for (std::size_t iter = 0; iter < writer_iters; ++iter) {
                        const int token1 = static_cast<int>(
                            tag | (static_cast<std::uint32_t>(iter * 2U) & 0x00FFFFFFU));
                        {
                            auto guard = vault[slot];
                            if (!guard.valid()) {
                                std::ostringstream out;
                                out << "writer guard invalid, slot=" << slot
                                    << ", iter=" << iter;
                                errors[worker_id] = out.str();
                                return;
                            }
                            *guard = token1;
                        }

                        {
                            auto guard = read_vault[slot];
                            if (!guard.valid()) {
                                std::ostringstream out;
                                out << "writer post-write read invalid, slot=" << slot
                                    << ", iter=" << iter;
                                errors[worker_id] = out.str();
                                return;
                            }
                            if (*guard != token1) {
                                std::ostringstream out;
                                out << "R-W-R mismatch (first write), slot=" << slot
                                    << ", iter=" << iter;
                                errors[worker_id] = out.str();
                                return;
                            }
                        }

                        const int token2 = static_cast<int>(
                            tag | (static_cast<std::uint32_t>(iter * 2U + 1U) & 0x00FFFFFFU));
                        {
                            auto guard = vault[slot];
                            if (!guard.valid()) {
                                std::ostringstream out;
                                out << "writer second guard invalid, slot=" << slot
                                    << ", iter=" << iter;
                                errors[worker_id] = out.str();
                                return;
                            }
                            *guard = token2;
                        }

                        {
                            auto guard = read_vault[slot];
                            if (!guard.valid()) {
                                std::ostringstream out;
                                out << "writer second post-write read invalid, slot=" << slot
                                    << ", iter=" << iter;
                                errors[worker_id] = out.str();
                                return;
                            }
                            if (*guard != token2) {
                                std::ostringstream out;
                                out << "R-W-R mismatch (second write), slot=" << slot
                                    << ", iter=" << iter;
                                errors[worker_id] = out.str();
                                return;
                            }
                        }

                        write_commits[slot].fetch_add(2U, std::memory_order_relaxed);
                    }
                    return;
                }

                const std::uint32_t reader_index = worker_id - writer_threads;
                const std::size_t slot = static_cast<std::size_t>(reader_index % static_cast<std::uint32_t>(slots));
                const std::uint32_t expected_tag = static_cast<std::uint32_t>(slot + 1U);

                for (std::size_t iter = 0; iter < reader_iters; ++iter) {
                    auto guard = read_vault[slot];
                    if (!guard.valid()) {
                        std::ostringstream out;
                        out << "reader guard invalid, slot=" << slot
                            << ", reader=" << worker_id
                            << ", iter=" << iter;
                        errors[worker_id] = out.str();
                        return;
                    }

                    const std::uint32_t observed = static_cast<std::uint32_t>(*guard);
                    const std::uint32_t observed_tag = observed >> 24U;
                    if (observed_tag != expected_tag) {
                        std::ostringstream out;
                        out << "reader observed torn/foreign tag, slot=" << slot
                            << ", reader=" << worker_id
                            << ", iter=" << iter;
                        errors[worker_id] = out.str();
                        return;
                    }

                    read_samples[slot].fetch_add(1U, std::memory_order_relaxed);
                }
            });

            for (const std::string& err : errors) {
                ++metrics.checks;
                expect_true(metrics, err.empty(), err.empty() ? "ok" : err);
            }

            metrics.operations += static_cast<std::uint64_t>(slots) * writer_iters * 4ULL;
            metrics.operations +=
                static_cast<std::uint64_t>(slots) * readers_per_slot * reader_iters;

            std::uint64_t commits_total = 0U;
            std::uint64_t reads_total = 0U;
            for (std::size_t slot = 0; slot < slots; ++slot) {
                commits_total += write_commits[slot].load(std::memory_order_relaxed);
                reads_total += read_samples[slot].load(std::memory_order_relaxed);

                auto guard = read_vault[slot];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "финальное чтение slot должно быть валидным");
                const std::uint32_t observed_tag =
                    static_cast<std::uint32_t>(*guard) >> 24U;
                expect_equal(metrics, observed_tag, static_cast<std::uint32_t>(slot + 1U), "финальный tag slot поврежден");
            }

            std::ostringstream note;
            note << "slots=" << slots
                 << ", readers/slot=" << readers_per_slot
                 << ", writer_iters=" << writer_iters
                 << ", reader_iters=" << reader_iters
                 << ", commits=" << commits_total
                 << ", samples=" << reads_total;
            metrics.add_note(note.str());
        });

        runner.run_case("concurrency/int: ABA цикл (emplace -> 120 readers -> pressure)", [&](case_metrics_t& metrics) {
            int_vault_t vault;
            const int_vault_t& read_vault = vault;

            const std::size_t hot_slot = vault.push_back(static_cast<int>(0x3A000001U));
            ++metrics.operations;
            expect_equal(metrics, hot_slot, std::size_t(0), "ABA hot slot должен быть индексом 0");

            const std::size_t cycles = profile_value<std::size_t>(
                runner.config(),
                24U,
                80U,
                4U,
                8U);
            const std::uint32_t post_emplace_readers = scale_for_tsan<std::uint32_t>(120U, 3U, 32U);

            const std::uint32_t workers = runner.limits().worker_threads;
            const std::uint32_t pressure_writers = runner.config().run_heavy
                                                       ? std::max<std::uint32_t>(4U, std::min<std::uint32_t>(workers, 16U))
                                                       : std::max<std::uint32_t>(2U, std::min<std::uint32_t>(workers, 8U));
            const std::uint32_t pressure_readers = runner.config().run_heavy
                                                       ? pressure_writers * 6U
                                                       : pressure_writers * 4U;
            const std::size_t pressure_iters = profile_value<std::size_t>(
                runner.config(),
                400U,
                1500U,
                4U,
                100U);

            std::uint64_t storm_reads_ok = 0U;
            std::uint64_t pressure_reads_ok = 0U;
            std::uint64_t pressure_writes_ok = 0U;

            for (std::size_t cycle = 0; cycle < cycles; ++cycle) {
                const bool erased = vault.erase(hot_slot);
                ++metrics.operations;
                expect_true(metrics, erased, "ABA: erase hot slot должен быть успешным");

                auto erased_guard = read_vault[hot_slot];
                ++metrics.operations;
                expect_true(metrics, !erased_guard.valid(), "ABA: read после erase должен быть пустым");

                const std::uint32_t token =
                    0x3A000000U | (static_cast<std::uint32_t>(cycle + 1U) & 0x0000FFFFU);
                const std::size_t reused = vault.emplace(static_cast<int>(token));
                ++metrics.operations;
                expect_equal(metrics, reused, hot_slot, "ABA: emplace должен вернуть тот же индекс hot slot");

                std::vector<std::string> storm_errors(post_emplace_readers);
                run_workers(post_emplace_readers, [&](std::uint32_t reader_id) {
                    auto guard = read_vault[hot_slot];
                    if (!guard.valid()) {
                        std::ostringstream out;
                        out << "ABA storm: invalid guard, cycle=" << cycle
                            << ", reader=" << reader_id;
                        storm_errors[reader_id] = out.str();
                        return;
                    }

                    const int observed = *guard;
                    if (observed != static_cast<int>(token)) {
                        std::ostringstream out;
                        out << "ABA storm: expected exact token after emplace, cycle=" << cycle
                            << ", reader=" << reader_id;
                        storm_errors[reader_id] = out.str();
                    }
                });

                for (const std::string& err : storm_errors) {
                    ++metrics.checks;
                    expect_true(metrics, err.empty(), err.empty() ? "ok" : err);
                }
                metrics.operations += post_emplace_readers;
                storm_reads_ok += post_emplace_readers;

                const std::uint32_t participants = pressure_writers + pressure_readers;
                std::vector<std::string> pressure_errors(participants);
                std::atomic<std::uint64_t> phase_reads{0U};
                std::atomic<std::uint64_t> phase_writes{0U};

                run_workers(participants, [&](std::uint32_t worker_id) {
                    if (worker_id < pressure_writers) {
                        for (std::size_t iter = 0; iter < pressure_iters; ++iter) {
                            auto guard = vault[hot_slot];
                            if (!guard.valid()) {
                                std::ostringstream out;
                                out << "ABA pressure writer invalid, cycle=" << cycle
                                    << ", writer=" << worker_id
                                    << ", iter=" << iter;
                                pressure_errors[worker_id] = out.str();
                                return;
                            }

                            const std::uint32_t current = static_cast<std::uint32_t>(*guard);
                            const std::uint32_t next =
                                (current & 0xFFFF0000U) | ((current + 1U) & 0x0000FFFFU);
                            *guard = static_cast<int>(next);
                            phase_writes.fetch_add(1U, std::memory_order_relaxed);
                        }
                        return;
                    }

                    for (std::size_t iter = 0; iter < pressure_iters; ++iter) {
                        auto guard = read_vault[hot_slot];
                        if (!guard.valid()) {
                            std::ostringstream out;
                            out << "ABA pressure reader invalid, cycle=" << cycle
                                << ", reader=" << worker_id
                                << ", iter=" << iter;
                            pressure_errors[worker_id] = out.str();
                            return;
                        }

                        const std::uint32_t observed = static_cast<std::uint32_t>(*guard);
                        const std::uint32_t observed_tag = observed >> 24U;
                        if (observed_tag != 0x3AU) {
                            std::ostringstream out;
                            out << "ABA pressure reader observed invalid tag, cycle=" << cycle
                                << ", reader=" << worker_id
                                << ", iter=" << iter;
                            pressure_errors[worker_id] = out.str();
                            return;
                        }
                        phase_reads.fetch_add(1U, std::memory_order_relaxed);
                    }
                });

                for (const std::string& err : pressure_errors) {
                    ++metrics.checks;
                    expect_true(metrics, err.empty(), err.empty() ? "ok" : err);
                }

                pressure_reads_ok += phase_reads.load(std::memory_order_relaxed);
                pressure_writes_ok += phase_writes.load(std::memory_order_relaxed);
                metrics.operations += static_cast<std::uint64_t>(participants) * pressure_iters;
            }

            expect_true(metrics, storm_reads_ok > 0U, "ABA storm не выполнил чтения");
            expect_true(metrics, pressure_reads_ok > 0U, "ABA pressure не выполнил чтения");
            expect_true(metrics, pressure_writes_ok > 0U, "ABA pressure не выполнил записи");

            auto final_guard = read_vault[hot_slot];
            ++metrics.operations;
            expect_true(metrics, final_guard.valid(), "ABA: финальный hot slot должен быть валиден");

            std::ostringstream note;
            note << "cycles=" << cycles
                 << ", post_emplace_readers=" << post_emplace_readers
                 << ", pressure_writers=" << pressure_writers
                 << ", pressure_readers=" << pressure_readers
                 << ", pressure_iters=" << pressure_iters
                 << ", storm_reads_ok=" << storm_reads_ok
                 << ", pressure_reads_ok=" << pressure_reads_ok
                 << ", pressure_writes_ok=" << pressure_writes_ok;
            metrics.add_note(note.str());
        });

        runner.run_case("concurrency/int: хаос-пермутации rw/erase/emplace", [&](case_metrics_t& metrics) {
            int_vault_t vault;
            const int_vault_t& read_vault = vault;

            const std::uint32_t workers = runner.limits().worker_threads;
            const std::size_t initial = profile_value<std::size_t>(
                runner.config(),
                24000U,
                180000U,
                8U,
                4000U);

            for (std::size_t idx = 0; idx < initial; ++idx) {
                const std::size_t inserted = vault.push_back(static_cast<int>(idx + 11U));
                ++metrics.operations;
                expect_equal(metrics, inserted, idx, "хаос prefill push_back должен быть последовательным");
            }

            std::atomic<std::size_t> frontier{initial};
            const std::size_t rounds = profile_value<std::size_t>(
                runner.config(),
                4000U,
                22000U,
                8U,
                900U);

            static constexpr std::array<std::uint8_t, 16> script = {
                0U,
                1U,
                0U,
                0U,
                0U,
                1U,
                1U,
                0U,
                2U,
                0U,
                3U,
                1U,
                3U,
                2U,
                0U,
                4U,
            };

            std::vector<std::string> errors(workers);
            std::vector<std::uint64_t> done_per_worker(workers, 0U);

            std::atomic<std::uint64_t> read_after_erase_empty{0U};
            std::atomic<std::uint64_t> read_after_erase_resurrected{0U};
            std::atomic<std::uint64_t> emplace_success{0U};
            std::atomic<std::uint64_t> push_success{0U};

            run_workers(workers, [&](std::uint32_t worker_id) {
                std::mt19937_64 rng(0xA24BAED4963EE407ULL + static_cast<std::uint64_t>(worker_id) * 73ULL);

                std::uint64_t done = 0U;
                bool has_pending_erase_read = false;
                std::size_t pending_erase_index = int_vault_t::invalid_index;

                for (std::size_t round = 0; round < rounds; ++round) {
                    for (std::uint8_t op : script) {
                        const std::size_t snapshot = frontier.load(std::memory_order_relaxed);

                        if (op == 0U) {
                            const std::size_t idx = has_pending_erase_read
                                                        ? pending_erase_index
                                                        : random_index(rng, snapshot + 1U);
                            auto guard = read_vault[idx];
                            if (has_pending_erase_read) {
                                if (guard.valid()) {
                                    read_after_erase_resurrected.fetch_add(1U, std::memory_order_relaxed);
                                } else {
                                    read_after_erase_empty.fetch_add(1U, std::memory_order_relaxed);
                                }
                                has_pending_erase_read = false;
                                pending_erase_index = int_vault_t::invalid_index;
                            } else if (guard.valid()) {
                                volatile int value = *guard;
                                (void)value;
                            }
                            ++done;
                            continue;
                        }

                        if (op == 1U) {
                            const std::size_t idx = random_index(rng, snapshot + 1U);
                            auto guard = vault[idx];
                            if (guard.valid()) {
                                *guard ^= static_cast<int>((worker_id + 1U) << 11U);
                            }
                            ++done;
                            continue;
                        }

                        if (op == 2U) {
                            const std::size_t idx = random_index(rng, snapshot + 1U);
                            if (vault.erase(idx)) {
                                has_pending_erase_read = true;
                                pending_erase_index = idx;
                            }
                            ++done;
                            continue;
                        }

                        if (op == 3U) {
                            const std::size_t idx = vault.emplace(static_cast<int>((rng() ^ 0x5A5A5A5AULL) & 0x7FFFFFFFU));
                            if (idx == int_vault_t::invalid_index) {
                                std::ostringstream out;
                                out << "хаос emplace invalid_index, worker=" << worker_id
                                    << ", round=" << round;
                                errors[worker_id] = out.str();
                                return;
                            }
                            update_frontier(frontier, idx + 1U);
                            emplace_success.fetch_add(1U, std::memory_order_relaxed);
                            ++done;
                            continue;
                        }

                        const std::size_t idx = vault.push_back(static_cast<int>((rng() ^ 0x13579BDFULL) & 0x7FFFFFFFU));
                        if (idx == int_vault_t::invalid_index) {
                            std::ostringstream out;
                            out << "хаос push_back invalid_index, worker=" << worker_id
                                << ", round=" << round;
                            errors[worker_id] = out.str();
                            return;
                        }
                        update_frontier(frontier, idx + 1U);
                        push_success.fetch_add(1U, std::memory_order_relaxed);
                        ++done;
                    }
                }

                done_per_worker[worker_id] = done;
            });

            for (const std::string& err : errors) {
                ++metrics.checks;
                expect_true(metrics, err.empty(), err.empty() ? "ok" : err);
            }

            std::uint64_t total_done = 0U;
            for (std::uint64_t done : done_per_worker) {
                ++metrics.checks;
                expect_true(metrics, done > 0U, "хаос worker не выполнил операций");
                total_done += done;
            }
            metrics.operations += total_done;

            const std::uint64_t empty_after_erase = read_after_erase_empty.load(std::memory_order_relaxed);
            const std::uint64_t resurrected_after_erase = read_after_erase_resurrected.load(std::memory_order_relaxed);
            const std::uint64_t emplaced_total = emplace_success.load(std::memory_order_relaxed);
            const std::uint64_t pushed_total = push_success.load(std::memory_order_relaxed);

            expect_true(metrics, empty_after_erase > 0U, "хаос сценарий не зафиксировал ни одного read-delete-read(empty)");
            expect_true(metrics, emplaced_total > 0U, "хаос сценарий не выполнил emplace");
            expect_true(metrics, pushed_total > 0U, "хаос сценарий не выполнил push_back");

            const std::size_t frontier_final = frontier.load(std::memory_order_relaxed);
            const std::size_t sample_step = std::max<std::size_t>(1U, frontier_final / 20000U);
            std::size_t valid_samples = 0U;
            for (std::size_t idx = 0; idx < frontier_final; idx += sample_step) {
                auto guard = read_vault[idx];
                ++metrics.operations;
                if (guard.valid()) {
                    ++valid_samples;
                }
            }
            expect_true(metrics, valid_samples > 0U, "хаос сценарий оставил контейнер без валидных слотов в выборке");

            std::ostringstream note;
            note << "workers=" << workers
                 << ", rounds=" << rounds
                 << ", script_len=" << script.size()
                 << ", operations_done=" << total_done
                 << ", empty_after_erase=" << empty_after_erase
                 << ", resurrected_after_erase=" << resurrected_after_erase
                 << ", emplaced=" << emplaced_total
                 << ", pushed=" << pushed_total
                 << ", frontier_final=" << frontier_final;
            metrics.add_note(note.str());
        });

        runner.run_case("concurrency/int: хаос-матрица all-ops (threads x volume x sequence)", [&](case_metrics_t& metrics) {
            struct profile_t final {
                const char* name;
                std::uint32_t workers;
                std::size_t initial;
                std::size_t rounds;
                std::size_t hot_span;
            };

            const std::uint32_t worker_limit = runner.limits().worker_threads;
            const std::uint32_t workers_small = std::max<std::uint32_t>(1U, std::min<std::uint32_t>(worker_limit, 4U));
            const std::uint32_t workers_mid = std::max<std::uint32_t>(1U, std::max<std::uint32_t>(workers_small, worker_limit / 2U));
            const std::uint32_t workers_full = std::max<std::uint32_t>(1U, worker_limit);

            std::vector<profile_t> profiles;
            if (runner.config().run_heavy) {
                profiles.push_back(profile_t{
                    "hot-small",
                    workers_small,
                    scale_for_tsan<std::size_t>(18000U, 6U, 3000U),
                    scale_for_tsan<std::size_t>(7000U, 6U, 1200U),
                    scale_for_tsan<std::size_t>(256U, 2U, 128U)});
                profiles.push_back(profile_t{
                    "mid-balanced",
                    workers_mid,
                    scale_for_tsan<std::size_t>(120000U, 8U, 12000U),
                    scale_for_tsan<std::size_t>(11000U, 8U, 1400U),
                    scale_for_tsan<std::size_t>(4096U, 4U, 512U)});
                profiles.push_back(profile_t{
                    "full-wide",
                    workers_full,
                    scale_for_tsan<std::size_t>(360000U, 10U, 24000U),
                    scale_for_tsan<std::size_t>(16000U, 10U, 1600U),
                    scale_for_tsan<std::size_t>(32768U, 8U, 1024U)});
            } else {
                profiles.push_back(profile_t{
                    "hot-small-lite",
                    workers_small,
                    scale_for_tsan<std::size_t>(4000U, 4U, 1000U),
                    scale_for_tsan<std::size_t>(1600U, 4U, 400U),
                    scale_for_tsan<std::size_t>(128U, 2U, 64U)});
                profiles.push_back(profile_t{
                    "wide-lite",
                    workers_full,
                    scale_for_tsan<std::size_t>(24000U, 6U, 3000U),
                    scale_for_tsan<std::size_t>(3200U, 6U, 500U),
                    scale_for_tsan<std::size_t>(2048U, 4U, 256U)});
            }

            static constexpr std::array<std::array<std::uint8_t, 5>, 6> scripts = {{
                {{0U, 1U, 2U, 3U, 4U}},
                {{0U, 2U, 1U, 3U, 4U}},
                {{3U, 1U, 2U, 4U, 0U}},
                {{4U, 2U, 0U, 1U, 3U}},
                {{1U, 0U, 4U, 2U, 3U}},
                {{2U, 3U, 1U, 0U, 4U}},
            }};

            for (const profile_t& profile : profiles) {
                int_vault_t vault;
                const int_vault_t& read_vault = vault;
                std::size_t index_base = int_vault_t::invalid_index;
                std::size_t max_index = 0U;

                for (std::size_t idx = 0; idx < profile.initial; ++idx) {
                    const std::size_t inserted = vault.push_back(static_cast<int>(idx + 101U));
                    ++metrics.operations;
                    expect_true(metrics, inserted != int_vault_t::invalid_index, "matrix prefill push_back invalid_index");
                    index_base = std::min(index_base, inserted);
                    max_index = std::max(max_index, inserted);
                }

                const auto to_physical = [index_base](std::size_t logical_index) noexcept {
                    return index_base + logical_index;
                };

                std::atomic<std::size_t> frontier{(max_index - index_base) + 1U};
                std::vector<std::string> errors(profile.workers);

                std::atomic<std::uint64_t> read_ok{0U};
                std::atomic<std::uint64_t> write_ok{0U};
                std::atomic<std::uint64_t> erase_ok{0U};
                std::atomic<std::uint64_t> emplace_ok{0U};
                std::atomic<std::uint64_t> push_ok{0U};
                std::atomic<std::uint64_t> read_after_erase_empty{0U};
                std::atomic<std::uint64_t> read_after_erase_resurrected{0U};

                run_workers(profile.workers, [&](std::uint32_t worker_id) {
                    std::mt19937_64 rng(0xB492B66FBE98F273ULL + static_cast<std::uint64_t>(worker_id) * 97ULL);
                    const std::array<std::uint8_t, 5>& script = scripts[worker_id % scripts.size()];

                    bool has_pending_erase_read = false;
                    std::size_t pending_erase_index = int_vault_t::invalid_index;

                    for (std::size_t round = 0; round < profile.rounds; ++round) {
                        for (std::size_t step = 0; step < script.size(); ++step) {
                            std::uint8_t op = script[(step + (rng() % script.size())) % script.size()];
                            if ((round & 127U) == 0U && step == 0U) {
                                op = static_cast<std::uint8_t>(rng() % 5U);
                            }

                            const std::size_t snapshot = frontier.load(std::memory_order_relaxed);
                            const std::size_t span = snapshot + 1U;
                            const std::size_t hot = std::max<std::size_t>(1U, std::min<std::size_t>(profile.hot_span, span));
                            const bool hot_pick = (rng() % 100U) < 75U;
                            std::size_t idx = hot_pick ? random_index(rng, hot) : random_index(rng, span);

                            if (op == 0U) {
                                if (has_pending_erase_read) {
                                    idx = pending_erase_index;
                                }

                                auto guard = read_vault[to_physical(idx)];
                                if (has_pending_erase_read) {
                                    if (guard.valid()) {
                                        read_after_erase_resurrected.fetch_add(1U, std::memory_order_relaxed);
                                    } else {
                                        read_after_erase_empty.fetch_add(1U, std::memory_order_relaxed);
                                    }
                                    has_pending_erase_read = false;
                                    pending_erase_index = int_vault_t::invalid_index;
                                } else if (guard.valid()) {
                                    volatile int value = *guard;
                                    (void)value;
                                    read_ok.fetch_add(1U, std::memory_order_relaxed);
                                }
                                continue;
                            }

                            if (op == 1U) {
                                auto guard = vault[to_physical(idx)];
                                if (guard.valid()) {
                                    *guard ^= static_cast<int>((worker_id + 1U) << 9U);
                                    write_ok.fetch_add(1U, std::memory_order_relaxed);
                                }
                                continue;
                            }

                            if (op == 2U) {
                                if (vault.erase(to_physical(idx))) {
                                    erase_ok.fetch_add(1U, std::memory_order_relaxed);
                                    has_pending_erase_read = true;
                                    pending_erase_index = idx;
                                }
                                continue;
                            }

                            if (op == 3U) {
                                const std::size_t emplaced = vault.emplace(static_cast<int>((rng() ^ 0x55AA55AAULL) & 0x7FFFFFFFU));
                                if (emplaced == int_vault_t::invalid_index) {
                                    std::ostringstream out;
                                    out << "matrix emplace invalid_index, profile=" << profile.name
                                        << ", worker=" << worker_id;
                                    errors[worker_id] = out.str();
                                    return;
                                }
                                if (emplaced < index_base) {
                                    std::ostringstream out;
                                    out << "matrix emplace index below base, profile=" << profile.name
                                        << ", worker=" << worker_id;
                                    errors[worker_id] = out.str();
                                    return;
                                }
                                update_frontier(frontier, (emplaced - index_base) + 1U);
                                emplace_ok.fetch_add(1U, std::memory_order_relaxed);
                                continue;
                            }

                            const std::size_t pushed = vault.push_back(static_cast<int>((rng() ^ 0xA5A5A5A5ULL) & 0x7FFFFFFFU));
                            if (pushed == int_vault_t::invalid_index) {
                                std::ostringstream out;
                                out << "matrix push_back invalid_index, profile=" << profile.name
                                    << ", worker=" << worker_id;
                                errors[worker_id] = out.str();
                                return;
                            }
                            if (pushed < index_base) {
                                std::ostringstream out;
                                out << "matrix push_back index below base, profile=" << profile.name
                                    << ", worker=" << worker_id;
                                errors[worker_id] = out.str();
                                return;
                            }
                            update_frontier(frontier, (pushed - index_base) + 1U);
                            push_ok.fetch_add(1U, std::memory_order_relaxed);
                        }
                    }
                });

                for (const std::string& err : errors) {
                    ++metrics.checks;
                    expect_true(metrics, err.empty(), err.empty() ? "ok" : err);
                }

                const std::uint64_t reads = read_ok.load(std::memory_order_relaxed);
                const std::uint64_t writes = write_ok.load(std::memory_order_relaxed);
                const std::uint64_t erases = erase_ok.load(std::memory_order_relaxed);
                const std::uint64_t emplaces = emplace_ok.load(std::memory_order_relaxed);
                const std::uint64_t pushes = push_ok.load(std::memory_order_relaxed);
                const std::uint64_t empty_after_erase = read_after_erase_empty.load(std::memory_order_relaxed);

                metrics.operations += reads + writes + erases + emplaces + pushes;

                expect_true(metrics, reads > 0U, "matrix chaos не выполнил чтения");
                expect_true(metrics, writes > 0U, "matrix chaos не выполнил записи");
                expect_true(metrics, erases > 0U, "matrix chaos не выполнил erase");
                expect_true(metrics, emplaces > 0U, "matrix chaos не выполнил emplace");
                expect_true(metrics, pushes > 0U, "matrix chaos не выполнил push_back");
                expect_true(metrics, empty_after_erase > 0U, "matrix chaos не зафиксировал read-delete-read(empty)");

                const std::size_t frontier_final = frontier.load(std::memory_order_relaxed);
                const std::size_t sample_step = std::max<std::size_t>(1U, frontier_final / 12000U);
                std::size_t valid_samples = 0U;
                for (std::size_t idx = 0; idx < frontier_final; idx += sample_step) {
                    auto guard = read_vault[to_physical(idx)];
                    ++metrics.operations;
                    if (guard.valid()) {
                        ++valid_samples;
                    }
                }
                expect_true(metrics, valid_samples > 0U, "matrix chaos: нет валидных слотов в финальной выборке");

                std::ostringstream note;
                note << "profile=" << profile.name
                     << ", workers=" << profile.workers
                     << ", initial=" << profile.initial
                     << ", rounds=" << profile.rounds
                     << ", hot_span=" << profile.hot_span
                     << ", reads=" << reads
                     << ", writes=" << writes
                     << ", erases=" << erases
                     << ", emplaces=" << emplaces
                     << ", pushes=" << pushes
                     << ", empty_after_erase=" << empty_after_erase
                     << ", index_base=" << index_base
                     << ", frontier_final=" << frontier_final;
                metrics.add_note(note.str());
            }
        });

        runner.run_case("concurrency/complex: all-ops chaos", [&](case_metrics_t& metrics) {
            struct profile_t final {
                const char* name;
                std::uint32_t workers;
                std::size_t initial;
                std::size_t iterations;
                std::size_t hot_span;
            };

            const std::uint32_t worker_limit = runner.limits().worker_threads;
            std::vector<profile_t> profiles;
            if (runner.config().run_heavy) {
                profiles.push_back(profile_t{
                    "complex-mid",
                    std::max<std::uint32_t>(1U, std::min<std::uint32_t>(worker_limit, 6U)),
                    scale_for_tsan<std::size_t>(9000U, 6U, 1500U),
                    scale_for_tsan<std::size_t>(7000U, 6U, 1200U),
                    scale_for_tsan<std::size_t>(1024U, 4U, 256U)});
                profiles.push_back(profile_t{
                    "complex-wide",
                    std::max<std::uint32_t>(1U, std::min<std::uint32_t>(worker_limit, 10U)),
                    scale_for_tsan<std::size_t>(22000U, 8U, 3000U),
                    scale_for_tsan<std::size_t>(12000U, 8U, 1500U),
                    scale_for_tsan<std::size_t>(4096U, 4U, 512U)});
            } else {
                profiles.push_back(profile_t{
                    "complex-lite",
                    std::max<std::uint32_t>(1U, std::min<std::uint32_t>(worker_limit, 4U)),
                    scale_for_tsan<std::size_t>(2200U, 4U, 600U),
                    scale_for_tsan<std::size_t>(1700U, 4U, 450U),
                    scale_for_tsan<std::size_t>(256U, 2U, 64U)});
            }

            for (const profile_t& profile : profiles) {
                thort::vault<complex_record_t> vault;
                const thort::vault<complex_record_t>& read_vault = vault;
                std::size_t index_base = thort::vault<complex_record_t>::invalid_index;
                std::size_t max_index = 0U;

                for (std::size_t idx = 0; idx < profile.initial; ++idx) {
                    const std::size_t inserted = vault.push_back(make_complex(idx + 1U, 24U + (idx % 8U)));
                    ++metrics.operations;
                    expect_true(metrics, inserted != thort::vault<complex_record_t>::invalid_index, "complex prefill push_back invalid_index");
                    index_base = std::min(index_base, inserted);
                    max_index = std::max(max_index, inserted);
                }

                const auto to_physical = [index_base](std::size_t logical_index) noexcept {
                    return index_base + logical_index;
                };

                std::atomic<std::size_t> frontier{(max_index - index_base) + 1U};
                std::vector<std::string> errors(profile.workers);

                std::atomic<std::uint64_t> read_ok{0U};
                std::atomic<std::uint64_t> write_ok{0U};
                std::atomic<std::uint64_t> erase_ok{0U};
                std::atomic<std::uint64_t> emplace_ok{0U};
                std::atomic<std::uint64_t> push_ok{0U};
                std::atomic<std::uint64_t> read_after_erase_empty{0U};

                run_workers(profile.workers, [&](std::uint32_t worker_id) {
                    std::mt19937_64 rng(0xDB4F0B9175AE2165ULL + static_cast<std::uint64_t>(worker_id) * 59ULL);

                    bool has_pending_erase_read = false;
                    std::size_t pending_erase_index = thort::vault<complex_record_t>::invalid_index;

                    for (std::size_t iter = 0; iter < profile.iterations; ++iter) {
                        const std::size_t snapshot = frontier.load(std::memory_order_relaxed);
                        const std::size_t span = snapshot + 1U;
                        const std::size_t hot = std::max<std::size_t>(1U, std::min<std::size_t>(profile.hot_span, span));
                        const bool hot_pick = (rng() % 100U) < 70U;
                        std::size_t idx = hot_pick ? random_index(rng, hot) : random_index(rng, span);

                        const std::uint32_t op = static_cast<std::uint32_t>(rng() % 100U);
                        if (op < 35U) {
                            if (has_pending_erase_read) {
                                idx = pending_erase_index;
                            }

                            auto guard = read_vault[to_physical(idx)];
                            if (has_pending_erase_read) {
                                if (!guard.valid()) {
                                    read_after_erase_empty.fetch_add(1U, std::memory_order_relaxed);
                                }
                                has_pending_erase_read = false;
                                pending_erase_index = thort::vault<complex_record_t>::invalid_index;
                            } else if (guard.valid()) {
                                if (guard->checksum() == 0U || guard->title.empty()) {
                                    std::ostringstream out;
                                    out << "complex read invalid content, profile=" << profile.name
                                        << ", worker=" << worker_id
                                        << ", iter=" << iter;
                                    errors[worker_id] = out.str();
                                    return;
                                }
                                read_ok.fetch_add(1U, std::memory_order_relaxed);
                            }
                            continue;
                        }

                        if (op < 65U) {
                            auto guard = vault[to_physical(idx)];
                            if (guard.valid()) {
                                const std::uint64_t seed =
                                    (static_cast<std::uint64_t>(worker_id) << 40U) ^
                                    (static_cast<std::uint64_t>(iter) << 8U) ^
                                    (rng() & 0xFFULL);
                                *guard = make_complex(seed, 20U + (seed % 12U));
                                write_ok.fetch_add(1U, std::memory_order_relaxed);
                            }
                            continue;
                        }

                        if (op < 80U) {
                            if (vault.erase(to_physical(idx))) {
                                erase_ok.fetch_add(1U, std::memory_order_relaxed);
                                has_pending_erase_read = true;
                                pending_erase_index = idx;
                            }
                            continue;
                        }

                        if (op < 90U) {
                            const std::uint64_t seed =
                                (static_cast<std::uint64_t>(worker_id) << 48U) ^
                                static_cast<std::uint64_t>(iter) ^
                                0xA5A5ULL;
                            const std::size_t emplaced = vault.emplace(make_complex(seed, 18U + (seed % 10U)));
                            if (emplaced == thort::vault<complex_record_t>::invalid_index) {
                                std::ostringstream out;
                                out << "complex emplace invalid_index, profile=" << profile.name
                                    << ", worker=" << worker_id;
                                errors[worker_id] = out.str();
                                return;
                            }
                            if (emplaced < index_base) {
                                std::ostringstream out;
                                out << "complex emplace index below base, profile=" << profile.name
                                    << ", worker=" << worker_id;
                                errors[worker_id] = out.str();
                                return;
                            }
                            update_frontier(frontier, (emplaced - index_base) + 1U);
                            emplace_ok.fetch_add(1U, std::memory_order_relaxed);
                            continue;
                        }

                        const std::uint64_t seed =
                            (static_cast<std::uint64_t>(worker_id) << 44U) ^
                            static_cast<std::uint64_t>(iter) ^
                            0x5A5AULL;
                        const std::size_t pushed = vault.push_back(make_complex(seed, 22U + (seed % 14U)));
                        if (pushed == thort::vault<complex_record_t>::invalid_index) {
                            std::ostringstream out;
                            out << "complex push_back invalid_index, profile=" << profile.name
                                << ", worker=" << worker_id;
                            errors[worker_id] = out.str();
                            return;
                        }
                        if (pushed < index_base) {
                            std::ostringstream out;
                            out << "complex push_back index below base, profile=" << profile.name
                                << ", worker=" << worker_id;
                            errors[worker_id] = out.str();
                            return;
                        }
                        update_frontier(frontier, (pushed - index_base) + 1U);
                        push_ok.fetch_add(1U, std::memory_order_relaxed);
                    }
                });

                for (const std::string& err : errors) {
                    ++metrics.checks;
                    expect_true(metrics, err.empty(), err.empty() ? "ok" : err);
                }

                const std::uint64_t reads = read_ok.load(std::memory_order_relaxed);
                const std::uint64_t writes = write_ok.load(std::memory_order_relaxed);
                const std::uint64_t erases = erase_ok.load(std::memory_order_relaxed);
                const std::uint64_t emplaces = emplace_ok.load(std::memory_order_relaxed);
                const std::uint64_t pushes = push_ok.load(std::memory_order_relaxed);
                const std::uint64_t empty_after_erase = read_after_erase_empty.load(std::memory_order_relaxed);

                metrics.operations += reads + writes + erases + emplaces + pushes;

                expect_true(metrics, reads > 0U, "complex chaos не выполнил чтения");
                expect_true(metrics, writes > 0U, "complex chaos не выполнил записи");
                expect_true(metrics, erases > 0U, "complex chaos не выполнил erase");
                expect_true(metrics, emplaces > 0U, "complex chaos не выполнил emplace");
                expect_true(metrics, pushes > 0U, "complex chaos не выполнил push_back");
                expect_true(metrics, empty_after_erase > 0U, "complex chaos не зафиксировал read-delete-read(empty)");

                const std::size_t frontier_final = frontier.load(std::memory_order_relaxed);
                const std::size_t sample_step = std::max<std::size_t>(1U, frontier_final / 5000U);
                std::size_t valid_samples = 0U;
                for (std::size_t idx = 0; idx < frontier_final; idx += sample_step) {
                    auto guard = read_vault[to_physical(idx)];
                    ++metrics.operations;
                    if (guard.valid()) {
                        expect_true(metrics, guard->checksum() != 0U, "complex checksum не должен быть нулевым в выборке");
                        ++valid_samples;
                    }
                }
                expect_true(metrics, valid_samples > 0U, "complex chaos: нет валидных слотов в финальной выборке");

                std::ostringstream note;
                note << "profile=" << profile.name
                     << ", workers=" << profile.workers
                     << ", initial=" << profile.initial
                     << ", iterations=" << profile.iterations
                     << ", hot_span=" << profile.hot_span
                     << ", reads=" << reads
                     << ", writes=" << writes
                     << ", erases=" << erases
                     << ", emplaces=" << emplaces
                     << ", pushes=" << pushes
                     << ", empty_after_erase=" << empty_after_erase
                     << ", index_base=" << index_base
                     << ", frontier_final=" << frontier_final;
                metrics.add_note(note.str());
            }
        });

        runner.run_case("concurrency/aligned-big: rw/erase/emplace chaos", [&](case_metrics_t& metrics) {
            static_assert(alignof(aligned_blob_8kb_t) <= alignof(std::max_align_t));
            static_assert(alignof(aligned_blob_max_t) <= alignof(std::max_align_t));

            thort::vault<aligned_blob_8kb_t> vault8;
            thort::vault<aligned_blob_max_t> vault_max;
            const thort::vault<aligned_blob_8kb_t>& read_vault8 = vault8;
            const thort::vault<aligned_blob_max_t>& read_vault_max = vault_max;

            const std::uint32_t workers = runner.limits().worker_threads;
            const std::size_t initial = profile_value<std::size_t>(
                runner.config(),
                768U,
                4096U,
                6U,
                256U);
            const std::size_t rounds = profile_value<std::size_t>(
                runner.config(),
                1800U,
                12000U,
                8U,
                450U);

            for (std::size_t idx = 0; idx < initial; ++idx) {
                const std::size_t idx8 = vault8.push_back(make_aligned_blob_8kb(idx + 1U));
                ++metrics.operations;
                expect_equal(metrics, idx8, idx, "aligned 8kb prefill должен быть последовательным");

                const std::size_t idxm = vault_max.push_back(make_aligned_blob_max(idx + 111U));
                ++metrics.operations;
                expect_equal(metrics, idxm, idx, "aligned max prefill должен быть последовательным");
            }

            std::atomic<std::size_t> frontier8{initial};
            std::atomic<std::size_t> frontier_max{initial};

            std::vector<std::string> errors(workers);

            std::atomic<std::uint64_t> read_ops{0U};
            std::atomic<std::uint64_t> write_ops{0U};
            std::atomic<std::uint64_t> erase_ops{0U};
            std::atomic<std::uint64_t> emplace_ops{0U};
            std::atomic<std::uint64_t> push_ops{0U};

            run_workers(workers, [&](std::uint32_t worker_id) {
                std::mt19937_64 rng(0xC6A4A7935BD1E995ULL + static_cast<std::uint64_t>(worker_id) * 41ULL);

                for (std::size_t round = 0; round < rounds; ++round) {
                    const bool use_max = (rng() & 1ULL) != 0ULL;
                    const std::uint32_t op = static_cast<std::uint32_t>(rng() % 100U);

                    if (!use_max) {
                        const std::size_t snapshot = frontier8.load(std::memory_order_relaxed);
                        const std::size_t idx = random_index(rng, snapshot + 1U);

                        if (op < 40U) {
                            auto guard = read_vault8[idx];
                            if (guard.valid()) {
                                volatile std::uint64_t sum = guard->checksum();
                                (void)sum;
                            }
                            read_ops.fetch_add(1U, std::memory_order_relaxed);
                            continue;
                        }

                        if (op < 65U) {
                            auto guard = vault8[idx];
                            if (guard.valid()) {
                                const std::size_t pos = random_index(rng, guard->payload.size());
                                guard->stamp ^= (static_cast<std::uint64_t>(worker_id) << 24U) ^ round;
                                guard->payload[pos] ^= (0x9E3779B97F4A7C15ULL + round);
                                guard->payload[pos] |= 1ULL;
                            }
                            write_ops.fetch_add(1U, std::memory_order_relaxed);
                            continue;
                        }

                        if (op < 80U) {
                            (void)vault8.erase(idx);
                            erase_ops.fetch_add(1U, std::memory_order_relaxed);
                            continue;
                        }

                        if (op < 92U) {
                            const std::size_t emplaced = vault8.emplace(make_aligned_blob_8kb((rng() ^ 0x8BADF00DULL) + round));
                            if (emplaced == thort::vault<aligned_blob_8kb_t>::invalid_index) {
                                std::ostringstream out;
                                out << "aligned 8kb emplace invalid_index, worker=" << worker_id;
                                errors[worker_id] = out.str();
                                return;
                            }
                            update_frontier(frontier8, emplaced + 1U);
                            emplace_ops.fetch_add(1U, std::memory_order_relaxed);
                            continue;
                        }

                        const std::size_t pushed = vault8.push_back(make_aligned_blob_8kb((rng() ^ 0x12344321ULL) + round));
                        if (pushed == thort::vault<aligned_blob_8kb_t>::invalid_index) {
                            std::ostringstream out;
                            out << "aligned 8kb push_back invalid_index, worker=" << worker_id;
                            errors[worker_id] = out.str();
                            return;
                        }
                        update_frontier(frontier8, pushed + 1U);
                        push_ops.fetch_add(1U, std::memory_order_relaxed);
                        continue;
                    }

                    const std::size_t snapshot = frontier_max.load(std::memory_order_relaxed);
                    const std::size_t idx = random_index(rng, snapshot + 1U);

                    if (op < 40U) {
                        auto guard = read_vault_max[idx];
                        if (guard.valid()) {
                            volatile std::uint64_t sum = guard->checksum();
                            (void)sum;
                        }
                        read_ops.fetch_add(1U, std::memory_order_relaxed);
                        continue;
                    }

                    if (op < 65U) {
                        auto guard = vault_max[idx];
                        if (guard.valid()) {
                            const std::size_t pos = random_index(rng, guard->payload.size());
                            guard->stamp ^= (static_cast<std::uint64_t>(worker_id) << 32U) ^ round;
                            guard->payload[pos] ^= static_cast<std::uint8_t>((round + worker_id) & 0xFFU);
                            guard->payload[0] |= 1U;
                        }
                        write_ops.fetch_add(1U, std::memory_order_relaxed);
                        continue;
                    }

                    if (op < 80U) {
                        (void)vault_max.erase(idx);
                        erase_ops.fetch_add(1U, std::memory_order_relaxed);
                        continue;
                    }

                    if (op < 92U) {
                        const std::size_t emplaced = vault_max.emplace(make_aligned_blob_max((rng() ^ 0xDEADBEEFULL) + round));
                        if (emplaced == thort::vault<aligned_blob_max_t>::invalid_index) {
                            std::ostringstream out;
                            out << "aligned max emplace invalid_index, worker=" << worker_id;
                            errors[worker_id] = out.str();
                            return;
                        }
                        update_frontier(frontier_max, emplaced + 1U);
                        emplace_ops.fetch_add(1U, std::memory_order_relaxed);
                        continue;
                    }

                    const std::size_t pushed = vault_max.push_back(make_aligned_blob_max((rng() ^ 0x31415926ULL) + round));
                    if (pushed == thort::vault<aligned_blob_max_t>::invalid_index) {
                        std::ostringstream out;
                        out << "aligned max push_back invalid_index, worker=" << worker_id;
                        errors[worker_id] = out.str();
                        return;
                    }
                    update_frontier(frontier_max, pushed + 1U);
                    push_ops.fetch_add(1U, std::memory_order_relaxed);
                }
            });

            for (const std::string& err : errors) {
                ++metrics.checks;
                expect_true(metrics, err.empty(), err.empty() ? "ok" : err);
            }

            const std::uint64_t reads = read_ops.load(std::memory_order_relaxed);
            const std::uint64_t writes = write_ops.load(std::memory_order_relaxed);
            const std::uint64_t erases = erase_ops.load(std::memory_order_relaxed);
            const std::uint64_t emplaces = emplace_ops.load(std::memory_order_relaxed);
            const std::uint64_t pushes = push_ops.load(std::memory_order_relaxed);
            metrics.operations += reads + writes + erases + emplaces + pushes;

            expect_true(metrics, reads > 0U, "aligned chaos не выполнил чтения");
            expect_true(metrics, writes > 0U, "aligned chaos не выполнил записи");
            expect_true(metrics, erases > 0U, "aligned chaos не выполнил erase");
            expect_true(metrics, emplaces > 0U, "aligned chaos не выполнил emplace");
            expect_true(metrics, pushes > 0U, "aligned chaos не выполнил push_back");

            const std::size_t frontier8_final = frontier8.load(std::memory_order_relaxed);
            const std::size_t frontier_max_final = frontier_max.load(std::memory_order_relaxed);

            std::size_t valid8 = 0U;
            std::size_t valid_max = 0U;

            const std::size_t step8 = std::max<std::size_t>(1U, frontier8_final / 5000U);
            const std::size_t step_max = std::max<std::size_t>(1U, frontier_max_final / 5000U);

            for (std::size_t idx = 0; idx < frontier8_final; idx += step8) {
                auto guard = read_vault8[idx];
                ++metrics.operations;
                if (guard.valid()) {
                    ++valid8;
                }
            }

            for (std::size_t idx = 0; idx < frontier_max_final; idx += step_max) {
                auto guard = read_vault_max[idx];
                ++metrics.operations;
                if (guard.valid()) {
                    ++valid_max;
                }
            }

            expect_true(metrics, valid8 > 0U, "aligned 8kb: нет валидных слотов в финальной выборке");
            expect_true(metrics, valid_max > 0U, "aligned max: нет валидных слотов в финальной выборке");

            std::ostringstream note;
            note << "align8=" << alignof(aligned_blob_8kb_t)
                 << ", align_max=" << alignof(aligned_blob_max_t)
                 << ", initial=" << initial
                 << ", rounds=" << rounds
                 << ", workers=" << workers
                 << ", reads=" << reads
                 << ", writes=" << writes
                 << ", erases=" << erases
                 << ", emplaces=" << emplaces
                 << ", pushes=" << pushes
                 << ", frontier8=" << frontier8_final
                 << ", frontier_max=" << frontier_max_final;
            metrics.add_note(note.str());
        });

        runner.run_case("concurrency/int heavy: глубина дерева + большой объем", [&](case_metrics_t& metrics) {
            int_vault_t vault;
            const int_vault_t& read_vault = vault;
            const bool heavy_profile = runner.config().run_heavy;

            const std::uint32_t workers = runner.limits().worker_threads;
            const std::uint64_t available = runner.limits().mem_available_bytes;

            const std::uint64_t depth_boundary =
                heavy_profile
                    ? (tsan_build_enabled()
                           ? ((1ULL << 18U) + 4096ULL)
                           : ((1ULL << 24U) + 4096ULL))
                    : (tsan_build_enabled()
                           ? ((1ULL << 16U) + 2048ULL)
                           : ((1ULL << 20U) + 4096ULL));
            const std::uint64_t memory_limited_target =
                available / (sizeof(int) * 12ULL);
            const std::uint64_t boundary_slack =
                heavy_profile
                    ? (tsan_build_enabled() ? 80000ULL : 1'000'000ULL)
                    : (tsan_build_enabled() ? 12000ULL : 180000ULL);
            const std::uint64_t target_u64 =
                std::min<std::uint64_t>(memory_limited_target, depth_boundary + boundary_slack);

            if (target_u64 < depth_boundary) {
                std::ostringstream why;
                why << "недостаточно памяти для depth4 boundary: target=" << target_u64;
                skip(why.str());
            }

            const std::size_t target = static_cast<std::size_t>(target_u64);
            std::vector<std::string> fill_errors(workers);

            run_workers(workers, [&](std::uint32_t worker_id) {
                const std::size_t base = target / workers;
                const std::size_t tail = target % workers;
                const std::size_t count = base + ((worker_id < tail) ? 1U : 0U);

                for (std::size_t iter = 0; iter < count; ++iter) {
                    const std::size_t idx = vault.push_back(static_cast<int>((worker_id << 24U) ^ static_cast<std::uint32_t>(iter)));
                    if (idx == int_vault_t::invalid_index) {
                        std::ostringstream out;
                        out << "fill push_back invalid_index, worker=" << worker_id;
                        fill_errors[worker_id] = out.str();
                        return;
                    }
                }
            });

            for (const std::string& err : fill_errors) {
                ++metrics.checks;
                expect_true(metrics, err.empty(), err.empty() ? "ok" : err);
            }

            metrics.operations += target;

            const std::array<std::size_t, 10> probes = {
                0U,
                63U,
                64U,
                4095U,
                4096U,
                262143U,
                262144U,
                static_cast<std::size_t>(depth_boundary - 1ULL),
                static_cast<std::size_t>(depth_boundary),
                target - 1U,
            };

            for (std::size_t probe : probes) {
                if (probe >= target) {
                    continue;
                }
                auto guard = read_vault[probe];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "probe на границе глубины дерева должен быть валиден");
            }

            std::atomic<std::size_t> frontier{target};
            const std::size_t stress_iters = profile_value<std::size_t>(
                runner.config(),
                25000U,
                150000U,
                16U,
                2000U);
            std::vector<std::string> stress_errors(workers);

            run_workers(workers, [&](std::uint32_t worker_id) {
                std::mt19937_64 rng(0x94D049BB133111EBULL + static_cast<std::uint64_t>(worker_id) * 101ULL);
                for (std::size_t iter = 0; iter < stress_iters; ++iter) {
                    const std::size_t snapshot = frontier.load(std::memory_order_relaxed);
                    const std::size_t idx = random_index(rng, snapshot + 1U);
                    const std::uint32_t op = static_cast<std::uint32_t>(rng() % 100U);

                    if (op < 45U) {
                        auto guard = read_vault[idx];
                        if (guard.valid()) {
                            volatile int value = *guard;
                            (void)value;
                        }
                        continue;
                    }

                    if (op < 70U) {
                        auto guard = vault[idx];
                        if (guard.valid()) {
                            *guard += 1;
                        }
                        continue;
                    }

                    if (op < 85U) {
                        (void)vault.erase(idx);
                        continue;
                    }

                    if (op < 95U) {
                        const std::size_t emplaced = vault.emplace(static_cast<int>((rng() ^ 0x1111ULL) & 0x7FFFFFFFU));
                        if (emplaced == int_vault_t::invalid_index) {
                            std::ostringstream out;
                            out << "stress emplace invalid_index, worker=" << worker_id;
                            stress_errors[worker_id] = out.str();
                            return;
                        }
                        update_frontier(frontier, emplaced + 1U);
                        continue;
                    }

                    const std::size_t appended = vault.push_back(static_cast<int>(rng() & 0x7FFFFFFFU));
                    if (appended == int_vault_t::invalid_index) {
                        std::ostringstream out;
                        out << "stress push_back invalid_index, worker=" << worker_id;
                        stress_errors[worker_id] = out.str();
                        return;
                    }
                    update_frontier(frontier, appended + 1U);
                }
            });

            for (const std::string& err : stress_errors) {
                ++metrics.checks;
                expect_true(metrics, err.empty(), err.empty() ? "ok" : err);
            }

            metrics.operations += static_cast<std::uint64_t>(workers) * stress_iters;

            const std::size_t frontier_final = frontier.load(std::memory_order_relaxed);
            expect_true(metrics, frontier_final >= static_cast<std::size_t>(depth_boundary), "после stress frontier неожиданно ниже depth boundary");

            auto depth4_guard = read_vault[static_cast<std::size_t>(depth_boundary - 1ULL)];
            ++metrics.operations;
            expect_true(metrics, depth4_guard.valid(), "проверка у границы depth перед порогом невалидна");

            auto depth4_guard_next = read_vault[static_cast<std::size_t>(depth_boundary)];
            ++metrics.operations;
            expect_true(metrics, depth4_guard_next.valid(), "проверка после depth boundary невалидна");

            std::ostringstream note;
            note << "fill_target=" << target
                 << ", depth_boundary=" << depth_boundary
                 << ", stress_iters/worker=" << stress_iters
                 << ", workers=" << workers
                 << ", frontier_final=" << frontier_final;
            metrics.add_note(note.str());
            metrics.add_note(heavy_profile ? "Режим heavy: полный профиль." : "Режим light: пониженный профиль без skip.");
        });

        runner.run_case("concurrency/blob32k heavy: память + cpu давление", [&](case_metrics_t& metrics) {
            thort::vault<blob_32kb_t> vault;
            const thort::vault<blob_32kb_t>& read_vault = vault;
            const bool heavy_profile = runner.config().run_heavy;

            const std::uint32_t workers = runner.limits().worker_threads;
            const std::uint64_t available = runner.limits().mem_available_bytes;
            const std::uint64_t item_size = sizeof(blob_32kb_t);

            const std::uint64_t raw = (item_size == 0ULL) ? 0ULL : (available / (item_size * 18ULL));
            const std::uint64_t clamped =
                heavy_profile
                    ? (tsan_build_enabled()
                           ? std::clamp<std::uint64_t>(raw, 512ULL, 4096ULL)
                           : std::clamp<std::uint64_t>(raw, 8192ULL, 65536ULL))
                    : (tsan_build_enabled()
                           ? std::clamp<std::uint64_t>(raw, 256ULL, 2048ULL)
                           : std::clamp<std::uint64_t>(raw, 1024ULL, 8192ULL));
            const std::size_t total_items = static_cast<std::size_t>(clamped);

            const std::size_t min_items = heavy_profile
                                              ? (tsan_build_enabled() ? 512U : 8192U)
                                              : (tsan_build_enabled() ? 256U : 1024U);
            if (total_items < min_items) {
                skip("недостаточно памяти для blob32k heavy сценария");
            }

            std::vector<std::string> fill_errors(workers);
            std::vector<std::vector<std::size_t>> inserted_indices(workers);
            run_workers(workers, [&](std::uint32_t worker_id) {
                const std::size_t base = total_items / workers;
                const std::size_t tail = total_items % workers;
                const std::size_t count = base + ((worker_id < tail) ? 1U : 0U);
                inserted_indices[worker_id].reserve(count);

                for (std::size_t iter = 0; iter < count; ++iter) {
                    const std::size_t idx = vault.push_back(make_blob(static_cast<std::uint64_t>(worker_id) << 32U | iter));
                    if (idx == thort::vault<blob_32kb_t>::invalid_index) {
                        std::ostringstream out;
                        out << "blob fill invalid_index, worker=" << worker_id;
                        fill_errors[worker_id] = out.str();
                        return;
                    }
                    inserted_indices[worker_id].push_back(idx);
                }
            });

            for (const std::string& err : fill_errors) {
                ++metrics.checks;
                expect_true(metrics, err.empty(), err.empty() ? "ok" : err);
            }
            metrics.operations += total_items;

            std::vector<std::size_t> all_indices;
            all_indices.reserve(total_items);
            for (const auto& per_worker : inserted_indices) {
                all_indices.insert(all_indices.end(), per_worker.begin(), per_worker.end());
            }

            expect_equal(metrics, all_indices.size(), total_items, "blob fill собрал неполный набор индексов");

            {
                std::vector<std::size_t> sorted = all_indices;
                std::sort(sorted.begin(), sorted.end());
                for (std::size_t idx = 1; idx < sorted.size(); ++idx) {
                    ++metrics.checks;
                    expect_true(metrics, sorted[idx] != sorted[idx - 1], "blob fill обнаружил дублирующийся индекс");
                }
            }

            const std::size_t sample_step = std::max<std::size_t>(1U, all_indices.size() / 4096U);
            std::size_t samples = 0U;
            for (std::size_t pos = 0; pos < all_indices.size(); pos += sample_step) {
                auto guard = read_vault[all_indices[pos]];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "blob sample guard невалиден после заполнения");
                expect_true(metrics, guard->checksum() != 0U, "blob checksum не должен быть нулевым");
                ++samples;
            }

            const std::size_t write_iters = scale_for_tsan<std::size_t>(14000U, 10U, 400U);
            std::vector<std::string> write_errors(workers);
            std::atomic<std::uint64_t> writes_ok{0U};

            run_workers(workers, [&](std::uint32_t worker_id) {
                std::mt19937_64 rng(0x2545F4914F6CDD1DULL + static_cast<std::uint64_t>(worker_id) * 13ULL);
                for (std::size_t iter = 0; iter < write_iters; ++iter) {
                    const std::size_t pos = random_index(rng, all_indices.size());
                    auto guard = vault[all_indices[pos]];
                    if (!guard.valid()) {
                        continue;
                    }

                    guard->stamp ^= (static_cast<std::uint64_t>(worker_id) << 40U) ^ static_cast<std::uint64_t>(iter);
                    guard->payload[0] ^= static_cast<std::uint8_t>((iter + worker_id) & 0xFFU);
                    writes_ok.fetch_add(1U, std::memory_order_relaxed);
                }
            });

            for (const std::string& err : write_errors) {
                ++metrics.checks;
                expect_true(metrics, err.empty(), err.empty() ? "ok" : err);
            }

            metrics.operations += static_cast<std::uint64_t>(workers) * write_iters;
            expect_true(metrics, writes_ok.load(std::memory_order_relaxed) > 0U, "blob write pressure не выполнил ни одной записи");

            for (std::size_t pos = sample_step; pos < all_indices.size(); pos += sample_step) {
                auto guard = read_vault[all_indices[pos]];
                ++metrics.operations;
                if (guard.valid()) {
                    expect_true(metrics, guard->checksum() != 0U, "blob sample checksum стал нулем после write pressure");
                }
            }

            std::ostringstream note;
            note << "blob_items=" << total_items
                 << ", sample_points=" << samples
                 << ", workers=" << workers
                 << ", write_iters/worker=" << write_iters
                 << ", successful_writes=" << writes_ok.load(std::memory_order_relaxed);
            metrics.add_note(note.str());
            metrics.add_note(heavy_profile ? "Режим heavy: полный профиль." : "Режим light: пониженный профиль без skip.");
        });
    }

}  // namespace thort::tests
