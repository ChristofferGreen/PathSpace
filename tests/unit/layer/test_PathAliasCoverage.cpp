#include "layer/PathAlias.hpp"
#include "PathSpace.hpp"
#include "path/Iterator.hpp"
#include "type/InputMetadataT.hpp"
#include "type/InputMetadata.hpp"
#include "type/InputData.hpp"
#include "third_party/doctest.h"
#include <array>
#include <span>
#include <vector>
#include "core/PathSpaceContext.hpp"
#include "core/NotificationSink.hpp"
#include "core/TestAccess.hpp"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <thread>

using namespace SP;

namespace {
struct PathAliasCoveragePrivatesTag;
using Access = SP::Testing::PrivateAccess<PathAliasCoveragePrivatesTag>;
} // namespace

template <>
struct SP::Testing::PrivateAccess<PathAliasCoveragePrivatesTag> {
    static auto mapVisitRoot(PathAlias const& alias, std::string const& path) -> std::string {
        return alias.mapVisitRoot(path);
    }
    static auto stripTargetPrefix(PathAlias const& alias, std::string const& upstreamPath) -> std::string {
        return alias.stripTargetPrefix(upstreamPath);
    }
    static auto listChildrenCanonical(PathAlias const& alias, std::string_view canonicalPath)
        -> std::vector<std::string> {
        return alias.listChildrenCanonical(canonicalPath);
    }
    static auto rootNode(PathAlias& alias) -> Node* { return alias.getRootNode(); }
};

