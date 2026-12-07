#include "core/Node.hpp"

#include "third_party/doctest.h"

#include <memory_resource>

using namespace SP;

TEST_SUITE("core.node") {
TEST_CASE("ResourcePtr frees resource objects and adopts heap objects") {
    std::pmr::monotonic_buffer_resource arena;
    {
        auto onArena = makeOnResource<Node>(&arena, &arena);
        CHECK(onArena.get_deleter().resource == &arena);
        CHECK(onArena->memoryResource() == &arena);
    }
    ResourcePtr<Node> adopted = std::make_unique<Node>();
    CHECK(adopted.get_deleter().resource == nullptr);
    adopted.reset();
    ResourcePtr<Node> empty;
    CHECK(empty == nullptr);
}

TEST_CASE("getOrCreateChild registers and returns child") {
    Node node;
    CHECK_FALSE(node.hasChildren());

    Node& child = node.getOrCreateChild("alpha");
    CHECK(node.hasChildren());
    CHECK(node.getChild("alpha") == &child);

    Node const& constNode = node;
    CHECK(constNode.getChild("alpha") == &child);
}

TEST_CASE("Node child management and payload helpers") {
    Node node;
    CHECK(node.isLeaf());
    CHECK_FALSE(node.hasChildren());
    CHECK_FALSE(node.hasData());
    CHECK(node.getChild("missing") == nullptr);

    auto& child = node.getOrCreateChild("alpha");
    CHECK(&child != nullptr);
    CHECK(node.hasChildren());
    CHECK_FALSE(node.isLeaf());
    CHECK(node.getChild("alpha") == &child);

    std::vector<std::string> names;
    node.forEachChild([&](std::string_view name, Node&) { names.emplace_back(name); });
    REQUIRE(names.size() == 1);
    CHECK(names.front() == "alpha");

    CHECK(node.eraseChild("missing") == false);
    CHECK(node.eraseChild("alpha"));
    CHECK_FALSE(node.hasChildren());

    node.data = std::make_unique<NodeData>();
    CHECK(node.hasData());
    node.clearLocal();
    CHECK_FALSE(node.hasData());

    node.podPayload = PodPayload<int>::CreateShared(std::pmr::get_default_resource());
    CHECK(node.hasData());
    node.clearLocal();
    CHECK_FALSE(node.hasData());

    node.getOrCreateChild("beta");
    node.data = std::make_unique<NodeData>();
    CHECK(node.hasChildren());
    CHECK(node.hasData());
    node.clearRecursive();
    CHECK_FALSE(node.hasChildren());
    CHECK_FALSE(node.hasData());
    CHECK(node.isLeaf());
}

TEST_CASE("Node child lookups respect empty names and non-matching keys") {
    Node node;
    auto& child = node.getOrCreateChild("alpha");
    (void)child;

    CHECK(node.getChild("") == nullptr);
    CHECK_FALSE(node.eraseChild(""));
    CHECK(node.getChild("beta") == nullptr);
    CHECK_FALSE(node.eraseChild("beta"));
}
}
