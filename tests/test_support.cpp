#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <tests/test_support.hpp>

namespace thort::tests {

    namespace {

        [[nodiscard]] std::uint64_t read_meminfo_value_bytes(const char* field) noexcept {
            std::ifstream input("/proc/meminfo");
            if (!input) {
                return 0;
            }

            std::string key;
            std::uint64_t value_kb = 0;
            std::string unit;
            while (input >> key >> value_kb >> unit) {
                if (key == field) {
                    return value_kb * 1024ULL;
                }
            }
            return 0;
        }

        [[nodiscard]] std::uint64_t safe_sum_ns(const std::vector<case_result_t>& results) noexcept {
            std::uint64_t total = 0;
            for (const case_result_t& result : results) {
                total += result.elapsed_ns;
            }
            return total;
        }

    }  // namespace

    void case_metrics_t::add_note(std::string note) {
        notes.push_back(std::move(note));
    }

    [[noreturn]] void fail(std::string_view message) {
        throw test_failure_t(std::string(message));
    }

    [[noreturn]] void skip(std::string_view message) {
        throw test_skip_t(std::string(message));
    }

    [[nodiscard]] std::string format_double(double value, int precision) {
        std::ostringstream out;
        out << std::fixed << std::setprecision(precision) << value;
        return out.str();
    }

    [[nodiscard]] std::string format_bytes(std::uint64_t bytes) {
        static constexpr std::array<const char*, 5> units = {
            "B", "KiB", "MiB", "GiB", "TiB"};

        double value = static_cast<double>(bytes);
        std::size_t unit_index = 0;
        while (value >= 1024.0 && unit_index + 1 < units.size()) {
            value /= 1024.0;
            ++unit_index;
        }

        return format_double(value, 2) + " " + units[unit_index];
    }

    [[nodiscard]] runtime_limits_t detect_runtime_limits() noexcept {
        runtime_limits_t limits;

        const std::uint32_t hw = std::thread::hardware_concurrency();
        limits.hardware_threads = (hw == 0U) ? 1U : hw;
        limits.worker_threads =
            (limits.hardware_threads > 4U) ? (limits.hardware_threads - 4U) : 1U;

        limits.mem_total_bytes = read_meminfo_value_bytes("MemTotal:");
        limits.mem_available_bytes = read_meminfo_value_bytes("MemAvailable:");
        if (limits.mem_available_bytes == 0) {
            limits.mem_available_bytes = limits.mem_total_bytes;
        }

        return limits;
    }

    void print_help() {
        std::cout
            << "Test runner options:\n"
            << "  --light-only     run only light scenarios\n"
            << "  --heavy-only     run only heavy scenarios\n"
            << "  --no-heavy       disable heavy scenarios\n"
            << "  --no-bench       disable benchmark suites\n"
            << "  --bench-only     run benchmarks only\n"
            << "  --workers=N      cap worker threads (up to cores-4)\n"
            << "  --help           show this help\n";
        std::cout
            << "\nTSAN runtime: set THORT_TSAN_SCALE=N (1..128),\n"
            << "where larger N reduces runtime workload more aggressively in TSAN builds.\n"
            << "Default TSAN divisor is N=4.\n"
            << "\nDefaults: light scenarios enabled, heavy scenarios disabled, benchmarks enabled.\n";
    }

    [[nodiscard]] run_config_t parse_run_config(int argc, char** argv) {
        run_config_t config;

        for (int arg_index = 1; arg_index < argc; ++arg_index) {
            const std::string arg = argv[arg_index];

            if (arg == "--help") {
                print_help();
                std::exit(0);
            }

            if (arg == "--light-only") {
                config.run_light = true;
                config.run_heavy = false;
                continue;
            }

            if (arg == "--heavy-only") {
                config.run_light = false;
                config.run_heavy = true;
                continue;
            }

            if (arg == "--no-heavy") {
                config.run_heavy = false;
                continue;
            }

            if (arg == "--no-bench") {
                config.run_benchmarks = false;
                continue;
            }

            if (arg == "--bench-only") {
                config.bench_only = true;
                config.run_benchmarks = true;
                continue;
            }

            static constexpr std::string_view workers_prefix = "--workers=";
            if (arg.rfind(workers_prefix, 0) == 0) {
                const std::string value_part = arg.substr(workers_prefix.size());
                try {
                    const unsigned long parsed = std::stoul(value_part);
                    const std::uint32_t workers = static_cast<std::uint32_t>(parsed);
                    if (workers == 0U) {
                        std::cerr << "[WARN] --workers=0 is invalid, auto mode will be used\n";
                    } else {
                        config.requested_workers = workers;
                    }
                } catch (...) {
                    std::cerr << "[WARN] failed to parse argument value for " << arg
                              << ", auto mode will be used\n";
                }
                continue;
            }

            std::cerr << "[WARN] unknown argument: " << arg << '\n';
        }

        if (!config.run_light && !config.run_heavy && !config.bench_only) {
            config.run_light = true;
        }

        return config;
    }

    runner_t::runner_t(runtime_limits_t limits, run_config_t config)
        : limits_(limits), config_(config) {
        if (config_.requested_workers.has_value()) {
            const std::uint32_t requested = config_.requested_workers.value();
            limits_.worker_threads = std::max<std::uint32_t>(
                1U, std::min<std::uint32_t>(limits_.worker_threads, requested));
        }
    }

