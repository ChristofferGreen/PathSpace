#include "core/WaitMap.hpp"

#include "third_party/doctest.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace SP;
using namespace std::chrono_literals;

namespace {

// Register a waiter on `waitPath`, deliver one notification on `notifyPath` and report whether it
// reached the waiter. Guard::notified() never blocks, so these checks do not depend on timing.
auto wakes(std::string const& waitPath, std::string const& notifyPath) -> bool {
    WaitMap waitMap;
    auto    guard = waitMap.wait(waitPath);
    waitMap.notify(notifyPath);
    return guard.notified();
}

// Far enough away that a test only returns from a wait through a notification; a lost wakeup is
// caught by the test binary's CPU watchdog, not by this deadline.
auto farDeadline() -> std::chrono::system_clock::time_point {
    return std::chrono::system_clock::now() + 24h;
}

} // namespace

TEST_SUITE("core.wait_map.glob") {

TEST_CASE("single-component wildcards in the middle of a pattern") {
    CHECK(wakes("/a/*/c", "/a/b/c"));
    CHECK(wakes("/a/*/c", "/a/anything/c"));
    CHECK_FALSE(wakes("/a/*/c", "/a/b/d"));
    CHECK_FALSE(wakes("/a/*/c", "/a/b/cc"));
    CHECK_FALSE(wakes("/a/*/c", "/x/b/c"));
    // '*' never crosses a component boundary.
    CHECK_FALSE(wakes("/a/*/c", "/a/b/x/c"));
    // A change below a match does not make the match readable (same as for concrete waiters).
    CHECK_FALSE(wakes("/a/*/c", "/a/b/c/d"));
}

TEST_CASE("notifications above a possible match wake the glob waiter") {
    // A nested space inserted at "/a/b" can make "/a/b/c" readable, so a notify on an ancestor of
    // a possible match wakes the waiter, exactly like it wakes concrete waiters below it.
    CHECK(wakes("/a/*/c", "/a/b"));
    CHECK(wakes("/a/*/c", "/a"));
    CHECK(wakes("/a/*/c", "/"));
    CHECK(wakes("/a/b/*", "/a/b"));
    CHECK_FALSE(wakes("/a/b/*", "/a/x"));
    CHECK_FALSE(wakes("/a/[0-9]/c", "/a/x"));
}

TEST_CASE("character classes and ranges") {
    CHECK(wakes("/sensors/[1-5]", "/sensors/3"));
    CHECK_FALSE(wakes("/sensors/[1-5]", "/sensors/7"));
    CHECK(wakes("/sensors/[0-9]*", "/sensors/42"));
    CHECK_FALSE(wakes("/sensors/[0-9]*", "/sensors/x42"));
    CHECK(wakes("/t/[a-zA-Z][0-9]", "/t/A5"));
    CHECK_FALSE(wakes("/t/[a-zA-Z][0-9]", "/t/55"));
    CHECK(wakes("/t/[!a-z][!0-9]", "/t/A$"));
    CHECK_FALSE(wakes("/t/[!a-z][!0-9]", "/t/a$"));
    CHECK(wakes("/t/sensor-?", "/t/sensor-x"));
    CHECK_FALSE(wakes("/t/sensor-?", "/t/sensor-xy"));
}

TEST_CASE("complex component patterns") {
    // The same component patterns as "Pattern Matching Complex Cases" in test_Iterator.cpp.
    CHECK(wakes("/p/*test*ing*", "/p/teststring"));
    CHECK(wakes("/p/*st[0-9]*st[a-z]", "/p/test5testt"));
    CHECK(wakes("/p/[a-z]*st[0-9]?", "/p/ttest52"));
    CHECK_FALSE(wakes("/p/*test*ing*", "/p/teststrong"));
}

TEST_CASE("super-matcher matches zero or more components") {
    CHECK(wakes("/root/**", "/root/a"));
    CHECK(wakes("/root/**", "/root/a/b/c"));
    CHECK(wakes("/root/**", "/root"));
    CHECK_FALSE(wakes("/root/**", "/other/a"));

    CHECK(wakes("/root/**/leaf", "/root/leaf"));
    CHECK(wakes("/root/**/leaf", "/root/a/b/leaf"));
    CHECK_FALSE(wakes("/root/**/leaf", "/other/a/leaf"));
    // "/root/a/b/other/leaf" would match, so a change at "/root/a/b/other" may matter.
    CHECK(wakes("/root/**/leaf", "/root/a/b/other"));

    CHECK(wakes("/**", "/anything/at/all"));
    CHECK(wakes("/**/c", "/a/b/c"));
}

TEST_CASE("nested patterns with several glob components") {
    CHECK(wakes("/a/*/b/*/c", "/a/x/b/y/c"));
    CHECK_FALSE(wakes("/a/*/b/*/c", "/a/x/q/y/c"));
    CHECK_FALSE(wakes("/a/*/b/*/c", "/a/x/b/y/d"));
    CHECK(wakes("/a/[xy]/b/[0-9]/c", "/a/y/b/7/c"));
    CHECK_FALSE(wakes("/a/[xy]/b/[0-9]/c", "/a/z/b/7/c"));
    CHECK(wakes("/a/*/b/**/c", "/a/x/b/1/2/3/c"));
}

TEST_CASE("glob notifications wake concrete and glob waiters at or below a match") {
    CHECK(wakes("/a/b/c", "/a/*/c"));
    CHECK(wakes("/a/b/c", "/a/*"));       // below the match "/a/b"
    CHECK(wakes("/a/b/c", "/a/**"));
    CHECK_FALSE(wakes("/a/b/c", "/a/*/d"));
    CHECK_FALSE(wakes("/a/b/c", "/x/*"));
    CHECK_FALSE(wakes("/a/b", "/a/b/*")); // above every match

    CHECK(wakes("/a/*/c", "/a/*/c"));
    CHECK(wakes("/a/b/*", "/a/[a-c]"));
    // A glob waiter in a branch the pattern cannot reach is left alone.
    CHECK_FALSE(wakes("/x/*", "/a/*"));
}

TEST_CASE("unrelated waiters are not woken") {
    WaitMap                                      waitMap;
    std::vector<std::unique_ptr<WaitMap::Guard>> unrelated;
    for (int i = 0; i < 64; ++i) {
        unrelated.push_back(std::make_unique<WaitMap::Guard>(waitMap.wait("/other/" + std::to_string(i) + "/*")));
        unrelated.push_back(std::make_unique<WaitMap::Guard>(waitMap.wait("/other/" + std::to_string(i))));
    }
    auto target = waitMap.wait("/a/*/c");
    waitMap.notify("/a/b/c");
    CHECK(target.notified());
    for (auto& guard : unrelated) {
        CHECK_FALSE(guard->notified());
    }
}

TEST_CASE("waiters on the same pattern share one entry") {
    WaitMap waitMap;
    auto    first  = waitMap.wait("/shared/*");
    auto    second = waitMap.wait("/shared/*");
    waitMap.notify("/shared/x");
    CHECK(first.notified());
    CHECK(second.notified());
}

TEST_CASE("very long patterns are woken conservatively") {
    std::string pattern;
    std::string path;
    for (int i = 0; i < 70; ++i) {
        pattern += (i == 1) ? "/*" : "/c" + std::to_string(i);
        path += "/c" + std::to_string(i);
    }
    CHECK(wakes(pattern, path));
}

TEST_CASE("notified resets once a wait consumed the notification") {
    WaitMap waitMap;
    auto    guard = waitMap.wait("/reset/*");
    CHECK_FALSE(guard.notified());
    waitMap.notify("/reset/x");
    CHECK(guard.notified());
    // The version changed since registration, so the wait returns without blocking.
    CHECK(guard.wait_until(farDeadline()) == std::cv_status::no_timeout);
    CHECK_FALSE(guard.notified());
    waitMap.notify("/reset/y");
    CHECK(guard.notified());
}

TEST_CASE("a blocked glob waiter is woken by a matching concrete notification") {
    WaitMap           waitMap;
    std::atomic<bool> registered{false};
    std::atomic<bool> woke{false};

    std::thread waiter([&] {
        auto guard = waitMap.wait("/dev/*/value");
        registered.store(true, std::memory_order_release);
        // Registration captured the version, so a notification sent from here on is not lost
        // even if it arrives before the thread blocks.
        woke.store(guard.wait_until(farDeadline()) == std::cv_status::no_timeout, std::memory_order_release);
    });

    while (!registered.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    waitMap.notify("/dev/cam/value");
    waiter.join();
    CHECK(woke.load(std::memory_order_acquire));
}

TEST_CASE("concurrent notifiers and glob waiters do not lose wakeups") {
    // Each round: a waiter registers on a pattern, then a notifier thread sends one matching
    // notification. The waiter must return through that notification.
    constexpr int Rounds = 200;
    WaitMap       waitMap;
    for (int round = 0; round < Rounds; ++round) {
        std::atomic<bool> registered{false};
        auto const        pattern = "/round/" + std::to_string(round % 8) + "/*";
        auto const        path    = "/round/" + std::to_string(round % 8) + "/v" + std::to_string(round);
        std::thread       notifier([&] {
            while (!registered.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            waitMap.notify(path);
        });
        auto guard = waitMap.wait(pattern);
        registered.store(true, std::memory_order_release);
        CHECK(guard.wait_until(farDeadline()) == std::cv_status::no_timeout);
        notifier.join();
    }
}

TEST_CASE("clear removes glob waiters together with concrete ones") {
    WaitMap waitMap;
    {
        auto glob     = waitMap.wait("/c/*/x");
        auto concrete = waitMap.wait("/c/a/x");
        CHECK(waitMap.hasWaiters());
    }
    waitMap.clear();
    CHECK_FALSE(waitMap.hasWaiters());
    // The registry is usable again after clear().
    CHECK(wakes("/c/*/x", "/c/a/x"));
}

}
