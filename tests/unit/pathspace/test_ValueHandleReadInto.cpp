#include "pathspace/PathSpaceBase.hpp"

#include "third_party/doctest.h"

#include <pathspace/PathSpace.hpp>
#include "PathSpaceTestHelper.hpp"

using namespace SP;

namespace {
struct ValueHandleReadIntoTag;
using Access = SP::Testing::PrivateAccess<ValueHandleReadIntoTag>;
} // namespace

template <>
struct SP::Testing::PrivateAccess<ValueHandleReadIntoTag> {
    static auto readInto(ValueHandle const& handle, void* destination, InputMetadata const& metadata)
        -> std::optional<Error> {
        return handle.readInto(destination, metadata);
    }
};

TEST_SUITE("pathspace.value_handle") {

TEST_CASE("ValueHandle readInto returns NotSupported when values are disabled") {
    PathSpace space;
    REQUIRE(space.insert("/value", 7).nbrValuesInserted == 1);

    VisitOptions opts;
    opts.includeValues = false;

    bool sawValue = false;
    auto result = space.visit(
        [&](PathEntry const& entry, ValueHandle& handle) {
            if (entry.path != "/value") {
                return VisitControl::Continue;
            }
            sawValue = true;
            int out = 0;
            InputMetadata meta{InputMetadataT<int>{}};
            auto err = Access::readInto(handle, &out, meta);
            REQUIRE(err.has_value());
            CHECK(err->code == Error::Code::NotSupported);
            return VisitControl::Stop;
        },
        opts);
    REQUIRE(result);
    CHECK(sawValue);
}

TEST_CASE("ValueHandle readInto snapshots POD payload when type info is missing") {
    PathSpace space;
    REQUIRE(space.insert("/value", 7).nbrValuesInserted == 1);

    Node* root = PathSpaceTestHelper::root(space);
    REQUIRE(root != nullptr);
    Node* node = root->getChild("value");
    REQUIRE(node != nullptr);
    REQUIRE(node->podPayload);

    VisitOptions opts;
    opts.includeValues = true;

    bool sawValue = false;
    auto result = space.visit(
        [&](PathEntry const& entry, ValueHandle& handle) {
            if (entry.path != "/value") {
                return VisitControl::Continue;
            }
            sawValue = true;
            int out = 0;
            InputMetadata meta{}; // typeInfo intentionally null
            auto err = Access::readInto(handle, &out, meta);
            REQUIRE(err.has_value());
            CHECK(err->code == Error::Code::UnserializableType);
            return VisitControl::Stop;
        },
        opts);
    REQUIRE(result);
    CHECK(sawValue);
}

} // TEST_SUITE
