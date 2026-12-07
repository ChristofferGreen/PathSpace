#pragma once

#include <atomic>
#include <cstddef>
#include <memory_resource>
#include <new>

namespace SP::testing {

// Memory resource that fails on demand: after failAfter(n) it serves n more allocations and then
// throws std::bad_alloc from every allocation until disarm(). Forwards to an upstream resource
// and counts live allocations so tests can check that nothing leaked.
class FailingMemoryResource final : public std::pmr::memory_resource {
public:
    explicit FailingMemoryResource(std::pmr::memory_resource* upstreamIn = std::pmr::new_delete_resource())
        : upstream(upstreamIn) {}

    void failAfter(std::size_t allowed) noexcept {
        this->remaining.store(allowed, std::memory_order_relaxed);
        this->armed.store(true, std::memory_order_release);
    }
    void disarm() noexcept { this->armed.store(false, std::memory_order_release); }

    [[nodiscard]] auto failures() const noexcept -> std::size_t {
        return this->failureCount.load(std::memory_order_relaxed);
    }
    [[nodiscard]] auto liveAllocations() const noexcept -> std::size_t {
        return this->live.load(std::memory_order_relaxed);
    }

private:
    auto do_allocate(std::size_t bytes, std::size_t alignment) -> void* override {
        if (this->armed.load(std::memory_order_acquire)) {
            auto left = this->remaining.load(std::memory_order_relaxed);
            while (true) {
                if (left == 0) {
                    this->failureCount.fetch_add(1, std::memory_order_relaxed);
                    throw std::bad_alloc{};
                }
                if (this->remaining.compare_exchange_weak(left, left - 1, std::memory_order_relaxed)) {
                    break;
                }
            }
        }
        void* ptr = this->upstream->allocate(bytes, alignment);
        this->live.fetch_add(1, std::memory_order_relaxed);
        return ptr;
    }
    auto do_deallocate(void* ptr, std::size_t bytes, std::size_t alignment) -> void override {
        this->upstream->deallocate(ptr, bytes, alignment);
        this->live.fetch_sub(1, std::memory_order_relaxed);
    }
    auto do_is_equal(std::pmr::memory_resource const& other) const noexcept -> bool override {
        return this == &other;
    }

    std::pmr::memory_resource* upstream;
    std::atomic<bool>          armed{false};
    std::atomic<std::size_t>   remaining{0};
    std::atomic<std::size_t>   failureCount{0};
    std::atomic<std::size_t>   live{0};
};

} // namespace SP::testing
