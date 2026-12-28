#pragma once

#include "chttp/core/memory.hpp"

#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>
#include <limits>

namespace chttp {

// ============================================================================
// Fixed-Size Slab / Object Pool (Intrusive Free-List)
// ----------------------------------------------------------------------------
// Zero heap allocation after initialization!
// Guarantees strict constant RAM footprint for connections, requests, timers,
// and HTTP/2 streams. Both allocate() and release() are O(1) (~2 ns).
// ============================================================================
template <typename T, std::size_t Align = kCacheLineSize>
class ObjectPool {
    static constexpr std::size_t kSlotAlign =
        Align > (alignof(T) > alignof(void*) ? alignof(T) : alignof(void*))
            ? Align : (alignof(T) > alignof(void*) ? alignof(T) : alignof(void*));
    static_assert(is_power_of_two(kSlotAlign), "ObjectPool alignment must be a power of two");
    static constexpr std::size_t kMinSlot   = sizeof(void*);
    static constexpr std::size_t kSlotSize  = align_up(sizeof(T) > kMinSlot ? sizeof(T) : kMinSlot, kSlotAlign);
    static_assert(kSlotSize != 0, "ObjectPool slot size overflow");

    struct FreeNode {
        FreeNode* next;
    };

public:
    explicit ObjectPool(std::size_t capacity) noexcept
        : capacity_(capacity)
        , active_(0)
        , peak_(0)
        , memory_(nullptr)
        , free_head_(nullptr) {
        if (capacity_ == 0 || capacity_ > static_cast<std::size_t>(-1) / kSlotSize) {
            capacity_ = 0;
            return;
        }
        // Lazy slot hand-out: do NOT touch every slot to build a freelist upfront.
        // Untouched mmap/heap pages cost 0 RSS, so idle RAM stays proportional to
        // live objects instead of pool capacity (fresh slots come from next_fresh_).
        memory_ = static_cast<std::uint8_t*>(aligned_alloc_bytes(capacity_ * kSlotSize, kSlotAlign));
        if (!memory_) {
            capacity_ = 0;
            return;
        }
    }

    ~ObjectPool() noexcept {
        if (memory_) {
            aligned_free_bytes(memory_);
        }
    }

    ObjectPool(const ObjectPool&) = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;

    ObjectPool(ObjectPool&& other) noexcept
        : capacity_(other.capacity_)
        , active_(other.active_)
        , peak_(other.peak_)
        , next_fresh_(other.next_fresh_)
        , memory_(other.memory_)
        , free_head_(other.free_head_) {
        other.capacity_ = 0;
        other.active_ = 0;
        other.next_fresh_ = 0;
        other.memory_ = nullptr;
        other.free_head_ = nullptr;
    }

    // O(1) slot acquisition + in-place construction
    template <typename... Args>
    [[nodiscard]] CHTTP_FORCE_INLINE T* acquire(Args&&... args) noexcept {
        void* slot = nullptr;
        if (CHTTP_LIKELY(free_head_ != nullptr)) {
            FreeNode* node = free_head_;
            free_head_ = node->next;
            slot = node;
        } else if (CHTTP_LIKELY(next_fresh_ < capacity_)) {
            slot = memory_ + next_fresh_++ * kSlotSize;
        } else {
            return nullptr;
        }
        ++active_;
        if (active_ > peak_) peak_ = active_;
        return ::new (slot) T(std::forward<Args>(args)...);
    }

    // O(1) raw uninitialized slot acquisition
    [[nodiscard]] CHTTP_FORCE_INLINE void* acquire_raw() noexcept {
        if (CHTTP_LIKELY(free_head_ != nullptr)) {
            FreeNode* node = free_head_;
            free_head_ = node->next;
            ++active_;
            if (active_ > peak_) peak_ = active_;
            return static_cast<void*>(node);
        }
        if (CHTTP_UNLIKELY(next_fresh_ >= capacity_)) return nullptr;
        void* slot = memory_ + next_fresh_++ * kSlotSize;
        ++active_;
        if (active_ > peak_) peak_ = active_;
        return slot;
    }

    // O(1) destruction + slot return to freelist
    CHTTP_FORCE_INLINE void release(T* obj) noexcept {
        if (CHTTP_UNLIKELY(!owns(obj) || active_ == 0)) return;
        obj->~T();
        auto* node = reinterpret_cast<FreeNode*>(obj);
        node->next = free_head_;
        free_head_ = node;
        --active_;
    }

    // O(1) index lookup for fixed-ID tables (e.g. epoll/IOCP user data)
    [[nodiscard]] CHTTP_FORCE_INLINE std::uint32_t index_of(const T* obj) const noexcept {
        if (!owns(obj)) return (std::numeric_limits<std::uint32_t>::max)();
        const auto base = reinterpret_cast<std::uintptr_t>(memory_);
        const auto addr = reinterpret_cast<std::uintptr_t>(obj);
        const std::size_t index = static_cast<std::size_t>((addr - base) / kSlotSize);
        return index <= (std::numeric_limits<std::uint32_t>::max)()
                   ? static_cast<std::uint32_t>(index)
                   : (std::numeric_limits<std::uint32_t>::max)();
    }

