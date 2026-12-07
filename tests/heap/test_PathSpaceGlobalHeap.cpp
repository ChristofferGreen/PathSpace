// Which allocations a space makes outside its memory resource. The space is built on a counting
// resource backed by malloc, so every remaining operator new call on this thread is an allocation
// that bypassed the resource. The list of expected ones is in docs/AI_Allocators.md.
#include "GlobalHeapCounter.hpp"

#include "CountingMemoryResource.hpp"
#include "PathSpace.hpp"
#include "third_party/doctest.h"

#include <memory>
#include <optional>
#include <string>

using SP::PathSpace;
using SP::testing::CountingMemoryResource;
using SP::testing::GlobalHeapScope;
using SP::testing::mallocResource;

namespace {

struct Point {
    int    x = 0;
    double y = 0.0;
};

// A first operation on this thread grows its thread-local in-flight stack once; take that
// allocation before measuring.
void warmUpThread(PathSpace& space) {
    REQUIRE(space.insert("/warmup", 1).errors.empty());
    REQUIRE(space.take<int>("/warmup").has_value());
}

} // namespace

TEST_SUITE_BEGIN("pathspace.allocator.global_heap");

TEST_CASE("inserting, reading and taking values allocates only from the space's resource") {
    CountingMemoryResource counting{mallocResource()};
    {
        PathSpace space{counting};
        warmUpThread(space);
        std::string const shortText = "ab"; // fits the small-string buffer: reading it back allocates nothing
        auto const        before    = counting.allocations();

        GlobalHeapScope scope;
        // New paths: nodes, map entries, POD lanes and generic payloads.
        REQUIRE(space.insert("/a/b/c", 1).errors.empty());
        REQUIRE(space.insert("/a/b/d", Point{2, 3.0}).errors.empty());
        REQUIRE(space.insert("/a/text", shortText).errors.empty());
        // Existing paths.
        for (int i = 0; i < 100; ++i) {
            REQUIRE(space.insert("/a/b/c", i).errors.empty());
            REQUIRE(space.insert("/a/text", shortText).errors.empty());
        }
        CHECK(space.read<int>("/a/b/c").value() == 1);
        CHECK(space.read<Point>("/a/b/d").value().x == 2);
        CHECK(space.read<std::string>("/a/text").value() == shortText);
        CHECK(space.take<int>("/a/b/c").value() == 1);
        CHECK(space.take<Point>("/a/b/d").value().y == 3.0);
        CHECK(space.take<std::string>("/a/text").value() == shortText);

        CHECK(scope.allocations() == 0);
        CHECK(counting.allocations() > before);
    }
    CHECK(counting.liveAllocations() == 0);
}

TEST_CASE("constructing a space allocates its shared runtime state from the global heap") {
    CountingMemoryResource counting{mallocResource()};
    { PathSpace warm{counting}; } // creates the process-wide TaskPool first

    std::optional<PathSpace> space;
    GlobalHeapScope          scope;
    space.emplace(counting);
    // Liveness flag, context, its wait registry and its waker: shared with nested spaces, handles
    // and tasks that can outlive the space, so they stay off the space's resource.
    CHECK(scope.allocations() <= 4);
    CHECK(counting.allocations() == 0); // an empty tree allocates nothing
}

TEST_CASE("upgrading a POD lane to generic storage makes a bounded number of global allocations") {
    CountingMemoryResource counting{mallocResource()};
    {
        PathSpace space{counting};
        warmUpThread(space);
        REQUIRE(space.insert("/mixed", 1).errors.empty());

        GlobalHeapScope scope;
        REQUIRE(space.insert("/mixed", 2.5).errors.empty()); // a second type moves the lane to NodeData
        // The internal "upgraded" notice carries a message string; the staging buffer for the
        // moved elements is on the resource.
        CHECK(scope.allocations() <= 1);
        CHECK(space.take<int>("/mixed").value() == 1);
        CHECK(space.take<double>("/mixed").value() == 2.5);
    }
    CHECK(counting.liveAllocations() == 0);
}

TEST_CASE("operations forwarded into a nested space build the forwarded path on the global heap") {
    CountingMemoryResource counting{mallocResource()};
    {
        PathSpace space{counting};
        warmUpThread(space);
        REQUIRE(space.insert("/mount", std::make_unique<PathSpace>(counting)).errors.empty());
        REQUIRE(space.insert("/mount/value", 1).errors.empty()); // warms the nesting depth of the in-flight stack

        GlobalHeapScope scope;
        REQUIRE(space.insert("/mount/value", 2).errors.empty());
        CHECK(space.take<int>("/mount/value").value() == 1);
        // One path string per call into the nested space (insert and take); nothing per value.
        CHECK(scope.allocations() <= 4);
    }
    CHECK(counting.liveAllocations() == 0);
}

TEST_SUITE_END();
