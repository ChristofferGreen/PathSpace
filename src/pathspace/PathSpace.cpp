#include "PathSpace.hpp"
#include "task/TaskPool.hpp"
#include "core/PathSpaceContext.hpp"
#include "log/TaggedLogger.hpp"
#include "path/ConcretePath.hpp"
#include "core/NodeData.hpp"
#include "type/InputData.hpp"
#include <algorithm>
#include <deque>
#include <cstdlib>
#include <cstddef>
#include <optional>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <chrono>
#include <vector>

namespace SP {

static bool subtree_has_payload(Node const& node) {
    if (node.data && !node.data->empty()) {
        return true;
    }
    if (node.podPayload && node.podPayload->size() > 0) {
        return true;
    }
    bool has = false;
    node.children.for_each([&](auto const& kv) {
        if (has) return;
        auto const& child = kv.second;
        if (child && subtree_has_payload(*child)) {
            has = true;
        }
    });
    return has;
}

auto gatherOrderedChildren(Node const& node) -> std::vector<std::string> {
    std::vector<std::string> names;
    node.children.for_each([&](auto const& kv) {
        auto const& child = kv.second;
        if (child && subtree_has_payload(*child)) {
            names.emplace_back(kv.first);
        }
    });
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

auto mergeWithNested(Node const& node, std::vector<std::string> names) -> std::vector<std::string> {
    std::vector<std::pair<std::shared_ptr<PathSpaceBase>, std::size_t>> nestedList;
    {
        std::lock_guard<std::mutex> guard(node.payloadMutex);
        if (node.data) {
            auto nestedCount = node.data->nestedCount();
            nestedList.reserve(nestedCount);
            for (std::size_t idx = 0; idx < nestedCount; ++idx) {
                if (auto nestedSpace = node.data->borrowNestedShared(idx)) {
                    nestedList.emplace_back(std::move(nestedSpace), idx);
                }
            }
        }
    }
    for (auto const& entry : nestedList) {
        auto const& nestedSpace = entry.first;
        auto const  idx         = entry.second;
        auto nestedNames = nestedSpace->read<Children>("/");
        if (!nestedNames) {
            continue;
        }
        for (auto const& child : nestedNames->names) {
            if (idx == 0) {
                names.emplace_back(child);
            } else {
                names.emplace_back(append_index_suffix(child, idx));
            }
        }
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

auto buildRemainingPath(std::vector<std::string> const& components, std::size_t startIndex) -> std::string {
    if (startIndex >= components.size()) {
        return "/";
    }
    std::string result{"/"};
    result.append(components[startIndex]);
    for (std::size_t idx = startIndex + 1; idx < components.size(); ++idx) {
        result.push_back('/');
        result.append(components[idx]);
    }
    return result;
}

auto joinBaseComponents(std::vector<std::string> const& components) -> std::string {
    if (components.empty()) {
        return "/";
    }
    std::string result;
    for (std::size_t i = 0; i < components.size(); ++i) {
        result.push_back('/');
        result.append(components[i]);
    }
    return result.empty() ? std::string("/") : result;
}

auto baseComponentsFromCanonical(std::string const& canonicalPath) -> Expected<std::vector<std::string>> {
    ConcretePathStringView view{canonicalPath};
    auto                   components = view.components();
    if (!components) {
        return std::unexpected(components.error());
    }
    std::vector<std::string> base;
    base.reserve(components->size());
    for (auto const& comp : *components) {
        auto parsed = parse_indexed_component(comp);
        if (parsed.malformed) {
            return std::unexpected(Error{Error::Code::InvalidPath, "Malformed indexed path component"});
        }
        base.emplace_back(parsed.base);
    }
    return base;
}

namespace {

auto appendComponent(std::string const& base, std::string_view component) -> std::string {
    if (base.empty() || base == "/") {
        return std::string{"/"}.append(component);
    }
    if (base.back() == '/') {
        std::string result = base;
        result.append(component);
        return result;
    }
    std::string result = base;
    result.push_back('/');
    result.append(component);
    return result;
}

auto makeMountPrefix(std::string const& spacePrefix, std::string const& path) -> std::string {
    if (spacePrefix.empty()) {
        return path;
    }
    std::string result = spacePrefix;
    result.append(path);
    return result;
}

// Effective time budget for one blocking read/take. A zero or negative timeout falls back to the
// default instead of failing spuriously; PATHSPACE_TEST_TIMEOUT_MS (milliseconds) or
// PATHSPACE_TEST_TIMEOUT (seconds) clamp it so tests cannot hang.
auto blockingWaitBudget(std::chrono::milliseconds requested) -> std::chrono::milliseconds {
    auto maxWait = requested;
    if (maxWait <= std::chrono::milliseconds{0}) {
        // Guard against accidental zero/negative timeouts to avoid spurious failures in blocking reads.
        maxWait = DEFAULT_TIMEOUT;
    }
    if (const char* envms = std::getenv("PATHSPACE_TEST_TIMEOUT_MS")) {
        char* endptr = nullptr;
        long ms = std::strtol(envms, &endptr, 10);
        if (endptr != envms && ms > 0) {
            auto clamp = std::chrono::milliseconds(ms);
            if (clamp < maxWait) {
                maxWait = clamp;
            }
        }
    } else if (const char* env = std::getenv("PATHSPACE_TEST_TIMEOUT")) {
        char* endptr = nullptr;
        long secs = std::strtol(env, &endptr, 10);
        if (endptr != env && secs > 0) {
            auto clamp = std::chrono::milliseconds(secs * 1000);
            if (clamp < maxWait) {
                maxWait = clamp;
            }
        }
    }
    return maxWait;
}

// Upper bound on one blocking wait before the reader re-checks the space on its own. Normal
// operation never relies on it (writers notify); it only bounds the damage of a writer that
// forgets to. PATHSPACE_WAIT_RECHECK_MS overrides it (tests set it very large to prove that no
// wakeup is being missed).
auto waitSafetyRecheckInterval() -> std::chrono::milliseconds {
    static auto const interval = []() {
        constexpr std::chrono::milliseconds Default{50};
        if (const char* env = std::getenv("PATHSPACE_WAIT_RECHECK_MS")) {
            char* endptr = nullptr;
            long  ms     = std::strtol(env, &endptr, 10);
            if (endptr != env && ms > 0) {
                return std::chrono::milliseconds{ms};
            }
        }
        return Default;
    }();
    return interval;
}

auto countCategory(std::pmr::deque<ElementType> const& types, DataCategory category) -> std::size_t {
    std::size_t total = 0;
    for (auto const& t : types) {
        if (t.category == category) {
            total += t.elements;
        }
    }
    return total;
}

// Wait key for a blocking span pack: one pattern that covers all of its lanes. A single lane is
// waited on directly; several lanes wait on "<deepest common ancestor>/**", which a write to any
// lane wakes (see "Glob waiters" in docs/AI_Architecture.md). Writes elsewhere below that
// ancestor cause a spurious retry at worst.
auto packWaitKey(std::span<const std::string> paths) -> std::string {
    if (paths.empty()) {
        return "/";
    }
    if (paths.size() == 1) {
        return paths.front();
    }
    // Longest prefix shared by all paths that ends at a component boundary.
    std::string_view common = paths.front();
    for (auto const& p : paths.subspan(1)) {
        std::size_t n = 0;
        while (n < common.size() && n < p.size() && common[n] == p[n]) {
            ++n;
        }
        common = common.substr(0, n);
    }
    auto const atBoundary = [&](std::size_t n) {
        return std::all_of(paths.begin(), paths.end(), [&](auto const& p) { return n == p.size() || p[n] == '/'; });
    };
    std::size_t length = common.size();
    while (length > 0 && !atBoundary(length)) {
        --length;
    }
    while (length > 0 && common[length - 1] == '/') {
        --length;
    }
    std::string key{common.substr(0, length)};
    key += "/**";
    return key;
}

// Spaces on which the current thread has an in()/out() call in flight (innermost last). An insert
// issued from inside such a call (for example from a span callback) is already protected by the
// outer call's registration and must not wait for a clear() that is itself waiting for that call.
// Error reported when an allocation fails inside an operation. The message fits the small-string
// buffer, so building it does not allocate.
auto outOfMemoryError() -> Error {
    return Error{Error::Code::OutOfMemory, "allocation failed"};
}

auto inFlightSpaces() -> std::vector<PathSpace const*>& {
    thread_local std::vector<PathSpace const*> stack;
    return stack;
}

} // namespace

void PathSpace::retargetNestedMounts(Node const* node, std::string const& basePath) {
    if (!node || !this->sharedContext()) {
        return;
    }

    std::vector<std::pair<std::shared_ptr<PathSpaceBase>, std::size_t>> nestedTargets;
    {
        std::lock_guard<std::mutex> guard(node->payloadMutex);
        if (!node->data) {
            return;
        }
        auto count = node->data->nestedCount();
        nestedTargets.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            if (auto nested = node->data->borrowNestedShared(i)) {
                nestedTargets.emplace_back(std::move(nested), i);
            }
        }
    }

    auto ctx = this->sharedContext();
    auto pfx = this->getPrefix();
    for (auto const& target : nestedTargets) {
        auto mountPrefix = makeMountPrefix(pfx, append_index_suffix(basePath, target.second));
        target.first->adoptContextAndPrefix(ctx, mountPrefix);
    }
}

PathSpace::PathSpace(TaskPool* pool)
    : PathSpace(*std::pmr::get_default_resource(), pool) {}

PathSpace::PathSpace(std::pmr::memory_resource& resource, TaskPool* pool)
    : leaf(&resource) {
    sp_log("PathSpace::PathSpace", "Function Called");
    // Ensure a non-null executor without relying on a global singleton.
    // If no pool is provided, create and own a TaskPool and use it as the executor.
    if (!pool) {
        this->pool = &TaskPool::Instance();
    } else {
        this->pool = pool;
    }
    Executor* exec = static_cast<Executor*>(this->pool);
    this->context = this->makeOwnContext(exec);
    this->setExecutor(exec);
};

PathSpace::PathSpace(std::shared_ptr<PathSpaceContext> context, std::string prefix)
    : leaf(context ? context->getMemoryResource() : std::pmr::get_default_resource()) {
    sp_log("PathSpace::PathSpace(context)", "Function Called");
    this->context = std::move(context);

    this->prefix = std::move(prefix);

    // Prefer the executor already attached to the shared context; otherwise, fall back
    // to the global TaskPool so immediate executions still have a scheduler.
    Executor* exec = nullptr;
    if (this->context) {
        exec = this->context->executor();
    }

    if (!exec) {
        this->pool = &TaskPool::Instance();
        exec       = static_cast<Executor*>(this->pool);
        if (this->context) {
            this->context->setExecutor(exec);
        }
    } else {
        this->pool = dynamic_cast<TaskPool*>(exec);
        if (!this->pool) {
            this->pool = &TaskPool::Instance();
        }
    }

    this->setExecutor(exec);
}

PathSpace::PathSpace(PathSpace const& other)
    : leaf(other.memoryResource()) {
    sp_log("PathSpace::PathSpace(copy)", "Function Called");
    this->pool = other.pool ? other.pool : &TaskPool::Instance();
    Executor* exec = static_cast<Executor*>(this->pool);
    this->context = this->makeOwnContext(exec);
    this->setExecutor(exec);
    this->prefix = other.prefix;
    this->activeOutCount.store(0, std::memory_order_relaxed);
    this->clearingInProgress.store(false, std::memory_order_release);
    this->copyFrom(other, nullptr);
}

auto PathSpace::operator=(PathSpace const& other) -> PathSpace& {
    sp_log("PathSpace::operator=(copy)", "Function Called");
    if (this == &other) {
        return *this;
    }
    this->clear();
    this->ownedPool.reset();
    this->pool = other.pool ? other.pool : &TaskPool::Instance();
    Executor* exec = static_cast<Executor*>(this->pool);
    this->context = this->makeOwnContext(exec);
    this->contextBorrowed = false; // the fresh context is this space's own
    this->setExecutor(exec);
    this->prefix = other.prefix;
    this->activeOutCount.store(0, std::memory_order_relaxed);
    this->clearingInProgress.store(false, std::memory_order_release);
    this->copyFrom(other, nullptr);
    return *this;
}

auto PathSpace::makeOwnContext(Executor* exec) const -> std::shared_ptr<PathSpaceContext> {
    auto ctx = std::make_shared<PathSpaceContext>(exec);
    if (auto const installed = ctx->setMemoryResource(this->memoryResource()); !installed) {
        sp_log("PathSpace: memory resource rejected by context", "PathSpace"); // unreachable: never null
    }
    return ctx;
}

auto PathSpace::clone(CopyStats* stats) const -> PathSpace {
    PathSpace copy{*this->memoryResource(), this->pool ? this->pool : &TaskPool::Instance()};
    copy.prefix = this->prefix;
    copy.copyFrom(*this, stats);
    return copy;
}

void PathSpace::adoptContextAndPrefix(std::shared_ptr<PathSpaceContext> newContext, std::string newPrefix) {
    sp_log("PathSpace::adoptContextAndPrefix", "Function Called");
    std::string                       previousPrefix;
    std::shared_ptr<PathSpaceContext> previousContext;
    {
        // Readers snapshot context/prefix under the same mutex (see PathSpaceBase::getContext).
        std::lock_guard<std::mutex> guard(this->bindingMutex);
        previousPrefix  = this->prefix;
        previousContext = this->context;
        this->context   = newContext;
        this->prefix    = newPrefix;
        if (newContext != previousContext) {
            // The context now in use was handed in by another space, which keeps owning it.
            this->contextBorrowed = static_cast<bool>(newContext);
        }
    }
    // Blocked readers wait on the previous context under the previous prefix; wake them so they
    // re-evaluate against the new binding.
    if (previousContext && previousContext != newContext) {
        previousContext->notifyAll();
    }
    auto const& ctx = newContext;
    auto const& pfx = newPrefix;
    if (ctx && ctx->executor()) {
        this->setExecutor(ctx->executor());
    }
    // Retarget tasks and nested spaces to the newly adopted context/executor.
    if (ctx) {
        auto* root = this->getRootNode();
        if (root) {
            std::vector<std::pair<Node*, std::string>> stack{{root, "/"}};
            while (!stack.empty()) {
                auto [node, path] = stack.back();
                stack.pop_back();
                {
                    std::lock_guard<std::mutex> guard(node->payloadMutex);
                    if (node->data) {
                        node->data->retargetTasks(this->getNotificationSink(),
                                                  this->getExecutor(),
                                                  previousPrefix,
                                                  pfx);
                        auto nestedCount = node->data->nestedCount();
                        for (std::size_t i = 0; i < nestedCount; ++i) {
                            if (auto* nested = node->data->nestedAt(i)) {
                                auto mountPrefix = makeMountPrefix(pfx, append_index_suffix(path, i));
                                nested->adoptContextAndPrefix(ctx, mountPrefix);
                            }
                        }
                    }
                }
                node->children.for_each([&](auto const& kv) {
                    auto childPath = appendComponent(path, kv.first);
                    stack.emplace_back(kv.second.get(), childPath);
                });
            }
        }
    }
}
void PathSpace::setOwnedPool(TaskPool* p) {
    // Optional helper: if transferring ownership explicitly, adopt and manage the pool lifetime.
    if (p) {
        // Do not take ownership of the global singleton
        if (p == &TaskPool::Instance()) {
            this->ownedPool.reset();
            this->pool = p;
        } else {
            this->ownedPool.reset(p);
            this->pool = this->ownedPool.get();
        }
        this->setExecutor(static_cast<Executor*>(this->pool));
    }
}

PathSpace::~PathSpace() {
    auto ctx = this->getContext();
    sp_log("PathSpace::~PathSpace", "Function Called");
    if (ctx) {
        this->shutdown();
    }
    // If we own a TaskPool instance, ensure worker threads are stopped before destruction.
    // Never shut down the global singleton instance here.
    if (this->ownedPool) {
        TaskPool* owned = this->ownedPool.get();
        if (owned && owned != &TaskPool::Instance()) {
            owned->shutdown();
        }
        this->ownedPool.reset();
        if (this->pool == owned) {
            this->pool = nullptr;
        }
    }
}

auto PathSpace::clear() -> void {
    auto ctx = this->getContext();
    sp_log("PathSpace::clear", "Function Called");
    this->clearingInProgress.store(true, std::memory_order_seq_cst);

    if (ctx) {
        // Wake any waiters before clearing to avoid dangling waits
        ctx->notifyAll();
    }

    while (this->activeOutCount.load(std::memory_order_seq_cst) > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    if (!ctx) {
        this->leaf.clear();
        this->links.clear();
        this->clearingInProgress.store(false, std::memory_order_release);
        return;
    }

    this->leaf.clear();
    this->links.clear();
    // The wait registry belongs to the context's owner; other spaces sharing the context have
    // their waiters in it.
    if (!this->borrowsContext()) {
        ctx->clearWaits();
    }
    this->clearingInProgress.store(false, std::memory_order_release);
}

auto PathSpace::shutdown() -> void {
    auto ctx = this->getContext();
    sp_log("PathSpace::shutdown", "Function Called");
    sp_log("PathSpace::shutdown Starting shutdown", "PathSpaceShutdown");
    if (!ctx) {
        return;
    }
    if (this->borrowsContext()) {
        // Mounted in (or taken out of) another space: the context, its observer and its waiters
        // are that space's. Shutting them down from here would leave the owner unable to block
        // ever again. Tear down this space's own tree only.
        this->clear();
        return;
    }
    this->clearingInProgress.store(true, std::memory_order_seq_cst);
    ctx->invalidateSink();
    // Mark shutting down and wake all waiters so blocking outs can exit promptly
    ctx->shutdown();
    sp_log("PathSpace::shutdown Context shutdown signaled", "PathSpaceShutdown");
    while (this->activeOutCount.load(std::memory_order_seq_cst) > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    this->leaf.clear();
    this->links.clear();
    // After clearing paths, purge any remaining wait registrations to prevent dangling waiters
    ctx->clearWaits();
    sp_log("PathSpace::shutdown Cleared paths and waits", "PathSpaceShutdown");
    this->clearingInProgress.store(false, std::memory_order_release);
}

auto PathSpace::in(Iterator const& path, InputData const& data) -> InsertReturn {
    auto ctx = this->getContext();
    auto pfx = this->getPrefix();
    sp_log("PathSpace::in", "Function Called");
    InsertReturn ret;

    // Follow symlinks first: the trie only ever sees resolved paths.
    auto resolution = this->links.resolve(path.toStringView());
    if (!resolution) {
        ret.errors.push_back(resolution.error());
        return ret;
    }
    std::optional<Iterator> rewritten;
    if (resolution->hops > 0) {
        rewritten.emplace(resolution->path);
    }
    Iterator const& target = rewritten ? *rewritten : path;

    // Inserts take part in the same handshake as reads: clear()/shutdown() wait for the ones in
    // flight, and an insert that arrives while the tree is being wiped waits for the wipe to end
    // instead of writing into nodes that are about to be freed.
    struct InFlight {
        PathSpace& self;
        explicit InFlight(PathSpace& owner) : self(owner) {
            auto& stack = inFlightSpaces();
            // Nested in an operation of this thread on the same space: that operation keeps the
            // tree alive, and waiting here for a clear that waits for it would never end.
            bool const nested = std::find(stack.begin(), stack.end(), &owner) != stack.end();
            while (true) {
                self.activeOutCount.fetch_add(1, std::memory_order_seq_cst);
                if (nested || !self.clearingInProgress.load(std::memory_order_seq_cst)) {
                    break;
                }
                self.activeOutCount.fetch_sub(1, std::memory_order_seq_cst);
                std::this_thread::yield();
            }
            stack.push_back(&owner);
        }
        ~InFlight() {
            inFlightSpaces().pop_back();
            self.activeOutCount.fetch_sub(1, std::memory_order_seq_cst);
        }
    };
    {
        InFlight inFlight{*this};
        if (auto hook = testing::GetPathSpaceAdmissionHook()) {
            hook();
        }

        // An allocation that fails (the space's resource or the global heap) leaves the tree as it
        // was before the failing step; values already inserted by this call stay and are notified
        // below.
        try {
            this->leaf.in(target, data, ret);
        } catch (std::bad_alloc const&) {
            ret.errors.emplace_back(outOfMemoryError());
        }

        if (ret.nbrSpacesInserted > 0 && ctx) {
            for (auto const& req : ret.retargets) {
                if (!req.space)
                    continue;
                auto mountPrefix = makeMountPrefix(pfx, req.mountPrefix);
                req.space->adoptContextAndPrefix(ctx, std::move(mountPrefix));
            }
            // Prevent upstream callers from re-applying retargets with an incorrect prefix.
            ret.retargets.clear();
        }
        // The tree is no longer touched below. Leave the handshake before notifying: observers run
        // user code, which must be free to call clear() on this space.
    }

    if (ret.nbrSpacesInserted > 0 || ret.nbrValuesInserted > 0 || ret.nbrTasksInserted > 0) {
        if (ctx && !ctx->hasWaiters()) {
            if (ret.nbrValuesSuppressed > 0 && ret.nbrValuesInserted >= ret.nbrValuesSuppressed) {
                ret.nbrValuesInserted -= ret.nbrValuesSuppressed;
            } else if (ret.nbrValuesSuppressed > 0) {
                ret.nbrValuesInserted = 0;
            }
            return ret;
        }
        if (ctx) {
            if (!pfx.empty()) {
                std::string notePath = pfx;
                notePath.append(target.toStringView().data(), target.toStringView().size());
                sp_log("PathSpace::in notify: " + notePath, "PathSpace");
                ctx->notify(notePath);
            } else {
                auto sv = target.toStringView();
                std::string_view notePath{sv.data(), sv.size()};
                sp_log("PathSpace::in notify: " + std::string(notePath), "PathSpace");
                ctx->notify(notePath);
            }
        }
    }
    if (ret.nbrValuesSuppressed > 0) {
        if (ret.nbrValuesInserted >= ret.nbrValuesSuppressed) {
            ret.nbrValuesInserted -= ret.nbrValuesSuppressed;
        } else {
            ret.nbrValuesInserted = 0;
        }
    }
    return ret;
}

auto PathSpace::out(Iterator const& path, InputMetadata const& inputMetadata, Out const& options, void* obj) -> std::optional<Error> {
    // Reads allocate when they move a POD lane to generic storage, build forwarded paths or
    // register a waiter; a failure leaves the node as it was and ends the call.
    try {
        return this->outUnguarded(path, inputMetadata, options, obj);
    } catch (std::bad_alloc const&) {
        return outOfMemoryError();
    }
}

auto PathSpace::outUnguarded(Iterator const& path, InputMetadata const& inputMetadata, Out const& options, void* obj) -> std::optional<Error> {
    sp_log("PathSpace::outBlock", "Function Called");

    struct ActiveOutGuard {
        PathSpace* self;
        bool engaged{false};
        bool tracked{false};
        ~ActiveOutGuard() {
            if (tracked) {
                inFlightSpaces().pop_back();
            }
            if (engaged) {
                self->activeOutCount.fetch_sub(1, std::memory_order_acq_rel);
            }
        }
    } guard{this};

    auto contextPtr = this->getContext();
    auto prefixCopy = this->getPrefix();

    // Register as in flight *before* sampling the clearing flag. clear()/shutdown() raise the flag
    // and then wait for the count to drain, so either they see this operation or it sees the flag;
    // checking first would let a clear start in between and free the tree under this read.
    guard.engaged = true;
    this->activeOutCount.fetch_add(1, std::memory_order_seq_cst);
    if (this->clearingInProgress.load(std::memory_order_seq_cst)) {
        return Error{Error::Code::Timeout, "PathSpace clearing in progress"};
    }
    inFlightSpaces().push_back(this);
    guard.tracked = true;
    if (auto hook = testing::GetPathSpaceAdmissionHook()) {
        hook();
    }
    // Blocking calls share one deadline across re-resolutions (see the relink loop below).
    auto const deadline = std::chrono::system_clock::now() + (options.doBlock ? blockingWaitBudget(options.timeout)
                                                                               : std::chrono::milliseconds{0});
    while (true) {
        // Follow symlinks first: the trie and the wait registry only ever see resolved paths. A
        // link change while blocked makes the attempt below return so the path is resolved again.
        auto const linkGeneration = this->links.generation();
        auto       resolution     = this->links.resolve(path.toStringView());
        if (!resolution) {
            return resolution.error();
        }
        std::optional<Iterator> rewritten;
        if (resolution->hops > 0) {
            rewritten.emplace(resolution->path);
        }
        Iterator const& target   = rewritten ? *rewritten : path;
        bool            relinked = false;

        auto retargetNestedIfNeeded = [&]() {
            if (!(options.doPop && inputMetadata.dataCategory == DataCategory::UniquePtr && contextPtr)) {
                return;
            }
            ConcretePathString raw{target.toString()};
            auto canonical = raw.canonicalized();
            if (!canonical) {
                return;
            }
            auto baseComponents = baseComponentsFromCanonical(canonical->getPath());
            if (!baseComponents) {
                return;
            }
            Node* node = this->getRootNode();
            for (auto const& comp : *baseComponents) {
                if (!node) {
                    break;
                }
                node = node->getChild(comp);
            }
            if (!node) {
                return;
            }
            auto basePath = joinBaseComponents(*baseComponents);
            this->retargetNestedMounts(node, basePath);
        };

        if (options.isMinimal) {
            auto err = this->leaf.out(target, inputMetadata, obj, options.doPop);
            if (!err.has_value()) {
                retargetNestedIfNeeded();
            }
            return err;
        }

        // After a successful read or pop, wake other waiters on the path so they re-check their state.
        auto notifyAfterSuccess = [&]() {
            if (!contextPtr) {
                return;
            }
            auto const notePath = prefixCopy.empty() ? target.toString() : prefixCopy + target.toString();
            sp_log("out(success) notify: " + notePath, "PathSpace");
            contextPtr->notify(notePath);
        };

        // A failed execution is final: waiting cannot turn it into a value, so a blocking call reports
        // it at once. A take has consumed the failed entry, which changes what the next reader sees, so
        // wake the other waiters on the path just like after a successful pop.
        auto finishFailedExecution = [&](Error const& error) -> bool {
            if (error.code != Error::Code::ExecutionFailed) {
                return false;
            }
            if (options.doPop) {
                notifyAfterSuccess();
            }
            return true;
        };

        // First try entirely outside the wait machinery to minimize lock time.
        {
            auto error = this->leaf.out(target, inputMetadata, obj, options.doPop);
            if (!error.has_value()) {
                retargetNestedIfNeeded();
                notifyAfterSuccess();
                return error;
            }
            if (finishFailedExecution(*error))
                return error;
            if (options.doBlock == false) {
                // A missing path behind a link whose target does not exist is reported as such.
                if (error->code == Error::Code::NoSuchPath && resolution->hops > 0
                    && !this->nodeExists(resolution->lastTarget)) {
                    return Error{Error::Code::DanglingLink,
                                 "Link " + resolution->lastLink + " points to missing " + resolution->lastTarget};
                }
                return error;
            }
        }

        sp_log("PathSpace::out waiting on: " + target.toString(), "PathSpace");

        std::optional<Error> result;
        auto const           waitKey = target.toString();
        auto exit = this->blockUntil(deadline, waitKey, "data at path: " + waitKey, [&](std::shared_ptr<PathSpaceContext> const& ctx, std::string const& pfx) {
            if (this->links.generation() != linkGeneration) {
                relinked = true;
                return true;
            }
            // The binding can change while blocked (re-home); the success notification follows it.
            contextPtr = ctx;
            prefixCopy = pfx;
            auto attempt = this->leaf.out(target, inputMetadata, obj, options.doPop);
            if (!attempt.has_value()) {
                retargetNestedIfNeeded();
                notifyAfterSuccess();
                return true;
            }
            if (finishFailedExecution(*attempt)) {
                result = std::move(attempt);
                return true;
            }
            sp_log(std::string("out(retry) still failing, error=") + attempt->message.value_or("no-message")
                       + " code=" + std::to_string(static_cast<int>(attempt->code)),
                   "PathSpace");
            return false;
        });
        if (relinked) {
            continue;
        }
        return exit ? exit : result;
    }
}

template <typename Attempt>
auto PathSpace::blockUntil(std::chrono::system_clock::time_point deadline,
                           std::string_view                      waitKey,
                           std::string_view                      subject,
                           Attempt&&                             attempt) const -> std::optional<Error> {
    // Register as a waiter *before* each attempt. A WaitMap guard captures the notification
    // version when it is created, so a notify that lands between the attempt and the wait makes
    // the wait return immediately instead of being lost. The wait therefore blocks until a
    // notification or the deadline; the periodic re-check is only a safety net for writers that
    // mutate the space without notifying.
    while (true) {
        // The binding can change while blocked (re-home), so look it up for every attempt.
        auto ctx = this->getContext();
        auto pfx = this->getPrefix();
        if (!ctx) {
            return Error{Error::Code::Timeout, "No context to wait on for " + std::string(subject)};
        }
        if (ctx->isShuttingDown()) {
            return Error{Error::Code::Timeout, "Shutting down while waiting for " + std::string(subject)};
        }
        if (this->clearingInProgress.load(std::memory_order_acquire)) {
            return Error{Error::Code::Timeout, "PathSpace clearing in progress"};
        }
        auto const now = std::chrono::system_clock::now();
        if (now >= deadline) {
            return Error{Error::Code::Timeout, "Operation timed out waiting for " + std::string(subject)};
        }

        auto guard = ctx->wait(pfx.empty() ? std::string(waitKey) : pfx + std::string(waitKey));
        if (attempt(ctx, pfx)) {
            return std::nullopt;
        }
        guard.wait_until(std::min(deadline, now + waitSafetyRecheckInterval()));
    }
}

auto PathSpace::notify(std::string const& notificationPath) -> void {
    auto ctx = this->getContext();
    auto pfx = this->getPrefix();
    sp_log("PathSpace::notify", "Function Called");
    if (!pfx.empty()) {
        std::string notePath = pfx;
        notePath.append(notificationPath.data(), notificationPath.size());
        sp_log("PathSpace::notify forwarding: " + notePath, "PathSpace");
        ctx->notify(notePath);
    } else {
        std::string_view notePath{notificationPath.data(), notificationPath.size()};
        sp_log("PathSpace::notify forwarding: " + std::string(notePath), "PathSpace");
        ctx->notify(notificationPath);
    }
}

auto PathSpace::notifyAbsolute(std::string const& absolutePath) -> void {
    if (auto ctx = this->getContext()) {
        ctx->notify(absolutePath);
    }
}

auto PathSpace::absoluteNotificationPath(std::string relativePath) const -> std::string {
    // A task inserted through a link lives at the link's target, where readers wait.
    if (auto resolved = this->links.resolve(relativePath); resolved && resolved->hops > 0) {
        relativePath = std::move(resolved->path);
    }
    auto pfx = this->getPrefix();
    if (pfx.empty()) {
        return relativePath;
    }
    return pfx + relativePath;
}

auto PathSpace::spanPackConst(std::span<const std::string> paths,
                              InputMetadata const& metadata,
                              Out const& options,
                              SpanPackConstCallback const& fn) const -> Expected<void> {
    auto resolved = this->resolveOperationPaths(paths);
    if (!resolved) {
        return std::unexpected(resolved.error());
    }
    if (*resolved) {
        return this->leaf.spanPackConst(**resolved, metadata, options, fn);
    }
    return this->leaf.spanPackConst(paths, metadata, options, fn);
}

auto PathSpace::spanPackMut(std::span<const std::string> paths,
                            InputMetadata const& metadata,
                            Out const& options,
                            SpanPackMutCallback const& fn) const -> Expected<void> {
    // Links are resolved once per call; a blocked span pack keeps waiting on the lanes it resolved.
    auto resolved = this->resolveOperationPaths(paths);
    if (!resolved) {
        return std::unexpected(resolved.error());
    }
    if (*resolved) {
        paths = **resolved;
    }
    if (!options.doBlock || !this->getContext()) {
        return this->leaf.spanPackMut(paths, metadata, options, fn);
    }

    auto const deadline = std::chrono::system_clock::now() + blockingWaitBudget(options.timeout);
    Out nonBlockingOptions = options;
    nonBlockingOptions.doBlock = false;

    // One waiter covers every lane: waiting on a single lane would miss a write to another lane
    // the pack is still missing.
    auto const waitKey = packWaitKey(paths);
    Expected<void> result{};
    auto exit = this->blockUntil(deadline, waitKey, "span pack take at " + waitKey, [&](auto const&, auto const&) {
        auto res = this->leaf.spanPackMut(paths, metadata, nonBlockingOptions, fn);
        if (!res && (res.error().code == Error::Code::NoObjectFound || res.error().code == Error::Code::NoSuchPath)) {
            return false;
        }
        result = std::move(res);
        return true;
    });
    if (exit) {
        return std::unexpected(*exit);
    }
    return result;
}

auto PathSpace::packInsert(std::span<const std::string> paths,
                           InputMetadata const& metadata,
                           std::span<void const* const> values) -> InsertReturn {
    auto resolved = this->resolveOperationPaths(paths);
    if (!resolved) {
        return InsertReturn{.errors = {resolved.error()}};
    }
    if (*resolved) {
        paths = **resolved;
    }
    auto ctx = this->getContext();
    auto pfx = this->getPrefix();
    InsertReturn ret;
    try {
        ret = this->leaf.packInsert(paths, metadata, values);
    } catch (std::bad_alloc const&) { // reservations were rolled back; nothing was inserted
        ret.errors.emplace_back(outOfMemoryError());
    }
    if (!ctx) {
        return ret;
    }

    if (ret.nbrValuesInserted > 0 || ret.nbrTasksInserted > 0 || ret.nbrSpacesInserted > 0) {
        // Notify waiters for each affected path; apply prefix when this PathSpace is mounted.
        for (auto const& path : paths) {
            if (!pfx.empty()) {
                ctx->notify(pfx + path);
            } else {
                ctx->notify(path);
            }
        }
    }
    return ret;
}

auto PathSpace::packInsertSpans(std::span<const std::string> paths,
                                std::span<SpanInsertSpec const> specs) -> InsertReturn {
    auto resolved = this->resolveOperationPaths(paths);
    if (!resolved) {
        return InsertReturn{.errors = {resolved.error()}};
    }
    if (*resolved) {
        paths = **resolved;
    }
    auto ctx = this->getContext();
    auto pfx = this->getPrefix();
    InsertReturn ret;
    try {
        ret = this->leaf.packInsertSpans(paths, specs);
    } catch (std::bad_alloc const&) { // reservations were rolled back; nothing was inserted
        ret.errors.emplace_back(outOfMemoryError());
    }
    if (!ctx) {
        return ret;
    }
    if (ret.nbrValuesInserted > 0 || ret.nbrTasksInserted > 0 || ret.nbrSpacesInserted > 0) {
        for (auto const& path : paths) {
            if (!pfx.empty()) {
                ctx->notify(pfx + path);
            } else {
                ctx->notify(path);
            }
        }
    }
    return ret;
}

auto PathSpace::getRootNode() -> Node* {
    return &this->leaf.rootNode();
}

auto PathSpace::listChildrenCanonical(std::string_view canonicalPath) const -> std::vector<std::string> {
    if (this->links.empty()) {
        return this->listTreeChildren(canonicalPath);
    }
    // Listing through a link lists its target; links themselves show up in their parent.
    auto resolved = this->links.resolve(canonicalPath);
    if (!resolved) {
        return {};
    }
    std::string_view const directory = resolved->hops > 0 ? std::string_view{resolved->path} : canonicalPath;
    auto names = this->listTreeChildren(directory);
    auto linkNames = this->links.childNames(directory);
    if (linkNames.empty()) {
        return names;
    }
    names.insert(names.end(), std::make_move_iterator(linkNames.begin()), std::make_move_iterator(linkNames.end()));
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

auto PathSpace::listTreeChildren(std::string_view canonicalPath) const -> std::vector<std::string> {
    ConcretePathStringView pathView{canonicalPath};
    auto componentsExpected = pathView.components();
    if (!componentsExpected) {
        return {};
    }

    auto const& components = componentsExpected.value();
    Node const* current    = &this->leaf.rootNode();

    if (components.empty()) {
        return mergeWithNested(*current, gatherOrderedChildren(*current));
    }

    for (std::size_t idx = 0; idx < components.size(); ++idx) {
        auto parsed           = parse_indexed_component(components[idx]);
        if (parsed.malformed) {
            return {};
        }
        Node const* child     = current->getChild(parsed.base);
        if (!child) {
            return {};
        }

        bool const isFinal = (idx + 1 == components.size());
        if (isFinal) {
            if (parsed.index.has_value()) {
                std::shared_ptr<PathSpaceBase> nested;
                {
                    std::lock_guard<std::mutex> guard(child->payloadMutex);
                    if (child->data) {
                        nested = child->data->borrowNestedShared(*parsed.index);
                    }
                }
                if (!nested) {
                    return {};
                }
                return nested->listChildrenCanonical("/");
            }
            return mergeWithNested(*child, gatherOrderedChildren(*child));
        }

        std::shared_ptr<PathSpaceBase> nestedSpace;
        {
            std::lock_guard<std::mutex> guard(child->payloadMutex);
            if (child->data) {
                nestedSpace = child->data->borrowNestedShared(parsed.index.value_or(0));
            }
        }

        if (parsed.index.has_value() && !nestedSpace) {
            return {};
        }

        if (nestedSpace && parsed.index.has_value()) {
            auto remaining = buildRemainingPath(components, idx + 1);
            auto names = nestedSpace->read<Children>(remaining);
            if (names) return names->names;
            return {};
        }

        if (nestedSpace && !parsed.index.has_value()) {
            auto remaining = buildRemainingPath(components, idx + 1);
            auto names = nestedSpace->read<Children>(remaining);
            if (names) return names->names;
            return {};
        }

        current = child;
    }

    return {};
}

void PathSpace::copyFrom(PathSpace const& other, CopyStats* stats) {
    CopyStats local{};
    struct SpaceFrame {
        PathSpace const* srcSpace;
        PathSpace*       dstSpace;
    };
    struct Frame {
        Node const* src;
        Node* dst;
        std::string path;
    };

    std::vector<SpaceFrame> spaceStack;
    spaceStack.push_back(SpaceFrame{&other, this});

    while (!spaceStack.empty()) {
        SpaceFrame spaceFrame = spaceStack.back();
        spaceStack.pop_back();
        PathSpace const* srcSpace = spaceFrame.srcSpace;
        PathSpace* dstSpace = spaceFrame.dstSpace;

        dstSpace->leaf.clear();
        dstSpace->links.assignFrom(srcSpace->links);
        Node& dstRoot       = dstSpace->leaf.rootNode();
        Node const& srcRoot = srcSpace->leaf.rootNode();

        std::vector<Frame> stack;
        stack.push_back(Frame{&srcRoot, &dstRoot, "/"});

        while (!stack.empty()) {
            Frame frame = std::move(stack.back());
            stack.pop_back();

            Node const& src = *frame.src;
            Node&       dst = *frame.dst;
            std::string const& currentPath = frame.path;

            local.nodesVisited += 1;

            std::vector<std::shared_ptr<PathSpaceBase>> nestedSpaces;
            bool                                        snapshotRestored = false;
            {
                std::lock_guard<std::mutex> guard(src.payloadMutex);
                if (src.data) {
                    auto snapshot = src.data->serializeSnapshot();
                    if (snapshot) {
                        auto restored = NodeData::deserializeSnapshot(*snapshot);
                        if (restored) {
                            dst.data = dst.makeData(std::move(*restored));
                            local.payloadsCopied += 1;
                            local.valuesCopied += dst.data->valueCount();
                            snapshotRestored = true;
                        } else {
                            local.payloadsSkipped += 1;
                        }
                    } else {
                        local.payloadsSkipped += 1;
                    }

                    auto nestedCount = src.data->nestedCount();
                    nestedSpaces.reserve(nestedCount);
                    for (std::size_t i = 0; i < nestedCount; ++i) {
                        nestedSpaces.push_back(src.data->borrowNestedShared(i));
                    }
                } else if (src.podPayload) {
                    auto payload = src.podPayload;
                    auto const& meta = payload->podMetadata();
                    auto elemSize    = payload->elementSize();
                    NodeData tmp;
                    bool ok = true;
                    auto spanErr = payload->withSpanRaw([&](void const* data, std::size_t count) {
                        auto* base = static_cast<std::byte const*>(data);
                        for (std::size_t i = 0; i < count; ++i) {
                            InputData in{base + i * elemSize, meta};
                            if (auto e = tmp.serialize(in)) {
                                ok = false;
                                return;
                            }
                        }
                    });
                    if (spanErr.has_value() || !ok) {
                        local.payloadsSkipped += 1;
                    } else {
                        dst.data = dst.makeData(std::move(tmp));
                        local.payloadsCopied += 1;
                        local.valuesCopied += dst.data->valueCount();
                        snapshotRestored = true;
                    }
                }
            }

            if (!snapshotRestored && !nestedSpaces.empty() && !dst.data) {
                dst.data = dst.makeData();
            }

            for (std::size_t idx = 0; idx < nestedSpaces.size(); ++idx) {
                auto const& nestedShared = nestedSpaces[idx];
                if (!nestedShared) {
                    local.nestedSpacesSkipped += 1;
                    continue;
                }
                if (auto nestedPathSpace = dynamic_cast<PathSpace const*>(nestedShared.get())) {
                    auto indexedPath = append_index_suffix(currentPath, idx);
                    auto mountPrefix = makeMountPrefix(dstSpace->prefix, indexedPath);
                    auto* nestedPool = nestedPathSpace->pool ? nestedPathSpace->pool : &TaskPool::Instance();
                    auto nestedPtr = std::make_unique<PathSpace>(*dstSpace->memoryResource(), nestedPool);
                    nestedPtr->adoptContextAndPrefix(dstSpace->context, mountPrefix);
                    PathSpace* nestedRaw = nestedPtr.get();
                    if (!dst.data) {
                        dst.data = dst.makeData();
                    }
                    auto expectedSlots = countCategory(dst.data->typeSummary(), DataCategory::UniquePtr);
                    auto attached      = dst.data->nestedCount();
                    auto attachNested = [&](std::unique_ptr<PathSpace> space) -> std::optional<Error> {
                        std::unique_ptr<PathSpaceBase> basePtr = std::move(space);
                        if (snapshotRestored) {
                            if (idx < attached && dst.data->nestedAt(idx) == nullptr) {
                                auto placed = dst.data->emplaceNestedAt(idx, basePtr);
                                if (placed.has_value()) {
                                    return placed;
                                }
                                return std::nullopt;
                            } else if (expectedSlots > attached) {
                                auto placed = dst.data->emplaceNestedAt(attached, basePtr);
                                if (placed.has_value()) {
                                    return placed;
                                }
                                return std::nullopt;
                            }
                        }
                        InputData nestedInput{std::move(basePtr)};
                        return dst.data->serialize(nestedInput);
                    };

                    if (auto err = attachNested(std::move(nestedPtr)); err.has_value()) {
                        local.nestedSpacesSkipped += 1;
                    } else {
                        local.nestedSpacesCopied += 1;
                        spaceStack.push_back(SpaceFrame{nestedPathSpace, nestedRaw});
                    }
                } else {
                    local.nestedSpacesSkipped += 1;
                }
            }

            std::vector<std::pair<std::string, Node const*>> childEntries;
            src.children.for_each([&](auto const& kv) {
                childEntries.emplace_back(kv.first, kv.second.get());
                dst.getOrCreateChild(kv.first);
            });

            for (auto const& entry : childEntries) {
                auto const& name     = entry.first;
                auto const* srcChild = entry.second;
                Node*       dstChild = dst.getChild(name);
                if (!dstChild || !srcChild) {
                    continue;
                }
                auto childPath = appendComponent(currentPath, name);
                stack.push_back(Frame{srcChild, dstChild, std::move(childPath)});
            }
        }
    }

    if (stats) {
        *stats = local;
    }
}

void PathSpace::copyNodeRecursive(Node const& src,
                                  Node& dst,
                                  std::shared_ptr<PathSpaceContext> const& context,
                                  std::string const& basePrefix,
                                  std::string const& currentPath,
                                  CopyStats& stats) {
    (void)src;
    (void)dst;
    (void)context;
    (void)basePrefix;
    (void)currentPath;
    (void)stats;
    std::abort();
}

// ---------- Symlinks ----------

namespace {

// Components of a path with the offset just past each one.
auto componentsWithEnds(std::string_view path) -> std::vector<std::pair<std::string_view, std::size_t>> {
    std::vector<std::pair<std::string_view, std::size_t>> components;
    std::size_t                                          pos = 0;
    while (pos < path.size()) {
        while (pos < path.size() && path[pos] == '/') {
            ++pos;
        }
        auto const end = std::min(path.find('/', pos), path.size());
        if (end > pos) {
            components.emplace_back(path.substr(pos, end - pos), end);
        }
        pos = end;
    }
    return components;
}

auto borrowNested(Node const& node, std::size_t index) -> std::shared_ptr<PathSpaceBase> {
    std::lock_guard<std::mutex> guard(node.payloadMutex);
    if (!node.data) {
        return nullptr;
    }
    return node.data->borrowNestedShared(index);
}

} // namespace

auto PathSpace::link(std::string_view linkPath, std::string_view targetPath) -> Expected<void> {
    auto canonical = LinkTable::canonicalLinkPath(linkPath);
    if (!canonical) {
        return std::unexpected(canonical.error());
    }
    // Links in the parent are followed, so the link lands where its parent really is.
    auto placed = this->links.resolveParent(*canonical);
    if (!placed) {
        return std::unexpected(placed.error());
    }
    if (placed->find('[') != std::string::npos) {
        return std::unexpected(Error{Error::Code::InvalidPath,
                                     "Link " + *canonical + " would land in an indexed nested space (" + *placed
                                         + "); create it in that space"});
    }
    // A link never hides data: refuse a path whose node (or a node below it) holds something.
    Node const* node = &this->leaf.rootNode();
    for (auto const& [name, end] : componentsWithEnds(*placed)) {
        (void)end;
        node = node->getChild(name);
        if (!node) {
            break;
        }
    }
    if (node && subtree_has_payload(*node)) {
        return std::unexpected(Error{Error::Code::InvalidPath, "Link path already holds data: " + *placed});
    }
    auto added = this->links.add(*placed, targetPath);
    if (!added) {
        return std::unexpected(added.error());
    }
    // Waiters below the new link path now resolve to the target.
    this->notifySubtree(*placed);
    return {};
}

auto PathSpace::unlink(std::string_view linkPath) -> Expected<void> {
    auto canonical = LinkTable::canonicalLinkPath(linkPath);
    if (!canonical) {
        return std::unexpected(canonical.error());
    }
    auto placed = this->links.resolveParent(*canonical);
    if (!placed) {
        return std::unexpected(placed.error());
    }
    auto removed = this->links.remove(*placed);
    if (!removed) {
        return std::unexpected(removed.error());
    }
    // Readers blocked through the link wait on its old target; wake them so they resolve again.
    this->notifySubtree(removed->linkPath);
    this->notifySubtree(removed->target);
    return {};
}

auto PathSpace::readLink(std::string_view linkPath) const -> Expected<std::string> {
    auto canonical = LinkTable::canonicalLinkPath(linkPath);
    if (!canonical) {
        return std::unexpected(canonical.error());
    }
    auto placed = this->links.resolveParent(*canonical);
    if (!placed) {
        return std::unexpected(placed.error());
    }
    return this->links.target(*placed);
}

auto PathSpace::resolveLinks(std::string_view path) const -> Expected<std::string> {
    auto resolution = this->links.resolve(path);
    if (!resolution) {
        return std::unexpected(resolution.error());
    }
    std::string resolved = resolution->hops > 0 ? std::move(resolution->path) : std::string(path);
    // A nested space on the way resolves the rest of the path with its own links.
    Node const* node = &this->leaf.rootNode();
    for (auto const& [component, end] : componentsWithEnds(resolved)) {
        if (component.find_first_of("*?\\") != std::string_view::npos || is_glob(component)) {
            break;
        }
        auto const parsed = parse_indexed_component(component);
        if (parsed.malformed) {
            break;
        }
        Node const* child = node->getChild(parsed.base);
        if (!child) {
            break;
        }
        if (auto nested = borrowNested(*child, parsed.index.value_or(0))) {
            std::string const rest = resolved.substr(end);
            if (rest.empty()) {
                break;
            }
            auto inner = nested->resolveLinks(rest);
            if (!inner) {
                return std::unexpected(inner.error());
            }
            if (*inner == rest) {
                break;
            }
            std::string joined = resolved.substr(0, end);
            if (*inner != "/") {
                joined.append(*inner);
            }
            return joined;
        }
        node = child;
    }
    return resolved;
}

auto PathSpace::resolveOperationPaths(std::span<const std::string> paths) const
    -> Expected<std::optional<std::vector<std::string>>> {
    if (this->links.empty()) {
        return std::optional<std::vector<std::string>>{};
    }
    std::vector<std::string> resolved;
    resolved.reserve(paths.size());
    bool crossed = false;
    for (auto const& path : paths) {
        auto resolution = this->links.resolve(path);
        if (!resolution) {
            return std::unexpected(resolution.error());
        }
        crossed = crossed || resolution->hops > 0;
        if (resolution->hops > 0) {
            resolved.push_back(std::move(resolution->path));
        } else {
            resolved.push_back(path);
        }
    }
    if (!crossed) {
        return std::optional<std::vector<std::string>>{};
    }
    return std::optional<std::vector<std::string>>{std::move(resolved)};
}

auto PathSpace::nodeExists(std::string_view path) const -> bool {
    Node const* node = &this->leaf.rootNode();
    for (auto const& [component, end] : componentsWithEnds(path)) {
        (void)end;
        auto const parsed = parse_indexed_component(component);
        Node const* child = node->getChild(parsed.base);
        if (!child) {
            return false;
        }
        // The rest is inside a nested space; it exists as far as this space can tell.
        if (borrowNested(*child, parsed.index.value_or(0))) {
            return true;
        }
        node = child;
    }
    return true;
}

auto PathSpace::notifySubtree(std::string const& path) const -> void {
    auto ctx = this->getContext();
    if (!ctx) {
        return;
    }
    auto pfx = this->getPrefix();
    ctx->notify(pfx.empty() ? path : pfx + path);
}

} // namespace SP
