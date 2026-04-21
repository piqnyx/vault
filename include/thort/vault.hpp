#pragma once

#if defined(__BMI2__) && (defined(__x86_64__) || defined(__i386__))
    #include <immintrin.h>
#endif

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <new>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

namespace thort {

    template <typename T>
        requires(alignof(T) <= alignof(std::max_align_t))
    class vault final {
    public:
        // =========================================================================
        // VAULT: TYPES AND ALIASES
        // =========================================================================

        using block_map_t = std::uint64_t;
        using slots_map_t = std::uint8_t;
        using index_t = std::size_t;
        using seed_t = std::uint32_t;
        using path_t = std::uint64_t;
        using slot_t = std::uint8_t;
        using depth_t = std::uint8_t;
        using delay_t = std::size_t;
        using state_machine_result_t = std::uint8_t;

    public:
        // =========================================================================
        // VAULT: PUBLIC CONSTANTS
        // =========================================================================

        // Invalid index returned by operator[], emplace, etc... when not found. Max value of index_t.
        static constexpr index_t invalid_index = static_cast<index_t>(-1);
        // Maximum supported index: invalid_index minus a safety margin to prevent overflow in internal
        // calculations and path encoding. This allows for a very large number of elements while still
        // leaving room for internal metadata and path encoding without risking overflow.
        // number of cores * 256 is an arbitrary safety margin that should be more than enough for
        // internal calculations and path encoding, even on systems with a large number of cores.
        const index_t max_index = invalid_index - std::thread::hardware_concurrency() * 256U - 1U;

    private:
        // =========================================================================
        // VAULT: PRIVATE CONSTANTS AND STRUCTURES
        // =========================================================================

        static constexpr block_map_t all_zeros_ = block_map_t(0);
        static constexpr block_map_t all_ones_ = block_map_t(~all_zeros_);

        // 64 slots or links per block
        static constexpr slot_t slots_in_block_ = sizeof(block_map_t) * 8;
        // 64 * sizeof(T) bytes per block
        static constexpr std::size_t block_size_bytes_ = slots_in_block_ * sizeof(T);
        // log2(64), number of bits to shift for block index
        static constexpr std::uint8_t bits_per_level_ = 6;

        // Initial number of cpu_relax_() calls per backoff step.
        static constexpr delay_t backoff_init_ = 1;
        // When the number of cpu_relax_() calls per step reaches this value,
        // the thread will also yield the CPU via sched_yield, allowing
        // exclusive-holder threads (writers, constructors) to finish faster.
        static constexpr delay_t backoff_yield_threshold_ = 128;
        // Maximum number of cpu_relax_() calls per backoff step.
        // Growth stops here; subsequent steps use this value + yield.
        static constexpr delay_t backoff_max_ = 256;
        // Exponential growth factor applied to delay after each backoff step.
        static constexpr std::uint8_t backoff_growth_ = 2;

        // EMPTY = 0x00, READY = 0x01, READ = 0x02, WRITE = 0x03 (lower 2 bits)
        static constexpr slots_map_t slot_empty_ = 0x00;
        static constexpr slots_map_t slot_ready_ = 0x01;
        static constexpr slots_map_t slot_read_ = 0x02;
        static constexpr slots_map_t slot_write_ = 0x03;
        // 0xFC mask for counter bits in slots_map_t (upper 6 bits)
        static constexpr slots_map_t counter_mask_ = 0xFC;
        // 0x03 mask for state bits in slots_map_t (lower 2 bits)
        static constexpr slots_map_t state_mask_ = 0x03;

        // State machine Result encoding: 2 bits per slot
        // in rshoulder_results_[] array, lshoulder_result_ byte or crate data_ reallocation result.
        // 00 = pending (winner is working), 01 = success, 10 = OOM.
        static constexpr std::uint8_t result_pending_ = 0x00;
        static constexpr std::uint8_t result_ok_ = 0x01;
        static constexpr std::uint8_t result_fail_ = 0x02;
        static constexpr std::uint8_t result_mask_ = 0x03;

        // SWAR per-byte popcount masks: alternating, paired, nibble boundaries.
        // Step 1: isolate odd/even bit pairs for half-add.
        static constexpr block_map_t swar_mask_alt_ = 0x5555555555555555ULL;
        // Step 2: isolate 2-bit groups for full-add.
        static constexpr block_map_t swar_mask_pair_ = 0x3333333333333333ULL;
        // Step 3: mask 4-bit sums to prevent carry across byte boundaries.
        static constexpr block_map_t swar_mask_nibl_ = 0x0F0F0F0F0F0F0F0FULL;
        // Broadcast: replicate value to all 8 bytes of a 64-bit word via multiply.
        // (rank+1) * bcast_ones_8_ places (rank+1) in every byte for parallel compare.
        static constexpr block_map_t bcast_ones_8_ = 0x0101010101010101ULL;
        // Byte-high-bit mask: isolates bit 7 of each byte.
        // Guards against borrow propagation in SWAR subtract compare.
        // Each byte's value ≤ 64 < 128 = 0x80, so bit 7 is always free.
        static constexpr block_map_t high_bits_8_ = 0x8080808080808080ULL;
        // Byte-select lookup table: position of k-th set bit in byte value b.
        // sel_lut_.data[b][k] = bit position ∈ [0,7], or 0xFF if b has < k+1 set bits.
        // 256 × 8 = 2048 bytes = 2 KB. constexpr, constructed at compile time.
        struct sel_lut_t {
            std::uint8_t data[256][8];

            constexpr sel_lut_t() : data{} {
                for (int b = 0; b < 256; ++b) {
                    int k = 0;
                    for (int bit = 0; bit < 8; ++bit) {
                        if (b & (1 << bit)) {
                            data[b][k++] = static_cast<std::uint8_t>(bit);
                        }
                    }
                    for (; k < 8; ++k) {
                        data[b][k] = 0xFF;
                    }
                }
            }
        };
        static constexpr sel_lut_t sel_lut_{};

