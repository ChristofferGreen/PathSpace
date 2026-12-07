#pragma once
#include "PathSpace.hpp"
#include "core/TestAccess.hpp"

#include <optional>
#include <utility>

namespace SP {

struct Permission {
    bool read    = true;
    bool write   = true;
    bool execute = true;
};

struct PathView : public PathSpaceBase {
    template <typename Tag> friend struct ::SP::Testing::PrivateAccess;

    PathView(std::shared_ptr<PathSpaceBase> const& space, std::function<Permission(Iterator const&)> permission, std::string root = "")
        : root(std::move(root)), permission(std::move(permission)), space(space) {}
    auto in(Iterator const& path, InputData const& data) -> InsertReturn override;
    auto out(Iterator const& path, InputMetadata const& inputMetadata, Out const& options, void* obj) -> std::optional<Error> override;
    auto shutdown() -> void override;
    auto notify(std::string const& notificationPath) -> void override;
    auto visit(PathVisitor const& visitor, VisitOptions const& options = {}) -> Expected<void> override;
    // Resolves links in the underlying space and maps the result back into the view; fails with
    // InvalidPermissions when the result lies outside the view's root.
    [[nodiscard]] auto resolveLinks(std::string_view path) const -> Expected<std::string> override;

protected:
    auto getRootNode() -> Node* override;

private:
    struct Followed {
        std::string                fullPath; // path to forward to the underlying space
        std::optional<std::string> viewPath; // set when a link was crossed: the resolved path in view terms
    };
    // Follows links of the underlying space from `fullPath` (already prefixed with the root).
    auto followLinks(std::string const& fullPath) const -> Expected<Followed>;

    std::string                                root;
    std::function<Permission(Iterator const&)> permission;
    std::shared_ptr<PathSpaceBase>             space;
};

namespace testing {
std::string joinCanonicalForTest(std::string const& prefix, std::string const& suffix);
std::optional<std::string> stripPrefixForTest(std::string const& absolute, std::string const& prefix);
} // namespace testing

} // namespace SP
