#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace thort::tests {

    class spin_lock_t final {
    public:
        spin_lock_t() noexcept = default;

        spin_lock_t(const spin_lock_t&) = delete;
        spin_lock_t& operator=(const spin_lock_t&) = delete;

        void lock() noexcept {
            while (flag_.test_and_set(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
        }

        void unlock() noexcept {
            flag_.clear(std::memory_order_release);
        }

    private:
        std::atomic_flag flag_ = ATOMIC_FLAG_INIT;
    };

    template <typename T, typename LockT>
    class vector_lock_box_t final {
    public:
        using value_type = T;
        using index_t = std::size_t;

        static constexpr index_t invalid_index = static_cast<index_t>(-1);

    public:
        vector_lock_box_t() = default;

        vector_lock_box_t(const vector_lock_box_t&) = delete;
        vector_lock_box_t& operator=(const vector_lock_box_t&) = delete;

        template <typename... Args>
        index_t push_back(Args&&... args) {
            std::lock_guard<LockT> lock(lock_);
            data_.emplace_back(std::in_place, std::forward<Args>(args)...);
            return data_.size() - 1;
        }

        template <typename... Args>
        index_t emplace(Args&&... args) {
            std::lock_guard<LockT> lock(lock_);

            if (!free_list_.empty()) {
                const index_t idx = free_list_.back();
                free_list_.pop_back();
                data_[idx].emplace(std::forward<Args>(args)...);
                return idx;
            }

            data_.emplace_back(std::in_place, std::forward<Args>(args)...);
            return data_.size() - 1;
        }

        [[nodiscard]] bool erase(index_t index) {
            std::lock_guard<LockT> lock(lock_);
            if (index >= data_.size()) {
                return false;
            }

            if (data_[index].has_value()) {
                data_[index].reset();
                free_list_.push_back(index);
            }
            return true;
        }

        [[nodiscard]] bool read(index_t index, T& out) const {
            std::lock_guard<LockT> lock(lock_);
            if (index >= data_.size() || !data_[index].has_value()) {
                return false;
            }
            out = *data_[index];
            return true;
        }

        template <typename Fn>
        [[nodiscard]] bool write(index_t index, Fn&& fn) {
            std::lock_guard<LockT> lock(lock_);
            if (index >= data_.size() || !data_[index].has_value()) {
                return false;
            }
            fn(*data_[index]);
            return true;
        }

        [[nodiscard]] index_t frontier() const {
            std::lock_guard<LockT> lock(lock_);
            return data_.size();
        }

        [[nodiscard]] std::size_t live_slots() const {
            std::lock_guard<LockT> lock(lock_);
            return static_cast<std::size_t>(std::count_if(
                data_.begin(),
                data_.end(),
                [](const std::optional<T>& value) { return value.has_value(); }));
        }

        [[nodiscard]] std::uint64_t estimate_reserved_bytes() const {
            std::lock_guard<LockT> lock(lock_);
            const std::uint64_t data_bytes =
                data_.capacity() * sizeof(std::optional<T>);
            const std::uint64_t free_list_bytes =
                free_list_.capacity() * sizeof(index_t);
            return data_bytes + free_list_bytes + sizeof(*this);
        }

    private:
        mutable LockT lock_;
        std::vector<std::optional<T>> data_;
        std::vector<index_t> free_list_;
    };

    template <typename T, typename LockT>
    class vector_full_erase_box_t final {
    public:
        using value_type = T;
        using index_t = std::size_t;

    public:
        vector_full_erase_box_t() = default;

        vector_full_erase_box_t(const vector_full_erase_box_t&) = delete;
        vector_full_erase_box_t& operator=(const vector_full_erase_box_t&) = delete;

        template <typename... Args>
        index_t push_back(Args&&... args) {
            std::lock_guard<LockT> lock(lock_);
            data_.emplace_back(std::forward<Args>(args)...);
            return data_.size() - 1U;
        }

        [[nodiscard]] bool erase_random(std::uint64_t random_value) {
            std::lock_guard<LockT> lock(lock_);
            if (data_.empty()) {
                return false;
            }

            const std::size_t idx = static_cast<std::size_t>(random_value % data_.size());
            data_.erase(data_.begin() + static_cast<std::ptrdiff_t>(idx));
            return true;
        }

        [[nodiscard]] std::size_t size_slots() const {
            std::lock_guard<LockT> lock(lock_);
            return data_.size();
        }

        [[nodiscard]] std::uint64_t estimate_reserved_bytes() const {
            std::lock_guard<LockT> lock(lock_);
            const std::uint64_t data_bytes =
                data_.capacity() * sizeof(T);
            return data_bytes + sizeof(*this);
        }

    private:
        mutable LockT lock_;
        std::vector<T> data_;
    };

    template <typename T>
    using vector_mutex_box_t = vector_lock_box_t<T, std::mutex>;

    template <typename T>
    using vector_spin_box_t = vector_lock_box_t<T, spin_lock_t>;

    template <typename T>
    using vector_mutex_full_erase_box_t = vector_full_erase_box_t<T, std::mutex>;

    template <typename T>
    using vector_spin_full_erase_box_t = vector_full_erase_box_t<T, spin_lock_t>;

}  // namespace thort::tests