        static constexpr std::size_t cache_line_size_ =
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
            64
#elif defined(__aarch64__) || defined(__arm64__) || defined(_M_ARM64)
    #if defined(__APPLE__) && defined(__MACH__)
            128  // Apple Silicon (M1, M2, M3)
    #else
            64  // Many other ARMv8-A (Cortex-A, Android, Linux)
    #endif
#elif defined(__powerpc64__) || defined(__ppc64__)
            128
#elif defined(__s390x__) || defined(__zarch__)
            256
#else
            64  // Reasonable default value for other architectures; adjust if you know the actual cache line size.
#endif
            ;

    private:
        // =========================================================================
        // VAULT: PRIVATE NESTED CLASSES
        // =========================================================================

        class spot {
        public:
            // =====================================================================
            // VAULT::SPOT: TYPES AND ALIASES
            // =====================================================================

            enum class type_t : std::uint8_t {
                branch,
                crate,
            };

        public:
            // =====================================================================
            // VAULT::SPOT: `= default` and `= delete`
            // =====================================================================

            spot(const spot&) = delete;
            spot& operator=(const spot&) = delete;
            spot(spot&&) = delete;
            spot& operator=(spot&&) = delete;

        protected:
            // =====================================================================
            // VAULT::SPOT: PROTECTED CONSTRUCTORS, DESTRUCTOR, OPERATORS=
            // =====================================================================

            explicit spot(type_t t, spot* p, slot_t slot) noexcept
                : reuse_map_(0), parent_(p), type_(t), index_in_parent_(slot) {
            }

            ~spot() noexcept = default;

        public:
            // =====================================================================
            // VAULT::SPOT: PUBLIC METHODS
            // =====================================================================

            [[nodiscard]] inline type_t type() const noexcept {
                return type_;
            }

            [[nodiscard]] inline slot_t index_in_parent() const noexcept {
                return index_in_parent_;
            }

            [[nodiscard]] inline spot* get_parent() const noexcept {
                return parent_.load(std::memory_order_acquire);
            }

            inline void set_parent(spot* p) noexcept {
                parent_.store(p, std::memory_order_release);
            }

            [[nodiscard]] inline std::atomic<block_map_t>& reuse_map() noexcept {
                return reuse_map_;
            }

            [[nodiscard]] inline const std::atomic<block_map_t>& reuse_map() const noexcept {
                return reuse_map_;
            }

            [[nodiscard]] inline bool is_crate() const noexcept {
                return type_ == type_t::crate;
            }

            [[nodiscard]] inline bool is_branch() const noexcept {
                return type_ == type_t::branch;
            }

        protected:
            // =====================================================================
            // VAULT::SPOT: PROTECTED FIELDS
            // =====================================================================

            std::atomic<block_map_t> reuse_map_;
            std::atomic<spot*> parent_;  // written at creation and by left_shoulder publish path
            type_t type_;
            std::uint8_t index_in_parent_;  // our slot index in parent->links[], set once

        };  // class vault::spot

        class branch : public spot {
        public:
            // =====================================================================
            // VAULT::BRANCH: PUBLIC CONSTANTS
            // =====================================================================

            static constexpr std::uint8_t slots_per_byte_ = 4;

        public:
            // =====================================================================
            // VAULT::BRANCH: `= default` and `= delete`
            // =====================================================================

            branch(const branch&) = delete;
            branch& operator=(const branch&) = delete;
            branch(branch&&) = delete;
            branch& operator=(branch&&) = delete;

        public:
            // =====================================================================
            // VAULT::BRANCH: CONSTRUCTORS, DESTRUCTOR
            // =====================================================================

            explicit branch(depth_t depth, spot* parent = nullptr, slot_t idx = 0) noexcept
                : spot(spot::type_t::branch, parent, idx), depth_(depth) {
                for (slot_t i = 0; i < slots_in_block_; ++i) {
                    links_[i].store(nullptr, std::memory_order_relaxed);
                    rshoulder_flags_[i].clear(std::memory_order_relaxed);
                }
                for (slot_t i = 0; i < slots_in_block_ / slots_per_byte_; ++i) {
                    rshoulder_results_[i].store(0, std::memory_order_relaxed);
                }
                lshoulder_flag_.clear(std::memory_order_relaxed);
                lshoulder_result_.store(0, std::memory_order_relaxed);
            }

            ~branch() noexcept = default;

        public:
            // =====================================================================
            // VAULT::BRANCH: PUBLIC METHODS
            // =====================================================================

            inline std::atomic<spot*>& link(slot_t i) noexcept {
                return links_[i];
            }

            inline const std::atomic<spot*>& link(slot_t i) const noexcept {
                return links_[i];
            }

            [[nodiscard]] inline bool try_claim_rshoulder(slot_t i) noexcept {
                return !rshoulder_flags_[i].test_and_set(std::memory_order_acq_rel);
            }

            inline void set_rshoulder_result(slot_t i, state_machine_result_t value) noexcept {
                rshoulder_results_[i / slots_per_byte_].fetch_or(
                    static_cast<state_machine_result_t>(value << ((i % slots_per_byte_) * 2)),
                    std::memory_order_release);
            }

            [[nodiscard]] inline state_machine_result_t get_rshoulder_result(slot_t i) const noexcept {
                return (rshoulder_results_[i / slots_per_byte_].load(
                            std::memory_order_acquire) >>
                        ((i % slots_per_byte_) * 2)) &
                       result_mask_;
            }

            [[nodiscard]] inline bool try_claim_lshoulder() noexcept {
                return !lshoulder_flag_.test_and_set(std::memory_order_acq_rel);
            }

            inline void set_lshoulder_result(state_machine_result_t value) noexcept {
                lshoulder_result_.store(value, std::memory_order_release);
            }

            [[nodiscard]] inline state_machine_result_t get_lshoulder_result() const noexcept {
                return lshoulder_result_.load(std::memory_order_acquire);
            }

            [[nodiscard]] inline bool is_lshoulder_busy() const noexcept {
                return lshoulder_flag_.test(std::memory_order_acquire);
            }

            [[nodiscard]] inline depth_t depth() const noexcept {
                return depth_;
            }

            [[nodiscard]] inline bool is_valid() const noexcept {
                return true;  // branch is valid if it exists
            }

        private:
            // =====================================================================
            // VAULT::BRANCH: PRIVATE FIELDS
            // =====================================================================

