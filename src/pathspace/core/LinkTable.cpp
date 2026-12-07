#include "core/LinkTable.hpp"
#include "path/utils.hpp"
#include "path/validation.hpp"

#include <algorithm>
#include <mutex>
#include <utility>

namespace SP {

namespace {

auto splitComponents(std::string_view path) -> std::vector<std::string_view> {
    std::vector<std::string_view> components;
    std::size_t                   pos = 0;
    while (pos < path.size()) {
        while (pos < path.size() && path[pos] == '/') {
            ++pos;
        }
        auto const end = std::min(path.find('/', pos), path.size());
        if (end > pos) {
            components.push_back(path.substr(pos, end - pos));
        }
        pos = end;
    }
    return components;
}

template <typename Components>
auto joinComponents(Components const& components) -> std::string {
    if (components.empty()) {
        return "/";
    }
    std::string result;
    for (auto const& component : components) {
        result.push_back('/');
        result.append(component);
    }
    return result;
}

// Characters that end link scanning: globs never follow links, and indexed or escaped
// components cannot name a link (see canonicalLinkPath).
auto stopsScan(std::string_view component) -> bool {
    return component.find_first_of("*?[]\\") != std::string_view::npos;
}

auto isPlainName(std::string_view component) -> bool {
    return !component.empty() && component != "." && component != ".." && !stopsScan(component);
}

// Target components may also address a nested space by index ("mount[1]").
auto isTargetComponent(std::string_view component) -> bool {
    if (isPlainName(component)) {
        return true;
    }
    if (component.find_first_of("*?\\") != std::string_view::npos) {
        return false;
    }
    auto const parsed = parse_indexed_component(component);
    return !parsed.malformed && parsed.index.has_value() && isPlainName(parsed.base);
}

} // namespace

auto LinkTable::canonicalLinkPath(std::string_view linkPath) -> Expected<std::string> {
    if (linkPath.empty() || linkPath.front() != '/') {
        return std::unexpected(Error{Error::Code::InvalidPath, "Link path must be absolute: " + std::string(linkPath)});
    }
    auto const components = splitComponents(linkPath);
    if (components.empty()) {
        return std::unexpected(Error{Error::Code::InvalidPath, "The root cannot be a link"});
    }
    for (auto const component : components) {
        if (!isPlainName(component)) {
            return std::unexpected(Error{Error::Code::InvalidPath,
                                         "Link path components must be plain names: " + std::string(linkPath)});
        }
    }
    return joinComponents(components);
}

auto LinkTable::resolve(std::string_view path) const -> Expected<Resolution> {
    if (this->empty()) {
        return Resolution{};
    }
    std::shared_lock lock(this->mutex);
    return this->resolveLocked(path);
}

auto LinkTable::resolveLocked(std::string_view path) const -> Expected<Resolution> {
    Resolution resolution{};
    if (this->links.empty()) {
        return resolution;
    }
    std::string current = joinComponents(splitComponents(path));
    // Every path produced so far. Rewriting is deterministic, so a repeat means a cycle.
    std::vector<std::string> seen{current};
    while (true) {
        bool        rewritten = false;
        std::size_t pos       = 0;
        while (pos < current.size()) {
            auto const start = pos + 1;
            auto const end   = std::min(current.find('/', start), current.size());
            auto const name  = std::string_view{current}.substr(start, end - start);
            if (name.empty() || stopsScan(name)) {
                break;
            }
            auto const it = this->links.find(std::string_view{current}.substr(0, end));
            if (it != this->links.end()) {
                if (resolution.hops == MaxHops) {
                    return std::unexpected(Error{Error::Code::LinkDepthExceeded,
                                                 "More than " + std::to_string(MaxHops) + " links crossed resolving "
                                                     + std::string(path)});
                }
                std::string next = it->second == "/" ? std::string{} : it->second;
                next.append(current, end);
                if (next.empty()) {
                    next = "/";
                }
                resolution.hops += 1;
                resolution.lastLink   = it->first;
                resolution.lastTarget = it->second;
                if (std::find(seen.begin(), seen.end(), next) != seen.end()) {
                    return std::unexpected(Error{Error::Code::LinkLoop,
                                                 "Link loop at " + it->first + " resolving " + std::string(path)});
                }
                seen.push_back(next);
                current   = std::move(next);
                rewritten = true;
                break;
            }
            pos = end;
        }
        if (!rewritten) {
            break;
        }
    }
    if (resolution.hops > 0) {
        resolution.path = std::move(current);
    }
    return resolution;
}

auto LinkTable::resolveParent(std::string_view path) const -> Expected<std::string> {
    auto components = splitComponents(path);
    if (components.empty()) {
        return std::string{"/"};
    }
    auto const last = components.back();
    components.pop_back();
    auto parent = joinComponents(components);
    if (!this->empty()) {
        std::shared_lock lock(this->mutex);
        auto resolved = this->resolveLocked(parent);
        if (!resolved) {
            return std::unexpected(resolved.error());
        }
        if (resolved->hops > 0) {
            parent = std::move(resolved->path);
        }
    }
    std::string result = parent == "/" ? std::string{} : std::move(parent);
    result.push_back('/');
    result.append(last);
    return result;
}

auto LinkTable::add(std::string const& linkPath, std::string_view target) -> Expected<std::string> {
    if (target.empty()) {
        return std::unexpected(Error{Error::Code::InvalidPath, "Link target must not be empty"});
    }
    std::vector<std::string_view> absolute;
    if (target.front() != '/') {
        absolute = splitComponents(linkPath);
        absolute.pop_back(); // relative to the link's parent
    }
    for (auto const component : splitComponents(target)) {
        if (component == ".") {
            continue;
        }
        if (component == "..") {
            if (absolute.empty()) {
                return std::unexpected(Error{Error::Code::InvalidPath,
                                             "Link target climbs above the root: " + std::string(target)});
            }
            absolute.pop_back();
            continue;
        }
        if (!isTargetComponent(component)) {
            return std::unexpected(Error{Error::Code::InvalidPath,
                                         "Link target must be a concrete path: " + std::string(target)});
        }
        absolute.push_back(component);
    }
    auto resolvedTarget = joinComponents(absolute);
    if (resolvedTarget != "/" && validate_path_impl(resolvedTarget).code != ValidationError::Code::None) {
        return std::unexpected(Error{Error::Code::InvalidPath, "Invalid link target: " + std::string(target)});
    }
    if (isPathPrefix(linkPath, resolvedTarget)) {
        return std::unexpected(Error{Error::Code::LinkLoop,
                                     "Link target " + resolvedTarget + " is the link itself or below it"});
    }

    std::unique_lock lock(this->mutex);
    auto [it, inserted] = this->links.try_emplace(linkPath, resolvedTarget);
    if (!inserted) {
        return std::unexpected(Error{Error::Code::InvalidPath, "Link already exists: " + linkPath});
    }
    this->count.store(this->links.size(), std::memory_order_release);
    this->bump();
    return resolvedTarget;
}

auto LinkTable::remove(std::string const& linkPath) -> Expected<Removed> {
    std::unique_lock lock(this->mutex);
    auto it = this->links.find(linkPath);
    if (it == this->links.end()) {
        return std::unexpected(Error{Error::Code::NotFound, "Not a link: " + linkPath});
    }
    Removed removed{.linkPath = it->first, .target = std::move(it->second)};
    this->links.erase(it);
    this->count.store(this->links.size(), std::memory_order_release);
    this->bump();
    return removed;
}

auto LinkTable::target(std::string const& linkPath) const -> Expected<std::string> {
    std::shared_lock lock(this->mutex);
    auto it = this->links.find(linkPath);
    if (it == this->links.end()) {
        return std::unexpected(Error{Error::Code::NotFound, "Not a link: " + linkPath});
    }
    return it->second;
}

auto LinkTable::childNames(std::string_view canonicalDirectory) const -> std::vector<std::string> {
    std::vector<std::string> names;
    if (this->empty()) {
        return names;
    }
    std::string prefix{canonicalDirectory};
    if (prefix.empty() || prefix.back() != '/') {
        prefix.push_back('/');
    }
    std::shared_lock lock(this->mutex);
    for (auto it = this->links.lower_bound(prefix); it != this->links.end(); ++it) {
        std::string_view const key = it->first;
        if (!key.starts_with(prefix)) {
            break;
        }
        auto const rest = key.substr(prefix.size());
        if (!rest.empty() && rest.find('/') == std::string_view::npos) {
            names.emplace_back(rest);
        }
    }
    return names;
}

auto LinkTable::clear() -> void {
    std::unique_lock lock(this->mutex);
    if (this->links.empty()) {
        return;
    }
    this->links.clear();
    this->count.store(0, std::memory_order_release);
    this->bump();
}

auto LinkTable::assignFrom(LinkTable const& other) -> void {
    if (this == &other) {
        return;
    }
    Map copy;
    {
        std::shared_lock lock(other.mutex);
        copy = other.links;
    }
    std::unique_lock lock(this->mutex);
    this->links = std::move(copy);
    this->count.store(this->links.size(), std::memory_order_release);
    this->bump();
}

auto LinkTable::bump() noexcept -> void {
    this->generationCounter.fetch_add(1, std::memory_order_acq_rel);
}

} // namespace SP
