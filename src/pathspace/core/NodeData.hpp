#pragma once

#include "ElementType.hpp"
#include "Error.hpp"
#include "type/SlidingBuffer.hpp"
#include "task/Future.hpp"
#include "task/IFutureAny.hpp"
#include "PathSpaceBase.hpp"
#include "core/TestAccess.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#include <mutex>
#include <atomic>
#include <memory_resource>
#include <string>

namespace SP {
struct InsertReturn;
struct InputMetadata;
struct InputData;
struct Task;
class PathSpaceBase;
struct NotificationSink;
struct Executor;
struct NodeDataTestHelper;

struct NodeData {
    template <typename Tag> friend struct ::SP::Testing::PrivateAccess;

    NodeData() = default;
    // The serialized byte buffer, the type/task/future/size queues and the nested-space slots
    // allocate from `resource` (non-null, must outlive the NodeData).
    explicit NodeData(std::pmr::memory_resource* resource)
        : data(resource), types(resource), tasks(resource), futures(resource), anyFutures(resource),
          valueSizes(resource), nestedSlots(resource) {}
    // Allocator-extended copy/move: the new payload's storage allocates from `resource`.
    NodeData(NodeData const& other, std::pmr::memory_resource* resource);
    NodeData(NodeData&& other, std::pmr::memory_resource* resource);
    NodeData(InputData const& inputData);
    NodeData(NodeData const& other);
    NodeData& operator=(NodeData const& other);
    NodeData(NodeData&&) noexcept;
    NodeData& operator=(NodeData&&) noexcept;
    ~NodeData();

    auto serialize(const InputData& inputData) -> std::optional<Error>;
    auto deserialize(void* obj, const InputMetadata& inputMetadata) const -> std::optional<Error>;
    auto deserializePop(void* obj, const InputMetadata& inputMetadata) -> std::optional<Error>;
    auto deserializeIndexed(std::size_t matchIndex,
                            InputMetadata const& inputMetadata,
                            bool doPop,
                            void* obj) -> std::optional<Error>;
    auto popFrontSerialized(NodeData& destination) -> std::optional<Error>;
    [[nodiscard]] auto empty() const -> bool;
    // Return a Future aligned with the front task (if present)
    [[nodiscard]] auto peekFuture() const -> std::optional<Future>;
    // Return a type-erased future aligned with the front typed task (if present)
    [[nodiscard]] auto peekAnyFuture() const -> std::optional<FutureAny>;
    [[nodiscard]] auto serializeSnapshot() const -> std::optional<std::vector<std::byte>>;
    static auto        deserializeSnapshot(std::span<const std::byte> bytes,
                                           bool preserveTypeInfo = true) -> std::optional<NodeData>;
    static auto        fromSerializedValue(InputMetadata const& metadata,
                                           std::span<const std::byte> bytes) -> Expected<NodeData>;
    [[nodiscard]] auto hasExecutionPayload() const noexcept -> bool;
    // Nested PathSpace queue helpers
    [[nodiscard]] auto hasNestedSpaces() const noexcept -> bool;
    [[nodiscard]] auto nestedCount() const noexcept -> std::size_t;
    [[nodiscard]] auto nestedAt(std::size_t index) const -> PathSpaceBase*;
    auto takeNestedAt(std::size_t index) -> std::unique_ptr<PathSpaceBase>;
    auto appendNested(std::unique_ptr<PathSpaceBase> space) -> void;
    [[nodiscard]] auto borrowNestedShared(std::size_t index) const -> std::shared_ptr<PathSpaceBase>;
    // Replace an existing placeholder slot (if present) without changing type metadata.
    auto emplaceNestedAt(std::size_t index, std::unique_ptr<PathSpaceBase>& space) -> std::optional<Error>;
    // Rebind existing tasks to a new notification sink/executor (used when a PathSpace is mounted).
    void               retargetTasks(const std::weak_ptr<NotificationSink>& sink,
                                     Executor*                              exec,
                                     std::string const&                     oldPrefix,
                                     std::string const&                     newPrefix);
    auto append(NodeData const& other) -> std::optional<Error>;
    [[nodiscard]] auto valueCount() const -> std::size_t;
    [[nodiscard]] auto typeSummary() const -> std::pmr::deque<ElementType> const& { return types; }
    // Resource the payload's storage allocates from.
    [[nodiscard]] auto memoryResource() const noexcept -> std::pmr::memory_resource* { return data.memoryResource(); }
    [[nodiscard]] auto rawBuffer() const -> std::span<std::uint8_t const> { return data.rawData(); }
    [[nodiscard]] auto rawBufferFrontOffset() const -> std::size_t { return data.virtualFront(); }
    [[nodiscard]] auto frontSerializedValueBytes() const
        -> std::optional<std::span<const std::byte>>;
    // Drop any nested payload metadata (used when copying non-ownable nested spaces)
    void dropNestedTypes();

private:
    auto popType() -> void;
    auto pushType(InputMetadata const& meta) -> void;
    auto validateInputs(const InputMetadata& inputMetadata) -> std::optional<Error>;
    auto deserializeImpl(void* obj, const InputMetadata& inputMetadata, bool doPop) -> std::optional<Error>;
    auto deserializeData(void* obj, const InputMetadata& inputMetadata, bool doPop) -> std::optional<Error>;
    auto deserializeExecution(void* obj, const InputMetadata& inputMetadata, bool doPop) -> std::optional<Error>;

