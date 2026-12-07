#pragma once

#include <cstddef>
#include <memory_resource>

namespace SP::testing {

// Counts global operator new calls made by the current thread while a GlobalHeapScope is alive.
// The replacement operators live in GlobalHeapCounter.cpp and are linked into PathSpaceHeapTests
// only, so the main test binary keeps the toolchain's (and sanitizers') own operators.
class GlobalHeapScope {
public:
    GlobalHeapScope() noexcept;
    ~GlobalHeapScope();
    GlobalHeapScope(GlobalHeapScope const&)            = delete;
    GlobalHeapScope& operator=(GlobalHeapScope const&) = delete;

    // operator new calls on this thread since the scope opened.
    [[nodiscard]] auto allocations() const noexcept -> std::size_t;

private:
    std::size_t start;
};

// Thread-safe resource that takes memory from malloc directly, never from operator new, so a space
// built on it (or on a CountingMemoryResource in front of it) leaves operator new to allocations
// that bypass the space's resource.
auto mallocResource() noexcept -> std::pmr::memory_resource*;

} // namespace SP::testing