            // HOT path — layout-sensitive
            std::atomic<spot*> links_[slots_in_block_];  // 512 bytes
            const depth_t depth_;

            // COLD — rshoulder metadata
            std::atomic_flag rshoulder_flags_[slots_in_block_];
            std::atomic<state_machine_result_t> rshoulder_results_[slots_in_block_ / slots_per_byte_];
            std::atomic_flag lshoulder_flag_;
            std::atomic<state_machine_result_t> lshoulder_result_;

        };  // class vault::branch

        class crate final : public spot {
        public:
            // =====================================================================
            // VAULT::CRATE: `= default` and `= delete`
            // =====================================================================

            crate(const crate&) = delete;
            crate& operator=(const crate&) = delete;
            crate(crate&&) = delete;
            crate& operator=(crate&&) = delete;

        public:
            // =====================================================================
            // VAULT::CRATE: CONSTRUCTORS, DESTRUCTOR
            // =====================================================================

            explicit crate(spot* parent = nullptr, slot_t idx = 0) noexcept
                : spot(spot::type_t::crate, parent, idx),
                  data_(static_cast<T*>(std::malloc(block_size_bytes_))),
                  alloc_map_(0),
                  realloc_result_(0) {
                realloc_flag_.clear(std::memory_order_relaxed);
                for (slot_t i = 0; i < slots_in_block_; ++i) {
                    slots_map_[i].store(0, std::memory_order_relaxed);
                }
            }

            ~crate() noexcept {
                T* ptr = data_.load(std::memory_order_acquire);
                if (!ptr) return;

                if constexpr (!std::is_trivially_destructible_v<T>) {
                    block_map_t m = alloc_map_.load(std::memory_order_acquire);
                    for (slot_t bit = 0; bit < slots_in_block_; ++bit) {
                        if (m & (block_map_t(1) << bit)) {
                            (ptr + bit)->~T();
                        }
                    }
                }
                std::free(ptr);
            }

        public:
            // =====================================================================
            // VAULT::CRATE: PUBLIC METHODS
            // =====================================================================

            [[nodiscard]] inline T* data() noexcept {
                return data_.load(std::memory_order_acquire);
            }

            [[nodiscard]] inline const T* data() const noexcept {
                return data_.load(std::memory_order_acquire);
            }

            [[nodiscard]] T* access() noexcept {
                T* ptr = data_.load(std::memory_order_acquire);
                if (ptr) {
                    return ptr;
                }

                // Data is null — race to recreate.
                if (try_claim_realloc()) {
                    ptr = static_cast<T*>(std::malloc(block_size_bytes_));
                    if (ptr) {
                        publish_data(ptr);
                        set_realloc_result(result_ok_);
                        return ptr;
                    }
                    set_realloc_result(result_fail_);
                    return nullptr;
                }

                // Loser — spin on result.
                delay_t delay = backoff_init_;
                while (true) {
                    state_machine_result_t r = get_realloc_result();
                    if (r == result_ok_) {
                        return data_.load(std::memory_order_acquire);
                    }
                    if (r == result_fail_) {
                        return nullptr;
                    }
                    backoff_(delay);
                }
            }

            [[nodiscard]] inline bool is_valid() const noexcept {
                return data_.load(std::memory_order_acquire) != nullptr;
            }

            [[nodiscard]] inline T* steal_data() noexcept {
                return data_.exchange(nullptr, std::memory_order_acq_rel);
            }

            inline void publish_data(T* ptr) noexcept {
                data_.store(ptr, std::memory_order_release);
            }

            inline void reset_realloc() noexcept {
                realloc_result_.store(result_pending_, std::memory_order_release);
                realloc_flag_.clear(std::memory_order_release);
            }

            [[nodiscard]] inline bool try_claim_realloc() noexcept {
                return !realloc_flag_.test_and_set(std::memory_order_acq_rel);
            }

            inline void set_realloc_result(state_machine_result_t value) noexcept {
                realloc_result_.store(value, std::memory_order_release);
            }

            [[nodiscard]] inline state_machine_result_t get_realloc_result() const noexcept {
                return realloc_result_.load(std::memory_order_acquire);
            }

            [[nodiscard]] inline std::atomic<block_map_t>& alloc_map() noexcept {
                return alloc_map_;
            }

            [[nodiscard]] inline const std::atomic<block_map_t>& alloc_map() const noexcept {
                return alloc_map_;
            }

            std::atomic<slots_map_t>& slot(slot_t i) noexcept { return slots_map_[i]; }
            std::atomic<slots_map_t>& slot(slot_t i) const noexcept { return slots_map_[i]; }

        private:
            // =====================================================================
            // VAULT::CRATE: PRIVATE FIELDS
            // =====================================================================

            mutable std::atomic<slots_map_t> slots_map_[slots_in_block_];
            std::atomic<T*> data_;
            std::atomic<block_map_t> alloc_map_;
            std::atomic_flag realloc_flag_;
            std::atomic<state_machine_result_t> realloc_result_;

        };  // class vault::crate

    public:
        // =========================================================================
        // VAULT: PUBLIC NESTED TYPES
        // =========================================================================

        class read_guard final {
        public:
            // =====================================================================
            // VAULT::READ_GUARD: `= default` and `= delete`
            // =====================================================================

            read_guard(const read_guard&) = delete;
            read_guard& operator=(const read_guard&) = delete;

            // =======================================================================
            // VAULT::READ_GUARD: CONSTRUCTORS, DESTRUCTOR, OPERATORS=
            // =======================================================================

            read_guard(read_guard&& o) noexcept
                : cr_(o.cr_), slot_(o.slot_) {
                o.cr_ = nullptr;
            }

            read_guard& operator=(read_guard&& o) noexcept {
                if (this != &o) {
                    release();
                    cr_ = o.cr_;
                    slot_ = o.slot_;
                    o.cr_ = nullptr;
                }
                return *this;
            }

            ~read_guard() noexcept {
                release();
            }

        public:
            // =====================================================================
            // VAULT::READ_GUARD: PUBLIC METHODS
            // =====================================================================

