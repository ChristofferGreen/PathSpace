// Allocation failure inside insert/read/take: the operation reports Error::Code::OutOfMemory and
// the space keeps the state it had before the failing step. Each case sweeps the failure point over
// every allocation the operation makes (fail at the 1st, 2nd, ... allocation) until the operation
// gets through without failing.
#include "FailingMemoryResource.hpp"
#include "PathSpaceNestingTestSupport.hpp"

#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using SP::testing::FailingMemoryResource;

namespace {

auto hasOutOfMemory(InsertReturn const& ret) -> bool {
    for (auto const& error : ret.errors) {
        if (error.code == Error::Code::OutOfMemory) {
            return true;
        }
    }
    return false;
}

auto isMissing(Error::Code code) -> bool {
    return code == Error::Code::NoSuchPath || code == Error::Code::NoObjectFound;
}

// Runs `setup` on a fresh space, then `operation` with the resource failing after `allowed`
// allocations, for allowed = 0, 1, 2, ... until the operation no longer hits a failure. `check`
// gets whether this round failed and verifies the space; every round ends by destroying the space
// and requiring that the resource got everything back.
void sweepFailurePoints(std::function<void(PathSpace&)> const&                          setup,
                        std::function<void(PathSpace&, FailingMemoryResource&, bool&)> const& operation,
                        std::function<void(PathSpace&, bool failed)> const&                   check) {
    constexpr std::size_t MaxRounds = 200; // every case here finishes well before this
    bool                  completed = false;
    for (std::size_t allowed = 0; allowed < MaxRounds && !completed; ++allowed) {
        CAPTURE(allowed);
        FailingMemoryResource resource;
        {
            PathSpace space{resource};
            setup(space);
            auto const failuresBefore = resource.failures();
            resource.failAfter(allowed);
            bool reportedOutOfMemory = false;
            operation(space, resource, reportedOutOfMemory);
            resource.disarm();
            bool const failed = resource.failures() > failuresBefore;
            CHECK(failed == reportedOutOfMemory);
            check(space, failed);
            completed = !failed;
        }
        CHECK(resource.liveAllocations() == 0);
    }
    CHECK(completed);
}

} // namespace

TEST_SUITE_BEGIN("pathspace.allocator.failure");

TEST_CASE("a failed insert on a new path inserts nothing and the space stays usable") {
    sweepFailurePoints(
        [](PathSpace&) {},
        [](PathSpace& space, FailingMemoryResource&, bool& oom) {
            oom = hasOutOfMemory(space.insert("/a/b/c/d", 7));
        },
        [](PathSpace& space, bool failed) {
            auto value = space.read<int>("/a/b/c/d");
            if (failed) {
                REQUIRE_FALSE(value.has_value());
                CHECK(isMissing(value.error().code));
                REQUIRE(space.insert("/a/b/c/d", 8).errors.empty());
                CHECK(space.take<int>("/a/b/c/d").value() == 8);
            } else {
                CHECK(value.value() == 7);
            }
        });
}

TEST_CASE("a failed generic insert keeps the values already queued at the node") {
    sweepFailurePoints(
        [](PathSpace& space) {
            REQUIRE(space.insert("/g", std::string("first")).errors.empty());
            REQUIRE(space.insert("/g", std::string("second")).errors.empty());
        },
        [](PathSpace& space, FailingMemoryResource&, bool& oom) {
            oom = hasOutOfMemory(space.insert("/g", std::string(300, 'x'))); // grows the byte buffer
        },
        [](PathSpace& space, bool failed) {
            CHECK(space.take<std::string>("/g").value() == "first");
            CHECK(space.take<std::string>("/g").value() == "second");
            auto third = space.take<std::string>("/g");
            if (failed) {
                CHECK_FALSE(third.has_value());
            } else {
                CHECK(third.value() == std::string(300, 'x'));
            }
        });
}

TEST_CASE("a failed insert that grows a POD lane keeps the lane intact") {
    static constexpr int Existing = 1024; // fills the lane's first buffer
    sweepFailurePoints(
        [](PathSpace& space) {
            for (int i = 0; i < Existing; ++i) {
                REQUIRE(space.insert("/lane", i).errors.empty());
            }
        },
        [](PathSpace& space, FailingMemoryResource&, bool& oom) {
            oom = hasOutOfMemory(space.insert("/lane", Existing));
        },
        [](PathSpace& space, bool failed) {
            for (int i = 0; i < Existing; ++i) {
                REQUIRE(space.take<int>("/lane").value() == i);
            }
            CHECK(space.take<int>("/lane").has_value() == !failed);
            REQUIRE(space.insert("/lane", 5).errors.empty());
            CHECK(space.take<int>("/lane").value() == 5);
        });
}

