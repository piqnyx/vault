#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace thort::tests {

    struct complex_record_t final {
        std::array<std::uint32_t, 128> fixed{};
        std::vector<std::uint16_t> dynamic;
        std::string title;
        std::uint64_t id = 0;

        complex_record_t() = default;

        explicit complex_record_t(std::uint64_t seed, std::size_t dynamic_size = 64)
            : dynamic(), title(), id(seed) {
            for (std::size_t idx = 0; idx < fixed.size(); ++idx) {
                fixed[idx] = static_cast<std::uint32_t>((seed + idx * 17U) & 0x7FFFFFFFU);
            }
            dynamic.reserve(dynamic_size);
            for (std::size_t idx = 0; idx < dynamic_size; ++idx) {
                dynamic.push_back(static_cast<std::uint16_t>((seed * 131U + idx * 13U) & 0xFFFFU));
            }
            title = "complex_" + std::to_string(seed);
        }

        [[nodiscard]] std::uint64_t checksum() const noexcept {
            static constexpr std::uint64_t k_mul_fixed = std::uint64_t{1315423911ULL};
            static constexpr std::uint64_t k_mul_dynamic = std::uint64_t{2654435761ULL};
            static constexpr std::uint64_t k_mul_title = std::uint64_t{1099511628211ULL};

            std::uint64_t sum = id;
            for (std::uint32_t value : fixed) {
                sum = (sum * k_mul_fixed) ^ static_cast<std::uint64_t>(value);
            }
            for (std::uint16_t value : dynamic) {
                sum = (sum * k_mul_dynamic) ^ static_cast<std::uint64_t>(value);
            }
            for (char ch : title) {
                sum = (sum * k_mul_title) ^
                      static_cast<std::uint64_t>(static_cast<unsigned char>(ch));
            }
            return sum;
        }
    };

    struct nested_record_t final {
        complex_record_t inner;
        std::array<std::uint64_t, 16> matrix{};
        std::vector<complex_record_t> children;

        nested_record_t() = default;

        explicit nested_record_t(std::uint64_t seed)
            : inner(seed, 48), children() {
            for (std::size_t idx = 0; idx < matrix.size(); ++idx) {
                matrix[idx] =
                    (seed + idx * 97U) ^
                    (static_cast<std::uint64_t>(idx) << 9U);
            }
            children.reserve(3);
            for (std::size_t idx = 0; idx < 3; ++idx) {
                children.emplace_back(seed + static_cast<std::uint64_t>(idx) + 1U, 16U + idx * 8U);
            }
        }

        [[nodiscard]] std::uint64_t checksum() const noexcept {
            static constexpr std::uint64_t k_mul_matrix = std::uint64_t{1469598103934665603ULL};
            static constexpr std::uint64_t k_mul_children = std::uint64_t{7809847782465536322ULL};

            std::uint64_t sum = inner.checksum();
            for (std::uint64_t value : matrix) {
                sum = (sum * k_mul_matrix) ^ value;
            }
            for (const complex_record_t& value : children) {
                sum = (sum * k_mul_children) ^ value.checksum();
            }
            return sum;
        }
    };

    template <std::size_t PayloadBytes>
    struct blob_fixed_t final {
        static constexpr std::size_t payload_bytes = PayloadBytes;

        std::array<std::uint8_t, payload_bytes> payload{};
        std::uint64_t stamp = 0;

        blob_fixed_t() = default;

        explicit blob_fixed_t(std::uint64_t seed) noexcept
            : payload(), stamp(seed) {
            for (std::size_t idx = 0; idx < payload.size(); ++idx) {
                payload[idx] = static_cast<std::uint8_t>((seed + idx * 37U) & 0xFFU);
            }
        }

        [[nodiscard]] std::uint64_t checksum() const noexcept {
            static constexpr std::uint64_t k_mul_blob = std::uint64_t{11400714819323198485ULL};

            std::uint64_t sum = stamp;
            for (std::size_t idx = 0; idx < payload.size(); idx += 257U) {
                sum = (sum * k_mul_blob) ^ static_cast<std::uint64_t>(payload[idx]);
            }
            return sum;
        }
    };

    using blob_4kb_t = blob_fixed_t<4U * 1024U>;
    using blob_8kb_t = blob_fixed_t<8U * 1024U>;
    using blob_16kb_t = blob_fixed_t<16U * 1024U>;
    using blob_32kb_t = blob_fixed_t<32U * 1024U>;
    using blob_64kb_t = blob_fixed_t<64U * 1024U>;
    using blob_128kb_t = blob_fixed_t<128U * 1024U>;
    using blob_1mb_t = blob_fixed_t<1024U * 1024U>;

    struct packed_skewed_4kb_t final {
        std::uint64_t stamp = 0;
        std::uint32_t id = 0;
        std::uint16_t shard = 0;
        std::array<std::uint8_t, 4096U - sizeof(std::uint64_t) - sizeof(std::uint32_t) - sizeof(std::uint16_t)> payload{};

        packed_skewed_4kb_t() = default;

        explicit packed_skewed_4kb_t(std::uint64_t seed) noexcept
            : stamp(seed),
              id(static_cast<std::uint32_t>(seed & 0xFFFFFFFFULL)),
              shard(static_cast<std::uint16_t>((seed >> 16U) & 0xFFFFULL)) {
            for (std::size_t idx = 0; idx < payload.size(); ++idx) {
                payload[idx] = static_cast<std::uint8_t>((seed + idx * 11U) & 0xFFU);
            }
        }

        [[nodiscard]] std::uint64_t checksum() const noexcept {
            std::uint64_t sum = stamp ^ static_cast<std::uint64_t>(id) ^ static_cast<std::uint64_t>(shard);
            for (std::size_t idx = 0; idx < payload.size(); idx += 131U) {
                sum = (sum * 0x9E3779B97F4A7C15ULL) ^ static_cast<std::uint64_t>(payload[idx]);
            }
            return sum;
        }
    };

    struct packed_skewed_16kb_t final {
        std::uint64_t stamp = 0;
        std::uint32_t id = 0;
        std::uint16_t shard = 0;
        std::array<std::uint8_t, 16U * 1024U - sizeof(std::uint64_t) - sizeof(std::uint32_t) - sizeof(std::uint16_t)> payload{};

        packed_skewed_16kb_t() = default;

        explicit packed_skewed_16kb_t(std::uint64_t seed) noexcept
            : stamp(seed),
              id(static_cast<std::uint32_t>(seed & 0xFFFFFFFFULL)),
              shard(static_cast<std::uint16_t>((seed >> 20U) & 0xFFFFULL)) {
            for (std::size_t idx = 0; idx < payload.size(); ++idx) {
                payload[idx] = static_cast<std::uint8_t>((seed + idx * 17U) & 0xFFU);
            }
        }

        [[nodiscard]] std::uint64_t checksum() const noexcept {
            std::uint64_t sum = stamp ^ static_cast<std::uint64_t>(id) ^ static_cast<std::uint64_t>(shard);
            for (std::size_t idx = 0; idx < payload.size(); idx += 257U) {
                sum = (sum * 0xD6E8FEB86659FD93ULL) ^ static_cast<std::uint64_t>(payload[idx]);
            }
            return sum;
        }
    };

    template <std::size_t PayloadBytes>
    struct non_trivial_blob_t final {
        static constexpr std::size_t payload_bytes = PayloadBytes;

        std::array<std::uint8_t, payload_bytes> payload{};
        std::vector<std::uint32_t> sidecar;
        std::string tag;
        std::uint64_t stamp = 0;

        non_trivial_blob_t()
            : payload(), sidecar(8U, 0U), tag("nt"), stamp(0) {
        }

        explicit non_trivial_blob_t(std::uint64_t seed)
            : payload(),
              sidecar(24U, static_cast<std::uint32_t>(seed & 0xFFFFFFFFULL)),
              tag("nt_" + std::to_string(seed)),
              stamp(seed) {
            for (std::size_t idx = 0; idx < payload.size(); ++idx) {
                payload[idx] = static_cast<std::uint8_t>((seed + idx * 29U) & 0xFFU);
            }
        }

        ~non_trivial_blob_t() noexcept {
            if (!sidecar.empty()) {
                sidecar[0] ^= 0U;
            }
        }

        [[nodiscard]] std::uint64_t checksum() const noexcept {
            std::uint64_t sum = stamp;
            for (std::size_t idx = 0; idx < payload.size(); idx += 257U) {
                sum = (sum * 0x9E3779B97F4A7C15ULL) ^ static_cast<std::uint64_t>(payload[idx]);
            }
            for (std::uint32_t value : sidecar) {
                sum = (sum * 0x94D049BB133111EBULL) ^ static_cast<std::uint64_t>(value);
            }
            for (char ch : tag) {
                sum = (sum * 0xD6E8FEB86659FD93ULL) ^ static_cast<std::uint64_t>(static_cast<unsigned char>(ch));
            }
            return sum;
        }
    };

    using non_trivial_blob_8kb_t = non_trivial_blob_t<8U * 1024U>;
    using non_trivial_blob_32kb_t = non_trivial_blob_t<32U * 1024U>;

    static_assert(sizeof(packed_skewed_4kb_t) == 4096U, "packed_skewed_4kb_t size mismatch");
    static_assert(sizeof(packed_skewed_16kb_t) == 16U * 1024U, "packed_skewed_16kb_t size mismatch");

    struct alignas(8) aligned_blob_8kb_t final {
        static constexpr std::size_t payload_words = 1024U;

        std::array<std::uint64_t, payload_words> payload{};
        std::uint64_t stamp = 0;

        aligned_blob_8kb_t() = default;

        explicit aligned_blob_8kb_t(std::uint64_t seed) noexcept
            : payload(), stamp(seed) {
            for (std::size_t idx = 0; idx < payload.size(); ++idx) {
                payload[idx] = (seed << 1U) ^ (static_cast<std::uint64_t>(idx) * 0x9E3779B97F4A7C15ULL);
            }
        }

        [[nodiscard]] std::uint64_t checksum() const noexcept {
            std::uint64_t sum = stamp ^ 0xD6E8FEB86659FD93ULL;
            for (std::size_t idx = 0; idx < payload.size(); idx += 17U) {
                sum = (sum * 0x9E3779B97F4A7C15ULL) ^ payload[idx];
            }
            return sum;
        }
    };

    struct alignas(std::max_align_t) aligned_blob_max_t final {
        static constexpr std::size_t payload_bytes = 12U * 1024U;

        std::array<std::uint8_t, payload_bytes> payload{};
        std::uint64_t stamp = 0;

        aligned_blob_max_t() = default;

        explicit aligned_blob_max_t(std::uint64_t seed) noexcept
            : payload(), stamp(seed) {
            for (std::size_t idx = 0; idx < payload.size(); ++idx) {
                payload[idx] = static_cast<std::uint8_t>((seed + idx * 29U) & 0xFFU);
            }
            payload[0] |= 1U;
        }

        [[nodiscard]] std::uint64_t checksum() const noexcept {
            std::uint64_t sum = stamp ^ 0xA0761D6478BD642FULL;
            for (std::size_t idx = 0; idx < payload.size(); idx += 131U) {
                sum = (sum * 0xE7037ED1A0B428DBULL) ^ static_cast<std::uint64_t>(payload[idx]);
            }
            return sum;
        }
    };

    [[nodiscard]] inline complex_record_t make_complex(std::uint64_t seed, std::size_t dynamic_size = 64) {
        return complex_record_t(seed, dynamic_size);
    }

    [[nodiscard]] inline nested_record_t make_nested(std::uint64_t seed) {
        return nested_record_t(seed);
    }

    [[nodiscard]] inline blob_32kb_t make_blob(std::uint64_t seed) noexcept {
        return blob_32kb_t(seed);
    }

    [[nodiscard]] inline aligned_blob_8kb_t make_aligned_blob_8kb(std::uint64_t seed) noexcept {
        return aligned_blob_8kb_t(seed);
    }

    [[nodiscard]] inline aligned_blob_max_t make_aligned_blob_max(std::uint64_t seed) noexcept {
        return aligned_blob_max_t(seed);
    }

}  // namespace thort::tests