            [[nodiscard]] inline const T* get() const noexcept {
                return cr_ ? cr_->data() + slot_ : nullptr;
            }

            [[nodiscard]] inline const T* operator->() const noexcept {
                return get();
            }

            [[nodiscard]] inline const T& operator*() const noexcept {
                return *(cr_->data() + slot_);
            }

            [[nodiscard]] inline bool valid() const noexcept {
                return cr_ != nullptr;
            }

        private:
            // =====================================================================
            // VAULT::READ_GUARD: PRIVATE CONSTRUCTORS
            // =====================================================================

            friend class vault;

            read_guard() noexcept : cr_(nullptr), slot_(0) {}

            read_guard(const crate* cr, slot_t slot) noexcept
                : cr_(nullptr), slot_(slot) {
                if (!cr || !cr->is_valid()) {
                    return;
                }

                delay_t delay = backoff_init_;
                slots_map_t cur = cr->slot(slot).load(std::memory_order_acquire);
                while (true) {
                    slots_map_t state = cur & state_mask_;

                    // EMPTY — means no value currently in this slot. Slot may be reused later
                    if (state == slot_empty_) {
                        return;  // invalid guard
                    }

                    // WRITE — someone writing. Spin, wait for READY or EMPTY.
                    if (state == slot_write_) {
                        backoff_(delay);
                        cur = cr->slot(slot).load(std::memory_order_acquire);
                        continue;
                    }

                    // READY or READ — try increment reader counter.
                    slots_map_t counter = (cur & counter_mask_) >> 2;
                    if (counter >= 63) {
                        backoff_(delay);
                        cur = cr->slot(slot).load(std::memory_order_acquire);
                        continue;
                    }

                    slots_map_t desired = static_cast<slots_map_t>(((counter + 1) << 2) | slot_read_);
                    if (cr->slot(slot).compare_exchange_weak(
                            cur, desired,
                            std::memory_order_acq_rel,
                            std::memory_order_relaxed)) {
                        cr_ = cr;
                        break;
                    }
                    // CAS failed — another thread modified this slot; pause before
                    // retry to reduce cache-line bouncing under contention.
                    // cas_pause_();
                }  // while (true)
            }

            // =====================================================================
            // VAULT::READ_GUARD: PRIVATE METHODS
            // =====================================================================

            void release() noexcept {
                if (!cr_) return;

                slots_map_t cur = cr_->slot(slot_).load(std::memory_order_acquire);
                delay_t delay = backoff_init_;
                while (true) {
                    slots_map_t counter = (cur & counter_mask_) >> 2;

                    if (counter <= 1) {
                        // Last reader → READ → READY.
                        if (cr_->slot(slot_).compare_exchange_weak(
                                cur, slot_ready_,
                                std::memory_order_acq_rel,
                                std::memory_order_relaxed)) {
                            break;
                        }
                    } else {
                        // Not last → decrement, keep READ.
                        slots_map_t desired = static_cast<slots_map_t>(((counter - 1) << 2) | slot_read_);
                        if (cr_->slot(slot_).compare_exchange_weak(
                                cur, desired,
                                std::memory_order_acq_rel,
                                std::memory_order_relaxed)) {
                            break;
                        }
                    }
                    // CAS failed — another reader is releasing concurrently; pause
                    // before retry to reduce cache-line bouncing.
                    // cas_pause_();
                }
                cr_ = nullptr;
            }

        private:
            // =====================================================================
            // VAULT::READ_GUARD: PRIVATE FIELDS
            // =====================================================================

            const crate* cr_;
            slot_t slot_;

        };  // class vault::read_guard

        class write_guard final {
        public:
            // =====================================================================
            // VAULT::WRITE_GUARD: `= default` and `= delete`
            // =====================================================================

            write_guard(const write_guard&) = delete;
            write_guard& operator=(const write_guard&) = delete;

            // =======================================================================
            // VAULT::WRITE_GUARD: CONSTRUCTORS, DESTRUCTOR, OPERATORS=
            // =======================================================================

            write_guard(write_guard&& o) noexcept
                : cr_(o.cr_), slot_(o.slot_) {
                o.cr_ = nullptr;
            }

            write_guard& operator=(write_guard&& o) noexcept {
                if (this != &o) {
                    release();
                    cr_ = o.cr_;
                    slot_ = o.slot_;
                    o.cr_ = nullptr;
                }
                return *this;
            }

            ~write_guard() noexcept {
                release();
            }

        public:
            // =====================================================================
            // VAULT::WRITE_GUARD: PUBLIC METHODS
            // =====================================================================

            [[nodiscard]] inline T* get() noexcept {
                return cr_ ? cr_->data() + slot_ : nullptr;
            }

            [[nodiscard]] inline const T* get() const noexcept {
                return cr_ ? cr_->data() + slot_ : nullptr;
            }

            [[nodiscard]] inline T* operator->() noexcept {
                return get();
            }

            [[nodiscard]] inline T& operator*() noexcept {
                return *(cr_->data() + slot_);
            }

            // Returns true if guard holds a valid write lock.
            [[nodiscard]] inline bool valid() const noexcept {
                return cr_ != nullptr;
            }

        private:
            // =====================================================================
            // VAULT::WRITE_GUARD: PRIVATE CONSTRUCTORS
            // =====================================================================

            friend class vault;

            write_guard() noexcept : cr_(nullptr), slot_(0) {}

            write_guard(crate* cr, slot_t slot) noexcept
                : cr_(nullptr), slot_(slot) {
                if (!cr || !cr->is_valid()) return;

                delay_t delay = backoff_init_;
                slots_map_t cur = cr->slot(slot).load(std::memory_order_acquire);
                while (true) {
                    slots_map_t state = cur & state_mask_;

                    // EMPTY — no data to modify.
                    if (state == slot_empty_) {
                        return;
                    }

                    // READ or WRITE — backoff, wait for READY or EMPTY.
                    if (state != slot_ready_) {
                        backoff_(delay);
                        cur = cr->slot(slot).load(std::memory_order_acquire);
                        continue;
                    }

                    // READY → CAS to WRITE.
                    slots_map_t desired = (cur & counter_mask_) | slot_write_;
                    if (cr->slot(slot).compare_exchange_weak(
                            cur, desired,
                            std::memory_order_acq_rel,
                            std::memory_order_relaxed)) {
                        cr_ = cr;
                        break;
                    }
                    // CAS failed — another writer or reader modified this slot;
                    // pause before retry to reduce cache-line bouncing.
                    // cas_pause_();
                }
            }

