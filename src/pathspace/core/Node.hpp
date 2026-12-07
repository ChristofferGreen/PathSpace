#pragma once

#include "core/NodeData.hpp"
#include "core/PodPayload.hpp"
#include "core/ResourcePtr.hpp"
#include "path/TransparentString.hpp"

#include <memory>
#include <memory_resource>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <parallel_hashmap/phmap.h>

namespace SP {

/**
 * Unified node type for the path trie.
 *
 * Motivation:
 * - Replace the variant-based node representation with a single, explicit structure.
 * - Keep structure (children) and payload (data or nested space) clearly separated.
 * - Prepare for better concurrency semantics and easier reasoning about invariants.
 *
 * Structure:
 * - children: sub-tree keyed by the next path component
 * - data: optional payload stored at this exact node
 * - nested: optional nested PathSpaceBase anchored at this node
 *
 * Notes:
 * - Concurrency: the children map uses phmap::parallel_node_hash_map with internal sharding.
 *   Additional higher-level locking/ordering may still be desirable depending on operations.
 * - Invariants: a node may have children, and/or a payload, and/or a nested space.
 *   Higher layers should define the precise combinations they permit.
 */


struct Node;

// Node storage on std::pmr::new_delete_resource() (the default resource) is recycled through a
// process-wide free list; it saves about 2% of the instructions of building a tree, since a Node is
// about 2 KB. Any other resource sees every Node allocation and deallocation. Defined below Node.
template <>
struct ResourceStorage<Node> {
    static auto allocate(std::pmr::memory_resource* resource) -> void*;
    static void deallocate(std::pmr::memory_resource* resource, void* ptr) noexcept;

private:
    struct FreeList {
        std::mutex         mutex;
        std::vector<void*> blocks;
    };
    static auto freeList() -> FreeList& {
        static FreeList list{};
        return list;
    }
};

// phmap's node-map policy plus one way to construct an entry: adopting a map node that was
// allocated and built beforehand. phmap reserves a table slot before it constructs the entry and
// does not undo that if construction throws, so Node::getOrCreateChild does every allocation
// first and then hands the finished entry over with Adopt, which cannot fail.
template <class Key, class Value>
struct ChildMapPolicy : phmap::priv::NodeHashMapPolicy<Key, Value> {
    using Base      = phmap::priv::NodeHashMapPolicy<Key, Value>;
    using slot_type = typename Base::slot_type;
    using Entry     = std::pair<const Key, Value>;

    struct Adopt {
        Entry* entry;
    };

    template <class Alloc, class... Args>
        requires(!(sizeof...(Args) == 1 && (std::is_same_v<std::remove_cvref_t<Args>, Adopt> && ...)))
    static void construct(Alloc* alloc, slot_type* slot, Args&&... args) {
        Base::construct(alloc, slot, std::forward<Args>(args)...);
    }

    template <class Alloc>
    static void construct(Alloc* /*alloc*/, slot_type* slot, Adopt adopt) noexcept {
        *slot = adopt.entry;
    }
};

struct Node final {
    // log2 of the shard count of parallel_node_hash_map: 4 means 16 submaps. Every Node embeds all of
    // its submaps (about 112 bytes each), so this exponent sets sizeof(Node): 12 meant 4096 submaps
    // and roughly 450 KB per node.
    static constexpr int DefaultSubmaps = 4;

    // Keys, map nodes and the child Node objects allocate from the node's memory resource.
    // Children are freed through their own resource (Node::memoryResource), so the owning pointer
    // needs no stored resource and stays one pointer wide.
    struct ChildDelete {
        void operator()(Node* child) const noexcept;
    };
    using ChildPtr    = std::unique_ptr<Node, ChildDelete>;
    using ChildrenMap = phmap::priv::parallel_hash_map<
        DefaultSubmaps,
        phmap::priv::raw_hash_set,
        std::mutex,
        ChildMapPolicy<std::pmr::string, ChildPtr>,
        TransparentStringHash,
        std::equal_to<>,
        std::pmr::polymorphic_allocator<std::pair<const std::pmr::string, ChildPtr>>>;

    // Sub-tree structure
    ChildrenMap children;

    // Protects payload members; children has its own internal sharding locks.
    mutable std::mutex payloadMutex;

    // Data payload at this node (if present). Created with makeData(), it lives on the node's
    // resource; a NodeData from std::make_unique can still be assigned and is freed with delete.
    ResourcePtr<NodeData> data;
    // POD fast-path lane, created on the node's resource (PodPayload<T>::CreateShared).
    std::shared_ptr<PodPayloadBase> podPayload;

    // The children map, the child Node objects (and, through getOrCreateChild, the whole subtree
    // below) and the payloads allocate from `resource`, which must not be null and must outlive
    // the node.
    explicit Node(std::pmr::memory_resource* resource = std::pmr::get_default_resource())
        : children(0,
                   ChildrenMap::hasher{},
                   ChildrenMap::key_equal{},
                   ChildrenMap::allocator_type{resource}) {}
    ~Node() = default;

