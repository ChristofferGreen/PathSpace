#include "GlobalHeapCounter.hpp"

#include <algorithm>
#include <cstdlib>
#include <new>

namespace {

thread_local std::size_t threadAllocations = 0;
thread_local int         activeScopes      = 0;

void countAllocation() noexcept {
    if (activeScopes > 0) {
        ++threadAllocations;
    }
}

auto allocateAligned(std::size_t size, std::size_t alignment) -> void* {
    void* ptr = nullptr;
    alignment = std::max(alignment, sizeof(void*));
    if (posix_memalign(&ptr, alignment, size == 0 ? 1 : size) != 0) {
        return nullptr;
    }
    return ptr;
}

auto allocateOrThrow(std::size_t size, std::size_t alignment) -> void* {
    countAllocation();
    if (void* ptr = allocateAligned(size, alignment)) {
        return ptr;
    }
    throw std::bad_alloc{};
}

class MallocResource final : public std::pmr::memory_resource {
    auto do_allocate(std::size_t bytes, std::size_t alignment) -> void* override {
        if (void* ptr = allocateAligned(bytes, alignment)) {
            return ptr;
        }
        throw std::bad_alloc{};
    }
    auto do_deallocate(void* ptr, std::size_t /*bytes*/, std::size_t /*alignment*/) -> void override {
        std::free(ptr); // NOLINT(cppcoreguidelines-no-malloc)
    }
    auto do_is_equal(std::pmr::memory_resource const& other) const noexcept -> bool override {
        return this == &other;
    }
};

} // namespace

namespace SP::testing {

GlobalHeapScope::GlobalHeapScope() noexcept : start(threadAllocations) {
    ++activeScopes;
}

GlobalHeapScope::~GlobalHeapScope() {
    --activeScopes;
}

auto GlobalHeapScope::allocations() const noexcept -> std::size_t {
    return threadAllocations - this->start;
}

auto mallocResource() noexcept -> std::pmr::memory_resource* {
    static MallocResource resource;
    return &resource;
}

} // namespace SP::testing

// Replacement global allocation functions (all forms route here; the nothrow forms of the
// standard library call these).
void* operator new(std::size_t size) {
    return allocateOrThrow(size, alignof(std::max_align_t));
}
void* operator new[](std::size_t size) {
    return allocateOrThrow(size, alignof(std::max_align_t));
}
void* operator new(std::size_t size, std::align_val_t alignment) {
    return allocateOrThrow(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
    return allocateOrThrow(size, static_cast<std::size_t>(alignment));
}
void operator delete(void* ptr) noexcept {
    std::free(ptr); // NOLINT(cppcoreguidelines-no-malloc)
}
void operator delete[](void* ptr) noexcept {
    std::free(ptr); // NOLINT(cppcoreguidelines-no-malloc)
}
void operator delete(void* ptr, std::size_t /*size*/) noexcept {
    std::free(ptr); // NOLINT(cppcoreguidelines-no-malloc)
}
void operator delete[](void* ptr, std::size_t /*size*/) noexcept {
    std::free(ptr); // NOLINT(cppcoreguidelines-no-malloc)
}
void operator delete(void* ptr, std::align_val_t /*alignment*/) noexcept {
    std::free(ptr); // NOLINT(cppcoreguidelines-no-malloc)
}
void operator delete[](void* ptr, std::align_val_t /*alignment*/) noexcept {
    std::free(ptr); // NOLINT(cppcoreguidelines-no-malloc)
}
void operator delete(void* ptr, std::size_t /*size*/, std::align_val_t /*alignment*/) noexcept {
    std::free(ptr); // NOLINT(cppcoreguidelines-no-malloc)
}
void operator delete[](void* ptr, std::size_t /*size*/, std::align_val_t /*alignment*/) noexcept {
    std::free(ptr); // NOLINT(cppcoreguidelines-no-malloc)
}
