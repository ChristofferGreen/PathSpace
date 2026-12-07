#pragma once
#include "PathSpaceBase.hpp"

#include "core/Error.hpp"
#include "core/InsertReturn.hpp"
#include "core/Leaf.hpp"
#include "core/Out.hpp"


#include "path/Iterator.hpp"


#include "task/Future.hpp"
#include "task/Task.hpp"
#include "type/InputData.hpp"
#include "type/InputMetadata.hpp"
#include <chrono>
#include <memory>
#include <memory_resource>
#include <string_view>
#include <vector>
#include <atomic>
#include "task/IFutureAny.hpp"
#include "core/TestAccess.hpp"

namespace SP {
namespace testing {
// Test-only hook: PathSpace::in/out call it right after the operation was admitted past the
// clear()/shutdown() gate and before it touches the tree. Lets tests hold an operation in flight.
using PathSpaceAdmissionHook = void (*)();
inline std::atomic<PathSpaceAdmissionHook>& pathSpaceAdmissionHook() {
    static std::atomic<PathSpaceAdmissionHook> hook{nullptr};
    return hook;
}
inline void SetPathSpaceAdmissionHook(PathSpaceAdmissionHook hook) {
    pathSpaceAdmissionHook().store(hook, std::memory_order_release);
}
inline PathSpaceAdmissionHook GetPathSpaceAdmissionHook() {
    return pathSpaceAdmissionHook().load(std::memory_order_acquire);
}
} // namespace testing

class TaskPool;
class PathSpaceContext;
struct PathSpaceTestHelper; // test-only access to private helpers
class PathSpace : public PathSpaceBase {
    template <typename Tag> friend struct ::SP::Testing::PrivateAccess;

public:
    /**
     * @brief Constructs a PathSpace object.
     * @param pool Pointer to a TaskPool for managing asynchronous operations. If nullptr, uses the global instance.
     */
    explicit PathSpace(TaskPool* pool = nullptr);
    /**
     * @brief Constructs a PathSpace whose tree nodes and payload buffers allocate from `resource`.
     * @param resource Memory resource for this space's storage. The caller keeps ownership: it must
     *                 outlive the space and every copy or clone made from it, and it must be safe to
     *                 use from several threads (spaces allocate from concurrent operations; wrap
     *                 std::pmr::monotonic_buffer_resource in std::pmr::synchronized_pool_resource or
     *                 a locking adapter unless the space is used from one thread only).
     * @param pool Pointer to a TaskPool for managing asynchronous operations. If nullptr, uses the global instance.
     * See "Allocator integration" in docs/AI_Architecture.md for what is and is not covered.
     */
    explicit PathSpace(std::pmr::memory_resource& resource, TaskPool* pool = nullptr);
    /**
     * @brief Constructs a PathSpace with a shared context and an optional path prefix.
     * @param context Shared runtime context (executor, wait/notify, sink).
     * @param prefix  Optional mount path prefix for this space.
     * The tree allocates from the context's memory resource as it is at construction time.
     */
    explicit PathSpace(std::shared_ptr<PathSpaceContext> context, std::string prefix = {});

    /**
     * @brief Copy-construct a PathSpace.
     * Copies the tree structure and serialized values. Execution payloads or
     * other uncopyable data are skipped silently. The copied PathSpace reuses
     * the same TaskPool/executor as the source but owns an independent context
     * (no wait registrations are shared).
     */
    PathSpace(PathSpace const& other);

    /**
     * @brief Copy-assign a PathSpace with best-effort payload copying.
     * Existing data is cleared; execution payloads are skipped. The resulting
     * PathSpace shares the source TaskPool.
     */
    auto operator=(PathSpace const& other) -> PathSpace&;

    struct CopyStats {
        std::size_t nodesVisited         = 0;
        std::size_t payloadsCopied       = 0;
        std::size_t payloadsSkipped      = 0;
        std::size_t valuesCopied         = 0;
        std::size_t nestedSpacesCopied   = 0;
        std::size_t nestedSpacesSkipped  = 0;
    };

    /**
     * @brief Create a deep structural copy of this PathSpace.
     * @param stats Optional pointer populated with copy outcomes.
     * @return New PathSpace sharing the same TaskPool as the source.
     */
    [[nodiscard]] auto clone(CopyStats* stats = nullptr) const -> PathSpace;

    ~PathSpace() override;

    /**
     * @brief Memory resource this space's tree nodes and payload buffers allocate from.
     * Copies and clones allocate from the same resource. The resource is fixed at construction.
     */
    [[nodiscard]] auto memoryResource() const noexcept -> std::pmr::memory_resource* {
        return this->leaf.memoryResource();
    }

    virtual auto clear() -> void;

protected:
    /**
     * Adopt a shared context and mount prefix after construction.
     * Protected: used internally when mounting nested spaces; not part of the public API.
     * External callers should not invoke this directly—mounting is coordinated by insert/in().
     */
    void adoptContextAndPrefix(std::shared_ptr<PathSpaceContext> context, std::string prefix) override;
    // Protected helper: transfer ownership of a TaskPool so PathSpace manages its lifetime.
    void setOwnedPool(TaskPool* p);

