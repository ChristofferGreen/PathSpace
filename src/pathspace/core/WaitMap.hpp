#pragma once
#include "path/TransparentString.hpp"
#include "core/TestAccess.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <condition_variable>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <memory>
#include <vector>

namespace SP {

struct WaitMap {
    template <typename Tag> friend struct ::SP::Testing::PrivateAccess;

    struct WaiterEntry;
    struct Guard {
        template <typename Tag> friend struct ::SP::Testing::PrivateAccess;

        Guard(WaitMap& waitMap, std::string_view path, std::uint64_t initialVersion, bool countImmediately);

        Guard(Guard const&) = delete;
        auto operator=(Guard const&) -> Guard& = delete;
        Guard(Guard&& other) noexcept;
        auto operator=(Guard&& other) noexcept -> Guard& = delete;

        // When a Guard is destroyed, decrement active waiter count if this Guard performed a wait.
        ~Guard() {
            if (counted) {
                auto prev = waitMap.activeWaiterCount.fetch_sub(1, std::memory_order_acq_rel);
                if (prev == 1) {
                    // Wake clear() waiters that might be waiting for all active waiters to drain.
                    std::lock_guard<std::mutex> lg(waitMap.activeWaitersMutex);
                    waitMap.noActiveWaitersCv.notify_all();
                }
            }
        }

        auto wait_until(std::chrono::time_point<std::chrono::system_clock> timeout) -> std::cv_status;
        template <typename Pred>
        bool wait_until(std::chrono::time_point<std::chrono::system_clock> timeout, Pred pred) {
            auto* waiterEntry = ensure_entry();
            auto const lockWaitStart = std::chrono::steady_clock::now();
            if (!waitLock.owns_lock()) {
                waitLock = std::unique_lock<std::mutex>(waiterEntry->mutex);
            }
            auto const lockWaitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - lockWaitStart);

            // Begin waiter tracking on first wait call in this Guard (template path only).
            if (!counted) {
                counted = true;
                waitMap.activeWaiterCount.fetch_add(1, std::memory_order_acq_rel);
            }

            auto const waitStart = std::chrono::steady_clock::now();
            auto const result = waiterEntry->cv.wait_until(waitLock, timeout, std::move(pred));
            // Release the entry mutex so the thread can still notify while it holds this Guard.
            waitLock.unlock();
            auto const waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - waitStart);

            if (WaitMap::debug_enabled()) {
                WaitMap::debug_log("wait_until(pred)",
                                   path,
                                   lockWaitMs,
                                   waitMs,
                                   0);
            }
            return result;
        }

        // True when a notification reached this guard's path since the guard captured its version
        // (or since its last wait returned). Never blocks; a wait_until would return at once.
        [[nodiscard]] auto notified() -> bool;

    private:
        friend struct WaitMap; // wait() counts the waiter under the registry lock and marks the Guard

        struct WaiterEntry*           ensure_entry();

        WaitMap&                     waitMap;
        std::string                  path;
        WaiterEntry*                 entry{nullptr};
        std::unique_lock<std::mutex> waitLock;
        // Tracks whether this Guard has incremented the active waiter count.
        bool                         counted = false;
        std::uint64_t                awaitedVersion{0};
        bool                         versionInitialized{false};


    };

    auto wait(std::string_view path) -> Guard;
    auto notify(std::string_view path) -> void;
    auto notifyAll() -> void;
    auto clear() -> void;

    auto hasWaiters() const -> bool {
        std::lock_guard<std::timed_mutex> lock(registryMutex);
        return this->root != nullptr;
    }

private:
    friend struct Guard;
public:
    struct WaiterEntry {
        std::condition_variable cv;
        std::mutex              mutex;
        std::atomic<std::uint64_t> notifyVersion{0};
    };
    // A glob waiter lives in the trie node of its literal prefix: the components before the first
    // one that holds a glob ("/a/b/*/c" lives in the node "/a/b"). `pattern` holds the remaining
    // components, starting with that first glob component.
    struct GlobWaiter {
        std::vector<std::string> pattern;
        WaiterEntry              entry;
    };
    // The one waiter registry: a trie keyed by path component. A node holds the entry for waiters
    // on exactly its path and the glob waiters whose literal prefix is its path. A notification
    // therefore only looks at the nodes along its own path and below it, never at unrelated
    // waiters (see "Wait/notify protocol" in docs/AI_Architecture.md).
    struct TrieNode {
        std::unordered_map<std::string, std::unique_ptr<TrieNode>, TransparentStringHash, std::equal_to<>> children;
        WaiterEntry entry;
        std::unordered_map<std::string, GlobWaiter, TransparentStringHash, std::equal_to<>> globs; // key: full pattern
    };
private:

    // Root of the trie (created on first use).
    std::unique_ptr<TrieNode> root;

    auto getEntry(std::string_view path) -> WaiterEntry&;
    auto entryLocked(std::string_view path) -> WaiterEntry&; // caller holds registryMutex

    mutable std::timed_mutex registryMutex;

    // Active waiter tracking to make clear() safe:
    // - activeWaiterCount counts Guards that have entered a wait (via template wait_until).
    // - noActiveWaitersCv is notified when the last active waiter departs, so clear() can wait if needed.
    // Note: clear() implementation should notify_all() first, then wait for activeWaiterCount==0 before destroying CVs.
    mutable std::mutex              activeWaitersMutex;
    std::condition_variable         noActiveWaitersCv;
    std::atomic<size_t>             activeWaiterCount{0};

public:
    static bool debug_enabled();
    static void debug_log(char const* event,
                          std::string_view path,
                          std::chrono::milliseconds lock_wait_ms,
                          std::chrono::milliseconds wait_ms,
                          std::size_t notified);

};

namespace testing {
// Test-only override to force WaitMap debug logging without relying on PATHSPACE_DEBUG_WAITMAP.
std::atomic<bool>& waitMapDebugOverride();

// Test-only hook: WaitMap::clear() calls it after the active waiters drained and before it
// destroys the registry, so a test can register a new waiter in exactly that window.
using WaitMapClearDrainedHook = void (*)();
inline std::atomic<WaitMapClearDrainedHook>& waitMapClearDrainedHook() {
    static std::atomic<WaitMapClearDrainedHook> hook{nullptr};
    return hook;
}
inline void SetWaitMapClearDrainedHook(WaitMapClearDrainedHook hook) {
    waitMapClearDrainedHook().store(hook, std::memory_order_release);
}
} // namespace testing

} // namespace SP
