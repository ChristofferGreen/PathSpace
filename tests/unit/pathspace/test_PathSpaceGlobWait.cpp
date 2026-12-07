#include "third_party/doctest.h"
#include <pathspace/PathSpace.hpp>
#include "core/PathSpaceContext.hpp"

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <thread>

using namespace SP;

namespace {

// Wait (without a clock) until a blocking call on `space` has registered as a waiter, so that the
// write that follows is delivered through a notification rather than seen by the first attempt.
// The space must be fresh: the registry keeps entries until clear().
void waitForWaiter(PathSpace& space) {
    auto ctx = space.sharedContext();
    REQUIRE(ctx);
    while (!ctx->hasWaiters()) {
        std::this_thread::yield();
    }
}

// Run `read` on a thread, let it block, run `write`, and return what the read produced.
template <typename Read, typename Write>
auto blockThenWrite(PathSpace& space, Read&& read, Write&& write) -> std::optional<int> {
    std::optional<int> result;
    std::thread        reader([&] {
        auto value = read();
        if (value.has_value()) {
            result = *value;
        }
    });
    waitForWaiter(space);
    write();
    reader.join();
    return result;
}

} // namespace

TEST_SUITE_BEGIN("pathspace.wait.glob");

TEST_CASE("blocking take on a final glob component wakes on a matching insert") {
    PathSpace space;
    auto      value = blockThenWrite(
        space,
        [&] { return space.take<int>("/sensors/[1-5]", Block{}); },
        [&] {
            REQUIRE(space.insert("/sensors/7", 70).errors.empty()); // does not match
            REQUIRE(space.insert("/sensors/3", 30).errors.empty());
        });
    REQUIRE(value.has_value());
    CHECK(*value == 30);
    CHECK(space.take<int>("/sensors/7").value_or(0) == 70);
}

TEST_CASE("blocking take on an intermediate glob component wakes on a matching insert") {
    PathSpace space;
    auto      value = blockThenWrite(
        space,
        [&] { return space.take<int>("/a/*/c", Block{}); },
        [&] {
            REQUIRE(space.insert("/a/b/d", 1).errors.empty()); // does not match
            REQUIRE(space.insert("/a/b/c", 2).errors.empty());
        });
    REQUIRE(value.has_value());
    CHECK(*value == 2);
}

TEST_CASE("blocking read on a super-matcher wakes on a child insert") {
    PathSpace space;
    auto      value = blockThenWrite(
        space,
        [&] { return space.read<int>("/root/**", Block{}); },
        [&] { REQUIRE(space.insert("/root/x", 5).errors.empty()); });
    REQUIRE(value.has_value());
    CHECK(*value == 5);
}

TEST_CASE("blocking glob read wakes when a nested space is mounted above the match") {
    // The insert notifies only the mount point "/mount"; the waiter's pattern lies below it.
    PathSpace space;
    auto      value = blockThenWrite(
        space,
        [&] { return space.read<int>("/mount/*", Block{}); },
        [&] {
            auto nested = std::make_unique<PathSpace>();
            REQUIRE(nested->insert("/v", 7).errors.empty());
            REQUIRE(space.insert("/mount", std::move(nested)).nbrSpacesInserted == 1);
        });
    REQUIRE(value.has_value());
    CHECK(*value == 7);
}

TEST_CASE("blocking intermediate glob read reaches into a nested space mounted later") {
    PathSpace space;
    auto      value = blockThenWrite(
        space,
        [&] { return space.read<int>("/dev/*/value", Block{}); },
        [&] {
            auto camera = std::make_unique<PathSpace>();
            REQUIRE(camera->insert("/value", 11).errors.empty());
            REQUIRE(space.insert("/dev/cam", std::move(camera)).nbrSpacesInserted == 1);
        });
    REQUIRE(value.has_value());
    CHECK(*value == 11);
}

TEST_CASE("blocking glob take wakes on a write inside a nested space") {
    PathSpace space;
    auto      nested    = std::make_unique<PathSpace>();
    auto*     nestedRaw = nested.get();
    REQUIRE(space.insert("/dev/cam", std::move(nested)).nbrSpacesInserted == 1);
    auto value = blockThenWrite(
        space,
        [&] { return space.take<int>("/dev/*/frames/[0-9]", Block{}); },
        [&] { REQUIRE(nestedRaw->insert("/frames/4", 44).errors.empty()); });
    REQUIRE(value.has_value());
    CHECK(*value == 44);
}

TEST_CASE("blocking glob read wakes on a glob insert") {
    PathSpace space;
    REQUIRE(space.insert("/g/a/x", std::string("creates /g/a")).errors.empty());
    auto value = blockThenWrite(
        space,
        [&] { return space.take<int>("/g/*/y", Block{}); },
        [&] { REQUIRE(space.insert("/g/*/y", 9).nbrValuesInserted == 1); });
    REQUIRE(value.has_value());
    CHECK(*value == 9);
}

TEST_CASE("intermediate glob reads without blocking") {
    PathSpace space;
    REQUIRE(space.insert("/i/b/v", 2).errors.empty());
    REQUIRE(space.insert("/i/a/v", 1).errors.empty());
    REQUIRE(space.insert("/i/c/w", 3).errors.empty());
    REQUIRE(space.insert("/i/d/v", std::string("text")).errors.empty());

    SUBCASE("the lexicographically first match wins") {
        CHECK(space.read<int>("/i/*/v").value_or(0) == 1);
        CHECK(space.take<int>("/i/*/v").value_or(0) == 1);
        CHECK(space.take<int>("/i/*/v").value_or(0) == 2);
    }
    SUBCASE("ranges and nested globs") {
        CHECK(space.read<int>("/i/[b-c]/v").value_or(0) == 2);
        CHECK(space.read<int>("/*/[c]/*").value_or(0) == 3);
    }
    SUBCASE("no match reports NoSuchPath") {
        auto missing = space.read<int>("/i/*/missing");
        REQUIRE_FALSE(missing.has_value());
        CHECK(missing.error().code == Error::Code::NoSuchPath);
    }
    SUBCASE("matches of another type only report InvalidType") {
        auto wrong = space.read<int>("/i/d*/v");
        REQUIRE_FALSE(wrong.has_value());
        CHECK(wrong.error().code == Error::Code::InvalidType);
    }
}

TEST_SUITE_END();
