#include "third_party/doctest.h"
#include <pathspace/PathSpace.hpp>
#include <pathspace/history/UndoableSpace.hpp>
#include <pathspace/layer/PathView.hpp>
#include "core/PathSpaceContext.hpp"
#include "path/ConcretePath.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace SP;
using namespace std::chrono_literals;

namespace {

// Long enough for any machine; the CPU watchdog in test_main.cpp catches real hangs.
constexpr auto MustSucceed = 60s;

// Waits (without a clock) until some call on `space` is registered as a waiter, so the write that
// follows reaches it through a notification rather than its first attempt. The space must be
// fresh: the registry keeps entries until clear().
void waitForWaiter(PathSpace& space) {
    auto ctx = space.sharedContext();
    REQUIRE(ctx);
    while (!ctx->hasWaiters()) {
        std::this_thread::yield();
    }
}

auto contains(std::vector<std::string> const& names, std::string const& name) -> bool {
    return std::find(names.begin(), names.end(), name) != names.end();
}

} // namespace

TEST_SUITE_BEGIN("core.symlink.basic");

TEST_CASE("insert, read and take through a link act on the target") {
    PathSpace space;
    REQUIRE(space.insert("/data/value", 1).errors.empty());
    REQUIRE(space.link("/alias", "/data").has_value());

    CHECK(space.read<int>("/alias/value").value_or(0) == 1);
    REQUIRE(space.insert("/alias/value", 2).errors.empty());
    CHECK(space.take<int>("/data/value").value_or(0) == 1);
    CHECK(space.take<int>("/alias/value").value_or(0) == 2);
    CHECK_FALSE(space.read<int>("/data/value").has_value());

    // The link path itself is not a node: nothing was written under /alias.
    CHECK_FALSE(contains(space.read<Children>("/data").value().names, "alias"));
}

TEST_CASE("a link to a leaf reads the leaf's values") {
    PathSpace space;
    REQUIRE(space.insert("/sensors/temp", 21).errors.empty());
    REQUIRE(space.link("/current", "/sensors/temp").has_value());
    CHECK(space.read<int>("/current").value_or(0) == 21);
    CHECK(space.readLink("/current").value_or("") == "/sensors/temp");
    CHECK(space.resolveLinks("/current").value_or("") == "/sensors/temp");
    CHECK(space.resolveLinks("/sensors/temp").value_or("") == "/sensors/temp");
}

TEST_CASE("relative targets resolve against the link's parent") {
    PathSpace space;
    REQUIRE(space.insert("/app/state/count", 3).errors.empty());
    REQUIRE(space.insert("/shared/config", 9).errors.empty());

    REQUIRE(space.link("/app/current", "state").has_value());
    REQUIRE(space.link("/app/config", "../shared/./config").has_value());
    CHECK(space.readLink("/app/current").value_or("") == "/app/state");
    CHECK(space.readLink("/app/config").value_or("") == "/shared/config");
    CHECK(space.read<int>("/app/current/count").value_or(0) == 3);
    CHECK(space.read<int>("/app/config").value_or(0) == 9);

    auto climbs = space.link("/app/bad", "../../../x");
    REQUIRE_FALSE(climbs.has_value());
    CHECK(climbs.error().code == Error::Code::InvalidPath);
}

TEST_CASE("chains of links are followed and a link to the root works") {
    PathSpace space;
    REQUIRE(space.insert("/a/b/c", 7).errors.empty());
    REQUIRE(space.link("/one", "/two").has_value());
    REQUIRE(space.link("/two", "/a/b").has_value());
    CHECK(space.read<int>("/one/c").value_or(0) == 7);
    CHECK(space.resolveLinks("/one/c").value_or("") == "/a/b/c");

    REQUIRE(space.link("/top", "/").has_value());
    CHECK(space.read<int>("/top/a/b/c").value_or(0) == 7);
    // Revisits /top on the way but terminates: /top/top/a/b/c -> /top/a/b/c -> /a/b/c.
    CHECK(space.read<int>("/top/top/a/b/c").value_or(0) == 7);
}

TEST_CASE("a link created below a linked directory lands in the directory's target") {
    PathSpace space;
    REQUIRE(space.insert("/real/x", 1).errors.empty());
    REQUIRE(space.link("/dir", "/real").has_value());
    REQUIRE(space.link("/dir/y", "/real/x").has_value());

    CHECK(space.readLink("/real/y").value_or("") == "/real/x");
    CHECK(space.readLink("/dir/y").value_or("") == "/real/x");
    CHECK(space.read<int>("/real/y").value_or(0) == 1);
    REQUIRE(space.unlink("/dir/y").has_value());
    CHECK(space.readLink("/real/y").error().code == Error::Code::NotFound);
}