    // Owned by nestedSlots; a borrow (borrowNestedShared) holds a second reference so the slot and
    // its space outlive the node for as long as the borrow lasts.
    struct NestedSlot {
        std::unique_ptr<PathSpaceBase> ptr;
        mutable std::atomic<std::size_t> borrows{0};
        // Back-reference for aliasing. Deliberately weak: as an owning pointer it formed a cycle
        // that kept every slot, and any space still mounted in it, alive forever.
        std::weak_ptr<NestedSlot> self;
        mutable std::mutex m;
        mutable std::condition_variable cv;
    };

    // Queue sizes before a mutation, so a mutation that fails part-way (an allocation throwing)
    // can be undone and leave the payload as it was. restore() never allocates.
    struct Checkpoint {
        std::size_t rawSize        = 0;
        std::size_t typeCount      = 0;
        std::size_t backElements   = 0;
        std::size_t taskCount      = 0;
        std::size_t futureCount    = 0;
        std::size_t anyFutureCount = 0;
        std::size_t valueSizeCount = 0;
        std::size_t nestedCount    = 0;
    };
    [[nodiscard]] auto checkpoint() const noexcept -> Checkpoint;
    void               restore(Checkpoint const& saved) noexcept;
    template <typename Mutation>
    auto               transactional(Mutation&& mutation) -> decltype(mutation());

    // A slot (and its shared_ptr control block) on the payload's resource.
    [[nodiscard]] auto makeNestedSlot() const -> std::shared_ptr<NestedSlot>;

    SP::SlidingBuffer                       data;
    std::pmr::deque<ElementType>            types;
    std::pmr::deque<std::shared_ptr<Task>>  tasks;   // NodeData is the primary owner of tasks
    std::pmr::deque<Future>                 futures; // Aligned with tasks; lightweight handles for result readiness
    std::pmr::deque<FutureAny>              anyFutures; // Aligned with tasks (invalid handle for untyped tasks)
    std::pmr::deque<std::size_t>            valueSizes; // Serialized byte lengths for non-execution values
    std::pmr::vector<std::shared_ptr<NestedSlot>> nestedSlots;

    void removeNestedTypeAt(std::size_t nestedIndex);
    [[nodiscard]] std::optional<Error> validateNested(std::unique_ptr<PathSpaceBase> const& space) const;

    friend struct NodeDataTestHelper; // test hooks

};

struct NodeDataTestHelper {
    static void setBorrowWaitHook(std::function<void()> hook);
    static void setNestedSerializeHook(std::function<std::optional<Error>()> hook);
};

} // namespace SP