    void runner_t::print_runtime_banner() const {
        std::cout << "\n===============================================\n";
        std::cout << "thort::vault - test harness\n";
        std::cout << "===============================================\n";
        std::cout << "Logical CPUs: " << limits_.hardware_threads << '\n';
        std::cout << "Worker threads (cores-4 cap): " << limits_.worker_threads << '\n';
        std::cout << "Total memory: " << format_bytes(limits_.mem_total_bytes) << '\n';
        std::cout << "Available memory: " << format_bytes(limits_.mem_available_bytes) << '\n';
        std::cout << "TSAN build: " << (tsan_build_enabled() ? "yes" : "no") << '\n';
        if (tsan_build_enabled()) {
            std::cout << "TSAN scale divisor: " << tsan_runtime_scale_divisor()
                      << " (THORT_TSAN_SCALE)\n";
        }
        std::cout << "Light scenarios: " << (config_.run_light ? "yes" : "no") << '\n';
        std::cout << "Heavy scenarios: " << (config_.run_heavy ? "yes" : "no") << '\n';
        std::cout << "Benchmarks: " << (config_.run_benchmarks ? "yes" : "no") << '\n';
        std::cout << "Bench-only mode: " << (config_.bench_only ? "yes" : "no") << '\n';
        std::cout << "-----------------------------------------------\n";
    }

    void runner_t::print_case_result(const case_result_t& result) const {
        const char* status = "OK";
        if (result.status == case_status_t::failed) {
            status = "FAIL";
        } else if (result.status == case_status_t::skipped) {
            status = "SKIP";
        }

        const std::uint64_t divisor =
            (result.operations > 0) ? result.operations : ((result.checks > 0) ? result.checks : 1U);
        const double ns_per_unit =
            static_cast<double>(result.elapsed_ns) / static_cast<double>(divisor);

        std::cout << '[' << status << "] " << result.name << '\n';
        std::cout << "  Checks           : " << result.checks << '\n';
        std::cout << "  Operations       : " << result.operations << '\n';
        std::cout << "  Time             : " << result.elapsed_ns << " ns\n";
        std::cout << "  Average          : " << format_double(ns_per_unit, 3) << " ns/unit\n";

        if (result.operations > 0 && result.elapsed_ns > 0) {
            const double mops =
                static_cast<double>(result.operations) * 1000.0 / static_cast<double>(result.elapsed_ns);
            std::cout << "  Throughput       : " << format_double(mops, 3) << " Mops/s\n";
        }

        if (!result.message.empty()) {
            std::cout << "  Reason           : " << result.message << '\n';
        }

        if (!result.notes.empty()) {
            std::cout << "  Notes:\n";
            for (const std::string& note : result.notes) {
                std::cout << "    - " << note << '\n';
            }
        }
    }

    [[nodiscard]] bool runner_t::has_failures() const noexcept {
        for (const case_result_t& result : results_) {
            if (result.status == case_status_t::failed) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] int runner_t::exit_code() const noexcept {
        return has_failures() ? 1 : 0;
    }

    void runner_t::print_summary() const {
        std::uint64_t passed = 0;
        std::uint64_t failed = 0;
        std::uint64_t skipped = 0;
        std::uint64_t checks = 0;
        std::uint64_t operations = 0;

        for (const case_result_t& result : results_) {
            checks += result.checks;
            operations += result.operations;
            if (result.status == case_status_t::passed) {
                ++passed;
            } else if (result.status == case_status_t::failed) {
                ++failed;
            } else {
                ++skipped;
            }
        }

        const std::uint64_t elapsed_ns = safe_sum_ns(results_);
        const double elapsed_ms = static_cast<double>(elapsed_ns) / 1'000'000.0;

        std::cout << "-----------------------------------------------\n";
        std::cout << "Summary: passed=" << passed
                  << " failed=" << failed
                  << " skipped=" << skipped
                  << " total=" << results_.size() << '\n';
        std::cout << "Total checks: " << checks << '\n';
        std::cout << "Total operations: " << operations << '\n';
        std::cout << "Total time: " << format_double(elapsed_ms, 3) << " ms\n";
        std::cout << "===============================================\n\n";
    }

    void append_bench_note(case_metrics_t& metrics, const bench_result_t& result) {
        std::ostringstream header;
        header << "bench: " << result.implementation << " / " << result.scenario;
        metrics.add_note(header.str());

        std::ostringstream timing;
        timing << "  operations=" << result.operations
               << ", time=" << result.elapsed_ns << " ns";
        metrics.add_note(timing.str());

        std::ostringstream perf;
        perf << "  average=" << format_double(result.ns_per_op, 3) << " ns/op"
             << ", throughput=" << format_double(result.mops, 3) << " Mops/s";
        metrics.add_note(perf.str());

        std::ostringstream checksum;
        checksum << "  checksum=" << result.checksum;
        metrics.add_note(checksum.str());
    }

    void append_speedup_note(
        case_metrics_t& metrics,
        std::string_view label,
        const bench_result_t& faster,
        const bench_result_t& slower) {
        if (faster.ns_per_op <= 0.0 || slower.ns_per_op <= 0.0) {
            metrics.add_note(std::string(label) + ": not enough data to compute speedup");
            return;
        }

        const double speedup = slower.ns_per_op / faster.ns_per_op;
        std::ostringstream out;
        out << label << ": "
            << faster.implementation << " is faster than "
            << slower.implementation << " by "
            << format_double(speedup, 3) << "x";
        metrics.add_note(out.str());
    }

    int run_all_tests(int argc, char** argv) {
        const run_config_t config = parse_run_config(argc, argv);
        const runtime_limits_t limits = detect_runtime_limits();

        runner_t runner(limits, config);
        runner.print_runtime_banner();

        if (!runner.config().bench_only) {
            register_core_tests(runner);
            register_concurrency_tests(runner);
            register_permutation_tests(runner);
        }

        if (runner.config().run_benchmarks) {
            register_benchmark_tests(runner);
        }

        runner.print_summary();
        return runner.exit_code();
    }

}  // namespace thort::tests