TEST_CASE("listing children shows links and lists through them") {
    PathSpace space;
    REQUIRE(space.insert("/data/a", 1).errors.empty());
    REQUIRE(space.insert("/data/b", 2).errors.empty());
    REQUIRE(space.link("/view", "/data").has_value());
    REQUIRE(space.link("/data/c", "/elsewhere").has_value()); // dangling links are listed too

    auto root = space.read<Children>("/");
    REQUIRE(root.has_value());
    CHECK(contains(root->names, "data"));
    CHECK(contains(root->names, "view"));

    auto through = space.read<Children>("/view");
    REQUIRE(through.has_value());
    CHECK(through->names == std::vector<std::string>{"a", "b", "c"});
}

TEST_CASE("globs after a link follow it, globs over the link name do not") {
    PathSpace space;
    REQUIRE(space.insert("/target/v", 5).errors.empty());
    REQUIRE(space.link("/m", "/target").has_value());

    CHECK(space.read<int>("/m/*").value_or(0) == 5);
    auto overLink = space.read<int>("/[m]/v");
    REQUIRE_FALSE(overLink.has_value());
    CHECK(overLink.error().code == Error::Code::NoSuchPath);

    // A glob insert through the link reaches the target's matching children.
    REQUIRE(space.insert("/m/[uv]", 6).errors.empty());
    CHECK(space.take<int>("/target/v").value_or(0) == 5);
    CHECK(space.take<int>("/target/v").value_or(0) == 6);
}

TEST_CASE("executions inserted through a link run at the target") {
    PathSpace space;
    REQUIRE(space.link("/jobs", "/work").has_value());
    REQUIRE(space.insert("/jobs/answer", [] { return 42; }).errors.empty());
    CHECK(space.read<int>("/work/answer", Block{MustSucceed}).value_or(0) == 42);

    REQUIRE(space.insert("/jobs/lazy", [] { return 7; }, In{.executionCategory = ExecutionCategory::Lazy}).errors.empty());
    CHECK(space.read<int>("/work/lazy", Block{MustSucceed}).value_or(0) == 7);
}

TEST_CASE("pack inserts and span packs follow links") {
    PathSpace space;
    REQUIRE(space.link("/pack", "/lanes").has_value());
    REQUIRE(space.insert<"/pack/x", "/pack/y">(1, 2).errors.empty());
    CHECK(space.read<int>("/lanes/x").value_or(0) == 1);
    CHECK(space.read<int>("/lanes/y").value_or(0) == 2);

    int sum = 0;
    auto read = space.read<"x", "y">("/pack", [&](std::span<const int> xs, std::span<const int> ys) {
        sum = xs.front() + ys.front();
    });
    REQUIRE(read.has_value());
    CHECK(sum == 3);
}

TEST_CASE("unlink removes the link and leaves the target") {
    PathSpace space;
    REQUIRE(space.insert("/t/v", 1).errors.empty());
    REQUIRE(space.link("/l", "/t").has_value());
    REQUIRE(space.unlink("/l").has_value());
    CHECK(space.read<int>("/t/v").value_or(0) == 1);
    CHECK(space.read<int>("/l/v").error().code == Error::Code::NoSuchPath);
    CHECK(space.unlink("/l").error().code == Error::Code::NotFound);
    CHECK(space.readLink("/l").error().code == Error::Code::NotFound);

    // The path is free again for data or a new link.
    REQUIRE(space.insert("/l/v", 2).errors.empty());
    CHECK(space.read<int>("/l/v").value_or(0) == 2);
}

TEST_CASE("clear drops links, copies and clones keep them") {
    PathSpace space;
    REQUIRE(space.insert("/t/v", 1).errors.empty());
    REQUIRE(space.link("/l", "/t").has_value());

    PathSpace copy{space};
    auto      clone = space.clone();
    CHECK(copy.read<int>("/l/v").value_or(0) == 1);
    CHECK(clone.read<int>("/l/v").value_or(0) == 1);
    // The copies are independent.
    REQUIRE(copy.unlink("/l").has_value());
    CHECK(space.readLink("/l").has_value());

    space.clear();
    CHECK(space.readLink("/l").error().code == Error::Code::NotFound);
    CHECK(clone.readLink("/l").value_or("") == "/t");
}

