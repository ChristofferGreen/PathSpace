#include "PathView.hpp"
#include "core/Error.hpp"
#include "path/utils.hpp"

#include <optional>
#include <string>

namespace SP {

namespace {

auto joinCanonical(std::string const& prefix, std::string const& suffix) -> std::string {
    if (prefix.empty() || prefix == "/") {
        return suffix.empty() ? std::string{"/"} : suffix;
    }
    if (suffix.empty() || suffix == "/") {
        return prefix;
    }
    std::string joined = prefix;
    bool prefixHasSlash = !joined.empty() && joined.back() == '/';
    bool suffixHasSlash = !suffix.empty() && suffix.front() == '/';
    if (prefixHasSlash && suffixHasSlash) {
        joined.pop_back();
    } else if (!prefixHasSlash && !suffixHasSlash) {
        joined.push_back('/');
    }
    joined.append(suffix);
    ConcretePathString canonical{joined};
    auto               normalized = canonical.canonicalized();
    if (normalized) {
        return normalized->getPath();
    }
    return joined;
}

} // namespace

auto PathView::followLinks(std::string const& fullPath) const -> Expected<Followed> {
    auto resolved = this->space->resolveLinks(fullPath);
    if (!resolved) {
        return std::unexpected(resolved.error());
    }
    if (*resolved == fullPath) {
        return Followed{.fullPath = fullPath, .viewPath = std::nullopt};
    }
    // The link leads elsewhere: the caller must also be allowed at the place it leads to, and
    // that place must be inside the view.
    auto viewPath = this->root.empty() ? std::optional<std::string>{*resolved} : stripPathPrefix(*resolved, this->root);
    if (!viewPath) {
        return std::unexpected(Error{Error::Code::InvalidPermissions,
                                     "Link resolves outside the view: " + fullPath + " -> " + *resolved});
    }
    return Followed{.fullPath = std::move(*resolved), .viewPath = std::move(viewPath)};
}

auto PathView::resolveLinks(std::string_view path) const -> Expected<std::string> {
    if (!this->space) {
        return std::unexpected(Error{Error::Code::InvalidPermissions, "PathSpace not set"});
    }
    std::string const fullPath = this->root.empty() ? std::string(path) : this->root + "/" + std::string(path);
    auto followed = this->followLinks(fullPath);
    if (!followed) {
        return std::unexpected(followed.error());
    }
    return followed->viewPath ? *followed->viewPath : std::string(path);
}

auto PathView::in(Iterator const& path, InputData const& data) -> InsertReturn {
    if (!this->space)
        return InsertReturn{.errors = {Error{Error::Code::InvalidPermissions, "PathSpace not set"}}};
    // Check write permission for the path
    auto perm = permission(path);
    if (!perm.write) {
        return InsertReturn{.errors = {Error{Error::Code::InvalidPermissions, "Write permission denied for path: " + path.toString()}}};
    }
    // Inserting a callable schedules code to run (immediately, or on the first read for lazy
    // executions), so it also needs execute. Reading an execution's result only needs read.
    if (data.metadata.dataCategory == DataCategory::Execution && !perm.execute) {
        return InsertReturn{.errors = {Error{Error::Code::InvalidPermissions, "Execute permission denied for path: " + path.toString()}}};
    }

    // If we have a root path, prepend it
    Iterator fullPath = root.empty() ? path : Iterator{root + "/" + path.toString()};

    // Symlinks: re-check the permissions where the path really leads.
    auto followed = this->followLinks(fullPath.toString());
    if (!followed) {
        return InsertReturn{.errors = {followed.error()}};
    }
    if (followed->viewPath) {
        auto resolvedPerm = permission(Iterator{*followed->viewPath});
        if (!resolvedPerm.write) {
            return InsertReturn{.errors = {Error{Error::Code::InvalidPermissions,
                                                 "Write permission denied for link target: " + *followed->viewPath}}};
        }
        if (data.metadata.dataCategory == DataCategory::Execution && !resolvedPerm.execute) {
            return InsertReturn{.errors = {Error{Error::Code::InvalidPermissions,
                                                 "Execute permission denied for link target: " + *followed->viewPath}}};
        }
        fullPath = Iterator{followed->fullPath};
    }

    // Forward to base class implementation
    return this->space->in(fullPath, data);
}

auto PathView::out(Iterator const& path, InputMetadata const& inputMetadata, Out const& options, void* obj) -> std::optional<Error> {
    if (!this->space)
        return Error{Error::Code::InvalidPermissions, "PathSpace not set"};
    // Check read permission for the path
    auto perm = permission(path);
    if (!perm.read) {
        return Error{Error::Code::InvalidPermissions, "Read permission denied for path: " + path.toString()};
    }

    // If we have a root path, prepend it
    Iterator fullPath = root.empty() ? path : Iterator{root + "/" + path.toString()};

    // Symlinks: re-check the permissions where the path really leads.
    auto followed = this->followLinks(fullPath.toString());
    if (!followed) {
        return followed.error();
    }
    if (followed->viewPath) {
        if (!permission(Iterator{*followed->viewPath}).read) {
            return Error{Error::Code::InvalidPermissions, "Read permission denied for link target: " + *followed->viewPath};
        }
        fullPath = Iterator{followed->fullPath};
    }

    // Forward to base class implementation
    return this->space->out(fullPath, inputMetadata, options, obj);
}

auto PathView::shutdown() -> void {
    if (!this->space)
        return;
    this->space->shutdown();
}

auto PathView::notify(std::string const& notificationPath) -> void {
    if (!this->space)
        return;
    this->space->notify(notificationPath);
}

auto PathView::visit(PathVisitor const& visitor, VisitOptions const& options) -> Expected<void> {
    if (!this->space) {
        return std::unexpected(Error{Error::Code::InvalidPermissions, "PathSpace not set"});
    }

    VisitOptions mapped = options;
    mapped.root        = joinCanonical(this->root, options.root);

    auto viewVisitor = [&](PathEntry const& upstreamEntry, ValueHandle& handle) -> VisitControl {
        auto viewPath = stripPathPrefix(upstreamEntry.path, this->root);
        if (!viewPath) {
            return VisitControl::SkipChildren;
        }
        Iterator iter{*viewPath};
        auto     perm = permission(iter);
        if (!perm.read) {
            return VisitControl::SkipChildren;
        }
        PathEntry remapped = upstreamEntry;
        remapped.path      = *viewPath;
        return visitor(remapped, handle);
    };

    return this->space->visit(viewVisitor, mapped);
}

auto PathView::getRootNode() -> Node* {
    if (!this->space)
        return nullptr;
    return this->space->getRootNode();
}

namespace testing {
auto joinCanonicalForTest(std::string const& prefix, std::string const& suffix) -> std::string {
    return joinCanonical(prefix, suffix);
}

auto stripPrefixForTest(std::string const& absolute, std::string const& prefix) -> std::optional<std::string> {
    return stripPathPrefix(absolute, prefix);
}
} // namespace testing

} // namespace SP
