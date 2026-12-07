#pragma once
#include "core/Error.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

namespace SP {

/**
 * Symlink table of one PathSpace (see docs/Plan_Symlinks.md).
 *
 * Links live beside the trie, keyed by their canonical absolute path in the owning space. They
 * work like a PathAlias mounted inside the space: a path that crosses a link is rewritten to the
 * link's target before it reaches the trie, so insert/read/take/wait all operate on the target.
 * Nested spaces keep their own table and resolve the part of a path that reaches them.
 *
 * Thread safety: every member may be called concurrently; lookups share a reader lock, changes
 * take it exclusively. No user code runs under the lock.
 */
class LinkTable {
public:
    // Upper bound on the links one resolution may cross (Linux uses 40 for ELOOP as well).
    static constexpr std::size_t MaxHops = 40;

    struct Resolution {
        // Resolved path. Empty when no link was crossed (the input applies unchanged); this keeps
        // operations on spaces without links free of allocations.
        std::string path;
        // Number of links crossed.
        std::size_t hops = 0;
        // Path and absolute target of the last link crossed (empty when hops == 0).
        std::string lastLink;
        std::string lastTarget;
    };

    struct Removed {
        std::string linkPath;
        std::string target;
    };

    LinkTable() = default;
    LinkTable(LinkTable const&)                    = delete;
    auto operator=(LinkTable const&) -> LinkTable& = delete;
    ~LinkTable()                                   = default;

    // True when no link exists; lets hot paths skip resolution without taking the lock.
    [[nodiscard]] auto empty() const noexcept -> bool { return this->count.load(std::memory_order_acquire) == 0; }
    // Bumped by every change; blocked readers compare it to notice that their resolution is stale.
    [[nodiscard]] auto generation() const noexcept -> std::uint64_t {
        return this->generationCounter.load(std::memory_order_acquire);
    }

    // Rewrites `path` through the links it crosses, left to right, until no prefix of it is a
    // link. Scanning stops at the first glob or indexed component: globs never follow links and
    // indexed components lead into nested spaces, which resolve their own links.
    // Errors: LinkLoop (a rewritten path repeats), LinkDepthExceeded (more than MaxHops links).
    [[nodiscard]] auto resolve(std::string_view path) const -> Expected<Resolution>;

    // Same as resolve() for the parent of `path`; the last component is kept as is. Returns the
    // canonical absolute path. Used to place, find and remove links (like POSIX, a link created
    // below a linked directory lands in the directory's target).
    [[nodiscard]] auto resolveParent(std::string_view path) const -> Expected<std::string>;

    // Adds a link at `linkPath` (canonical, absolute, already parent-resolved) to `target`
    // (absolute, or relative to the link's parent; "." and ".." are applied lexically).
    // Returns the absolute target. Errors: InvalidPath (malformed path or target, root link,
    // link already present), LinkLoop (target at or below the link itself).
    auto add(std::string const& linkPath, std::string_view target) -> Expected<std::string>;

    // Removes the link at `linkPath` (canonical, parent-resolved). NotFound when there is none.
    auto remove(std::string const& linkPath) -> Expected<Removed>;

    // Target as given to add(), made absolute. NotFound when `linkPath` is not a link.
    [[nodiscard]] auto target(std::string const& linkPath) const -> Expected<std::string>;

    // Names of the links directly below `canonicalDirectory` (sorted).
    [[nodiscard]] auto childNames(std::string_view canonicalDirectory) const -> std::vector<std::string>;

    // Drops every link.
    auto clear() -> void;

    // Replaces this table with a copy of `other`.
    auto assignFrom(LinkTable const& other) -> void;

    // Validates a link path: absolute, concrete, not the root, no indexed or escaped components.
    // Returns the canonical form.
    [[nodiscard]] static auto canonicalLinkPath(std::string_view linkPath) -> Expected<std::string>;

private:
    using Map = std::map<std::string, std::string, std::less<>>;

    [[nodiscard]] auto resolveLocked(std::string_view path) const -> Expected<Resolution>;
    auto bump() noexcept -> void;

    mutable std::shared_mutex     mutex;
    Map                           links; // link path -> absolute target
    std::atomic<std::size_t>      count{0};
    std::atomic<std::uint64_t>    generationCounter{0};
};

} // namespace SP