TEST_CASE("a failed upgrade of a POD lane to generic storage keeps every value in order") {
    sweepFailurePoints(
        [](PathSpace& space) {
            for (int i = 0; i < 5; ++i) {
                REQUIRE(space.insert("/mixed", i).errors.empty());
            }
        },
        [](PathSpace& space, FailingMemoryResource&, bool& oom) {
            oom = hasOutOfMemory(space.insert("/mixed", 2.5)); // a second type moves the lane
        },
        [](PathSpace& space, bool failed) {
            for (int i = 0; i < 5; ++i) {
                REQUIRE(space.take<int>("/mixed").value() == i);
            }
            auto tail = space.take<double>("/mixed");
            CHECK(tail.has_value() == !failed);
            REQUIRE(space.insert("/mixed", 9).errors.empty());
            CHECK(space.take<int>("/mixed").value() == 9);
        });
}

TEST_CASE("a failed execution insert queues no execution") {
    sweepFailurePoints(
        [](PathSpace& space) { REQUIRE(space.insert("/exec", 1).errors.empty()); },
        [](PathSpace& space, FailingMemoryResource&, bool& oom) {
            oom = hasOutOfMemory(space.insert("/exec", [] { return 7; }));
        },
        [](PathSpace& space, bool failed) {
            CHECK(space.take<int>("/exec").value() == 1);
            if (failed) {
                auto next = space.take<int>("/exec");
                REQUIRE_FALSE(next.has_value());
                CHECK(isMissing(next.error().code));
            } else {
                CHECK(space.take<int>("/exec", Block{}).value() == 7);
            }
        });
}

TEST_CASE("a failed nested-space insert leaves the space with the caller") {
    std::unique_ptr<PathSpace> keep;
    sweepFailurePoints(
        [](PathSpace&) {},
        [&](PathSpace& space, FailingMemoryResource&, bool& oom) {
            auto nested = std::make_unique<PathSpace>();
            REQUIRE(nested->insert("/inner", 3).errors.empty());
            auto ret = space.insert("/mount", std::move(nested));
            oom      = hasOutOfMemory(ret);
            if (oom) {
                CHECK(nested != nullptr); // not consumed
                CHECK(nested->read<int>("/inner").value() == 3);
            }
        },
        [](PathSpace& space, bool failed) {
            auto value = space.read<int>("/mount/inner");
            CHECK(value.has_value() == !failed);
        });
}

TEST_CASE("a failed pack insert publishes nothing and leaves no lane blocked") {
    sweepFailurePoints(
        [](PathSpace& space) { REQUIRE(space.insert("/p/a", 1).errors.empty()); },
        [](PathSpace& space, FailingMemoryResource&, bool& oom) {
            oom = hasOutOfMemory(space.insert<"/p/a", "/p/b", "/p/c">(10, 20, 30));
        },
        [](PathSpace& space, bool failed) {
            CHECK(space.take<int>("/p/a").value() == 1);
            CHECK(space.take<int>("/p/a").has_value() == !failed);
            CHECK(space.take<int>("/p/b").has_value() == !failed);
            CHECK(space.take<int>("/p/c").has_value() == !failed);
            // An unpublished reservation would make these pushes spin (caught by the CPU watchdog).
            REQUIRE(space.insert("/p/a", 2).errors.empty());
            REQUIRE(space.insert<"/p/a", "/p/b">(3, 4).errors.empty());
            CHECK(space.take<int>("/p/a").value() == 2);
            CHECK(space.take<int>("/p/a").value() == 3);
            CHECK(space.take<int>("/p/b").value() == 4);
        });
}

TEST_CASE("reads and takes do not allocate from the resource and are unaffected") {
    FailingMemoryResource resource;
    {
        PathSpace space{resource};
        REQUIRE(space.insert("/r", 1).errors.empty());
        REQUIRE(space.insert("/r", 2).errors.empty());
        REQUIRE(space.insert("/s", std::string("text")).errors.empty());
        resource.failAfter(0);
        CHECK(space.read<int>("/r").value() == 1);
        CHECK(space.take<int>("/r").value() == 1);
        CHECK(space.take<std::string>("/s").value() == "text");
        auto missing = space.read<int>("/nothing");
        REQUIRE_FALSE(missing.has_value());
        CHECK(isMissing(missing.error().code));
        CHECK(resource.failures() == 0);
        resource.disarm();
    }
    CHECK(resource.liveAllocations() == 0);
}

TEST_CASE("only std::bad_alloc is translated; other exceptions from the resource propagate") {
    struct ThrowingResource final : std::pmr::memory_resource {
        auto do_allocate(std::size_t, std::size_t) -> void* override { throw std::runtime_error("resource bug"); }
        auto do_deallocate(void*, std::size_t, std::size_t) -> void override {}
        auto do_is_equal(std::pmr::memory_resource const& other) const noexcept -> bool override { return this == &other; }
    } throwing;
    PathSpace space{throwing};
    CHECK_THROWS_AS(space.insert("/x", 1), std::runtime_error);
    auto value = space.read<int>("/x");
    REQUIRE_FALSE(value.has_value());
    CHECK(isMissing(value.error().code));
}

TEST_SUITE_END();