TEST_SUITE("layer.path_alias.coverage") {
TEST_CASE("PathAlias rewrites inserts and reads via target prefix") {
    auto upstream = std::make_shared<PathSpace>();
    PathAlias alias{upstream, "/upstream"};

    // Insert through alias, verify upstream value.
    auto ins = alias.in(Iterator{"/node"}, InputData{123});
    REQUIRE(ins.errors.empty());

    auto direct = upstream->read<int>("/upstream/node");
    CHECK(direct.has_value());
    CHECK(*direct == 123);

    // Read back through alias.
    auto viaAlias = alias.read<int>("/node");
    CHECK(viaAlias.has_value());
    CHECK(*viaAlias == 123);

    // Retarget and ensure new inserts go to the updated prefix.
    alias.setTargetPrefix("/newroot/");
    auto ins2 = alias.in(Iterator{"/second"}, InputData{321});
    REQUIRE(ins2.errors.empty());

    auto newVal = upstream->read<int>("/newroot/second");
    CHECK(newVal.has_value());
    CHECK(*newVal == 321);
}

TEST_CASE("PathAlias children listing and notify path mapping") {
    auto upstream = std::make_shared<PathSpace>();
    PathAlias alias{upstream, "/mount"};

    upstream->insert("/mount/a", 1);
    upstream->insert("/mount/b", 2);

    auto children = alias.read<Children>("/");
    REQUIRE(children.has_value());
    CHECK(children->names.size() == 2);

    // Exercise notify mapping; no observable state change needed for coverage.
    alias.notify("/");
    alias.notify("/_system");
}

TEST_CASE("PathAlias surfaces errors when upstream is missing") {
    PathAlias alias{std::shared_ptr<PathSpaceBase>{}, "/missing"};

    auto insertResult = alias.in(Iterator{"/value"}, InputData{42});
    CHECK_FALSE(insertResult.errors.empty());

    int outValue = 0;
    auto outErr = alias.out(Iterator{"/value"}, InputMetadataT<int>{}, Out{}, &outValue);
    CHECK(outErr.has_value());

    auto spanConst = alias.spanPackConst(
        std::span<const std::string>{}, InputMetadata{}, Out{}, [](std::span<const RawSpan<const void*>>) {
            return std::optional<Error>{};
        });
    CHECK_FALSE(spanConst);

    auto spanMut = alias.spanPackMut(
        std::span<const std::string>{}, InputMetadata{}, Out{}, [](std::span<const RawSpan<void*>>) {
            return SpanPackResult{.error = std::nullopt, .shouldPop = false};
        });
    CHECK_FALSE(spanMut);

    auto packRes = alias.packInsert(std::span<const std::string>{}, InputMetadata{}, std::span<void const* const>{});
    CHECK_FALSE(packRes.errors.empty());

    auto visitRes = alias.visit([](PathEntry const&, ValueHandle&) { return VisitControl::Continue; });
    CHECK_FALSE(visitRes);
}

struct RecordingSink : NotificationSink {
    void notify(std::string const& notificationPath) override { paths.push_back(notificationPath); }
    std::vector<std::string> paths;
};

TEST_CASE("PathAlias retargeting notifies mount prefix when known") {
    auto upstream = std::make_shared<PathSpace>();
    PathAlias alias{upstream, "target///"};

    auto ctx  = std::make_shared<PathSpaceContext>();
    auto sink = std::make_shared<RecordingSink>();
    ctx->setSink(sink);

    // Mount the alias so retargeting can notify a concrete prefix.
    alias.adoptContextAndPrefix(ctx, "/alias/mount");

    std::atomic<std::cv_status> waitStatus{std::cv_status::timeout};
    std::thread waiter([&] {
        auto guard = ctx->wait("/alias/mount");
        waitStatus.store(guard.wait_until(std::chrono::system_clock::now() + std::chrono::milliseconds(250)));
    });

    // Give the waiter time to register before retargeting.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    // Retarget with missing leading slash and trailing slashes to exercise normalization.
    alias.setTargetPrefix("newroot///");
    waiter.join();

    CHECK(alias.targetPrefix() == "/newroot");
    CHECK(waitStatus.load() == std::cv_status::no_timeout);
    REQUIRE_FALSE(sink->paths.empty());
    CHECK(sink->paths.back() == "/alias/mount");
}

TEST_CASE("PathAlias retargeting falls back to notifyAll when mount prefix is unknown") {
    auto upstream = std::make_shared<PathSpace>();
    PathAlias alias{upstream, "/root"};

    auto ctx = std::make_shared<PathSpaceContext>();
    alias.adoptContextAndPrefix(ctx, "");

    std::atomic<int> woke{0};
    auto waiter = [&](std::string path) {
        auto guard = ctx->wait(path);
        if (guard.wait_until(std::chrono::system_clock::now() + std::chrono::milliseconds(250)) == std::cv_status::no_timeout) {
            ++woke;
        }
    };

    std::thread w1(waiter, "/foo");
    std::thread w2(waiter, "/bar");

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    alias.setTargetPrefix("/next");

    w1.join();
    w2.join();

    CHECK(woke.load() == 2);
}

TEST_CASE("PathAlias visit remaps target prefix to alias root") {
    auto upstream = std::make_shared<PathSpace>();
    PathAlias alias{upstream, "/target"};

    REQUIRE(upstream->insert("/target/child", 5).errors.empty());
    REQUIRE(upstream->insert("/target/nested/grand", 7).errors.empty());

    std::vector<std::string> paths;
    auto visitRes = alias.visit(
        [&](PathEntry const& entry, ValueHandle& handle) {
            paths.push_back(entry.path);
            if (entry.path == "/child") {
                auto val = handle.read<int>();
                REQUIRE(val.has_value());
                CHECK(*val == 5);
            }
            return VisitControl::Continue;
        });
    REQUIRE(visitRes);

    CHECK(paths.size() >= 3); // "/", "/child", "/nested", "/nested/grand"
    CHECK(paths.front() == "/");
    CHECK(std::find(paths.begin(), paths.end(), "/child") != paths.end());
    CHECK(std::find(paths.begin(), paths.end(), "/nested/grand") != paths.end());
}

TEST_CASE("PathAlias rejects glob paths for insert and read") {
    auto upstream = std::make_shared<PathSpace>();
    PathAlias alias{upstream, "/root"};

    auto insertResult = alias.in(Iterator{"/*"}, InputData{99});
    CHECK_FALSE(insertResult.errors.empty());
    CHECK(insertResult.errors.front().code == Error::Code::InvalidPath);

    int value = 0;
    auto readErr = alias.out(Iterator{"/*"}, InputMetadataT<int>{}, Out{}, &value);
    CHECK(readErr.has_value());
    CHECK(readErr->code == Error::Code::InvalidPath);

    auto children = upstream->read<Children>("/root");
    REQUIRE(children.has_value());
    CHECK(children->names.empty()); // glob insert didn't create new nodes
}

TEST_CASE("PathAlias rejects glob paths introduced by mapped prefixes") {
    auto upstream = std::make_shared<PathSpace>();
    PathAlias alias{upstream, "/mapped/*"};

    auto insertResult = alias.in(Iterator{"/value"}, InputData{1});
    CHECK_FALSE(insertResult.errors.empty());
    CHECK(insertResult.errors.front().code == Error::Code::InvalidPath);

    int outValue = 0;
    auto outErr = alias.out(Iterator{"/value"}, InputMetadataT<int>{}, Out{}, &outValue);
    CHECK(outErr.has_value());
    CHECK(outErr->code == Error::Code::InvalidPath);
}

TEST_CASE("PathAlias span packs reject glob paths before and after mapping") {
    auto upstream = std::make_shared<PathSpace>();
    std::array<std::string, 1> globInput{"/raw/*"};
    std::array<std::string, 1> normalInput{"/plain"};

    PathAlias rawGlobAlias{upstream, "/prefix"};
    bool constCalled = false;
    auto constErr = rawGlobAlias.spanPackConst(
        std::span<const std::string>(globInput),
        InputMetadata{},
        Out{},
        [&](std::span<RawConstSpan const>) {
            constCalled = true;
            return std::optional<Error>{};
        });
    CHECK_FALSE(constErr);
    CHECK_FALSE(constCalled);
    CHECK(constErr.error().code == Error::Code::InvalidPath);

    PathAlias mappedGlobAlias{upstream, "/prefix/*"};
    bool mutCalled = false;
    auto mutErr = mappedGlobAlias.spanPackMut(
        std::span<const std::string>(normalInput),
        InputMetadata{},
        Out{},
        [&](std::span<RawMutSpan const>) {
            mutCalled = true;
            return SpanPackResult{};
        });
    CHECK_FALSE(mutErr);
    CHECK_FALSE(mutCalled);
    CHECK(mutErr.error().code == Error::Code::InvalidPath);
}

TEST_CASE("PathAlias span pack const rejects glob paths introduced by mapping") {
    auto upstream = std::make_shared<PathSpace>();
    std::array<std::string, 1> normalInput{"/plain"};

    PathAlias alias{upstream, "/prefix/*"};
    bool constCalled = false;
    auto constErr = alias.spanPackConst(
        std::span<const std::string>(normalInput),
        InputMetadata{},
        Out{},
        [&](std::span<RawConstSpan const>) {
            constCalled = true;
            return std::optional<Error>{};
        });
    CHECK_FALSE(constErr);
    CHECK_FALSE(constCalled);
    CHECK(constErr.error().code == Error::Code::InvalidPath);
}

TEST_CASE("PathAlias span pack mut rejects raw glob paths") {
    auto upstream = std::make_shared<PathSpace>();
    std::array<std::string, 1> globInput{"/raw/*"};

    PathAlias alias{upstream, "/prefix"};
    bool mutCalled = false;
    auto mutErr = alias.spanPackMut(
        std::span<const std::string>(globInput),
        InputMetadata{},
        Out{},
        [&](std::span<RawMutSpan const>) {
            mutCalled = true;
            return SpanPackResult{};
        });
    CHECK_FALSE(mutErr);
    CHECK_FALSE(mutCalled);
    CHECK(mutErr.error().code == Error::Code::InvalidPath);
}

TEST_CASE("PathAlias packInsert rejects glob inputs pre and post mapping") {
    auto upstream = std::make_shared<PathSpace>();
    int  value    = 7;
    void const* values[]{&value};

    PathAlias rawGlobAlias{upstream, "/root"};
    std::array<std::string, 1> rawGlob{"/child/*"};
    auto rawResult = rawGlobAlias.packInsert(std::span<const std::string>(rawGlob), InputMetadataT<int>{}, std::span<void const* const>(values, 1));
    CHECK_FALSE(rawResult.errors.empty());
    CHECK(rawResult.errors.front().code == Error::Code::InvalidPath);

    PathAlias mappedGlobAlias{upstream, "/root/*"};
    std::array<std::string, 1> cleanPath{"/child"};
    auto mappedResult = mappedGlobAlias.packInsert(std::span<const std::string>(cleanPath), InputMetadataT<int>{}, std::span<void const* const>(values, 1));
    CHECK_FALSE(mappedResult.errors.empty());
    CHECK(mappedResult.errors.front().code == Error::Code::InvalidPath);
}

TEST_CASE("PathAlias notify is a no-op without an upstream") {
    PathAlias alias{std::shared_ptr<PathSpaceBase>{}, "/target"};
    // Should not throw or crash when upstream is missing.
    alias.notify("/any");
    alias.shutdown(); // cover the no-op shutdown path
}

TEST_CASE("PathAlias mapping helpers handle root and prefix boundaries") {
    auto upstream = std::make_shared<PathSpace>();
    PathAlias alias{upstream, "/root"};

    CHECK(Access::mapVisitRoot(alias, "") == "/root");
    CHECK(Access::mapVisitRoot(alias, "/") == "/root");
    CHECK(Access::mapVisitRoot(alias, "/child") == "/root/child");

    CHECK(Access::stripTargetPrefix(alias, "/root") == "/");
    CHECK(Access::stripTargetPrefix(alias, "/root/child") == "/child");

    alias.setTargetPrefix("/");
    CHECK(Access::mapVisitRoot(alias, "") == "/");
    CHECK(Access::mapVisitRoot(alias, "/") == "/");
    CHECK(Access::mapVisitRoot(alias, "/child") == "/child");
    CHECK(Access::stripTargetPrefix(alias, "/any") == "/any");
}

TEST_CASE("PathAlias helper paths ignore non-delimited prefix matches") {
    auto upstream = std::make_shared<PathSpace>();
    PathAlias alias{upstream, "/root"};

    // "/rootchild" is a sibling of "/root", not below it, so it is passed through unchanged.
    CHECK(Access::stripTargetPrefix(alias, "/rootchild") == "/rootchild");
    CHECK(Access::stripTargetPrefix(alias, "/other") == "/other");
}

TEST_CASE("PathAlias listChildrenCanonical maps empty tails to prefix") {
    auto upstream = std::make_shared<PathSpace>();
    PathAlias alias{upstream, "/root"};

    auto children = Access::listChildrenCanonical(alias, "");
    CHECK(children.empty());
}

TEST_CASE("PathAlias getRootNode forwards and handles null upstream") {
    auto upstream = std::make_shared<PathSpace>();
    PathAlias alias{upstream, "/root"};

    upstream->insert("/root/node", 1);
    CHECK(Access::rootNode(alias) != nullptr);

    PathAlias missing{std::shared_ptr<PathSpaceBase>{}, "/missing"};
    CHECK(Access::rootNode(missing) == nullptr);
}

TEST_CASE("PathAlias listChildrenCanonical returns empty for invalid mapped paths") {
    auto upstream = std::make_shared<PathSpace>();
    PathAlias alias{upstream, "/bad/.."};

    auto children = Access::listChildrenCanonical(alias, "/child");
    CHECK(children.empty());
}
}
