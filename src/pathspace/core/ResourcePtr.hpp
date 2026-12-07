#pragma once

#include <cstddef>
#include <memory>
#include <memory_resource>
#include <new>
#include <utility>

namespace SP {

/**
 * How storage for one T is obtained from and returned to a resource. Specialize it to put a cache
 * in front of particular resources (Node does, for the default new/delete resource).
 */
template <typename T>
struct ResourceStorage {
    static auto allocate(std::pmr::memory_resource* resource) -> void* {
        return resource->allocate(sizeof(T), alignof(T));
    }
    static void deallocate(std::pmr::memory_resource* resource, void* ptr) noexcept {
        resource->deallocate(ptr, sizeof(T), alignof(T));
    }
};

/**
 * Deleter for objects placed on a std::pmr::memory_resource by makeOnResource().
 *
 * It remembers the resource the object came from and returns the storage there. A deleter
 * without a resource (converted from std::default_delete, e.g. when a std::unique_ptr built with
 * std::make_unique is assigned to a ResourcePtr) falls back to `delete`, so heap-allocated
 * objects can still be adopted.
 */
template <typename T>
struct ResourceDelete {
    std::pmr::memory_resource* resource = nullptr;

    constexpr ResourceDelete() noexcept = default;
    constexpr explicit ResourceDelete(std::pmr::memory_resource* resourceIn) noexcept
        : resource(resourceIn) {}
    // Adopts objects that were allocated with `new`.
    constexpr ResourceDelete(std::default_delete<T> /*unused*/) noexcept {} // NOLINT(google-explicit-constructor)

    void operator()(T* ptr) const noexcept {
        if (this->resource == nullptr) {
            delete ptr; // NOLINT(cppcoreguidelines-owning-memory): adopted from std::make_unique
            return;
        }
        std::destroy_at(ptr);
        ResourceStorage<T>::deallocate(this->resource, ptr);
    }
};

// Sole owner of an object whose storage lives on a memory resource.
template <typename T>
using ResourcePtr = std::unique_ptr<T, ResourceDelete<T>>;

// Allocates storage for a T from `resource` (non-null; must outlive the object) and constructs it
// with `args`. If allocation or construction throws, nothing is leaked and the exception
// propagates.
template <typename T, typename... Args>
auto makeOnResource(std::pmr::memory_resource* resource, Args&&... args) -> ResourcePtr<T> {
    void* storage = ResourceStorage<T>::allocate(resource);
    try {
        T* object = ::new (storage) T(std::forward<Args>(args)...);
        return ResourcePtr<T>(object, ResourceDelete<T>{resource});
    } catch (...) {
        ResourceStorage<T>::deallocate(resource, storage);
        throw;
    }
}

} // namespace SP