            // =====================================================================
            // VAULT::WRITE_GUARD: PRIVATE METHODS
            // =====================================================================

            void release() noexcept {
                if (!cr_) {
                    return;
                }
                cr_->slot(slot_).store(slot_ready_, std::memory_order_release);
                cr_ = nullptr;
            }

        private:
            // =====================================================================
            // VAULT::WRITE_GUARD: PRIVATE FIELDS
            // =====================================================================

            crate* cr_;
            slot_t slot_;

        };  // class vault::write_guard

    public:
        // ==========================================================================
        // VAULT: `= default` and `= delete`
        // ==========================================================================

        vault(const vault&) = delete;
        vault& operator=(const vault&) = delete;
        vault(vault&&) = delete;
        vault& operator=(vault&&) = delete;

    public:
        // =============================================================================
        // VAULT: CONSTRUCTORS, DESTRUCTOR, OPERATORS=
        // =============================================================================

        vault()
            : root_{new branch(1, nullptr, 0)},
              push_auto_index_{0} {
        }

        ~vault() noexcept {
            branch* r = root_.load(std::memory_order_acquire);
            if (r) {
                depth_t d = r->depth();
                if (d > 0) {
                    destroy_tree_(r, d);
                }
            }
        }

        [[nodiscard]] read_guard operator[](index_t index) const noexcept {
            slot_t slot = 0;
            const crate* cr = locate_(index, slot);
            return read_guard(cr, slot);  // constructor does CAS spin
        }

        [[nodiscard]] write_guard operator[](index_t index) noexcept {
            slot_t slot = 0;
            crate* cr = locate_(index, slot);
            return write_guard(cr, slot);  // constructor does CAS spin
        }

    public:
        // =========================================================================
        // VAULT: PUBLIC METHODS
        // =========================================================================

        template <typename... Args>
        index_t emplace(Args&&... args) noexcept(noexcept(T(std::forward<Args>(args)...))) {
            while (true) {
                branch* root = root_.load(std::memory_order_acquire);
                if (root->reuse_map().load(std::memory_order_acquire) == all_zeros_) {
                    return push_back(std::forward<Args>(args)...);
                }

                const seed_t tl_seed = next_seed_();  // change seed to reduce contention on same bits
                const depth_t depth = root->depth();
                branch* br = root;
                path_t path = all_zeros_;

                // Descend through branch levels to the parent branch of target crate.
                for (depth_t lv = depth - 1; lv > 0; --lv) {
                    const block_map_t map =
                        br->reuse_map().load(std::memory_order_acquire);
                    if (map == all_zeros_) {
                        br = nullptr;
                        break;
                    }
                    const slot_t si = pick_set_bit_(map, tl_seed);
                    branch* child = static_cast<branch*>(br->link(si).load(std::memory_order_acquire));
                    if (!child) {
                        br = nullptr;
                        break;
                    }
                    path = (path << bits_per_level_) | static_cast<path_t>(si);
                    br = child;
                }

                if (!br) {
                    continue;
                }

                const block_map_t branch_map =
                    br->reuse_map().load(std::memory_order_acquire);
                if (branch_map == all_zeros_) {
                    continue;
                }

                const slot_t crate_slot = pick_set_bit_(branch_map, tl_seed);
                spot* leaf = br->link(crate_slot).load(std::memory_order_acquire);
                if (!leaf) {
                    continue;
                }

                path = (path << bits_per_level_) | static_cast<path_t>(crate_slot);
                crate* cr = static_cast<crate*>(leaf);

                // Pick slot within crate.
                const block_map_t crate_map =
                    cr->reuse_map().load(std::memory_order_acquire);
                if (crate_map == all_zeros_) {
                    continue;
                }

                const slot_t slot = pick_set_bit_(crate_map, tl_seed);
                const index_t idx =
                    (static_cast<index_t>(path) << bits_per_level_) |
                    static_cast<index_t>(slot);

                if (const index_t result =
                        emplace_at_</*Reuse=*/true>(
                            cr, slot, idx, std::forward<Args>(args)...);
                    result != invalid_index) {
                    return result;
                }
            }
        }

        template <typename... Args>
        [[nodiscard]] index_t push_back(Args&&... args) noexcept(noexcept(T(std::forward<Args>(args)...))) {
            // Step 1: reserve index by incrementing push_auto_index_.
            const index_t idx = push_auto_index_.fetch_add(1, std::memory_order_relaxed);
            if (idx > max_index) {
                push_auto_index_.fetch_sub(1, std::memory_order_relaxed);
                return invalid_index;
            }

            // Step 2: ensure tree is deep enough, get synchronized root+depth.
            branch* cur = left_shoulder_(idx);
            if (!cur) {
                return invalid_index;
            }

            // Step 3: decode path and slot
            const path_t path = idx >> bits_per_level_;
            const slot_t slot = static_cast<slot_t>(idx & (slots_in_block_ - 1));

            // Step 4: navigate intermediate levels, creating branches (right shoulder).
            for (depth_t lv = cur->depth() - 1; lv > 0; --lv) {
                slot_t si = static_cast<slot_t>(
                    (path >> (bits_per_level_ * lv)) & (slots_in_block_ - 1));
                branch* br = right_shoulder_<branch>(cur, si);
                if (!br) {
                    return invalid_index;
                }
                cur = br;
            }

            // Step 5: create crate at leaf level.
            slot_t si = static_cast<slot_t>(path & (slots_in_block_ - 1));
            crate* cr = right_shoulder_<crate>(cur, si);
            if (!cr) {
                return invalid_index;
            }

            // Step 6: construct T in slot, set READY.
            return emplace_at_<false>(cr, slot, idx,
                                      std::forward<Args>(args)...);
        }

