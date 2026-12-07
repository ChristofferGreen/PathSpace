#include "third_party/doctest.h"
#include <pathspace/PathSpace.hpp>
#include "core/PathSpaceContext.hpp"

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>

using namespace SP;

namespace {

// Wait (without a clock) until a blocking call on the fresh `space` registered as a waiter.
void waitForWaiter(PathSpace& space) {
    auto ctx = space.sharedContext();
    REQUIRE(ctx);
    while (!ctx->hasWaiters()) {
        std::this_thread::yield();
    }
}

} // namespace

TEST_SUITE_BEGIN("pathspace.wait.unified");

TEST_CASE("blocking span pack take wakes when the last missing lane arrives") {
    // Lane "a" is ready, lane "b" is not. The take must wake on the write to "b" alone; it used to
    // wait on one lane at a time and could sit on "a" until the safety re-check.
    PathSpace space;
    REQUIRE(space.insert("/lanes/a", 1).errors.empty());

    std::optional<int> sum;
    std::thread        taker([&] {
        auto res = space.take<"a", "b">("/lanes",
                                        [&](std::span<int> a, std::span<int> b) {
                                            sum = a.front() + b.front();
                                            return true;
                                        },
                                        Out{} & Block{});
        CHECK(res.has_value());
    });
    waitForWaiter(space);
    REQUIRE(space.insert("/lanes/b", 2).errors.empty());
    taker.join();
    REQUIRE(sum.has_value());
    CHECK(*sum == 3);
}

TEST_CASE("blocking span pack take in a nested space wakes on a lane write") {
    PathSpace outer;
    auto      inner    = std::make_unique<PathSpace>();
    auto*     innerRaw = inner.get();
    REQUIRE(outer.insert("/mnt", std::move(inner)).nbrSpacesInserted == 1);
    REQUIRE(innerRaw->insert("/pair/b", 20).errors.empty());

    std::optional<int> sum;
    std::thread        taker([&] {
        auto res = innerRaw->take<"a", "b">("/pair",
                                            [&](std::span<int> a, std::span<int> b) {
                                                sum = a.front() + b.front();
                                                return true;
                                            },
                                            Out{} & Block{});
        CHECK(res.has_value());
    });
    waitForWaiter(outer); // the nested space waits in the outer space's context
    REQUIRE(innerRaw->insert("/pair/a", 10).errors.empty());
    taker.join();
    REQUIRE(sum.has_value());
    CHECK(*sum == 30);
}

TEST_CASE("blocking reads report shutdown through the shared loop") {
    PathSpace          space;
    std::optional<Error> error;
    std::thread        reader([&] {
        auto res = space.read<int>("/never", Block{});
        if (!res) {
            error = res.error();
        }
    });
    waitForWaiter(space);
    space.sharedContext()->shutdown();
    reader.join();
    REQUIRE(error.has_value());
    CHECK(error->code == Error::Code::Timeout);
    REQUIRE(error->message.has_value());
    CHECK(error->message->find("Shutting down while waiting for data at path: /never") != std::string::npos);
}

TEST_SUITE_END();