TEST_SUITE_END();

TEST_SUITE_BEGIN("core.symlink.errors");

TEST_CASE("invalid link paths and targets are rejected") {
    PathSpace space;
    CHECK(space.link("relative", "/t").error().code == Error::Code::InvalidPath);
    CHECK(space.link("/", "/t").error().code == Error::Code::InvalidPath);
    CHECK(space.link("/a/*", "/t").error().code == Error::Code::InvalidPath);
    CHECK(space.link("/a[1]", "/t").error().code == Error::Code::InvalidPath);
    CHECK(space.link("/a/..", "/t").error().code == Error::Code::InvalidPath);
    CHECK(space.link("/a", "").error().code == Error::Code::InvalidPath);
    CHECK(space.link("/a", "/t/*").error().code == Error::Code::InvalidPath);

    REQUIRE(space.link("/a", "/t").has_value());
    CHECK(space.link("/a", "/u").error().code == Error::Code::InvalidPath); // already a link
    CHECK(space.readLink("/a").value_or("") == "/t");
}

TEST_CASE("a link never hides data") {
    PathSpace space;
    REQUIRE(space.insert("/busy/value", 1).errors.empty());
    CHECK(space.link("/busy", "/t").error().code == Error::Code::InvalidPath);
    CHECK(space.link("/busy/value", "/t").error().code == Error::Code::InvalidPath);
    // Once drained the node holds nothing and may become a link.
    REQUIRE(space.take<int>("/busy/value").has_value());
    CHECK(space.link("/busy", "/t").has_value());
}

TEST_CASE("a target at or below the link is a loop at creation") {
    PathSpace space;
    CHECK(space.link("/a", "/a").error().code == Error::Code::LinkLoop);
    CHECK(space.link("/a", "/a/b").error().code == Error::Code::LinkLoop);
    CHECK(space.link("/a/b", ".").has_value()); // the parent is fine: /a/b/x -> /a/x
}

TEST_CASE("cycles between links report LinkLoop") {
    PathSpace space;
    REQUIRE(space.link("/a", "/b").has_value());
    REQUIRE(space.link("/b", "/a").has_value());

    auto read = space.read<int>("/a/x");
    REQUIRE_FALSE(read.has_value());
    CHECK(read.error().code == Error::Code::LinkLoop);

    auto insert = space.insert("/b/x", 1);
    REQUIRE(insert.errors.size() == 1);
    CHECK(insert.errors.front().code == Error::Code::LinkLoop);
    CHECK(insert.nbrValuesInserted == 0);

    // Blocking calls fail at once as well: waiting cannot fix a loop.
    auto blocking = space.take<int>("/a/x", Block{MustSucceed});
    REQUIRE_FALSE(blocking.has_value());
    CHECK(blocking.error().code == Error::Code::LinkLoop);

    CHECK(space.resolveLinks("/a").error().code == Error::Code::LinkLoop);
    CHECK(space.read<Children>("/a").value().names.empty());
    // Creating a link inside a looping directory fails too.
    CHECK(space.link("/a/c", "/t").error().code == Error::Code::LinkLoop);

    // Breaking the cycle makes the paths usable again.
    REQUIRE(space.unlink("/b").has_value());
    REQUIRE(space.insert("/a/x", 2).errors.empty());
    CHECK(space.read<int>("/b/x").value_or(0) == 2);
}

TEST_CASE("chains longer than MaxLinkHops report LinkDepthExceeded") {
    PathSpace space;
    REQUIRE(space.insert("/end/v", 1).errors.empty());
    // /l0 -> /l1 -> ... -> /l<N-1> -> /end crosses N links.
    auto const chain = [&](std::string const& prefix, std::size_t links) {
        for (std::size_t i = 0; i < links; ++i) {
            auto target = i + 1 == links ? std::string{"/end"} : prefix + std::to_string(i + 1);
            REQUIRE(space.link(prefix + std::to_string(i), target).has_value());
        }
    };
    chain("/ok", PathSpace::MaxLinkHops);
    chain("/deep", PathSpace::MaxLinkHops + 1);

    CHECK(space.read<int>("/ok0/v").value_or(0) == 1);
    auto deep = space.read<int>("/deep0/v");
    REQUIRE_FALSE(deep.has_value());
    CHECK(deep.error().code == Error::Code::LinkDepthExceeded);
    CHECK(space.read<int>("/deep1/v").value_or(0) == 1);

    // A cycle that grows the path never repeats; the depth limit ends it.
    REQUIRE(space.link("/grow", "/back/g").has_value());
    REQUIRE(space.link("/back", "/grow").has_value());
    CHECK(space.read<int>("/grow/v").error().code == Error::Code::LinkDepthExceeded);
}

