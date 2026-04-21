#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <include/thort/vault.hpp>
#include <new>
#include <random>
#include <sstream>
#include <tests/test_support.hpp>
#include <tests/test_types.hpp>
#include <utility>
#include <vector>

namespace thort::tests {

    namespace {

        using int_vault_t = thort::vault<int>;

        [[nodiscard]] std::size_t compute_blob_count(const runner_t& runner, bool heavy) {
            const std::uint64_t available = runner.limits().mem_available_bytes;
            const std::uint64_t item_bytes = sizeof(blob_32kb_t);
            const std::uint64_t budget = heavy ? (available / 20ULL) : (available / 128ULL);
            const std::uint64_t raw = (item_bytes == 0ULL) ? 0ULL : (budget / item_bytes);

            const std::uint64_t min_count = heavy ? 4096ULL : 512ULL;
            const std::uint64_t max_count = heavy ? 32768ULL : 4096ULL;
            const std::uint64_t clamped = std::clamp(raw, min_count, max_count);
            const std::uint64_t tuned = scale_for_tsan<std::uint64_t>(
                clamped,
                heavy ? 8ULL : 6ULL,
                heavy ? 256ULL : 64ULL);
            return static_cast<std::size_t>(tuned);
        }

    }  // namespace

    void register_core_tests(runner_t& runner) {
        runner.run_case("core/int: push_back + read + write", [&](case_metrics_t& metrics) {
            int_vault_t vault;
            const std::size_t count = profile_value<std::size_t>(
                runner.config(),
                50000U,
                200000U,
                8U,
                5000U);

            for (std::size_t idx = 0; idx < count; ++idx) {
                const int value = static_cast<int>(idx * 3U + 1U);
                const std::size_t inserted = vault.push_back(value);
                ++metrics.operations;
                expect_equal(metrics, inserted, idx, "push_back must return sequential index");
            }

            const std::size_t sample_step = (count > 100000U) ? 7U : 1U;
            for (std::size_t idx = 0; idx < count; idx += sample_step) {
                auto guard = vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "guard must be valid after push_back");
                const int expected = static_cast<int>(idx * 3U + 1U);
                expect_equal(metrics, *guard, expected, "read value mismatch");
            }

            for (std::size_t idx = 0; idx < count; idx += 11U) {
                auto guard = vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "write_guard must be valid");
                *guard += 5;
            }

            for (std::size_t idx = 0; idx < count; idx += 11U) {
                auto guard = vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "guard must be valid after write");
                const int expected = static_cast<int>(idx * 3U + 6U);
                expect_equal(metrics, *guard, expected, "write through write_guard did not persist");
            }