        [[nodiscard]] bool erase(index_t index) noexcept {
            slot_t slot;
            crate* cr = locate_(index, slot);
            if (!cr) return false;

            // Spin until we grab WRITE or find EMPTY.
            slots_map_t cur = cr->slot(slot).load(std::memory_order_acquire);
            delay_t delay = backoff_init_;
            while (true) {
                slots_map_t state = cur & state_mask_;

                // EMPTY — already erased.
                if (state == slot_empty_) {
                    return true;
                }

                // READ or WRITE — backoff, wait for READY or EMPTY.
                if (state != slot_ready_) {
                    backoff_(delay);
                    cur = cr->slot(slot).load(std::memory_order_acquire);
                    continue;
                }

                // READY — CAS to WRITE (exclusive).
                slots_map_t desired = (cur & counter_mask_) | slot_write_;
                if (cr->slot(slot).compare_exchange_weak(
                        cur, desired,
                        std::memory_order_acq_rel,
                        std::memory_order_relaxed)) {
                    break;
                }
                // CAS failed — cur updated automatically, retry.
                // Pause before retry to reduce cache-line bouncing under
                // contention with concurrent readers/writers/erasers.
                // cas_pause_();
            }

            // === WRITE exclusive zone ===

            // Destroy T if non-trivial.
            if constexpr (!std::is_trivially_destructible_v<T>) {
                (cr->data() + slot)->~T();
            }

            // Clear bit in alloc_map — slot is free. to skip it in ~crate().
            if constexpr (!std::is_trivially_destructible_v<T>) {
                cr->alloc_map().fetch_and(~(block_map_t(1) << slot), std::memory_order_release);
            }

            // Publish: WRITE → EMPTY (state=00, counter=0).
            cr->slot(slot).store(slot_empty_, std::memory_order_release);

            // Propagate from parent to root
            propagate_reuse_set_(
                static_cast<branch*>(cr->get_parent()),
                cr->index_in_parent());

            // Publish reuse bit
            block_map_t old_reuse = cr->reuse_map().fetch_or(
                block_map_t(1) << slot, std::memory_order_release);

            // === DEALLOCATION CHECK ===
            // If before our fetch_or, all bits EXCEPT ours were set — that
            // means we made reuse_map = all_ones. All 64 slots are empty.
            if (old_reuse == (all_ones_ ^ (block_map_t(1) << slot))) {
                // Sealing crate: CAS all_ones → 0.
                // If CAS failed — another thread cleared a bit, abort.

                block_map_t expected = all_ones_;
                if (cr->reuse_map().compare_exchange_weak(
                        expected, all_zeros_,
                        std::memory_order_acq_rel,
                        std::memory_order_relaxed)) {
                    // Sealed — take data_, free memory.
                    T* old_ptr = cr->steal_data();
                    std::free(old_ptr);
                    // Reset realloc state machine (result ← pending, flag ← clear).
                    cr->reset_realloc();
                    // Opening crate: all slots are available for emplacers again.
                    // access() will recreate data_ if necessary.
                    cr->reuse_map().store(all_ones_, std::memory_order_release);
                }
            }

            return true;
        }

    private:
        // =========================================================================
        // VAULT: PRIVATE METHODS
        // =========================================================================

        void destroy_tree_(spot* node, depth_t depth) noexcept {
            if (!node) {
                return;
            }
            if (node->is_crate()) {
                delete static_cast<crate*>(node);
                return;
            }
            auto* br = static_cast<branch*>(node);
            for (slot_t i = 0; i < slots_in_block_; ++i) {
                spot* child = br->link(i).load(std::memory_order_acquire);
                if (child) {
                    destroy_tree_(child, depth - 1);
                }
            }
            delete br;
        }

        crate* locate_(index_t index, slot_t& slot) noexcept {
            // Start at root, navigate down. At each level, extract 6 bits from path, follow link.
            branch* cur = root_.load(std::memory_order_acquire);
            const depth_t d = cur->depth();

            // If tree depth insufficient, path would be truncated → wrong crate.
            // Must fail early rather than return a crate that doesn't belong to us.
            if (required_depth_for_(index) > d) [[unlikely]] {
                return nullptr;
            }

            // Decode slot within crate (lower 6 bits).
            slot = static_cast<slot_t>(index & (slots_in_block_ - 1));

            // Path above crate level (remaining bits).
            path_t path = index >> bits_per_level_;

            // Navigate intermediate levels (depth-1 down to 1).
            // At each level, extract 6 bits from path, follow link.
            // If link is null or points to wrong type → crate doesn't exist yet.
            for (depth_t lv = d - 1; lv > 0; --lv) {
                slot_t idx = static_cast<slot_t>(
                    (path >> (bits_per_level_ * lv)) & (slots_in_block_ - 1));
                spot* child = cur->link(idx).load(std::memory_order_acquire);
                if (!child || !child->is_branch()) {
                    return nullptr;
                }
                cur = static_cast<branch*>(child);
            }

            // Leaf level: extract last 6 bits, expect crate.
            slot_t idx = static_cast<slot_t>(path & (slots_in_block_ - 1));
            spot* child = cur->link(idx).load(std::memory_order_acquire);
            if (!child || !child->is_crate()) {
                return nullptr;
            }
            return static_cast<crate*>(child);
        }

        const crate* locate_(index_t index, slot_t& slot) const noexcept {
            return const_cast<vault*>(this)->locate_(index, slot);
        }

