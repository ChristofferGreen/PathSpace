#pragma once

#include "history/UndoableSpace.hpp"
#include "PathSpace.hpp"
#include "core/NodeData.hpp"
#include "core/TestAccess.hpp"
#include "history/UndoHistoryUtils.hpp"
#include "history/UndoJournalPersistence.hpp"
#include "history/UndoSavefileCodec.hpp"
#include "third_party/doctest.h"
#include "type/InputData.hpp"
#include "type/InputMetadataT.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace SP;
using namespace SP::History;
namespace UndoPaths = SP::History::UndoUtils::Paths;
namespace UndoUtilsAlias = SP::History::UndoUtils;

// Shared by every history coverage translation unit. The tag lives in a named namespace so the
// single specialization below is identical wherever this header is included.
namespace UndoableSpaceHistoryCoverage {
struct PrivateAccessTag;
} // namespace UndoableSpaceHistoryCoverage

template <>
struct SP::Testing::PrivateAccess<UndoableSpaceHistoryCoverage::PrivateAccessTag> {
    using MatchedJournalRoot = UndoableSpace::MatchedJournalRoot;

    static auto journalRoots(UndoableSpace& space) -> auto& { return space.journalRoots; }
    static auto inner(UndoableSpace& space) -> std::unique_ptr<PathSpaceBase>& { return space.inner; }

    static auto findJournalRootByPath(UndoableSpace const& space, std::string const& path)
        -> std::optional<MatchedJournalRoot> {
        return space.findJournalRootByPath(path);
    }

    static auto payloadBytes(NodeData const& data) -> std::size_t {
        return UndoableSpace::payloadBytes(data);
    }
    static auto payloadBytes(std::optional<NodeData> const& data) -> std::size_t {
        return UndoableSpace::payloadBytes(data);
    }
    static auto adjustLiveBytes(UndoableSpace& space,
                                std::size_t&   liveBytes,
                                std::size_t    beforeBytes,
                                std::size_t    afterBytes) -> void {
        space.adjustLiveBytes(liveBytes, beforeBytes, afterBytes);
    }
    static auto computeJournalLiveBytes(UndoableSpace const& space, UndoJournalRootState const& state)
        -> std::size_t {
        return space.computeJournalLiveBytes(state);
    }

    static auto parseJournalRelativeComponents(UndoableSpace const&        space,
                                               UndoJournalRootState const& state,
                                               std::string_view            fullPath)
        -> Expected<std::vector<std::string>> {
        return space.parseJournalRelativeComponents(state, fullPath);
    }
    static auto captureJournalNodeData(UndoableSpace const&            space,
                                       UndoJournalRootState const&     state,
                                       std::vector<std::string> const& relativeComponents)
        -> Expected<std::optional<NodeData>> {
        return space.captureJournalNodeData(state, relativeComponents);
    }
    static auto interpretSteps(UndoableSpace const& space, InputData const& data) -> std::size_t {
        return space.interpretSteps(data);
    }
    static auto applyJournalSteps(UndoableSpace&                               space,
                                  std::shared_ptr<UndoJournalRootState> const& state,
                                  std::size_t                                  steps,
                                  bool                                         undo) -> Expected<void> {
        return space.applyJournalSteps(state, steps, undo);
    }
    static auto performJournalStep(UndoableSpace&        space,
                                   UndoJournalRootState& state,
                                   bool                  sourceIsUndo,
                                   std::string_view      operationName,
                                   std::string_view      emptyMessage) -> Expected<void> {
        return space.performJournalStep(state, sourceIsUndo, operationName, emptyMessage);
    }
    static auto handleJournalControlInsert(UndoableSpace&            space,
                                           MatchedJournalRoot const& matchedRoot,
                                           std::string const&        command,
                                           InputData const&          data) -> InsertReturn {
        return space.handleJournalControlInsert(matchedRoot, command, data);
    }

    static auto recordJournalUnsupportedPayloadLocked(UndoableSpace&        space,
                                                      UndoJournalRootState& state,
                                                      std::string_view      path,
                                                      std::string_view      reason) -> void {
        space.recordJournalUnsupportedPayloadLocked(state, path, reason);
    }
    static auto readHistoryStatsValue(UndoableSpace const&       space,
                                      HistoryStats const&        stats,
                                      std::optional<std::size_t> headGeneration,
                                      std::string const&         relativePath,
                                      InputMetadata const&       metadata,
                                      void*                      obj) -> std::optional<Error> {
        return space.readHistoryStatsValue(stats, headGeneration, relativePath, metadata, obj);
    }
    static auto readDiagnosticsHistoryValue(UndoableSpace&            space,
                                            MatchedJournalRoot const& matchedRoot,
                                            std::string const&        relativePath,
                                            InputMetadata const&      metadata,
                                            void*                     obj) -> std::optional<Error> {
        return space.readDiagnosticsHistoryValue(matchedRoot, relativePath, metadata, obj);
    }
    static auto readJournalHistoryValue(UndoableSpace&            space,
                                        MatchedJournalRoot const& matchedRoot,
                                        std::string const&        relativePath,
                                        InputMetadata const&      metadata,
                                        void*                     obj) -> std::optional<Error> {
        return space.readJournalHistoryValue(matchedRoot, relativePath, metadata, obj);
    }

    static auto ensureJournalPersistenceSetup(UndoableSpace& space, UndoJournalRootState& state)
        -> Expected<void> {
        return space.ensureJournalPersistenceSetup(state);
    }
    static auto loadJournalPersistence(UndoableSpace& space, UndoJournalRootState& state)
        -> Expected<void> {
        return space.loadJournalPersistence(state);
    }
    static auto compactJournalPersistence(UndoableSpace& space, UndoJournalRootState& state, bool fsync)
        -> Expected<void> {
        return space.compactJournalPersistence(state, fsync);
    }
    static auto updateJournalDiskTelemetry(UndoableSpace& space, UndoJournalRootState& state) -> void {
        space.updateJournalDiskTelemetry(state);
    }
    static auto encodeRootForPersistence(UndoableSpace const& space, std::string const& rootPath)
        -> std::string {
        return space.encodeRootForPersistence(rootPath);
    }
    static auto persistenceRootPath(UndoableSpace const& space, HistoryOptions const& opts)
        -> std::filesystem::path {
        return space.persistenceRootPath(opts);
    }
    static auto defaultPersistenceRoot(UndoableSpace const& space) -> std::filesystem::path {
        return space.defaultPersistenceRoot();
    }
};

using Access = SP::Testing::PrivateAccess<UndoableSpaceHistoryCoverage::PrivateAccessTag>;

namespace {

[[maybe_unused]] auto makeSavefileEntry(std::string path) -> UndoJournal::JournalEntry {
    UndoJournal::JournalEntry entry;
    entry.operation = UndoJournal::OperationKind::Insert;
    entry.path = std::move(path);
    entry.sequence = 1;
    return entry;
}

} // namespace