    // Resource this node and its subtree allocate from.
    [[nodiscard]] auto memoryResource() const noexcept -> std::pmr::memory_resource* {
        return this->children.get_allocator().resource();
    }

    // A NodeData on this node's resource; `args` are forwarded ahead of the resource to one of
    // NodeData's allocator-extended constructors.
    template <typename... Args>
    [[nodiscard]] auto makeData(Args&&... args) const -> ResourcePtr<NodeData> {
        auto* const resource = this->memoryResource();
        return makeOnResource<NodeData>(resource, std::forward<Args>(args)..., resource);
    }

    // Structural queries
    bool hasChildren() const noexcept { return !children.empty(); }
    bool hasData() const noexcept { return static_cast<bool>(data) || static_cast<bool>(podPayload); }
    bool isLeaf() const noexcept { return !hasChildren(); }

    // Create or fetch a child node for the given name.
    // The child is resolved while the shard lock is held. An iterator returned by try_emplace
    // refers to a slot of the shard's table, which a concurrent insert into the same shard may
    // reallocate once the lock is released; the Node itself is stable (node map).
    // Exception safety: the map entry, its key and the child Node are allocated before the map is
    // touched. If an allocation fails (the resource throws), the exception propagates and the map
    // is unchanged.
    Node& getOrCreateChild(std::string_view name) {
        if (Node* existing = this->getChild(name)) {
            return *existing;
        }
        return this->createChild(name);
    }

    // Like getOrCreateChild, for callers that just saw `name` missing: skips the lookup and
    // allocates the new entry up front (a child created concurrently in between is returned and
    // the spare entry freed).
    Node& createChild(std::string_view name) {
        using Entry          = ChildrenMap::value_type;
        auto* const resource = this->memoryResource();
        std::pmr::polymorphic_allocator<Entry> entryAllocator{resource};
        Entry*                                 entry = entryAllocator.allocate(1);
        try {
            ChildPtr child{makeOnResource<Node>(resource, resource).release()};
            entryAllocator.construct(entry, std::piecewise_construct, std::forward_as_tuple(name), std::forward_as_tuple(std::move(child)));
        } catch (...) {
            entryAllocator.deallocate(entry, 1);
            throw;
        }
        auto discardEntry = [&]() noexcept {
            std::destroy_at(entry);
            entryAllocator.deallocate(entry, 1);
        };

        Node* result  = nullptr;
        bool  adopted = false;
        try {
            children.lazy_emplace_l(
                name,
                [&](auto& existing) { result = existing.second.get(); }, // created concurrently
                [&](auto const& construct) {
                    construct(ChildMapPolicy<std::pmr::string, ChildPtr>::Adopt{entry});
                    adopted = true;
                    result  = entry->second.get();
                });
        } catch (...) { // growing the table failed before a slot was prepared
            discardEntry();
            throw;
        }
        if (!adopted) {
            discardEntry();
        }
        return *result;
    }

    // Lookup a child by name (const)
    Node const* getChild(std::string_view name) const {
        Node const* result = nullptr;
        children.if_contains(name, [&](auto const& kv) { result = kv.second.get(); });
        return result;
    }

    // Lookup a child by name (mutable)
    Node* getChild(std::string_view name) {
        Node* result = nullptr;
        children.if_contains(name, [&](auto const& kv) { result = kv.second.get(); });
        return result;
    }

    // Iterate over children (const)
    template <typename Fn>
    void forEachChild(Fn&& fn) const {
        children.for_each([&](auto const& kv) { fn(std::string_view{kv.first}, *kv.second); });
    }

    // Remove a child by name; returns true if erased
    bool eraseChild(std::string_view name) {
        return children.erase(name) > 0;
    }

    // Clear payloads at this node (does not clear children)
    void clearLocal() noexcept {
        data.reset();
        podPayload.reset();
    }

    // Clear entire sub-tree (children and payloads)
    void clearRecursive() noexcept {
        clearLocal();
        children.clear();
    }

};

inline void Node::ChildDelete::operator()(Node* child) const noexcept {
    auto* const resource = child->memoryResource();
    std::destroy_at(child);
    ResourceStorage<Node>::deallocate(resource, child);
}

inline auto ResourceStorage<Node>::allocate(std::pmr::memory_resource* resource) -> void* {
    if (resource == std::pmr::new_delete_resource()) {
        auto& list = freeList();
        std::lock_guard<std::mutex> guard(list.mutex);
        if (!list.blocks.empty()) {
            void* block = list.blocks.back();
            list.blocks.pop_back();
            return block;
        }
    }
    return resource->allocate(sizeof(Node), alignof(Node));
}

inline void ResourceStorage<Node>::deallocate(std::pmr::memory_resource* resource, void* ptr) noexcept {
    if (resource == std::pmr::new_delete_resource()) {
        auto& list = freeList();
        std::lock_guard<std::mutex> guard(list.mutex);
        try {
            list.blocks.push_back(ptr);
            return;
        } catch (...) { // NOLINT(bugprone-empty-catch): the list could not grow; free the block instead
        }
    }
    resource->deallocate(ptr, sizeof(Node), alignof(Node));
}

} // namespace SP
