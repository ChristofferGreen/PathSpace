#include "core/WaitMap.hpp"
#include "log/TaggedLogger.hpp"
#include "path/utils.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
constexpr auto NotifyLockWatchdog = std::chrono::milliseconds(100);

auto thread_id_string() -> std::string {
    std::ostringstream os;
    os << std::this_thread::get_id();
    return os.str();
}

} // namespace

namespace SP {

namespace testing {
std::atomic<bool>& waitMapDebugOverride() {
    static std::atomic<bool> enabled{false};
    return enabled;
}
} // namespace testing

bool WaitMap::debug_enabled() {
    if (testing::waitMapDebugOverride().load(std::memory_order_relaxed)) {
        return true;
    }
    static bool enabled = [] {
        if (const char* flag = std::getenv("PATHSPACE_DEBUG_WAITMAP")) {
            return std::strcmp(flag, "0") != 0;
        }
        return false;
    }();
    return enabled;
}

void WaitMap::debug_log(char const* event,
                        std::string_view path,
                        std::chrono::milliseconds lock_wait_ms,
                        std::chrono::milliseconds wait_ms,
                        std::size_t notified) {
    if (!debug_enabled()) {
        return;
    }
    auto tid = thread_id_string();
    std::fprintf(stderr,
                 "WaitMap[%s] %s path=%.*s lock_ms=%lld wait_ms=%lld notify=%zu\n",
                 tid.c_str(),
                 event,
                 static_cast<int>(path.size()),
                 path.data(),
                 static_cast<long long>(lock_wait_ms.count()),
                 static_cast<long long>(wait_ms.count()),
                 notified);
}

namespace {

// Bump the entry's version and wake its waiters. The version is bumped while holding the entry's
// mutex: a waiter checks the version and blocks on the condition variable under that same mutex,
// so it either sees the new version or is already blocked when notify_all runs. Without the mutex
// a wakeup could slip in between the waiter's check and its block and be lost.
// Lock order is registryMutex -> WaiterEntry::mutex; waiters never take the registry while
// holding an entry mutex.
void signalEntry(WaitMap::WaiterEntry& entry) {
    {
        std::lock_guard<std::mutex> guard(entry.mutex);
        entry.notifyVersion.fetch_add(1, std::memory_order_release);
    }
    entry.cv.notify_all();
}

} // namespace

WaitMap::Guard::Guard(WaitMap& waitMap,
                      std::string_view path,
                      std::uint64_t initialVersion,
                      bool countImmediately)
    : waitMap(waitMap),
      path(path),
      counted(countImmediately),
      awaitedVersion(initialVersion),
      versionInitialized(true) {
    if (countImmediately) {
        waitMap.activeWaiterCount.fetch_add(1, std::memory_order_acq_rel);
    }
}

WaitMap::Guard::Guard(Guard&& other) noexcept
    : waitMap(other.waitMap),
      path(std::move(other.path)),
      entry(other.entry),
      waitLock(std::move(other.waitLock)),
      counted(other.counted),
      awaitedVersion(other.awaitedVersion),
      versionInitialized(other.versionInitialized) {
    other.entry = nullptr;
    other.counted = false;
    other.versionInitialized = false;
}

auto WaitMap::Guard::ensure_entry() -> WaiterEntry* {
    if (!entry) {
        entry = &waitMap.getEntry(path);
    }
    return entry;
}

auto WaitMap::Guard::wait_until(std::chrono::time_point<std::chrono::system_clock> timeout) -> std::cv_status {
    auto* entryPtr = ensure_entry();
    if (!versionInitialized) {
        awaitedVersion     = entryPtr->notifyVersion.load(std::memory_order_acquire);
        versionInitialized = true;
    }
    auto expectedVersion = awaitedVersion;
    auto const lockWaitStart = std::chrono::steady_clock::now();
    if (!waitLock.owns_lock()) {
        waitLock = std::unique_lock<std::mutex>(entryPtr->mutex);
    }
    auto const lockWaitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - lockWaitStart);

    // Begin waiter tracking on first wait call in this Guard
    if (!counted) {
        counted = true;
        this->waitMap.activeWaiterCount.fetch_add(1, std::memory_order_acq_rel);
    }

    auto const waitStart = std::chrono::steady_clock::now();
    auto       status    = std::cv_status::no_timeout;
    while (entryPtr->notifyVersion.load(std::memory_order_acquire) == expectedVersion) {
        status = entryPtr->cv.wait_until(waitLock, timeout);
        if (status == std::cv_status::timeout) {
            break;
        }
    }
    awaitedVersion = entryPtr->notifyVersion.load(std::memory_order_acquire);
    // Do not keep the entry's mutex locked after the wait: a thread holding a Guard must still be
    // able to call notify() (which takes this mutex), and the next wait_until locks it again.
    waitLock.unlock();
    auto const waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - waitStart);

    if (WaitMap::debug_enabled()) {
        WaitMap::debug_log("wait_until", path, lockWaitMs, waitMs, 0);
    }
    return status;
}

