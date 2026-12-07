#include "PathSpace.hpp"
#include "third_party/doctest.h"

#include <chrono>
#include <future>
#include <optional>
#include <stdexcept>
#include <thread>

using namespace SP;

// Contract for executions whose callable threw (docs/AI_Architecture.md, "Task exceptions"):
// read and take report Error::Code::ExecutionFailed, blocking calls return it as soon as the task
// failed, take removes the failed entry and read leaves it in place.
//
// No test waits on the wall clock. Blocking calls use a timeout far beyond any run time; they return
// because the worker's completion notification wakes them. Should a wake-up be lost, the reader hangs
// and the test binary's stall watchdog aborts the case.

namespace {

constexpr auto NoDeadline = std::chrono::hours(1);

auto throwingExecution() -> int {
    throw std::runtime_error("boom");
}

auto isFailure(Expected<int> const& result) -> bool {
    return !result.has_value() && result.error().code == Error::Code::ExecutionFailed;
}

} // namespace

TEST_SUITE("task.failure.execution") {

TEST_CASE("read reports an eager failed execution and leaves it in place") {
    PathSpace space;
    REQUIRE(space.insert("/work", throwingExecution).errors.empty());
    REQUIRE(space.insert("/work", 5).errors.empty());

    // Wakes on the worker's notification once the callable threw.
    CHECK(isFailure(space.read<int>("/work", Block{NoDeadline})));

    // Reads do not change the node: the failure is reported again, blocking or not.
    CHECK(isFailure(space.read<int>("/work")));
    CHECK(isFailure(space.read<int>("/work", Block{NoDeadline})));

    // A take reports the failure and removes the failed entry; the value behind it is reachable.
    CHECK(isFailure(space.take<int>("/work")));
    auto behind = space.take<int>("/work");
    REQUIRE(behind.has_value());
    CHECK(*behind == 5);
}

TEST_CASE("a blocking take consumes an eager failed execution") {
    PathSpace space;
    REQUIRE(space.insert("/work", throwingExecution).errors.empty());
    REQUIRE(space.insert("/work", 7).errors.empty());

    CHECK(isFailure(space.take<int>("/work", Block{NoDeadline})));

    auto behind = space.read<int>("/work");
    REQUIRE(behind.has_value());
    CHECK(*behind == 7);
}

TEST_CASE("a lazy failed execution is reported to read and take") {
    PathSpace space;
    REQUIRE(space.insert("/work", throwingExecution, In{.executionCategory = ExecutionCategory::Lazy}).errors.empty());
    REQUIRE(space.insert("/work", 9).errors.empty());

    // The first read starts the task; it is either still running or already failed.
    auto first = space.read<int>("/work");
    REQUIRE_FALSE(first.has_value());
    bool const runningOrFailed = first.error().code == Error::Code::UnknownError
                                 || first.error().code == Error::Code::ExecutionFailed;
    CHECK(runningOrFailed);

    CHECK(isFailure(space.read<int>("/work", Block{NoDeadline})));
    CHECK(isFailure(space.read<int>("/work")));

    CHECK(isFailure(space.take<int>("/work")));
    auto behind = space.take<int>("/work");
    REQUIRE(behind.has_value());
    CHECK(*behind == 9);
}

TEST_CASE("a blocking take starts a lazy execution and reports its failure") {
    PathSpace space;
    REQUIRE(space.insert("/work", throwingExecution, In{.executionCategory = ExecutionCategory::Lazy}).errors.empty());

    CHECK(isFailure(space.take<int>("/work", Block{NoDeadline})));
    // The failed entry was the only one; it is gone.
    CHECK_FALSE(space.read<int>("/work").has_value());
    CHECK_FALSE(isFailure(space.read<int>("/work")));
}

TEST_CASE("a reader blocked on a running execution wakes when it fails") {
    PathSpace          space;
    std::promise<void> release;
    auto               gate = release.get_future().share();
    REQUIRE(space.insert("/work",
                         [gate]() -> int {
                             gate.wait();
                             throw std::runtime_error("boom");
                         })
                .errors.empty());
    REQUIRE(space.insert("/work", 11).errors.empty());

    std::optional<Expected<int>> blockedResult;
    std::thread reader([&] { blockedResult = space.take<int>("/work", Block{NoDeadline}); });

    // The task cannot finish before the gate opens, so the reader ends up registered as a waiter.
    auto context = space.sharedContext();
    REQUIRE(context);
    while (!context->hasWaiters()) {
        std::this_thread::yield();
    }
    release.set_value();
    reader.join();

    REQUIRE(blockedResult.has_value());
    CHECK(isFailure(*blockedResult));
    auto behind = space.take<int>("/work");
    REQUIRE(behind.has_value());
    CHECK(*behind == 11);
}

TEST_CASE("a glob take reports a failed execution and consumes it") {
    PathSpace space;
    REQUIRE(space.insert("/jobs/a", throwingExecution).errors.empty());
    REQUIRE(space.insert("/jobs/b", 3).errors.empty());
    REQUIRE(isFailure(space.read<int>("/jobs/a", Block{NoDeadline})));

    // The children are tried in name order; the failure in "a" is reported, not skipped.
    CHECK(isFailure(space.read<int>("/jobs/*")));
    CHECK(isFailure(space.take<int>("/jobs/*")));

    auto next = space.take<int>("/jobs/*");
    REQUIRE(next.has_value());
    CHECK(*next == 3);
}

}