        template <bool Reuse = false, typename... Args>
        index_t emplace_at_(crate* cr, slot_t slot, index_t global_index,
                            Args&&... args) noexcept(noexcept(T(std::forward<Args>(args)...))) {
            block_map_t old_reuse = 0;
            if constexpr (Reuse) {
                block_map_t bit = block_map_t(1) << slot;
                old_reuse = cr->reuse_map().fetch_and(~bit, std::memory_order_acq_rel);
                if (!(old_reuse & bit) || old_reuse == all_zeros_) {
                    return invalid_index;
                }
            }

            auto restore = [&]() {
                const block_map_t restore_old =
                    cr->reuse_map().fetch_or(block_map_t(1) << slot,
                                             std::memory_order_release);
                if (restore_old == all_zeros_) {
                    propagate_reuse_set_(
                        static_cast<branch*>(cr->get_parent()),
                        cr->index_in_parent());
                }
                cr->slot(slot).store(slot_empty_, std::memory_order_release);
            };

            T* data_ptr = cr->access();
            if (!data_ptr) {
                if constexpr (Reuse) {
                    restore();
                }
                return invalid_index;
            }

            if constexpr (!noexcept(T(std::forward<Args>(args)...))) {
                try {
                    new (data_ptr + slot) T(std::forward<Args>(args)...);
                } catch (...) {
                    if constexpr (Reuse) {
                        restore();
                    }
                    throw;
                }
            } else {
                new (data_ptr + slot) T(std::forward<Args>(args)...);
            }

            if constexpr (!std::is_trivially_destructible_v<T>) {
                cr->alloc_map().fetch_or(block_map_t(1) << slot, std::memory_order_release);
            }

            if constexpr (Reuse) {
                if (old_reuse == (block_map_t(1) << slot)) {
                    propagate_reuse_clear_(
                        static_cast<branch*>(cr->get_parent()),
                        cr->index_in_parent());
                }
            }

            cr->slot(slot).store(slot_ready_, std::memory_order_release);
            return global_index;
        }

        template <typename SpotType>
        [[nodiscard]] SpotType* right_shoulder_(branch* parent, slot_t idx) noexcept {
            spot* child = parent->link(idx).load(std::memory_order_acquire);
            if (child) {
                return static_cast<SpotType*>(child);
            }

            if (parent->try_claim_rshoulder(idx)) {
                SpotType* node;
                if constexpr (std::is_same_v<SpotType, branch>) {
                    node = new (std::nothrow) branch(
                        parent->depth() - 1, static_cast<spot*>(parent), idx);
                } else {
                    node = new (std::nothrow) crate(
                        static_cast<spot*>(parent), idx);
                }
                if (node && node->is_valid()) {
                    parent->link(idx).store(
                        static_cast<spot*>(node), std::memory_order_release);
                    parent->set_rshoulder_result(idx, result_ok_);
                    return node;
                }
                // trade-off: permanent fail after first OOM for this child slot, no retry by design.
                if (node) {
                    delete node;  // crate allocated but malloc inside failed
                }
                parent->set_rshoulder_result(idx, result_fail_);
                return nullptr;
            }

            delay_t delay = backoff_init_;
            while (true) {
                state_machine_result_t r = parent->get_rshoulder_result(idx);
                if (r == result_ok_) {
                    return static_cast<SpotType*>(
                        parent->link(idx).load(std::memory_order_acquire));
                }
                if (r == result_fail_) {
                    return nullptr;  // OOM in winner, no node will be published.
                }
                // r == result_pending_: winner still working.
                backoff_(delay);
            }
        }

        [[nodiscard]] branch* left_shoulder_(index_t idx) noexcept {
            const depth_t target = required_depth_for_(idx);
            branch* cur = root_.load(std::memory_order_acquire);

            while (cur->depth() < target) {
                // Fast path: parent already exists.
                spot* p = cur->get_parent();
                if (p) {
                    cur = static_cast<branch*>(p);
                    continue;
                }

                if (cur->try_claim_lshoulder()) {
                    // Build autonomous chain — not linked to tree.
                    branch* prev = cur;
                    branch* chain_head = nullptr;
                    for (depth_t grow = cur->depth(); grow < target; ++grow) {
                        branch* new_parent = new (std::nothrow) branch(grow + 1, nullptr, 0);
                        if (!new_parent) {
                            // OOM: delete only chain, tree untouched.
                            branch* to_del = chain_head;
                            while (to_del) {
                                branch* next = static_cast<branch*>(to_del->get_parent());
                                delete to_del;
                                to_del = next;
                            }
                            cur->set_lshoulder_result(result_fail_);
                            return nullptr;
                        }
                        new_parent->link(0).store(
                            static_cast<spot*>(prev), std::memory_order_relaxed);
                        if (prev == cur) {
                            chain_head = new_parent;
                        } else {
                            prev->set_parent(new_parent);
                        }
                        prev = new_parent;
                    }
                    // prev = new root, chain_head = B1

                    // Read reuse_map AFTER building chain, BEFORE publishing.
                    if (cur->reuse_map().load(std::memory_order_acquire) != all_zeros_) {
                        for (branch* s = chain_head; s;
                             s = static_cast<branch*>(s->get_parent())) {
                            s->reuse_map().fetch_or(
                                block_map_t(1), std::memory_order_relaxed);
                        }
                    }

                    // Link chain to tree.
                    cur->set_parent(static_cast<spot*>(chain_head));

                    // Publish new root.
                    root_.store(prev, std::memory_order_release);
                    cur->set_lshoulder_result(result_ok_);

                    cur = prev;
                    break;
                }

                // Loser: spin on result.
                delay_t delay = backoff_init_;
                while (true) {
                    state_machine_result_t r = cur->get_lshoulder_result();
                    if (r == result_ok_) break;
                    if (r == result_fail_) return nullptr;
                    backoff_(delay);
                }
            }

            return cur;
        }

        inline void propagate_reuse_set_(branch* parent, slot_t child_idx) noexcept {
            // First write: set child's bit in immediate parent.
            block_map_t mask = block_map_t(1) << child_idx;
            block_map_t old = parent->reuse_map().fetch_or(mask, std::memory_order_acq_rel);
            if (old & mask) return;         // Our bit was already set at this level; nothing changed, stop propagation.
            if (old != all_zeros_) return;  // Map was already non-zero before this write; ancestors are already marked.

            // Continue up the branch chain.
            branch* cur = parent;
            while (true) {
                branch* p = static_cast<branch*>(cur->get_parent());
                if (!p) {
                    if (cur->is_lshoulder_busy()) {
                        delay_t delay = backoff_init_;
                        while (true) {
                            state_machine_result_t r = cur->get_lshoulder_result();
                            if (r == result_ok_) {
                                p = static_cast<branch*>(cur->get_parent());
                                if (p) break;
                                return;
                            }
                            if (r == result_fail_) return;
                            backoff_(delay);
                        }
                        continue;
                    }
                    return;
                }
                mask = block_map_t(1) << cur->index_in_parent();
                old = p->reuse_map().fetch_or(mask, std::memory_order_acq_rel);
                if (old & mask) return;         // Our bit was already set at this level; nothing changed, stop propagation.
                if (old != all_zeros_) return;  // Map was already non-zero before this write; ancestors are already marked.
                cur = p;
            }
        }