    // Protected test utilities:
    // - notifyAll(): wakes all waiters across paths via the shared context
    // - shutdownPublic(): cooperatively signals shutdown() for tests; expose via a test-only subclass if needed
    void notifyAll() {
        if (auto ctx = this->getContext()) ctx->notifyAll();
    }
    void shutdownPublic() { this->shutdown(); }

    // Protected probe: non-blocking peek of a typed Future at a concrete path (if present).
    // Prefer PathSpaceBase::readFuture() for the public API. Returns std::nullopt if not found or not an execution node.
    auto peekFuture(std::string_view pathIn) const -> std::optional<Future> {
        Iterator const it{pathIn};
        return this->leaf.peekFuture(it);
    }

protected:
    auto in(Iterator const& path, InputData const& data) -> InsertReturn override;
    auto out(Iterator const& path, InputMetadata const& inputMetadata, Out const& options, void* obj) -> std::optional<Error> override;
    auto shutdown() -> void override;
    auto notify(std::string const& notificationPath) -> void override;
    auto notifyAbsolute(std::string const& absolutePath) -> void override;
    auto absoluteNotificationPath(std::string relativePath) const -> std::string override;
    auto spanPackConst(std::span<const std::string> paths,
                       InputMetadata const& metadata,
                       Out const& options,
                       SpanPackConstCallback const& fn) const -> Expected<void> override;
    auto spanPackMut(std::span<const std::string> paths,
                     InputMetadata const& metadata,
                     Out const& options,
                     SpanPackMutCallback const& fn) const -> Expected<void> override;
    auto packInsert(std::span<const std::string> paths,
                    InputMetadata const& metadata,
                    std::span<void const* const> values) -> InsertReturn override;
    auto packInsertSpans(std::span<const std::string> paths,
                         std::span<SpanInsertSpec const> specs) -> InsertReturn override;
    auto getRootNode() -> Node* override;
    auto listChildrenCanonical(std::string_view canonicalPath) const -> std::vector<std::string> override;
    // Expose typed future peek to PathSpaceBase::readFuture
    std::optional<FutureAny> typedPeekFuture(std::string_view pathIn) const override {
        Iterator const it{pathIn};
        return this->leaf.peekAnyFuture(it);
    }


    // Optional mount prefix used when a shared context is present (guarded by bindingMutex).
    std::string prefix;
    auto getPrefix() const -> std::string {
        std::lock_guard<std::mutex> guard(this->bindingMutex);
        return this->prefix;
    }
    TaskPool*   pool = nullptr;
    // If non-null, this PathSpace owns the TaskPool and will shut it down and destroy it at teardown.
    std::unique_ptr<TaskPool> ownedPool;
    Leaf        leaf;

private:
    // out() without the translation of std::bad_alloc into Error::Code::OutOfMemory.
    auto outUnguarded(Iterator const& path, InputMetadata const& inputMetadata, Out const& options, void* obj) -> std::optional<Error>;
    // Fresh context owned by this space, carrying this space's memory resource.
    auto makeOwnContext(Executor* exec) const -> std::shared_ptr<PathSpaceContext>;
    void copyFrom(PathSpace const& other, CopyStats* stats);
    static void copyNodeRecursive(Node const& src,
                                  Node& dst,
                                  std::shared_ptr<PathSpaceContext> const& context,
                                  std::string const& basePrefix,
                                  std::string const& currentPath,
                                  CopyStats& stats);
    void retargetNestedMounts(Node const* node, std::string const& basePath);

    // The one blocking loop (out() and spanPackMut()): register a waiter on `waitKey` (the space's
    // current prefix is prepended), run `attempt`, and wait for a notification until `attempt`
    // reports completion by returning true. Returns an error only for shutdown, clear(), a missing
    // context or the deadline; `subject` names what was awaited in those messages. Defined in
    // PathSpace.cpp, where its only callers are.
    template <typename Attempt>
    auto blockUntil(std::chrono::system_clock::time_point deadline,
                    std::string_view                      waitKey,
                    std::string_view                      subject,
                    Attempt&&                             attempt) const -> std::optional<Error>;

    friend struct PathSpaceTestHelper; // unit tests

    // clear()/shutdown() handshake. activeOutCount counts the in()/out() calls in flight (the name
    // predates inserts taking part); an operation registers first and samples the flag second,
    // clear raises the flag first and waits for the count second.
    std::atomic<std::size_t> activeOutCount{0};
    std::atomic<bool>        clearingInProgress{false};
    // True once this space adopted a context that belongs to another space (it was mounted as a
    // nested space or re-homed). A borrowed context is shared with its owner and the owner's other
    // spaces: this space tears down its own tree only and never shuts the context down or clears
    // its wait registry. Guarded by bindingMutex.
    bool contextBorrowed = false;
    auto borrowsContext() const -> bool {
        std::lock_guard<std::mutex> guard(this->bindingMutex);
        return this->contextBorrowed;
    }
};

} // namespace SP