TEST_CASE("dangling links") {
    PathSpace space;
    REQUIRE(space.link("/dangling", "/missing/target").has_value());

    auto read = space.read<int>("/dangling");
    REQUIRE_FALSE(read.has_value());
    CHECK(read.error().code == Error::Code::DanglingLink);
    CHECK(space.read<int>("/dangling/below").error().code == Error::Code::DanglingLink);
    CHECK(space.take<int>("/dangling").error().code == Error::Code::DanglingLink);
    CHECK(space.read<Children>("/dangling").value().names.empty());

    // An insert through a dangling link creates the target.
    REQUIRE(space.insert("/dangling", 4).errors.empty());
    CHECK(space.read<int>("/missing/target").value_or(0) == 4);
    CHECK(space.take<int>("/dangling").value_or(0) == 4);
    // The target exists now (empty): that is "no value", not a dangling link.
    CHECK(space.read<int>("/dangling").error().code == Error::Code::NoObjectFound);
    // A missing path below an existing target is a plain NoSuchPath.
    CHECK(space.read<int>("/dangling/below").error().code == Error::Code::NoSuchPath);
}

TEST_CASE("link error codes have labels") {
    CHECK(errorCodeToString(Error::Code::LinkLoop) == "link_loop");
    CHECK(errorCodeToString(Error::Code::LinkDepthExceeded) == "link_depth_exceeded");
    CHECK(errorCodeToString(Error::Code::DanglingLink) == "dangling_link");
}

TEST_SUITE_END();

TEST_SUITE_BEGIN("core.symlink.wait");

TEST_CASE("a wait through a link wakes on an insert at the target") {
    PathSpace          space;
    REQUIRE(space.link("/mirror", "/source").has_value());
    std::optional<int> result;
    std::thread        reader([&] {
        auto value = space.take<int>("/mirror/event", Block{MustSucceed});
        if (value) {
            result = *value;
        }
    });
    waitForWaiter(space);
    REQUIRE(space.insert("/source/event", 11).errors.empty());
    reader.join();
    CHECK(result == std::optional<int>{11});
}

TEST_CASE("a wait at the target wakes on an insert through a link") {
    PathSpace          space;
    REQUIRE(space.link("/mirror", "/source").has_value());
    std::optional<int> result;
    std::thread        reader([&] {
        auto value = space.take<int>("/source/event", Block{MustSucceed});
        if (value) {
            result = *value;
        }
    });
    waitForWaiter(space);
    REQUIRE(space.insert("/mirror/event", 12).errors.empty());
    reader.join();
    CHECK(result == std::optional<int>{12});
}

TEST_CASE("a waiter follows a link created while it waits") {
    PathSpace          space;
    std::optional<int> result;
    std::thread        reader([&] {
        auto value = space.take<int>("/later/event", Block{MustSucceed});
        if (value) {
            result = *value;
        }
    });
    waitForWaiter(space);
    REQUIRE(space.link("/later", "/source").has_value());
    REQUIRE(space.insert("/source/event", 13).errors.empty());
    reader.join();
    CHECK(result == std::optional<int>{13});
    CHECK_FALSE(space.read<int>("/source/event").has_value());
}

TEST_CASE("a waiter stops following a link removed while it waits") {
    PathSpace          space;
    REQUIRE(space.link("/gone", "/source").has_value());
    std::optional<int> result;
    std::thread        reader([&] {
        auto value = space.take<int>("/gone/event", Block{MustSucceed});
        if (value) {
            result = *value;
        }
    });
    waitForWaiter(space);
    REQUIRE(space.unlink("/gone").has_value());
    REQUIRE(space.insert("/gone/event", 14).errors.empty());
    reader.join();
    CHECK(result == std::optional<int>{14});
}

TEST_CASE("a blocked read on a dangling link wakes when the target appears") {
    PathSpace          space;
    REQUIRE(space.link("/pending", "/later/value").has_value());
    std::optional<int> result;
    std::thread        reader([&] {
        auto value = space.read<int>("/pending", Block{MustSucceed});
        if (value) {
            result = *value;
        }
    });
    waitForWaiter(space);
    REQUIRE(space.insert("/later/value", 15).errors.empty());
    reader.join();
    CHECK(result == std::optional<int>{15});
}