auto WaitMap::Guard::notified() -> bool {
    auto* entryPtr = ensure_entry();
    auto const current = entryPtr->notifyVersion.load(std::memory_order_acquire);
    if (!versionInitialized) {
        awaitedVersion     = current;
        versionInitialized = true;
        return false;
    }
    return current != awaitedVersion;
}

auto WaitMap::wait(std::string_view path) -> Guard {
    sp_log("WaitMap::wait for path: " + std::string(path), "WaitMap");
    if (WaitMap::debug_enabled()) {
        WaitMap::debug_log("wait", path, std::chrono::milliseconds{0}, std::chrono::milliseconds{0}, 0);
    }
    // Pre-register the waiter entry so notify/notifyAll cannot miss this waiter
    // if they run before the thread calls Guard::wait_until.
    // The waiter is counted while the registry is still locked: clear() checks the count under
    // the same lock before it destroys the entries, so it can never free an entry between this
    // lookup and the Guard taking effect.
    std::uint64_t initialVersion = 0;
    WaiterEntry*  entry          = nullptr;
    {
        std::lock_guard<std::timed_mutex> lock(registryMutex);
        entry          = &this->entryLocked(path);
        initialVersion = entry->notifyVersion.load(std::memory_order_acquire);
        this->activeWaiterCount.fetch_add(1, std::memory_order_acq_rel);
    }
    Guard guard(*this, path, initialVersion, false);
    guard.counted = true; // counted above, under the registry lock
    guard.entry   = entry;
    return guard;
}

namespace {

using TrieNode   = WaitMap::TrieNode;
using GlobWaiter = WaitMap::GlobWaiter;

// Next non-empty component of `path` at or after `pos` ("/a//b" has the components "a" and "b").
// Advances `pos` past it; returns an empty view when the path is exhausted.
auto nextComponent(std::string_view path, std::size_t& pos) -> std::string_view {
    while (pos < path.size() && path[pos] == '/') {
        ++pos;
    }
    auto const start = pos;
    while (pos < path.size() && path[pos] != '/') {
        ++pos;
    }
    return path.substr(start, pos - start);
}

// ----- Glob pattern automaton -----
//
// A pattern is a sequence of components; '**' matches zero or more whole components, every other
// component exactly one (see "Glob Paths" in docs/AI_Architecture.md). The matcher runs the
// pattern as an NFA over a path's components: bit i of a StateSet means "the first i pattern
// components have been consumed". It answers the waiter question "can the pattern match this path
// or a path below it?", the glob counterpart of a notify waking the waiters below the notified
// node. A false positive only costs a spurious wakeup (the waiter re-checks); a false negative
// would lose one, so every approximation errs towards waking.

using StateSet = std::uint64_t;
// Patterns with more components than the state set can track are treated as matching everything.
constexpr std::size_t MaxTrackedPatternComponents = 63;

auto isSuperComponent(std::string_view component) -> bool {
    // Any component holding '**' is treated as the super-matcher (over-approximates "a**").
    return component.find("**") != std::string_view::npos;
}

auto componentMatches(std::string_view patternComponent, std::string_view name) -> bool {
    // Literal components are compared as the trie stores them (raw, escapes included).
    return is_glob(patternComponent) ? match_names(patternComponent, name) : patternComponent == name;
}

template <typename Pattern>
auto closeOverSupers(Pattern const& pattern, StateSet states) -> StateSet {
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        if (((states >> i) & 1U) != 0 && isSuperComponent(pattern[i])) {
            states |= StateSet{1} << (i + 1); // '**' may match zero components
        }
    }
    return states;
}

template <typename Pattern>
auto initialStates(Pattern const& pattern) -> StateSet {
    return closeOverSupers(pattern, StateSet{1});
}

// Consume one concrete path component.
template <typename Pattern>
auto stepStates(Pattern const& pattern, StateSet states, std::string_view name) -> StateSet {
    StateSet next = 0;
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        if (((states >> i) & 1U) == 0) {
            continue;
        }
        if (isSuperComponent(pattern[i])) {
            next |= StateSet{1} << i; // '**' absorbs the component and may absorb more
        } else if (componentMatches(pattern[i], name)) {
            next |= StateSet{1} << (i + 1);
        }
    }
    return closeOverSupers(pattern, next);
}

template <typename Pattern>
auto acceptState(Pattern const& pattern) -> StateSet {
    return StateSet{1} << pattern.size();
}