    [[nodiscard]] CHTTP_FORCE_INLINE T* at_index(std::uint32_t idx) noexcept {
        if (!memory_ || idx >= capacity_) return nullptr;
        return reinterpret_cast<T*>(memory_ + static_cast<std::size_t>(idx) * kSlotSize);
    }

    [[nodiscard]] CHTTP_FORCE_INLINE bool owns(const void* ptr) const noexcept {
        if (!ptr || !memory_ || capacity_ == 0) return false;
        const auto base = reinterpret_cast<std::uintptr_t>(memory_);
        const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
        if (addr < base) return false;
        const std::uintptr_t diff = addr - base;
        const std::size_t total = capacity_ * kSlotSize;
        return diff < total && (diff % kSlotSize) == 0;
    }

    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t active() const noexcept { return active_; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t available() const noexcept { return capacity_ - active_; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t peak() const noexcept { return peak_; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t bytes_reserved() const noexcept { return capacity_ * kSlotSize; }
    [[nodiscard]] static constexpr std::size_t slot_size() noexcept { return kSlotSize; }

private:
    std::size_t   capacity_;
    std::size_t   active_;
    std::size_t   peak_;
    std::size_t   next_fresh_ = 0; // bump index for never-used slots (lazy RSS)
    std::uint8_t* memory_;
    FreeNode*     free_head_;
};

// ============================================================================
// Raw Fixed-Block Slab Pool (for uniform byte buffers, e.g. 4KB/16KB chunks)
// ============================================================================
class SlabPool {
    struct FreeNode {
        FreeNode* next;
    };

public:
    SlabPool(std::size_t block_size, std::size_t block_count, std::size_t align = kCacheLineSize) noexcept
        : block_size_(align_up(block_size < sizeof(FreeNode) ? sizeof(FreeNode) : block_size,
                               effective_alignment(align)))
        , block_count_(block_count)
        , active_(0)
        , memory_(nullptr)
        , free_head_(nullptr) {
        if (block_count_ == 0 || block_size_ == 0 ||
            block_count_ > (std::numeric_limits<std::size_t>::max)() / block_size_) {
            block_count_ = 0;
            return;
        }
        memory_ = static_cast<std::uint8_t*>(aligned_alloc_bytes(
            block_size_ * block_count_, effective_alignment(align)));
        if (!memory_) {
            block_count_ = 0;
            return;
        }
        // Fresh blocks need no initialization. Only touch a page when the
        // caller actually uses it, as in ObjectPool.
    }

    ~SlabPool() noexcept {
        if (memory_) aligned_free_bytes(memory_);
    }

    SlabPool(const SlabPool&) = delete;
    SlabPool& operator=(const SlabPool&) = delete;

    [[nodiscard]] CHTTP_FORCE_INLINE void* alloc() noexcept {
        if (!free_head_) {
            if (CHTTP_UNLIKELY(next_fresh_ == block_count_)) return nullptr;
            ++active_;
            return memory_ + next_fresh_++ * block_size_;
        }
        FreeNode* node = free_head_;
        free_head_ = node->next;
        ++active_;
        return static_cast<void*>(node);
    }

    CHTTP_FORCE_INLINE void free(void* ptr) noexcept {
        if (CHTTP_UNLIKELY(!owns(ptr) || active_ == 0 ||
                           static_cast<std::uint8_t*>(ptr) >= memory_ + next_fresh_ * block_size_)) return;
        auto* node = static_cast<FreeNode*>(ptr);
        node->next = free_head_;
        free_head_ = node;
        --active_;
    }

    [[nodiscard]] CHTTP_FORCE_INLINE bool owns(const void* ptr) const noexcept {
        if (!ptr || !memory_ || block_count_ == 0) return false;
        const auto base = reinterpret_cast<std::uintptr_t>(memory_);
        const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
        if (addr < base) return false;
        const std::uintptr_t diff = addr - base;
        const std::size_t total = block_size_ * block_count_;
        return diff < total && (diff % block_size_) == 0;
    }

    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t block_size() const noexcept { return block_size_; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t capacity() const noexcept { return block_count_; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t active() const noexcept { return active_; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t bytes_reserved() const noexcept { return block_size_ * block_count_; }

private:
    [[nodiscard]] static constexpr std::size_t effective_alignment(std::size_t align) noexcept {
        if (!is_power_of_two(align)) return 0;
        return align < alignof(FreeNode) ? alignof(FreeNode) : align;
    }

    std::size_t   block_size_;
    std::size_t   block_count_;
    std::size_t   next_fresh_ = 0;
    std::size_t   active_;
    std::uint8_t* memory_;
    FreeNode*     free_head_;
};

} // namespace chttp