TEST_CASE("concurrent producers through a link and consumers at the target") {
    PathSpace space;
    REQUIRE(space.link("/in", "/queue").has_value());
    constexpr int     Producers   = 4;
    constexpr int     PerProducer = 200;
    std::atomic<long> consumedSum{0};
    std::atomic<int>  consumedCount{0};

    std::vector<std::thread> consumers;
    for (int c = 0; c < 2; ++c) {
        consumers.emplace_back([&] {
            for (int i = 0; i < Producers * PerProducer / 2; ++i) {
                auto value = space.take<int>("/queue/items", Block{MustSucceed});
                CHECK(value.has_value());
                consumedSum += value.value_or(0);
                ++consumedCount;
            }
        });
    }
    std::vector<std::thread> producers;
    for (int p = 0; p < Producers; ++p) {
        producers.emplace_back([&, p] {
            for (int i = 0; i < PerProducer; ++i) {
                CHECK(space.insert("/in/items", p * PerProducer + i).errors.empty());
            }
        });
    }
    for (auto& t : producers) {
        t.join();
    }
    for (auto& t : consumers) {
        t.join();
    }
    constexpr long Total = Producers * PerProducer;
    CHECK(consumedCount.load() == Total);
    CHECK(consumedSum.load() == Total * (Total - 1) / 2);
}

TEST_CASE("links can change while other threads use them") {
    PathSpace space;
    REQUIRE(space.insert("/a/v", 1).errors.empty());
    REQUIRE(space.insert("/b/v", 2).errors.empty());
    REQUIRE(space.link("/cur", "/a").has_value());

    std::atomic<bool> stop{false};
    std::thread       flipper([&] {
        for (int i = 0; i < 500; ++i) {
            CHECK(space.unlink("/cur").has_value());
            CHECK(space.link("/cur", i % 2 == 0 ? "/b" : "/a").has_value());
        }
        stop = true;
    });
    int reads = 0;
    while (!stop.load()) {
        auto value = space.read<int>("/cur/v");
        // Between unlink and link the path does not exist; otherwise it reads one of the targets.
        if (value) {
            CHECK((*value == 1 || *value == 2));
            ++reads;
        } else {
            CHECK(value.error().code == Error::Code::NoSuchPath);
        }
    }
    flipper.join();
    CHECK(space.read<int>("/a/v").value_or(0) == 1);
    CHECK(space.read<int>("/b/v").value_or(0) == 2);
    (void)reads;
}

TEST_SUITE_END();

TEST_SUITE_BEGIN("core.symlink.view");

TEST_CASE("a PathView checks the permission of the resolved path") {
    auto backing = std::make_shared<PathSpace>();
    REQUIRE(backing->insert("/public/info", 1).errors.empty());
    REQUIRE(backing->insert("/private/secret", 2).errors.empty());
    REQUIRE(backing->link("/public/leak", "/private").has_value());
    REQUIRE(backing->link("/public/alias", "/public/info").has_value());

    auto perms = [](Iterator const& iter) -> Permission {
        bool const allowed = iter.toStringView().starts_with("/public");
        return Permission{.read = allowed, .write = allowed, .execute = allowed};
    };
    PathView view(backing, perms);

    CHECK(view.read<int>("/public/info").value_or(0) == 1);
    CHECK(view.read<int>("/public/alias").value_or(0) == 1);

    auto leaked = view.read<int>("/public/leak/secret");
    REQUIRE_FALSE(leaked.has_value());
    CHECK(leaked.error().code == Error::Code::InvalidPermissions);

    auto write = view.insert("/public/leak/secret", 3);
    REQUIRE(write.errors.size() == 1);
    CHECK(write.errors.front().code == Error::Code::InvalidPermissions);
    CHECK(backing->take<int>("/private/secret").value_or(0) == 2);
    CHECK_FALSE(backing->read<int>("/private/secret").has_value());

    CHECK(view.resolveLinks("/public/alias").value_or("") == "/public/info");
}