// Can `pattern` match the concrete path `remainder` or a path below it?
auto patternReachesPath(std::vector<std::string> const& pattern, std::string_view remainder) -> bool {
    if (pattern.size() > MaxTrackedPatternComponents) {
        return true;
    }
    auto        states = initialStates(pattern);
    std::size_t pos    = 0;
    for (auto name = nextComponent(remainder, pos); !name.empty(); name = nextComponent(remainder, pos)) {
        states = stepStates(pattern, states, name);
        if (states == 0) {
            return false;
        }
    }
    return true;
}

// Signal the waiters registered at `node` itself: concrete and glob alike.
void signalNode(TrieNode& node, std::size_t& signaled) {
    signalEntry(node.entry);
    ++signaled;
    for (auto& [pattern, glob] : node.globs) {
        (void)pattern;
        signalEntry(glob.entry);
        ++signaled;
    }
}

// Signal every waiter at `node` and below it.
void signalSubtree(TrieNode& node, std::size_t& signaled) {
    signalNode(node, signaled);
    if (node.children.empty()) {
        return; // the common case: no allocation
    }
    std::vector<TrieNode*> pending;
    for (auto& [name, child] : node.children) {
        (void)name;
        pending.push_back(child.get());
    }
    while (!pending.empty()) {
        auto* current = pending.back();
        pending.pop_back();
        signalNode(*current, signaled);
        for (auto& [name, child] : current->children) {
            (void)name;
            pending.push_back(child.get());
        }
    }
}

// Collect every waiter entry in the trie (notifyAll, clear).
void collectAll(TrieNode* root, std::vector<WaitMap::WaiterEntry*>& out) {
    if (!root) {
        return;
    }
    std::vector<TrieNode*> pending{root};
    while (!pending.empty()) {
        auto* current = pending.back();
        pending.pop_back();
        out.push_back(&current->entry);
        for (auto& [pattern, glob] : current->globs) {
            (void)pattern;
            out.push_back(&glob.entry);
        }
        for (auto& [name, child] : current->children) {
            (void)name;
            pending.push_back(child.get());
        }
    }
}

// Concrete notification: walk the trie along `path`. Glob waiters hanging off the nodes on the way
// are woken when their pattern can match `path` or a path below it; the node of `path` itself is
// woken together with everything below it. Unrelated branches are never visited.
void notifyConcrete(TrieNode* root, std::string_view path, std::size_t& signaled) {
    auto*       node = root;
    std::size_t pos  = 0;
    while (node) {
        std::size_t const remainderStart = pos;
        auto const        name           = nextComponent(path, pos);
        if (name.empty()) {
            signalSubtree(*node, signaled);
            return;
        }
        if (!node->globs.empty()) {
            auto const remainder = path.substr(remainderStart);
            for (auto& [key, glob] : node->globs) {
                if (patternReachesPath(glob.pattern, remainder)) {
                    sp_log("Found matching glob waiter: " + key, "WaitMap");
                    signalEntry(glob.entry);
                    ++signaled;
                }
            }
        }
        auto it = node->children.find(name);
        node    = it == node->children.end() ? nullptr : it->second.get();
    }
}

// Glob notification (for example a glob insert): wake every waiter that may be at or below a path
// the pattern matches. The pattern runs as an automaton down the trie, so only branches it can
// still match are visited. Glob waiters on a visited node are woken without matching the two
// patterns against each other (conservative: a spurious wakeup at worst).
void notifyGlob(TrieNode* root, std::string_view path, std::size_t& signaled) {
    std::vector<std::string_view> pattern;
    std::size_t                   pos = 0;
    for (auto name = nextComponent(path, pos); !name.empty(); name = nextComponent(path, pos)) {
        pattern.push_back(name);
    }
    if (pattern.size() > MaxTrackedPatternComponents) {
        signalSubtree(*root, signaled);
        return;
    }
    auto const accept = acceptState(pattern);

    std::vector<std::pair<TrieNode*, StateSet>> pending{{root, initialStates(pattern)}};
    while (!pending.empty()) {
        auto [node, states] = pending.back();
        pending.pop_back();
        if ((states & accept) != 0) {
            signalSubtree(*node, signaled);
            continue;
        }
        for (auto& [key, glob] : node->globs) {
            (void)key;
            signalEntry(glob.entry);
            ++signaled;
        }
        // Follow literal components by lookup; any glob component needs a scan of the children.
        bool scanChildren = false;
        for (std::size_t i = 0; i < pattern.size() && !scanChildren; ++i) {
            scanChildren = ((states >> i) & 1U) != 0 && is_glob(pattern[i]);
        }
        if (scanChildren) {
            for (auto& [name, child] : node->children) {
                if (auto next = stepStates(pattern, states, name); next != 0) {
                    pending.emplace_back(child.get(), next);
                }
            }
            continue;
        }
        for (std::size_t i = 0; i < pattern.size(); ++i) {
            if (((states >> i) & 1U) == 0) {
                continue;
            }
            if (auto it = node->children.find(pattern[i]); it != node->children.end()) {
                if (auto next = stepStates(pattern, states, it->first); next != 0) {
                    pending.emplace_back(it->second.get(), next);
                }
            }
        }
    }
}

} // namespace