        inline void propagate_reuse_clear_(branch* parent, slot_t child_idx) noexcept {
            // First write: clear child's bit in immediate parent.
            block_map_t mask = block_map_t(1) << child_idx;
            block_map_t old = parent->reuse_map().fetch_and(~mask, std::memory_order_acq_rel);
            if (!(old & mask)) return;  // Our bit was already clear at this level; nothing changed, stop propagation.
            if (old != mask) return;    // Map was not exactly this bit before clear; parent stays non-zero, ancestors remain valid.

            // Continue up the branch chain.
            branch* cur = parent;
            while (true) {
                branch* p = static_cast<branch*>(cur->get_parent());
                if (!p) {
                    if (cur->is_lshoulder_busy()) {
                        delay_t delay = backoff_init_;
                        while (true) {
                            state_machine_result_t r = cur->get_lshoulder_result();
                            if (r == result_ok_) {
                                p = static_cast<branch*>(cur->get_parent());
                                if (p) break;
                                return;
                            }
                            if (r == result_fail_) return;
                            backoff_(delay);
                        }
                        continue;
                    }
                    return;
                }
                mask = block_map_t(1) << cur->index_in_parent();
                old = p->reuse_map().fetch_and(~mask, std::memory_order_acq_rel);
                if (!(old & mask)) return;  // Our bit was already clear at this level; nothing changed, stop propagation.
                if (old != mask) return;    // Map was not exactly this bit before clear; parent stays non-zero, ancestors remain valid.
                cur = p;
            }
        }

        [[nodiscard]] static inline seed_t next_seed_() noexcept {
            static thread_local seed_t s = static_cast<seed_t>(
                reinterpret_cast<std::uintptr_t>(&s));  // address-based seed to reduce inter-thread collisions on low bits
            s = s * 2654435761u + 1;
            return s;
        }

        [[nodiscard]] static inline depth_t required_depth_for_(index_t index) noexcept {
            const path_t path = index >> bits_per_level_;
            if (path == all_zeros_) {
                return 1;
            }
            // Bits needed to represent path.
            const path_t bits = static_cast<path_t>(
                std::numeric_limits<path_t>::digits - std::countl_zero(path));
            // bits_per_level_-bit groups needed = ceil(bits / bits_per_level_).
            return static_cast<depth_t>((bits + (bits_per_level_ - 1)) / bits_per_level_);
        }

        static inline void cpu_relax_() noexcept {
#if defined(__x86_64__) || defined(__i386__)
            __asm__ __volatile__("pause");
#elif defined(__aarch64__) || defined(__arm__)
            __asm__ __volatile__("yield");
#else
            std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
        }

        [[nodiscard]] static inline slot_t pick_set_bit_(
            block_map_t map, seed_t seed) noexcept {
            const slot_t total = static_cast<slot_t>(std::popcount(map));
            const slot_t rank = static_cast<slot_t>(seed % total);

            // #if defined(__BMI2__) && (defined(__x86_64__) || defined(__i386__))
            //             return static_cast<slot_t>(
            //                 std::countr_zero(_pdep_u64(block_map_t(1) << rank, map)));
            // #else

            // Step 1: per-byte popcount via SWAR half/full/add-mask.
            block_map_t s = map - ((map >> 1) & swar_mask_alt_);
            s = (s & swar_mask_pair_) + ((s >> 2) & swar_mask_pair_);
            s = (s + (s >> 4)) & swar_mask_nibl_;

            // Step 2: prefix sum — cum[byte k] = Σ popcount(byte 0..k).
            block_map_t cum = s * bcast_ones_8_;

            // Step 3: parallel byte ge-compare: high bit set where cum[k] ≥ rank+1.
            // OR with high_bits_8_ prevents cross-byte borrow (each byte ≤ 64 < 128).
            block_map_t r_plus_1 = static_cast<block_map_t>(rank + 1) * bcast_ones_8_;
            block_map_t geq = ((cum | high_bits_8_) - r_plus_1) & high_bits_8_;

            // Step 4: byte offset = position of first high bit, divided by 8.
            slot_t byte_off = static_cast<slot_t>(std::countr_zero(geq) >> 3);
            block_map_t byte_shift = static_cast<block_map_t>(byte_off) << 3;

            // Step 5: target byte value and its cumulative popcount.
            slot_t target_byte = static_cast<slot_t>(map >> byte_shift);
            slot_t cum_at = static_cast<slot_t>(cum >> byte_shift);

            // Step 6: rank within target byte.
            // prev_cum = cum_at - popcount(target_byte).
            // For byte_off == 0: prev_cum = 0 (cum_at == popcount(byte 0)).
            slot_t pop_tb = static_cast<slot_t>(std::popcount(target_byte));
            const std::uint32_t prev_cum = static_cast<std::uint32_t>(cum_at - pop_tb);
            const std::uint32_t rank_u = static_cast<std::uint32_t>(rank);
            slot_t rank_in_byte = static_cast<slot_t>(rank_u - prev_cum);

            // Step 7: bit position within byte via LUT.
            slot_t bit_in_byte = sel_lut_.data[target_byte][rank_in_byte];

            return static_cast<slot_t>(byte_off * 8 + bit_in_byte);
            // #endif
        }

        static inline void backoff_(delay_t& delay) noexcept {
            for (delay_t i = 0; i < delay; ++i) {
                cpu_relax_();
            }
            if (delay >= backoff_yield_threshold_) {
                std::this_thread::yield();
            }
            delay = std::min(delay * backoff_growth_, backoff_max_);
        }

    private:
        // =========================================================================
        // VAULT: PRIVATE FIELDS
        // =========================================================================

        alignas(cache_line_size_) std::atomic<branch*> root_;
        alignas(cache_line_size_) std::atomic<index_t> push_auto_index_;

    };  // class vault

}  // namespace thort