TEST_CASE("a link cannot lead out of a rooted PathView") {
    auto backing = std::make_shared<PathSpace>();
    REQUIRE(backing->insert("/outside/v", 1).errors.empty());
    REQUIRE(backing->insert("/app/inside/v", 2).errors.empty());
    REQUIRE(backing->link("/app/escape", "/outside").has_value());
    REQUIRE(backing->link("/app/stay", "/app/inside").has_value());

    auto     allowAll = [](Iterator const&) { return Permission{}; };
    PathView view(backing, allowAll, "/app");

    CHECK(view.read<int>("/stay/v").value_or(0) == 2);
    auto escaped = view.read<int>("/escape/v");
    REQUIRE_FALSE(escaped.has_value());
    CHECK(escaped.error().code == Error::Code::InvalidPermissions);
    CHECK(view.resolveLinks("/escape/v").error().code == Error::Code::InvalidPermissions);
    CHECK(view.resolveLinks("/stay/v").value_or("") == "/inside/v");
}

TEST_CASE("a PathView sees links inside nested spaces") {
    auto backing = std::make_shared<PathSpace>();
    auto nested  = std::make_unique<PathSpace>();
    REQUIRE(nested->insert("/secret/v", 1).errors.empty());
    REQUIRE(nested->insert("/open/v", 2).errors.empty());
    REQUIRE(nested->link("/door", "/secret").has_value());
    REQUIRE(backing->insert("/mount", std::move(nested)).errors.empty());

    // The nested space resolves its own links (absolute targets are relative to its root).
    CHECK(backing->read<int>("/mount/door/v").value_or(0) == 1);
    CHECK(backing->resolveLinks("/mount/door/v").value_or("") == "/mount/secret/v");

    auto perms = [](Iterator const& iter) -> Permission {
        bool const allowed = !iter.toStringView().starts_with("/mount/secret");
        return Permission{.read = allowed, .write = allowed, .execute = allowed};
    };
    PathView view(backing, perms);
    CHECK(view.read<int>("/mount/open/v").value_or(0) == 2);
    CHECK(view.read<int>("/mount/door/v").error().code == Error::Code::InvalidPermissions);
}

TEST_SUITE_END();

TEST_SUITE_BEGIN("core.symlink.diagnostics");

TEST_CASE("a diagnostics subtree is mirrored through a link") {
    PathSpace space;
    // A component publishes its diagnostics under its own subtree.
    REQUIRE(space.insert("/system/net/diagnostics/errors", 0).errors.empty());
    REQUIRE(space.insert("/system/net/diagnostics/latencyMs", 12).errors.empty());
    // Operators read every component's diagnostics in one place.
    REQUIRE(space.link("/diagnostics/net", "/system/net/diagnostics").has_value());

    auto names = space.read<Children>("/diagnostics");
    REQUIRE(names.has_value());
    CHECK(names->names == std::vector<std::string>{"net"});
    auto mirrored = space.read<Children>("/diagnostics/net");
    REQUIRE(mirrored.has_value());
    CHECK(mirrored->names == std::vector<std::string>{"errors", "latencyMs"});
    CHECK(space.read<int>("/diagnostics/net/latencyMs").value_or(0) == 12);

    // Updates by the component are visible through the mirror, and a monitor waiting on the mirror
    // wakes when the component publishes.
    std::optional<int> alert;
    std::thread        monitor([&] {
        auto value = space.take<int>("/diagnostics/net/alerts", Block{MustSucceed});
        if (value) {
            alert = *value;
        }
    });
    waitForWaiter(space);
    REQUIRE(space.insert("/system/net/diagnostics/alerts", 503).errors.empty());
    monitor.join();
    CHECK(alert == std::optional<int>{503});
}

TEST_CASE("history diagnostics of a mounted UndoableSpace are mirrored through a link") {
    PathSpace space;
    auto      undoable = std::make_unique<History::UndoableSpace>(std::make_unique<PathSpace>());
    History::HistoryOptions options;
    options.useMutationJournal = true;
    REQUIRE(undoable->enableHistory(ConcretePathStringView{"/doc"}, options).has_value());
    REQUIRE(undoable->insert("/doc/title", std::string{"alpha"}).errors.empty());

    std::unique_ptr<PathSpaceBase> mounted = std::move(undoable);
    REQUIRE(space.insert("/apps/editor", std::move(mounted)).errors.empty());
    REQUIRE(space.link("/diagnostics/editor", "/apps/editor/diagnostics/history/_doc").has_value());

    CHECK(space.read<std::size_t>("/diagnostics/editor/stats/undoCount").value_or(0) == 1);
    CHECK(space.read<std::string>("/diagnostics/editor/entries/0/operation").value_or("") == "insert");
}

TEST_SUITE_END();
