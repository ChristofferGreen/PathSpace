#include "type/TypeMetadataRegistry.hpp"

#include "third_party/doctest.h"

#include <typeindex>

using namespace SP;

namespace {
struct TypeMetadataRegistryPrivatesTag;
using Access = SP::Testing::PrivateAccess<TypeMetadataRegistryPrivatesTag>;
} // namespace

template <>
struct SP::Testing::PrivateAccess<TypeMetadataRegistryPrivatesTag> {
    static auto makeView(TypeMetadataRegistry::Entry const* entry) -> std::optional<TypeMetadataView> {
        return TypeMetadataRegistry::make_view(entry);
    }

    static auto registerEntry(TypeMetadataRegistry& registry,
                              std::type_index       typeIndex,
                              std::string           name,
                              InputMetadata const&  metadata,
                              TypeOperations const& operations) -> bool {
        return registry.registerEntry(typeIndex, std::move(name), metadata, operations);
    }
};

TEST_SUITE("type.type_metadata.privates") {
TEST_CASE("make_view returns nullopt for missing entry") {
    CHECK_FALSE(Access::makeView(nullptr).has_value());
}

TEST_CASE("registerEntry rejects missing metadata or empty names") {
    TypeMetadataRegistry registry;
    InputMetadata        missingMeta{}; // typeInfo == nullptr
    TypeOperations       ops{};

    CHECK_FALSE(Access::registerEntry(registry, std::type_index(typeid(int)),
                                       "int",
                                       missingMeta,
                                       ops));

    InputMetadata validMeta{InputMetadataT<int>{}};
    CHECK_FALSE(Access::registerEntry(registry, std::type_index(typeid(int)),
                                       "",
                                       validMeta,
                                       ops));
}

TEST_CASE("registerEntry rejects duplicate names and types") {
    TypeMetadataRegistry registry;
    TypeOperations       ops{};

    InputMetadata intMeta{InputMetadataT<int>{}};
    CHECK(Access::registerEntry(registry, std::type_index(typeid(int)),
                                 "int_type",
                                 intMeta,
                                 ops));

    InputMetadata doubleMeta{InputMetadataT<double>{}};
    CHECK_FALSE(Access::registerEntry(registry, std::type_index(typeid(double)),
                                       "int_type",
                                       doubleMeta,
                                       ops));

    CHECK_FALSE(Access::registerEntry(registry, std::type_index(typeid(int)),
                                       "int_type_alt",
                                       intMeta,
                                       ops));
}

}
