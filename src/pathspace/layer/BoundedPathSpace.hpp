#pragma once

#include "PathSpace.hpp"
#include "core/PathSpaceContext.hpp"
#include "core/TestAccess.hpp"

#include <mutex>
#include <string>
#include <unordered_map>

namespace SP {

// Non-templated bounded wrapper: limits queue length per path.
// - On insert: if count >= maxItems, pop oldest entries of the same type (via out with doPop) until space; if pop fails (type mismatch), the insert is dropped
//   and reported as CapacityExceeded in InsertReturn::errors (the message names the eviction error). A pop that finds the queue empty means the
//   queue was drained behind the wrapper (through the backing space): the count is reset and the
//   insert proceeds.
// - Counts are kept per queue: "/q" and "/q[1]" address the same queue.
//   Eviction needs a type that can be serialized and deserialized (the caller's value is restored
//   after the pop); other types are rejected with CapacityExceeded once the queue is full.
// - On out/take (doPop): the count is decremented when a value is popped (a take of a failed
//   execution reports ExecutionFailed and also removes the entry, so it is counted as well).
// - Reads without pop leave the count unchanged.
class BoundedPathSpace final : public PathSpaceBase {
    template <typename Tag> friend struct ::SP::Testing::PrivateAccess;

public:
    BoundedPathSpace(std::shared_ptr<PathSpaceBase> backing, std::size_t maxItems)
        : backing(std::move(backing)), maxItems(maxItems ? maxItems : 1) {}

    auto in(Iterator const& path, InputData const& data) -> InsertReturn override {
        if (!this->backing) return {.errors = {Error{Error::Code::InvalidPermissions, "No backing PathSpace"}}};

        std::string p = countKey(path);

        if (data.replaceExistingPayload) {
            std::lock_guard<std::mutex> lock(this->countsMutex);
            this->counts[p] = 0;
        }

        // Preserve original payload bytes so we can restore after pop loop.
        SlidingBuffer originalBytes;
        // Only snapshot when we have a known size to restore.
        if (data.metadata.serialize && data.obj) {
            data.metadata.serialize(data.obj, originalBytes);
        }

        // Making room pops the oldest entry into the caller's object and then restores the caller's
        // value from the serialized copy above. A type that cannot be serialized and deserialized
        // cannot be restored, so refuse instead of overwriting (or stealing) the caller's value.
        bool needsEviction = false;
        {
            std::lock_guard<std::mutex> lock(this->countsMutex);
            needsEviction = this->counts[p] >= this->maxItems;
        }
        if (needsEviction && !(data.metadata.serialize && data.metadata.deserialize)) {
            return {.errors = {Error{Error::Code::CapacityExceeded,
                                     "BoundedPathSpace dropped the insert: queue is full and entries cannot be evicted "
                                     "for a type that cannot be restored"}}};
        }

        // Pop until there is room (same type only).
        while (true) {
            {
                std::lock_guard<std::mutex> lock(this->countsMutex);
                if (this->counts[p] < this->maxItems) break;
            }
            auto err = this->backing->out(path, data.metadata, Out{.doPop = true}, data.obj);
            // A failed execution at the front is consumed by the pop: it counts as evicted.
            if (err && err->code != Error::Code::ExecutionFailed) {
                if (err->code == Error::Code::NoObjectFound || err->code == Error::Code::NoSuchPath) {
                    // Nothing left to evict: the queue was drained through the backing space and
                    // the count is stale. There is room, so resynchronise and insert.
                    std::lock_guard<std::mutex> lock(this->countsMutex);
                    this->counts[p] = 0;
                    break;
                }
                // Type mismatch or other failure: the queue stays full, so the insert is dropped.
                // Report it; an empty InsertReturn would look like "nothing to insert".
                return {.errors = {Error{Error::Code::CapacityExceeded,
                                         "BoundedPathSpace dropped the insert: queue is full and eviction failed ("
                                             + err->message.value_or("no detail") + ")"}}};
            }
            {
                std::lock_guard<std::mutex> lock(this->countsMutex);
                auto& cnt = this->counts[p];
                if (cnt > 0) --cnt;
            }
        }

        // Restore caller's value before inserting (it may have been clobbered by pop loop).
        if (data.metadata.deserialize && !originalBytes.empty()) {
            if (auto error = data.metadata.deserialize(data.obj, originalBytes)) {
                return {.errors = {*error}};
            }
        }

        auto ret = this->backing->in(path, data);
        if (ret.errors.empty()) {
            std::lock_guard<std::mutex> lock(this->countsMutex);
            ++this->counts[p];
        }
        return ret;
    }

    auto out(Iterator const& path,
             InputMetadata const& inputMetadata,
             Out const& options,
             void* obj) -> std::optional<Error> override {
        if (!this->backing) return Error{Error::Code::InvalidPermissions, "No backing PathSpace"};
        auto err = this->backing->out(path, inputMetadata, options, obj);
        // A take of a failed execution reports ExecutionFailed but has removed the entry.
        bool const removed = !err || err->code == Error::Code::ExecutionFailed;
        if (removed && options.doPop) {
            std::string p = countKey(path);
            std::lock_guard<std::mutex> lock(this->countsMutex);
            auto it = this->counts.find(p);
            if (it != this->counts.end() && it->second > 0) --it->second;
        }
        return err;
    }

    void adoptContextAndPrefix(std::shared_ptr<PathSpaceContext> context, std::string prefix) override {
        PathSpaceBase::adoptContextAndPrefix(context, prefix);
        if (this->backing) this->backing->adoptContextAndPrefix(std::move(context), std::move(prefix));
    }

    auto notify(std::string const& notificationPath) -> void override {
        if (this->backing) this->backing->notify(notificationPath);
    }

    auto shutdown() -> void override {
        if (this->backing) this->backing->shutdown();
    }

    auto visit(PathVisitor const& visitor, VisitOptions const& options = {}) -> Expected<void> override {
        if (!this->backing) return std::unexpected(Error{Error::Code::InvalidPermissions, "No backing PathSpace"});
        return this->backing->visit(visitor, options);
    }

protected:
    auto getRootNode() -> Node* override {
        if (!this->backing) return nullptr;
        return this->backing->getRootNode();
    }

private:
    // Counts are per queue (node). An indexed path such as "/q[1]" addresses an element of the
    // queue at "/q", so both spellings must share one count.
    static auto countKey(Iterator const& path) -> std::string {
        auto full = path.toString();
        if (auto stripped = PathSpaceContext::stripIndexSuffixes(full)) {
            return std::move(*stripped);
        }
        return full;
    }

    std::shared_ptr<PathSpaceBase> backing;
    std::size_t maxItems;
    std::unordered_map<std::string, std::size_t> counts;
    std::mutex countsMutex;
};

} // namespace SP
