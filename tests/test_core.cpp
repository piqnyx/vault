#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <include/thort/vault.hpp>
#include <new>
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
        runner.run_case("core/int: push_back + чтение + запись", [&](case_metrics_t& metrics) {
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
                expect_equal(metrics, inserted, idx, "push_back должен возвращать последовательный индекс");
            }

            const std::size_t sample_step = (count > 100000U) ? 7U : 1U;
            for (std::size_t idx = 0; idx < count; idx += sample_step) {
                auto guard = vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "guard должен быть валиден после push_back");
                const int expected = static_cast<int>(idx * 3U + 1U);
                expect_equal(metrics, *guard, expected, "прочитанное значение не совпадает");
            }

            for (std::size_t idx = 0; idx < count; idx += 11U) {
                auto guard = vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "write_guard должен быть валиден");
                *guard += 5;
            }

            for (std::size_t idx = 0; idx < count; idx += 11U) {
                auto guard = vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "guard после записи должен быть валиден");
                const int expected = static_cast<int>(idx * 3U + 6U);
                expect_equal(metrics, *guard, expected, "запись через write_guard не сохранилась");
            }

            std::ostringstream note;
            note << "Объем: " << count << " элементов int";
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
                expect_equal(metrics, inserted, idx, "индекс push_back должен быть последовательным");
            }

            std::vector<std::uint8_t> erased(count, 0U);
            std::size_t erased_total = 0;
            for (std::size_t idx = 0; idx < count; idx += 3U) {
                const bool erased_now = vault.erase(idx);
                ++metrics.operations;
                expect_true(metrics, erased_now, "erase должен возвращать true для существующего индекса");

                const bool erased_again = vault.erase(idx);
                ++metrics.operations;
                expect_true(metrics, erased_again, "повторный erase существующего слота тоже true");

                erased[idx] = 1U;
                ++erased_total;
            }

            std::vector<std::uint8_t> reused(count, 0U);
            for (std::size_t iter = 0; iter < erased_total; ++iter) {
                const std::size_t reused_idx = vault.emplace(static_cast<int>(1000000U + iter));
                ++metrics.operations;
                expect_true(metrics, reused_idx < count, "ожидался reuse, а не расширение индекса");
                expect_true(metrics, erased[reused_idx] != 0U, "emplace должен брать только ранее стертые слоты");
                expect_true(metrics, reused[reused_idx] == 0U, "reuse индекса не должен повторяться");
                reused[reused_idx] = 1U;
            }

            const std::size_t frontier_idx = vault.emplace(777);
            ++metrics.operations;
            expect_equal(metrics, frontier_idx, count, "после исчерпания reuse должен начаться новый frontier");

            metrics.add_note("Проверен полный цикл erase->reuse->frontier без изменения контейнера.");
        });

        runner.run_case("core/int: целостность survivor-слотов после массового reuse", [&](case_metrics_t& metrics) {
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
                expect_equal(metrics, inserted, idx, "prefill push_back должен оставаться последовательным");
            }

            std::vector<std::uint8_t> erased_flags(count, 0U);
            std::size_t erased_total = 0U;
            for (std::size_t idx = 1; idx < count; idx += 3U) {
                const bool erased = vault.erase(idx);
                ++metrics.operations;
                expect_true(metrics, erased, "erase для выбранного индекса должен возвращать true");
                erased_flags[idx] = 1U;
                ++erased_total;
            }

            for (std::size_t iter = 0; iter < erased_total; ++iter) {
                const std::size_t idx = vault.emplace(static_cast<int>(700000U + iter));
                ++metrics.operations;
                expect_true(metrics, idx < count, "reuse должен попадать в ранее существовавший диапазон");
                expect_true(metrics, erased_flags[idx] != 0U, "reuse не должен затрагивать survivor-индексы");
            }

            std::vector<std::uint8_t> seen_new(erased_total, 0U);
            std::size_t seen_new_total = 0U;
            std::size_t survivors_verified = 0U;

            for (std::size_t idx = 0; idx < count; ++idx) {
                auto guard = vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "после refill каждый слот диапазона должен быть валиден");

                if (erased_flags[idx] == 0U) {
                    const int expected = static_cast<int>(idx + 1000U);
                    expect_equal(metrics, *guard, expected, "survivor-значение повреждено после массового reuse");
                    ++survivors_verified;
                    continue;
                }

                const int value = *guard;
                expect_true(metrics, value >= 700000, "reused слот содержит значение вне ожидаемого диапазона");
                expect_true(
                    metrics,
                    value < static_cast<int>(700000U + erased_total),
                    "reused слот содержит значение вне диапазона выданных токенов");

                const std::size_t token = static_cast<std::size_t>(value - 700000);
                expect_true(metrics, seen_new[token] == 0U, "token после reuse не должен повторяться");
                seen_new[token] = 1U;
                ++seen_new_total;
            }

            expect_equal(metrics, seen_new_total, erased_total, "не все refill-токены представлены в контейнере");
            expect_equal(metrics, survivors_verified, count - erased_total, "не все survivor-слоты удалось проверить");

            std::ostringstream note;
            note << "count=" << count
                 << ", erased=" << erased_total
                 << ", survivors=" << (count - erased_total);
            metrics.add_note(note.str());
            metrics.add_note("Тест проверяет, что массовый reuse не повреждает нестертые значения.");
        });

        runner.run_case("core/int: invalid cases + move для guard", [&](case_metrics_t& metrics) {
            int_vault_t vault;

            {
                auto guard = vault[0];
                ++metrics.operations;
                expect_true(metrics, !guard.valid(), "чтение из пустого контейнера должно быть невалидным");
            }

            {
                auto guard = vault[0];
                ++metrics.operations;
                expect_true(metrics, !guard.valid(), "запись в пустой контейнер должна быть невалидной");
            }

            const bool erased_empty = vault.erase(0);
            ++metrics.operations;
            expect_true(metrics, !erased_empty, "erase пустого индекса должен вернуть false");

            const std::size_t idx = vault.push_back(10);
            ++metrics.operations;
            expect_equal(metrics, idx, std::size_t(0), "первый push_back должен вернуть 0");

            {
                auto wg_move_a = vault[idx];
                ++metrics.operations;
                expect_true(metrics, wg_move_a.valid(), "guard должен быть валиден");

                auto wg_move_b(std::move(wg_move_a));
                ++metrics.operations;
                expect_true(metrics, wg_move_b.valid(), "move-constructed guard должен быть валиден");
                expect_true(metrics, !wg_move_a.valid(), "moved-from guard должен стать невалидным");
            }

            {
                auto wg_a = vault[idx];
                ++metrics.operations;
                expect_true(metrics, wg_a.valid(), "write_guard должен быть валиден");

                auto wg_b = std::move(wg_a);
                ++metrics.operations;
                expect_true(metrics, wg_b.valid(), "move-assigned write_guard должен быть валиден");
                expect_true(metrics, !wg_a.valid(), "moved-from write_guard должен стать невалидным");

                *wg_b = 42;
            }

            {
                auto rg_after = vault[idx];
                ++metrics.operations;
                expect_true(metrics, rg_after.valid(), "после write_guard чтение должно быть валидным");
                expect_equal(metrics, *rg_after, 42, "новое значение не сохранилось");
            }

            const bool erased = vault.erase(idx);
            ++metrics.operations;
            expect_true(metrics, erased, "erase существующего индекса должен вернуть true");

            auto rg_erased = vault[idx];
            ++metrics.operations;
            expect_true(metrics, !rg_erased.valid(), "после erase чтение должно стать невалидным");

            auto wg_erased = vault[idx];
            ++metrics.operations;
            expect_true(metrics, !wg_erased.valid(), "после erase запись должна стать невалидной");
        });

        runner.run_case("core/int: изоляция batch push_back между инстансами", [&](case_metrics_t& metrics) {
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
                expect_equal(metrics, inserted, idx, "первый инстанс должен выдавать последовательные индексы");
            }

            slot.destroy();
            slot.construct();

            for (std::size_t idx = 0; idx < second_pass_pushes; ++idx) {
                const std::size_t inserted = slot.ptr->push_back(static_cast<int>(1000U + idx));
                ++metrics.operations;
                expect_true(metrics, inserted != int_vault_t::invalid_index, "второй инстанс получил invalid_index при push_back");
                expect_equal(metrics, inserted, idx, "состояние batch не должно переноситься между инстансами");

                auto guard = (*slot.ptr)[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "второй инстанс: слот должен быть валиден после push_back");
            }

            metrics.add_note("Кейс фиксирует перенос thread_local batch-состояния между двумя инстансами на одном адресе.");
        });

        runner.run_case("core/complex: вложенные и динамические структуры", [&](case_metrics_t& metrics) {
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
                expect_equal(metrics, inserted, idx, "complex emplace должен расти последовательно");
            }

            for (std::size_t idx = 0; idx < complex_count; idx += 37U) {
                auto guard = complex_vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "complex guard невалиден");
                expect_equal(metrics, guard->checksum(), complex_checksums[idx], "checksum complex не совпал");
            }

            for (std::size_t idx = 0; idx < complex_count; idx += 53U) {
                auto guard = complex_vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "complex write_guard невалиден");
                *guard = make_complex(idx + 100000U, 48U);
                complex_checksums[idx] = guard->checksum();
            }

            for (std::size_t idx = 0; idx < nested_count; ++idx) {
                nested_record_t value = make_nested(idx + 5000U);
                const std::size_t inserted = nested_vault.push_back(std::move(value));
                ++metrics.operations;
                expect_equal(metrics, inserted, idx, "nested push_back должен быть последовательным");
            }

            for (std::size_t idx = 0; idx < nested_count; idx += 19U) {
                auto guard = nested_vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "nested guard невалиден");
                expect_true(metrics, guard->checksum() != 0U, "nested checksum не должен быть нулевым");
            }

            for (std::size_t idx = 0; idx < nested_count; idx += 11U) {
                const bool erased = nested_vault.erase(idx);
                ++metrics.operations;
                expect_true(metrics, erased, "erase nested должен возвращать true");
            }

            metrics.add_note("Проверены типы с векторами/строками/вложенными структурами.");
            metrics.add_note("Покрыты push_back, emplace, чтение, запись и erase для сложных объектов.");
        });

        runner.run_case("core/blob32k: легкая нагрузка", [&](case_metrics_t& metrics) {
            thort::vault<blob_32kb_t> vault;
            const std::size_t count = compute_blob_count(runner, false);

            for (std::size_t idx = 0; idx < count; ++idx) {
                const std::size_t inserted = vault.emplace(make_blob(idx + 1U));
                ++metrics.operations;
                expect_equal(metrics, inserted, idx, "blob emplace должен быть последовательным");
            }

            for (std::size_t idx = 0; idx < count; idx += 64U) {
                auto guard = vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "blob guard невалиден");
                expect_true(metrics, guard->checksum() != 0U, "blob checksum не должен быть нулевым");
            }

            for (std::size_t idx = 0; idx < count; idx += 97U) {
                auto guard = vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "blob write_guard невалиден");
                guard->stamp ^= 0xABCDEF0123456789ULL;
            }

            for (std::size_t idx = 0; idx < count; idx += 5U) {
                const bool erased = vault.erase(idx);
                ++metrics.operations;
                expect_true(metrics, erased, "blob erase должен возвращать true");
            }

            std::ostringstream note;
            note << "Легкая blob нагрузка: " << count << " элементов по 32 KiB";
            metrics.add_note(note.str());
        });

        runner.run_case("core/blob32k: тяжелая нагрузка", [&](case_metrics_t& metrics) {
            const bool heavy_profile = runner.config().run_heavy;
            thort::vault<blob_32kb_t> vault;
            const std::size_t count = compute_blob_count(runner, heavy_profile);

            for (std::size_t idx = 0; idx < count; ++idx) {
                const std::size_t inserted = vault.push_back(make_blob(idx + 777U));
                ++metrics.operations;
                expect_equal(metrics, inserted, idx, "blob push_back должен быть последовательным");
            }

            for (std::size_t idx = 0; idx < count; idx += 103U) {
                auto guard = vault[idx];
                ++metrics.operations;
                expect_true(metrics, guard.valid(), "blob heavy guard невалиден");
                expect_true(metrics, guard->checksum() != 0U, "blob heavy checksum не должен быть нулевым");
            }

            for (std::size_t idx = 0; idx < count; idx += 7U) {
                const bool erased = vault.erase(idx);
                ++metrics.operations;
                expect_true(metrics, erased, "blob heavy erase должен быть true");
            }

            const std::size_t refill_count = heavy_profile
                                                 ? (count / 7U)
                                                 : std::max<std::size_t>(1U, count / 11U);
            for (std::size_t iter = 0; iter < refill_count; ++iter) {
                const std::size_t idx = vault.emplace(make_blob(900000U + iter));
                ++metrics.operations;
                expect_true(metrics, idx != thort::vault<blob_32kb_t>::invalid_index, "blob heavy emplace вернул invalid_index");
            }

            std::ostringstream note;
            note << "Тяжелая blob нагрузка: " << count << " элементов по 32 KiB";
            metrics.add_note(note.str());
            metrics.add_note(heavy_profile ? "Режим heavy: полный профиль." : "Режим light: пониженный профиль без skip.");
            metrics.add_note("Размер подобран автоматически по доступной памяти, с безопасным бюджетом.");
        });
    }

}  // namespace thort::tests