            std::ostringstream note;
            note << "Volume: " << count << " int elements";
            metrics.add_note(note.str());
        });

        runner.run_case("core/int: erase + emplace reuse", [&](case_metrics_t& metrics) {
            int_vault_t vault;
            const std::size_t count = profile_value<std::size_t>(
                runner.config(),
                4096U,
                32768U,
                8U,
                1024U);

            for (std::size_t idx = 0; idx < count; ++idx) {
                const std::size_t inserted = vault.push_back(static_cast<int>(idx));
                ++metrics.operations;
                expect_equal(metrics, inserted, idx, "push_back index must be sequential");
            }

            std::vector<std::uint8_t> erased(count, 0U);
            std::size_t erased_total = 0;
            for (std::size_t idx = 0; idx < count; idx += 3U) {
                const bool erased_now = vault.erase(idx);
                ++metrics.operations;
                expect_true(metrics, erased_now, "erase must return true for an existing index");

                const bool erased_again = vault.erase(idx);
                ++metrics.operations;
                expect_true(metrics, erased_again, "repeated erase of an existing slot must also be true");

                erased[idx] = 1U;
                ++erased_total;
            }

            std::vector<std::uint8_t> reused(count, 0U);
            for (std::size_t iter = 0; iter < erased_total; ++iter) {
                const std::size_t reused_idx = vault.emplace(static_cast<int>(1000000U + iter));
                ++metrics.operations;
                expect_true(metrics, reused_idx < count, "expected reuse instead of frontier growth");
                expect_true(metrics, erased[reused_idx] != 0U, "emplace must pick only previously erased slots");
                expect_true(metrics, reused[reused_idx] == 0U, "reused index must not repeat");
                reused[reused_idx] = 1U;
            }

            const std::size_t frontier_idx = vault.emplace(777);
            ++metrics.operations;
            expect_equal(metrics, frontier_idx, count, "after reuse is exhausted, a new frontier must begin");

            metrics.add_note("Verified full erase->reuse->frontier cycle without container changes.");
        });

        runner.run_case("core/int: survivor slot integrity after mass reuse", [&](case_metrics_t& metrics) {
            int_vault_t vault;

            const std::size_t count = profile_value<std::size_t>(
                runner.config(),
                7000U,
                50000U,
                8U,
                1400U);

            for (std::size_t idx = 0; idx < count; ++idx) {
                const std::size_t inserted = vault.push_back(static_cast<int>(idx + 1000U));
                ++metrics.operations;
                expect_equal(metrics, inserted, idx, "prefill push_back must stay sequential");
            }

            std::vector<std::uint8_t> erased_flags(count, 0U);
            std::size_t erased_total = 0U;
            for (std::size_t idx = 1; idx < count; idx += 3U) {
                const bool erased = vault.erase(idx);
                ++metrics.operations;
                expect_true(metrics, erased, "erase for selected index must return true");
                erased_flags[idx] = 1U;
                ++erased_total;
            }

            for (std::size_t iter = 0; iter < erased_total; ++iter) {
                const std::size_t idx = vault.emplace(static_cast<int>(700000U + iter));
                ++metrics.operations;
                expect_true(metrics, idx < count, "reuse must stay within the existing range");
                expect_true(metrics, erased_flags[idx] != 0U, "reuse must not touch survivor indices");
            }

            std::vector<std::uint8_t> seen_new(erased_total, 0U);
            std::size_t seen_new_total = 0U;
            std::size_t survivors_verified = 0U;

            for (std::size_t idx = 0; idx < count; ++idx) {
                auto guard = vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "after refill each slot in range must be valid");

                if (erased_flags[idx] == 0U) {
                    const int expected = static_cast<int>(idx + 1000U);
                    expect_equal(metrics, *guard, expected, "survivor value was corrupted after mass reuse");
                    ++survivors_verified;
                    continue;
                }

                const int value = *guard;
                expect_true(metrics, value >= 700000, "reused slot contains value below expected range");
                expect_true(
                    metrics,
                    value < static_cast<int>(700000U + erased_total),
                    "reused slot contains value outside issued token range");

                const std::size_t token = static_cast<std::size_t>(value - 700000);
                expect_true(metrics, seen_new[token] == 0U, "token after reuse must not repeat");
                seen_new[token] = 1U;
                ++seen_new_total;
            }

            expect_equal(metrics, seen_new_total, erased_total, "not all refill tokens are present in container");
            expect_equal(metrics, survivors_verified, count - erased_total, "not all survivor slots were verified");

            std::ostringstream note;
            note << "count=" << count
                 << ", erased=" << erased_total
                 << ", survivors=" << (count - erased_total);
            metrics.add_note(note.str());
            metrics.add_note("This test verifies that mass reuse does not corrupt non-erased values.");
        });

        runner.run_case("core/int: full crate erase + recreate without neighbor corruption", [&](case_metrics_t& metrics) {
            int_vault_t vault;

            static constexpr std::size_t crate_slots = 64U;
            static constexpr std::size_t crates_total = 3U;
            static constexpr std::size_t total = crate_slots * crates_total;
            static constexpr std::size_t target_begin = crate_slots;
            static constexpr std::size_t target_end = target_begin + crate_slots;

            const std::size_t cycles = profile_value<std::size_t>(
                runner.config(),
                40U,
                240U,
                8U,
                8U);

            std::vector<int> baseline(total, 0);
            for (std::size_t idx = 0; idx < total; ++idx) {
                baseline[idx] = static_cast<int>(100000U + idx);
                const std::size_t inserted = vault.push_back(baseline[idx]);
                ++metrics.operations;
                expect_equal(metrics, inserted, idx, "prefill for crate-cycle must be sequential");
            }

            const auto verify_neighbors = [&]() {
                for (std::size_t idx = 0; idx < target_begin; ++idx) {
                    auto guard = vault[idx];
                    ++metrics.operations;
                    expect_true(metrics, guard.valid(), "left neighbor crate must stay valid");
                    expect_equal(metrics, *guard, baseline[idx], "left neighbor crate was corrupted after erase/recreate");
                }

                for (std::size_t idx = target_end; idx < total; ++idx) {
                    auto guard = vault[idx];
                    ++metrics.operations;
                    expect_true(metrics, guard.valid(), "right neighbor crate must stay valid");
                    expect_equal(metrics, *guard, baseline[idx], "right neighbor crate was corrupted after erase/recreate");
                }
            };

            for (std::size_t cycle = 0; cycle < cycles; ++cycle) {
                for (std::size_t step = 0; step < crate_slots; ++step) {
                    const std::size_t off = (step * 17U + 5U) & (crate_slots - 1U);
                    const std::size_t idx = target_begin + off;
                    const bool erased = vault.erase(idx);
                    ++metrics.operations;
                    expect_true(metrics, erased, "full target-crate erase: erase must return true");
                }

                for (std::size_t off = 0; off < crate_slots; ++off) {
                    auto guard = vault[target_begin + off];
                    ++metrics.operations;
                    expect_true(metrics, !guard.valid(), "after full erase all target slots must be empty");
                }

                verify_neighbors();

                const int token_base = static_cast<int>(700000000U + cycle * 256U);
                std::vector<std::uint8_t> seen_slots(crate_slots, 0U);
                for (std::size_t iter = 0; iter < crate_slots; ++iter) {
                    const std::size_t idx = vault.emplace(token_base + static_cast<int>(iter));
                    ++metrics.operations;
                    expect_true(
                        metrics,
                        idx >= target_begin && idx < target_end,
                        "after dealloc/recreate emplace must return target-crate index");

                    const std::size_t local = idx - target_begin;
                    expect_true(metrics, seen_slots[local] == 0U, "within one recreate cycle target-crate index must not repeat");
                    seen_slots[local] = 1U;
                }

                std::vector<std::uint8_t> seen_tokens(crate_slots, 0U);
                for (std::size_t off = 0; off < crate_slots; ++off) {
                    auto guard = vault[target_begin + off];
                    ++metrics.operations;
                    expect_true(metrics, guard.valid(), "after refill target-crate slot must be valid");

                    const int value = *guard;
                    expect_true(metrics, value >= token_base, "recreate value is below expected range");
                    expect_true(
                        metrics,
                        value < token_base + static_cast<int>(crate_slots),
                        "recreate value is above expected range");

                    const std::size_t token = static_cast<std::size_t>(value - token_base);
                    expect_true(metrics, seen_tokens[token] == 0U, "recreate token must not repeat in target-crate");
                    seen_tokens[token] = 1U;
                }

                verify_neighbors();
            }

            std::ostringstream note;
            note << "cycles=" << cycles
                 << ", target_range=[" << target_begin << ", " << (target_end - 1U) << "]"
                 << ", neighbors_checked=" << (total - crate_slots);
            metrics.add_note(note.str());
            metrics.add_note("This case intentionally exercises a full EMPTY->recreate cycle of one crate.");
        });

        runner.run_case("core/int: phased full crate erase + survivor checks", [&](case_metrics_t& metrics) {
            int_vault_t vault;

            static constexpr std::size_t crate_slots = 64U;
            static constexpr std::size_t crates_total = 8U;
            static constexpr std::size_t total = crate_slots * crates_total;

            std::vector<int> baseline(total, 0);
            for (std::size_t idx = 0; idx < total; ++idx) {
                baseline[idx] = static_cast<int>(200000U + idx);
                const std::size_t inserted = vault.push_back(baseline[idx]);
                ++metrics.operations;
                expect_equal(metrics, inserted, idx, "prefill for phased-crates must be sequential");
            }

            std::vector<std::uint8_t> ever_erased(total, 0U);
            std::vector<std::uint8_t> free_slots(total, 0U);
            std::size_t free_total = 0U;
            std::size_t erased_total = 0U;

            const auto erase_full_crate = [&](std::size_t crate_id) {
                const std::size_t begin = crate_id * crate_slots;
                for (std::size_t step = 0; step < crate_slots; ++step) {
                    const std::size_t off = (step * 9U + 7U) & (crate_slots - 1U);
                    const std::size_t idx = begin + off;
                    const bool erased = vault.erase(idx);
                    ++metrics.operations;
                    expect_true(metrics, erased, "phase full-crate erase must return true");

                    if (free_slots[idx] == 0U) {
                        free_slots[idx] = 1U;
                        ever_erased[idx] = 1U;
                        ++free_total;
                        ++erased_total;
                    }
                }
            };

            static constexpr std::size_t phase_crates[3] = {2U, 5U, 1U};
            const int refill_floor = 930000000;
            int refill_token = refill_floor;

            for (std::size_t phase = 0; phase < 3U; ++phase) {
                erase_full_crate(phase_crates[phase]);

                const std::size_t burst = 19U + phase * 11U;
                for (std::size_t iter = 0; iter < burst && free_total > 0U; ++iter) {
                    const std::size_t idx = vault.emplace(refill_token++);
                    ++metrics.operations;

                    expect_true(metrics, idx < total, "phase refill must stay within prefill range");
                    expect_true(metrics, free_slots[idx] != 0U, "phase refill must consume only free slots");

                    free_slots[idx] = 0U;
                    --free_total;
                }
            }

            while (free_total > 0U) {
                const std::size_t idx = vault.emplace(refill_token++);
                ++metrics.operations;

                expect_true(metrics, idx < total, "final refill must stay within prefill range");
                expect_true(metrics, free_slots[idx] != 0U, "final refill must close only free slots");

                free_slots[idx] = 0U;
                --free_total;
            }

            std::vector<std::uint8_t> seen_tokens(erased_total, 0U);
            std::size_t seen_erased = 0U;
            std::size_t survivors_verified = 0U;

            for (std::size_t idx = 0; idx < total; ++idx) {
                auto guard = vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "after phased refill each index must be valid");

                if (ever_erased[idx] == 0U) {
                    expect_equal(metrics, *guard, baseline[idx], "survivor slot changed after phased erase/refill");
                    ++survivors_verified;
                    continue;
                }

                const int value = *guard;
                expect_true(metrics, value >= refill_floor, "reused slot contains value below refill_floor");
                expect_true(
                    metrics,
                    value < refill_floor + static_cast<int>(erased_total),
                    "reused slot contains value above refill token range");

                const std::size_t token = static_cast<std::size_t>(value - refill_floor);
                expect_true(metrics, seen_tokens[token] == 0U, "refill token must not duplicate");
                seen_tokens[token] = 1U;
                ++seen_erased;
            }

            expect_equal(metrics, survivors_verified, total - erased_total, "not all survivor slots were checked");
            expect_equal(metrics, seen_erased, erased_total, "not all erased slots were correctly refilled");

            std::ostringstream note;
            note << "total=" << total
                 << ", erased_total=" << erased_total
                 << ", survivors=" << (total - erased_total)
                 << ", phases=3";
            metrics.add_note(note.str());
            metrics.add_note("This case covers phased deletes across multiple regions with intermediate refill bursts.");
        });

        runner.run_case("core/int: reference-model consistency all-ops", [&](case_metrics_t& metrics) {
            int_vault_t vault;

            std::vector<int> model_values;
            std::vector<std::uint8_t> model_live;

            std::size_t frontier = 0U;
            std::size_t live_count = 0U;

            const std::size_t bootstrap = profile_value<std::size_t>(
                runner.config(),
                4096U,
                32768U,
                8U,
                1024U);
            const std::size_t rounds = profile_value<std::size_t>(
                runner.config(),
                30000U,
                200000U,
                8U,
                3000U);

            model_values.reserve(bootstrap + 4096U);
            model_live.reserve(bootstrap + 4096U);

            for (std::size_t idx = 0; idx < bootstrap; ++idx) {
                const int value = static_cast<int>((idx * 31U + 7U) & 0x7FFFFFFFU);
                const std::size_t inserted = vault.push_back(value);
                ++metrics.operations;
                expect_equal(metrics, inserted, idx, "model prefill push_back must be sequential");

                model_values.push_back(value);
                model_live.push_back(1U);
                ++frontier;
                ++live_count;
            }

            std::mt19937_64 rng(0x7A5B22367996DCFDULL);
            std::uint64_t unexpected_fallback = 0U;
            std::uint64_t overwrite_hits = 0U;

            const auto is_live = [&](std::size_t idx) noexcept {
                return (idx < frontier) && (model_live[idx] != 0U);
            };

            for (std::size_t iter = 0; iter < rounds; ++iter) {
                if ((iter & 255U) == 0U && frontier >= 64U) {
                    const std::size_t crates = (frontier + 63U) / 64U;
                    const std::size_t crate = rng() % crates;
                    const std::size_t begin = crate * 64U;
                    const std::size_t end = std::min(frontier, begin + 64U);

                    for (std::size_t idx = begin; idx < end; ++idx) {
                        const bool erased = vault.erase(idx);
                        ++metrics.operations;
                        expect_true(metrics, erased, "model full-crate erase must succeed");

                        if (model_live[idx] != 0U) {
                            model_live[idx] = 0U;
                            --live_count;
                        }
                    }
                }

                const std::uint32_t op = static_cast<std::uint32_t>(rng() % 100U);

                if (op < 28U) {
                    const std::size_t idx = rng() % (frontier + 128U);
                    auto guard = vault[idx];
                    ++metrics.operations;

                    const bool expected = is_live(idx);
                    expect_equal(metrics, guard.valid(), expected, "model read: valid flag mismatch with reference");
                    if (expected) {
                        expect_equal(metrics, *guard, model_values[idx], "model read: value mismatch with reference");
                    }
                    continue;
                }

                if (op < 50U) {
                    const std::size_t idx = rng() % (frontier + 128U);
                    auto guard = vault[idx];
                    ++metrics.operations;

                    const bool expected = is_live(idx);
                    expect_equal(metrics, guard.valid(), expected, "model write: valid flag mismatch with reference");
                    if (expected) {
                        const int next = static_cast<int>((rng() ^ (static_cast<std::uint64_t>(idx) << 7U)) & 0x7FFFFFFFULL);
                        *guard = next;
                        model_values[idx] = next;
                    }
                    continue;
                }

                if (op < 72U) {
                    const std::size_t idx = rng() % (frontier + 128U);
                    const bool erased = vault.erase(idx);
                    ++metrics.operations;

                    const bool expected = idx < frontier;
                    expect_equal(metrics, erased, expected, "model erase: result mismatch with reference");
                    if (expected && model_live[idx] != 0U) {
                        model_live[idx] = 0U;
                        --live_count;
                    }
                    continue;
                }

                const std::size_t frontier_before = frontier;
                const std::size_t free_before = frontier_before - live_count;
                const int token = static_cast<int>(0x3A000000U | static_cast<std::uint32_t>(iter & 0x00FFFFFFU));

                const std::size_t idx = vault.emplace(token);
                ++metrics.operations;
                expect_true(metrics, idx != int_vault_t::invalid_index, "model emplace returned invalid_index");

                if (idx < frontier_before) {
                    if (model_live[idx] != 0U) {
                        ++overwrite_hits;
                    }
                    model_values[idx] = token;
                    if (model_live[idx] == 0U) {
                        model_live[idx] = 1U;
                        ++live_count;
                    }
                } else {
                    expect_equal(metrics, idx, frontier_before, "model emplace expanded frontier by more than one step");
                    if (free_before > 0U) {
                        ++unexpected_fallback;
                    }

                    model_values.push_back(token);
                    model_live.push_back(1U);
                    ++frontier;
                    ++live_count;
                }

                if ((iter & 511U) == 0U && frontier > 0U) {
                    for (std::size_t probe = 0; probe < 32U; ++probe) {
                        const std::size_t probe_idx = rng() % frontier;
                        auto guard = vault[probe_idx];
                        ++metrics.operations;

                        const bool expected = model_live[probe_idx] != 0U;
                        expect_equal(metrics, guard.valid(), expected, "model periodic check: valid flag mismatch");
                        if (expected) {
                            expect_equal(metrics, *guard, model_values[probe_idx], "model periodic check: value mismatch");
                        }
                    }
                }
            }

            for (std::size_t idx = 0; idx < frontier; ++idx) {
                auto guard = vault[idx];
                ++metrics.operations;

                const bool expected = model_live[idx] != 0U;
                expect_equal(metrics, guard.valid(), expected, "model final check: valid flag mismatch");
                if (expected) {
                    expect_equal(metrics, *guard, model_values[idx], "model final check: value mismatch");
                }
            }

            expect_equal(metrics, unexpected_fallback, std::uint64_t(0), "single-thread emplace must not fall back to push_back when free slots exist");
            expect_equal(metrics, overwrite_hits, std::uint64_t(0), "emplace must not hit occupied slots in reference model");

            std::ostringstream note;
            note << "bootstrap=" << bootstrap
                 << ", rounds=" << rounds
                 << ", frontier=" << frontier
                 << ", live=" << live_count;
            metrics.add_note(note.str());
            metrics.add_note("This case checks container consistency against a reference model after all-ops and full-crate erase cycles.");
        });

        runner.run_case("core/int: invalid cases + guard moves", [&](case_metrics_t& metrics) {
            int_vault_t vault;

            {
                auto guard = vault[0];
                ++metrics.operations;
                expect_true(metrics, !guard.valid(), "read from empty container must be invalid");
            }

            {
                auto guard = vault[0];
                ++metrics.operations;
                expect_true(metrics, !guard.valid(), "write to empty container must be invalid");
            }

            const bool erased_empty = vault.erase(0);
            ++metrics.operations;
            expect_true(metrics, !erased_empty, "erase on empty index must return false");

            const std::size_t idx = vault.push_back(10);
            ++metrics.operations;
            expect_equal(metrics, idx, std::size_t(0), "first push_back must return 0");

            {
                auto wg_move_a = vault[idx];
                ++metrics.operations;
                expect_true(metrics, wg_move_a.valid(), "guard must be valid");

                auto wg_move_b(std::move(wg_move_a));
                ++metrics.operations;
                expect_true(metrics, wg_move_b.valid(), "move-constructed guard must be valid");
                expect_true(metrics, !wg_move_a.valid(), "moved-from guard must become invalid");
            }

            {
                auto wg_a = vault[idx];
                ++metrics.operations;
                expect_true(metrics, wg_a.valid(), "write_guard must be valid");

                auto wg_b = std::move(wg_a);
                ++metrics.operations;
                expect_true(metrics, wg_b.valid(), "move-assigned write_guard must be valid");
                expect_true(metrics, !wg_a.valid(), "moved-from write_guard must become invalid");

                *wg_b = 42;
            }

            {
                auto rg_after = vault[idx];
                ++metrics.operations;
                expect_true(metrics, rg_after.valid(), "read after write_guard must be valid");
                expect_equal(metrics, *rg_after, 42, "new value did not persist");
            }

            const bool erased = vault.erase(idx);
            ++metrics.operations;
            expect_true(metrics, erased, "erase on existing index must return true");

            auto rg_erased = vault[idx];
            ++metrics.operations;
            expect_true(metrics, !rg_erased.valid(), "read after erase must be invalid");

            auto wg_erased = vault[idx];
            ++metrics.operations;
            expect_true(metrics, !wg_erased.valid(), "write after erase must be invalid");
        });

        runner.run_case("core/int: batch push_back isolation across instances", [&](case_metrics_t& metrics) {
            struct vault_slot_t final {
                alignas(int_vault_t) unsigned char storage[sizeof(int_vault_t)]{};
                int_vault_t* ptr = nullptr;

                void construct() {
                    destroy();
                    ptr = new (static_cast<void*>(storage)) int_vault_t();
                }

                void destroy() noexcept {
                    if (ptr) {
                        ptr->~vault();
                        ptr = nullptr;
                    }
                }

                ~vault_slot_t() {
                    destroy();
                }
            };

            constexpr std::size_t first_pass_pushes = 17U;
            constexpr std::size_t second_pass_pushes = 96U;

            vault_slot_t slot;

            slot.construct();
            for (std::size_t idx = 0; idx < first_pass_pushes; ++idx) {
                const std::size_t inserted = slot.ptr->push_back(static_cast<int>(idx + 1U));
                ++metrics.operations;
                expect_equal(metrics, inserted, idx, "first instance must produce sequential indices");
            }

            slot.destroy();
            slot.construct();

            for (std::size_t idx = 0; idx < second_pass_pushes; ++idx) {
                const std::size_t inserted = slot.ptr->push_back(static_cast<int>(1000U + idx));
                ++metrics.operations;
                expect_true(metrics, inserted != int_vault_t::invalid_index, "second instance returned invalid_index on push_back");
                expect_equal(metrics, inserted, idx, "batch state must not leak across instances");

                auto guard = (*slot.ptr)[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "second instance: slot must be valid after push_back");
            }

            metrics.add_note("This case protects against thread_local batch state leaking between two instances at the same address.");
        });

        runner.run_case("core/complex: nested and dynamic structures", [&](case_metrics_t& metrics) {
            thort::vault<complex_record_t> complex_vault;
            thort::vault<nested_record_t> nested_vault;

            const std::size_t complex_count = profile_value<std::size_t>(
                runner.config(),
                2500U,
                12000U,
                8U,
                400U);
            const std::size_t nested_count = profile_value<std::size_t>(
                runner.config(),
                700U,
                3000U,
                8U,
                150U);

            std::vector<std::uint64_t> complex_checksums(complex_count, 0U);
            for (std::size_t idx = 0; idx < complex_count; ++idx) {
                complex_record_t value = make_complex(idx, 40U + (idx % 13U));
                complex_checksums[idx] = value.checksum();
                const std::size_t inserted = complex_vault.emplace(std::move(value));
                ++metrics.operations;
                expect_equal(metrics, inserted, idx, "complex emplace must grow sequentially");
            }

            for (std::size_t idx = 0; idx < complex_count; idx += 37U) {
                auto guard = complex_vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "complex guard invalid");
                expect_equal(metrics, guard->checksum(), complex_checksums[idx], "complex checksum mismatch");
            }

            for (std::size_t idx = 0; idx < complex_count; idx += 53U) {
                auto guard = complex_vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "complex write_guard invalid");
                *guard = make_complex(idx + 100000U, 48U);
                complex_checksums[idx] = guard->checksum();
            }

            for (std::size_t idx = 0; idx < nested_count; ++idx) {
                nested_record_t value = make_nested(idx + 5000U);
                const std::size_t inserted = nested_vault.push_back(std::move(value));
                ++metrics.operations;
                expect_equal(metrics, inserted, idx, "nested push_back must be sequential");
            }

            for (std::size_t idx = 0; idx < nested_count; idx += 19U) {
                auto guard = nested_vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "nested guard invalid");
                expect_true(metrics, guard->checksum() != 0U, "nested checksum must be non-zero");
            }

            for (std::size_t idx = 0; idx < nested_count; idx += 11U) {
                const bool erased = nested_vault.erase(idx);
                ++metrics.operations;
                expect_true(metrics, erased, "nested erase must return true");
            }

            metrics.add_note("Validated types with vectors/strings/nested structures.");
            metrics.add_note("Covered push_back, emplace, read, write, and erase for complex objects.");
        });

        runner.run_case("core/blob32k: light load", [&](case_metrics_t& metrics) {
            thort::vault<blob_32kb_t> vault;
            const std::size_t count = compute_blob_count(runner, false);

            for (std::size_t idx = 0; idx < count; ++idx) {
                const std::size_t inserted = vault.emplace(make_blob(idx + 1U));
                ++metrics.operations;
                expect_equal(metrics, inserted, idx, "blob emplace must be sequential");
            }

            for (std::size_t idx = 0; idx < count; idx += 64U) {
                auto guard = vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "blob guard invalid");
                expect_true(metrics, guard->checksum() != 0U, "blob checksum must be non-zero");
            }

            for (std::size_t idx = 0; idx < count; idx += 97U) {
                auto guard = vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "blob write_guard invalid");
                guard->stamp ^= 0xABCDEF0123456789ULL;
            }

            for (std::size_t idx = 0; idx < count; idx += 5U) {
                const bool erased = vault.erase(idx);
                ++metrics.operations;
                expect_true(metrics, erased, "blob erase must return true");
            }

            std::ostringstream note;
            note << "Light blob load: " << count << " elements of 32 KiB";
            metrics.add_note(note.str());
        });

        runner.run_case("core/blob32k: heavy load", [&](case_metrics_t& metrics) {
            const bool heavy_profile = runner.config().run_heavy;
            thort::vault<blob_32kb_t> vault;
            const std::size_t count = compute_blob_count(runner, heavy_profile);

            for (std::size_t idx = 0; idx < count; ++idx) {
                const std::size_t inserted = vault.push_back(make_blob(idx + 777U));
                ++metrics.operations;
                expect_equal(metrics, inserted, idx, "blob push_back must be sequential");
            }

            for (std::size_t idx = 0; idx < count; idx += 103U) {
                auto guard = vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "blob heavy guard invalid");
                expect_true(metrics, guard->checksum() != 0U, "blob heavy checksum must be non-zero");
            }

            for (std::size_t idx = 0; idx < count; idx += 7U) {
                const bool erased = vault.erase(idx);
                ++metrics.operations;
                expect_true(metrics, erased, "blob heavy erase must be true");
            }

            const std::size_t refill_count = heavy_profile
                                                 ? (count / 7U)
                                                 : std::max<std::size_t>(1U, count / 11U);
            for (std::size_t iter = 0; iter < refill_count; ++iter) {
                const std::size_t idx = vault.emplace(make_blob(900000U + iter));
                ++metrics.operations;
                expect_true(metrics, idx != thort::vault<blob_32kb_t>::invalid_index, "blob heavy emplace returned invalid_index");
            }

            std::ostringstream note;
            note << "Heavy blob load: " << count << " elements of 32 KiB";
            metrics.add_note(note.str());
            metrics.add_note(heavy_profile ? "Heavy mode: full profile." : "Light mode: reduced profile without skip.");
            metrics.add_note("Size is auto-selected from available memory with a safe budget.");
        });
    }

}  // namespace thort::tests
