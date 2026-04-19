#pragma once

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace thort::tests {

    struct runtime_limits_t final {
        std::uint64_t mem_total_bytes = 0;
        std::uint64_t mem_available_bytes = 0;
        std::uint32_t hardware_threads = 1;
        std::uint32_t worker_threads = 1;
    };

    struct run_config_t final {
        bool run_light = true;
        bool run_heavy = false;
        bool run_benchmarks = true;
        bool bench_only = false;
        std::optional<std::uint32_t> requested_workers;
    };

    struct case_metrics_t final {
        std::uint64_t checks = 0;
        std::uint64_t operations = 0;
        std::vector<std::string> notes;

        void add_note(std::string note);
    };

    enum class case_status_t : std::uint8_t {
        passed,
        failed,
        skipped,
    };

    struct case_result_t final {
        std::string name;
        case_status_t status = case_status_t::passed;
        std::uint64_t elapsed_ns = 0;
        std::uint64_t checks = 0;
        std::uint64_t operations = 0;
        std::string message;
        std::vector<std::string> notes;
    };

    class test_failure_t final : public std::runtime_error {
    public:
        explicit test_failure_t(const std::string& message)
            : std::runtime_error(message) {
        }
    };

    class test_skip_t final : public std::runtime_error {
    public:
        explicit test_skip_t(const std::string& message)
            : std::runtime_error(message) {
        }
    };

    [[noreturn]] void fail(std::string_view message);
    [[noreturn]] void skip(std::string_view message);

    inline void add_check(case_metrics_t& metrics) noexcept {
        ++metrics.checks;
    }

    inline void add_ops(case_metrics_t& metrics, std::uint64_t amount = 1) noexcept {
        metrics.operations += amount;
    }

    inline void expect_true(case_metrics_t& metrics, bool condition, std::string_view message) {
        ++metrics.checks;
        if (!condition) {
            fail(message);
        }
    }

    template <typename Left, typename Right>
    inline void expect_equal(
        case_metrics_t& metrics,
        const Left& left,
        const Right& right,
        std::string_view message) {
        ++metrics.checks;
        if (!(left == right)) {
            fail(message);
        }
    }

    struct bench_result_t final {
        std::string implementation;
        std::string scenario;
        std::uint64_t operations = 0;
        std::uint64_t elapsed_ns = 0;
        double ns_per_op = 0.0;
        double mops = 0.0;
        std::uint64_t checksum = 0;
    };

    template <typename Fn>
    [[nodiscard]] bench_result_t run_benchmark(
        std::string implementation,
        std::string scenario,
        std::uint64_t operations,
        Fn&& fn) {
        const auto started = std::chrono::steady_clock::now();
        const std::uint64_t checksum = static_cast<std::uint64_t>(fn());
        const auto finished = std::chrono::steady_clock::now();

        const std::uint64_t elapsed_ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(finished - started).count());

        const std::uint64_t safe_ops = (operations == 0) ? 1 : operations;
        bench_result_t out;
        out.implementation = std::move(implementation);
        out.scenario = std::move(scenario);
        out.operations = operations;
        out.elapsed_ns = elapsed_ns;
        out.ns_per_op = static_cast<double>(elapsed_ns) / static_cast<double>(safe_ops);
        out.mops = (elapsed_ns == 0)
                       ? 0.0
                       : static_cast<double>(safe_ops) * 1000.0 / static_cast<double>(elapsed_ns);
        out.checksum = checksum;
        return out;
    }

    void append_bench_note(case_metrics_t& metrics, const bench_result_t& result);
    void append_speedup_note(
        case_metrics_t& metrics,
        std::string_view label,
        const bench_result_t& faster,
        const bench_result_t& slower);

    template <typename Fn>
    inline void run_workers(std::uint32_t worker_threads, Fn&& fn) {
        if (worker_threads == 0) {
            worker_threads = 1;
        }

        std::vector<std::thread> workers;
        workers.reserve(worker_threads);
        for (std::uint32_t worker_id = 0; worker_id < worker_threads; ++worker_id) {
            workers.emplace_back([&fn, worker_id]() {
                fn(worker_id);
            });
        }
        for (auto& worker : workers) {
            worker.join();
        }
    }

    [[nodiscard]] std::string format_bytes(std::uint64_t bytes);
    [[nodiscard]] std::string format_double(double value, int precision = 3);

    [[nodiscard]] runtime_limits_t detect_runtime_limits() noexcept;
    [[nodiscard]] run_config_t parse_run_config(int argc, char** argv);

    [[nodiscard]] constexpr bool tsan_build_enabled() noexcept {
#if defined(BEEHIVE_TSAN_ENABLED)
        return true;
#else
        return false;
#endif
    }

    [[nodiscard]] inline std::uint32_t tsan_runtime_scale_divisor() noexcept {
#if defined(BEEHIVE_TSAN_ENABLED)
        static const std::uint32_t cached = []() noexcept {
            constexpr std::uint32_t default_divisor = 4U;
            constexpr std::uint32_t min_divisor = 1U;
            constexpr std::uint32_t max_divisor = 128U;

            const char* raw = std::getenv("THORT_TSAN_SCALE");
            if (raw == nullptr || raw[0] == '\0') {
                return default_divisor;
            }

            char* end = nullptr;
            const unsigned long parsed = std::strtoul(raw, &end, 10);
            if (end == raw || parsed == 0UL) {
                return default_divisor;
            }

            if (parsed < static_cast<unsigned long>(min_divisor)) {
                return min_divisor;
            }
            if (parsed > static_cast<unsigned long>(max_divisor)) {
                return max_divisor;
            }
            return static_cast<std::uint32_t>(parsed);
        }();
        return cached;
#else
        return 1U;
#endif
    }

    template <typename T>
    [[nodiscard]] inline T scale_for_tsan(
        T value,
        T divisor,
        T min_value = static_cast<T>(1)) noexcept {
#if defined(BEEHIVE_TSAN_ENABLED)
        if (divisor <= static_cast<T>(1)) {
            divisor = static_cast<T>(1);
        }
        const T effective_divisor =
            static_cast<T>(divisor * static_cast<T>(tsan_runtime_scale_divisor()));
        const T scaled = static_cast<T>(value / effective_divisor);
        return (scaled < min_value) ? min_value : scaled;
#else
        (void)divisor;
        (void)min_value;
        return value;
#endif
    }

    template <typename T>
    [[nodiscard]] inline T profile_value(
        const run_config_t& config,
        T light_value,
        T heavy_value,
        T tsan_divisor = static_cast<T>(8),
        T tsan_min = static_cast<T>(1)) noexcept {
        const T base = config.run_heavy ? heavy_value : light_value;
        return scale_for_tsan(base, tsan_divisor, tsan_min);
    }

    class runner_t final {
    public:
        runner_t(runtime_limits_t limits, run_config_t config);

        template <typename Fn>
        void run_case(std::string_view name, Fn&& fn) {
            std::cout << "\n";
            std::cout << "-----------------------------------------------\n";
            std::cout << "[RUN] " << name << '\n';
            std::cout << "-----------------------------------------------\n"
                      << std::flush;

            const auto started = std::chrono::steady_clock::now();
            case_metrics_t metrics{};

            case_result_t result;
            result.name = std::string(name);
            result.status = case_status_t::passed;

            try {
                fn(metrics);
            } catch (const test_skip_t& ex) {
                result.status = case_status_t::skipped;
                result.message = ex.what();
            } catch (const test_failure_t& ex) {
                result.status = case_status_t::failed;
                result.message = ex.what();
            } catch (const std::exception& ex) {
                result.status = case_status_t::failed;
                result.message = std::string("необработанное исключение: ") + ex.what();
            } catch (...) {
                result.status = case_status_t::failed;
                result.message = "необработанное неизвестное исключение";
            }

            const auto finished = std::chrono::steady_clock::now();
            result.elapsed_ns = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(finished - started).count());
            result.checks = metrics.checks;
            result.operations = metrics.operations;
            result.notes = std::move(metrics.notes);

            results_.push_back(std::move(result));
            print_case_result(results_.back());
        }

        void print_runtime_banner() const;
        void print_summary() const;

        [[nodiscard]] bool has_failures() const noexcept;
        [[nodiscard]] int exit_code() const noexcept;

        [[nodiscard]] const runtime_limits_t& limits() const noexcept {
            return limits_;
        }

        [[nodiscard]] const run_config_t& config() const noexcept {
            return config_;
        }

    private:
        void print_case_result(const case_result_t& result) const;

    private:
        runtime_limits_t limits_;
        run_config_t config_;
        std::vector<case_result_t> results_;
    };

    void print_help();

    void register_core_tests(runner_t& runner);
    void register_concurrency_tests(runner_t& runner);
    void register_permutation_tests(runner_t& runner);
    void register_benchmark_tests(runner_t& runner);

    int run_all_tests(int argc, char** argv);

}  // namespace thort::tests
