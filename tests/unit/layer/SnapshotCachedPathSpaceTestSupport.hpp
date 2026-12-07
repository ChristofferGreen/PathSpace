#pragma once

#include "third_party/doctest.h"
#include "core/PathSpaceContext.hpp"
#include "core/TestAccess.hpp"
#include <pathspace/PathSpace.hpp>
#include <pathspace/layer/SnapshotCachedPathSpace.hpp>
#include <pathspace/type/InputData.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

using namespace SP;
using namespace std::chrono_literals;

namespace SnapshotCacheTestSupport {
// Named (not anonymous) so every TU including this header sees the identical specialization.
struct SnapshotCachePrivatesTag;
} // namespace SnapshotCacheTestSupport

template <>
struct SP::Testing::PrivateAccess<SnapshotCacheTestSupport::SnapshotCachePrivatesTag> {
    static auto startSnapshotWorker(SnapshotCachedPathSpace& cached) -> void { cached.startSnapshotWorker(); }
    static auto stopSnapshotWorker(SnapshotCachedPathSpace& cached) -> void { cached.stopSnapshotWorker(); }
    static auto markSnapshotDirty(SnapshotCachedPathSpace& cached, std::string_view path) -> void {
        cached.markSnapshotDirty(path);
    }
    static auto trySnapshotRead(SnapshotCachedPathSpace& cached,
                                Iterator const&          path,
                                InputMetadata const&     inputMetadata,
                                Out const&               options,
                                void*                    obj) -> bool {
        return cached.trySnapshotRead(path, inputMetadata, options, obj);
    }
    static auto adoptContextAndPrefix(SnapshotCachedPathSpace&          cached,
                                      std::shared_ptr<PathSpaceContext> context,
                                      std::string                       prefix) -> void {
        cached.adoptContextAndPrefix(std::move(context), std::move(prefix));
    }
    static auto context(PathSpaceBase const& space) -> std::shared_ptr<PathSpaceContext> {
        return space.getContext();
    }
    static auto listChildrenCanonical(SnapshotCachedPathSpace const& cached, std::string_view canonicalPath)
        -> std::vector<std::string> {
        return cached.listChildrenCanonical(canonicalPath);
    }
    static auto typedPeekFuture(SnapshotCachedPathSpace const& cached, std::string_view path)
        -> std::optional<FutureAny> {
        return cached.typedPeekFuture(path);
    }
};

namespace SnapshotCacheTestSupport {
using Access = SP::Testing::PrivateAccess<SnapshotCachePrivatesTag>;
} // namespace SnapshotCacheTestSupport