auto WaitMap::notify(std::string_view path) -> void {
    auto const lockAttempt = std::chrono::steady_clock::now();
    std::unique_lock<std::timed_mutex> registryLock(registryMutex, std::defer_lock);
    if (!registryLock.try_lock_for(NotifyLockWatchdog)) {
        [[maybe_unused]] auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - lockAttempt);
        sp_log("WaitMap notify lock waited " + std::to_string(waited.count()) + "ms for path " + std::string(path),
               "WaitMap");
        registryLock.lock();
    }
    auto const lockWaitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - lockAttempt);

    // Entries are signaled while the registry mutex is held, so clear() cannot destroy them
    // concurrently (lock order: registry mutex, then entry mutex).
    std::size_t signaled = 0;
    if (this->root) {
        if (is_concrete(path)) {
            notifyConcrete(this->root.get(), path, signaled);
        } else {
            notifyGlob(this->root.get(), path, signaled);
        }
    }

    if (WaitMap::debug_enabled()) {
        WaitMap::debug_log("notify", path, lockWaitMs, std::chrono::milliseconds{0}, signaled);
    }
}

auto WaitMap::notifyAll() -> void {
    std::vector<WaiterEntry*> toNotify;

    std::unique_lock<std::timed_mutex> lock(registryMutex);
    collectAll(this->root.get(), toNotify);

    // Hold the registry mutex while notifying to avoid concurrent clear().
    for (auto* entry : toNotify) {
        signalEntry(*entry);
    }
}

auto WaitMap::clear() -> void {
    // Step 1: wake all current waiters so they can exit waits before we destroy CVs
    std::vector<WaiterEntry*> toNotify;
    {
        std::lock_guard<std::timed_mutex> lock(registryMutex);
        collectAll(this->root.get(), toNotify);
    } // release registry lock before notifying

    for (auto* entry : toNotify) {
        signalEntry(*entry);
    }

    // Step 2: wait for any in-flight waiters to drain so no one is waiting on CVs we are about to destroy
    {
        std::unique_lock<std::mutex> lk(this->activeWaitersMutex);
        this->noActiveWaitersCv.wait(lk, [this] {
            return this->activeWaiterCount.load(std::memory_order_acquire) == 0;
        });
    }

    if (auto hook = testing::waitMapClearDrainedHook().load(std::memory_order_acquire)) {
        hook();
    }

    // Step 3: destroy the waiter structures - unless a waiter registered since the drain. Waiters
    // are counted under the registry lock, so the check below cannot miss one. Such a waiter is
    // legitimately waiting again (it was not told to stop); its entry must stay valid, and
    // waiting for it to leave could take as long as its timeout. The registry is then left as it
    // is and gets cleaned up by a later clear().
    {
        std::lock_guard<std::timed_mutex> lock(registryMutex);
        if (this->activeWaiterCount.load(std::memory_order_acquire) == 0) {
            this->root.reset();
        }
    }
}

auto WaitMap::getEntry(std::string_view path) -> WaiterEntry& {
    std::lock_guard<std::timed_mutex> lock(registryMutex);
    return this->entryLocked(path);
}

// Requires registryMutex. Concrete paths use the entry of their trie node; a glob pattern gets its
// own entry in the node of its literal prefix. Nodes are created on first use and live until
// clear(), so the returned reference stays valid while a Guard uses it.
auto WaitMap::entryLocked(std::string_view path) -> WaiterEntry& {
    if (!this->root) {
        this->root = std::make_unique<TrieNode>();
    }
    bool const  isGlobPattern = is_glob(path);
    auto*       node          = this->root.get();
    std::size_t pos           = 0;
    for (auto name = nextComponent(path, pos); !name.empty(); name = nextComponent(path, pos)) {
        if (isGlobPattern && is_glob(name)) {
            auto [it, inserted] = node->globs.try_emplace(std::string(path));
            if (inserted) {
                it->second.pattern.emplace_back(name);
                for (auto rest = nextComponent(path, pos); !rest.empty(); rest = nextComponent(path, pos)) {
                    it->second.pattern.emplace_back(rest);
                }
            }
            return it->second.entry;
        }
        auto it = node->children.find(name);
        if (it == node->children.end()) {
            it = node->children.emplace(std::string(name), std::make_unique<TrieNode>()).first;
        }
        node = it->second.get();
    }
    return node->entry;
}

} // namespace SP
