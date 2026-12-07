#include "history/UndoableSpace.hpp"

#include "PathSpace.hpp"
#include "core/NodeData.hpp"
#include "third_party/doctest.h"
#include "type/InputData.hpp"
#include "type/InputMetadataT.hpp"

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>

using namespace SP;
using namespace SP::History;

namespace {
struct UndoableSpaceTransactionsCoverageTag;
using Access = SP::Testing::PrivateAccess<UndoableSpaceTransactionsCoverageTag>;
} // namespace

template <>
struct SP::Testing::PrivateAccess<UndoableSpaceTransactionsCoverageTag> {
    using HistoryTransaction      = UndoableSpace::HistoryTransaction;
    using JournalTransactionGuard = UndoableSpace::JournalTransactionGuard;

    static auto beginJournalTransactionInternal(UndoableSpace&                               space,
                                                std::shared_ptr<UndoJournalRootState> const& state)
        -> Expected<JournalTransactionGuard> {
        return space.beginJournalTransactionInternal(state);
    }
    static auto commitJournalTransaction(UndoableSpace& space, UndoJournalRootState& state)
        -> Expected<void> {
        return space.commitJournalTransaction(state);
    }
    static auto recordJournalMutation(UndoableSpace&                 space,
                                      UndoJournalRootState&          state,
                                      UndoJournal::OperationKind     operation,
                                      std::string_view               fullPath,
                                      std::optional<NodeData> const& valueAfter,
                                      std::optional<NodeData> const& inverseValue,
                                      bool                           barrier) -> Expected<void> {
        return space.recordJournalMutation(state, operation, fullPath, valueAfter, inverseValue, barrier);
    }
    static auto recordJournalOperation(UndoableSpace&                          space,
                                       UndoJournalRootState&                   state,
                                       std::string_view                        type,
                                       std::chrono::steady_clock::duration     duration,
                                       bool                                    success,
                                       UndoJournal::JournalState::Stats const& beforeStats,
                                       std::size_t                             beforeLiveBytes,
                                       HistoryTelemetry const&                 beforeTelemetry,
                                       HistoryTelemetry const&                 afterTelemetry,
                                       std::string_view                        tag,
                                       std::string                             message) -> void {
        space.recordJournalOperation(state,
                                     type,
                                     duration,
                                     success,
                                     beforeStats,
                                     beforeLiveBytes,
                                     beforeTelemetry,
                                     afterTelemetry,
                                     tag,
                                     std::move(message));
    }
};

TEST_SUITE_BEGIN("history.undoable.transactions.coverage");

TEST_CASE("beginJournalTransactionInternal rejects missing state") {
    UndoableSpace space{std::make_unique<PathSpace>(), {}};
    auto result = Access::beginJournalTransactionInternal(space, nullptr);
    CHECK_FALSE(result.has_value());
    CHECK(result.error().code == Error::Code::UnknownError);
}

TEST_CASE("commitJournalTransaction handles empty and mismatched ownership") {
    UndoableSpace space{std::make_unique<PathSpace>(), {}};
    UndoJournalRootState state;

    auto ok = Access::commitJournalTransaction(space, state);
    CHECK(ok.has_value());

    state.activeTransaction = UndoJournalRootState::TransactionState{
        .owner          = std::thread::id{},
        .depth          = 1,
        .dirty          = false,
        .pendingEntries = {},
    };
    auto mismatch = Access::commitJournalTransaction(space, state);
    CHECK_FALSE(mismatch.has_value());
    CHECK(mismatch.error().code == Error::Code::InvalidPermissions);
}

TEST_CASE("recordJournalMutation ignores missing transactions and logs unsupported payloads") {
    UndoableSpace space{std::make_unique<PathSpace>(), {}};

    InputMetadata meta{InputMetadataT<int>{}};
    int           value = 5;
    NodeData      after;
    NodeData      before;
    REQUIRE_FALSE(after.serialize(InputData{&value, meta}).has_value());
    REQUIRE_FALSE(before.serialize(InputData{&value, meta}).has_value());

    UndoJournalRootState noTx;
    auto ok = Access::recordJournalMutation(space, noTx,
                                            UndoJournal::OperationKind::Insert,
                                            "/doc/value",
                                            after,
                                            before,
                                            false);
    CHECK(ok.has_value());
    CHECK(noTx.telemetry.unsupportedTotal == 0);

    UndoJournalRootState unsupportedState;
    std::optional<NodeData> emptyPayload{NodeData{}};
    auto bad = Access::recordJournalMutation(space, unsupportedState,
                                             UndoJournal::OperationKind::Insert,
                                             "/doc/empty",
                                             emptyPayload,
                                             emptyPayload,
                                             false);
    CHECK_FALSE(bad.has_value());
    CHECK(unsupportedState.telemetry.unsupportedTotal == 1);
    REQUIRE(unsupportedState.telemetry.unsupportedLog.size() == 1);
    CHECK(unsupportedState.telemetry.unsupportedLog.front().path == "/doc/empty");
    CHECK(unsupportedState.telemetry.unsupportedLog.front().reason.find("Unable to serialize")
          != std::string::npos);
}

TEST_CASE("HistoryTransaction commit is a no-op without a guard") {
    Access::HistoryTransaction tx;
    auto result = tx.commit();
    CHECK(result.has_value());
    CHECK_FALSE(static_cast<bool>(tx));
}

TEST_CASE("JournalTransactionGuard commit clears active state when empty") {
    UndoableSpace space{std::make_unique<PathSpace>(), {}};
    auto state = std::make_shared<UndoJournalRootState>();

    auto guardExpected = Access::beginJournalTransactionInternal(space, state);
    REQUIRE(guardExpected.has_value());
    auto guard = std::move(guardExpected.value());
    CHECK(state->activeTransaction.has_value());

    guard.markDirty();
    auto committed = guard.commit();
    CHECK(committed.has_value());
    CHECK_FALSE(state->activeTransaction.has_value());
}

TEST_CASE("recordJournalOperation updates telemetry and last operation fields") {
    UndoableSpace space{std::make_unique<PathSpace>(), {}};
    UndoJournalRootState state;
    state.liveBytes = 7;

    UndoJournal::JournalEntry entry;
    entry.path = "/doc";
    state.journal.append(entry);

    auto beforeStats = state.journal.stats();
    beforeStats.undoCount = 2;
    beforeStats.redoCount = 1;
    beforeStats.undoBytes = 4;
    beforeStats.redoBytes = 3;

    HistoryTelemetry beforeTelemetry = state.telemetry;
    HistoryTelemetry afterTelemetry  = state.telemetry;

    Access::recordJournalOperation(space, state,
                                   "test",
                                   std::chrono::milliseconds(5),
                                   false,
                                   beforeStats,
                                   9,
                                   beforeTelemetry,
                                   afterTelemetry,
                                   "tag",
                                   "message");

    REQUIRE(state.telemetry.lastOperation.has_value());
    auto const& op = *state.telemetry.lastOperation;
    CHECK(op.type == "test");
    CHECK(op.tag == "tag");
    CHECK(op.message == "message");
    CHECK(op.undoCountBefore == 2);
    CHECK(op.redoCountBefore == 1);
    CHECK(op.undoCountAfter == state.journal.stats().undoCount);
    CHECK(op.redoCountAfter == state.journal.stats().redoCount);
    CHECK(op.bytesBefore == (beforeStats.undoBytes + beforeStats.redoBytes + 9));
    CHECK(op.bytesAfter
          == (state.journal.stats().undoBytes + state.journal.stats().redoBytes + state.liveBytes));
    CHECK(state.telemetry.cachedUndo == state.journal.stats().undoCount);
    CHECK(state.telemetry.cachedRedo == state.journal.stats().redoCount);
}

TEST_CASE("JournalTransactionGuard commit and deactivate handle inactive guards") {
    Access::JournalTransactionGuard guard;
    auto result = guard.commit();
    CHECK(result.has_value());

    guard.deactivate();
    CHECK_FALSE(static_cast<bool>(guard));
}

TEST_CASE("commitJournalTransaction handles zero depth and updates timestamps") {
    UndoableSpace space{std::make_unique<PathSpace>(), {}};

    UndoJournalRootState state;
    state.activeTransaction = UndoJournalRootState::TransactionState{
        .owner          = std::this_thread::get_id(),
        .depth          = 0,
        .dirty          = false,
        .pendingEntries = {},
    };
    auto emptyCommit = Access::commitJournalTransaction(space, state);
    CHECK(emptyCommit.has_value());
    CHECK_FALSE(state.activeTransaction.has_value());

    state.activeTransaction = UndoJournalRootState::TransactionState{
        .owner          = std::this_thread::get_id(),
        .depth          = 1,
        .dirty          = true,
        .pendingEntries = {},
    };
    UndoJournal::JournalEntry entry;
    entry.path        = "/doc/value";
    entry.timestampMs = 0;
    entry.monotonicNs = 0;
    state.activeTransaction->pendingEntries.push_back(entry);

    auto commit = Access::commitJournalTransaction(space, state);
    CHECK(commit.has_value());
    CHECK(state.journal.size() == 1);
    auto const& stored = state.journal.entryAt(0);
    CHECK(stored.timestampMs != 0);
    CHECK(stored.monotonicNs != 0);
    CHECK(stored.sequence == 0);
}

TEST_CASE("commitJournalTransaction compacts persisted journal after trimming") {
    UndoableSpace space{std::make_unique<PathSpace>(), {}};

    UndoJournalRootState state;
    state.persistenceEnabled = true;
    state.options.manualGarbageCollect = false;

    auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    auto tempRoot = std::filesystem::temp_directory_path()
                    / (std::string("pathspace_undo_tx_compact_") + std::to_string(now));
    std::filesystem::create_directories(tempRoot);
    state.journalPath = tempRoot / "journal.log";

    UndoJournal::JournalState::RetentionPolicy retention{};
    retention.maxEntries = 1;
    state.journal.setRetentionPolicy(retention);

    UndoJournal::JournalEntry entryA;
    entryA.path = "/doc/first";
    UndoJournal::JournalEntry entryB;
    entryB.path = "/doc/second";

    state.activeTransaction = UndoJournalRootState::TransactionState{
        .owner          = std::this_thread::get_id(),
        .depth          = 1,
        .dirty          = true,
        .pendingEntries = {entryA, entryB},
    };

    auto result = Access::commitJournalTransaction(space, state);
    CHECK(result.has_value());
    CHECK(state.journal.size() == 1);
    CHECK(state.telemetry.trimOperations >= 1);

    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
}

TEST_CASE("recordJournalMutation reports inverse payload encoding failures") {
    UndoableSpace space{std::make_unique<PathSpace>(), {}};

    InputMetadata meta{InputMetadataT<int>{}};
    int           value = 9;
    NodeData      after;
    REQUIRE_FALSE(after.serialize(InputData{&value, meta}).has_value());

    UndoJournalRootState state;
    std::optional<NodeData> inverse{NodeData{}};
    auto result = Access::recordJournalMutation(space, state,
                                                UndoJournal::OperationKind::Insert,
                                                "/doc/inverse",
                                                after,
                                                inverse,
                                                false);
    CHECK_FALSE(result.has_value());
    CHECK(state.telemetry.unsupportedTotal == 1);
    REQUIRE(state.telemetry.unsupportedLog.size() == 1);
    CHECK(state.telemetry.unsupportedLog.front().reason.find("serialize")
          != std::string::npos);
}

#ifndef _WIN32
TEST_CASE("commitJournalTransaction reports append failures") {
    UndoableSpace space{std::make_unique<PathSpace>(), {}};
    UndoJournalRootState state;

    auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    auto tempRoot = std::filesystem::temp_directory_path()
                    / (std::string("pathspace_undo_tx_append_fail_") + std::to_string(now));
    std::filesystem::create_directories(tempRoot);
    auto roDir = tempRoot / "readonly";
    std::filesystem::create_directories(roDir);

    auto originalPerms = std::filesystem::status(roDir).permissions();
    auto readonlyPerms = originalPerms
                         & ~std::filesystem::perms::owner_write
                         & ~std::filesystem::perms::group_write
                         & ~std::filesystem::perms::others_write;
    std::error_code ec;
    std::filesystem::permissions(roDir, readonlyPerms, ec);
    REQUIRE_FALSE(ec);

    state.persistenceEnabled = true;
    state.journalPath = roDir / "journal.bin";
    state.options.manualGarbageCollect = false;
    state.persistenceWriter = std::make_unique<UndoJournal::JournalFileWriter>(state.journalPath);

    UndoJournal::JournalEntry entry;
    entry.path = "/doc/value";
    state.activeTransaction = UndoJournalRootState::TransactionState{
        .owner          = std::this_thread::get_id(),
        .depth          = 1,
        .dirty          = true,
        .pendingEntries = {entry},
    };

    auto result = Access::commitJournalTransaction(space, state);
    CHECK_FALSE(result.has_value());
    CHECK(result.error().code == Error::Code::UnknownError);

    std::filesystem::permissions(roDir, originalPerms, ec);
    CHECK_FALSE(ec);
    std::filesystem::remove_all(tempRoot, ec);
}

TEST_CASE("commitJournalTransaction reports persistence open failures") {
    UndoableSpace space{std::make_unique<PathSpace>(), {}};
    UndoJournalRootState state;

    auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    auto tempRoot = std::filesystem::temp_directory_path()
                    / (std::string("pathspace_undo_tx_open_fail_") + std::to_string(now));
    std::filesystem::create_directories(tempRoot);
    auto roDir = tempRoot / "readonly";
    std::filesystem::create_directories(roDir);

    auto originalPerms = std::filesystem::status(roDir).permissions();
    auto readonlyPerms = originalPerms
                         & ~std::filesystem::perms::owner_write
                         & ~std::filesystem::perms::group_write
                         & ~std::filesystem::perms::others_write;
    std::error_code ec;
    std::filesystem::permissions(roDir, readonlyPerms, ec);
    REQUIRE_FALSE(ec);

    state.persistenceEnabled = true;
    state.journalPath = roDir / "journal.bin";
    state.options.manualGarbageCollect = false;

    UndoJournal::JournalEntry entry;
    entry.path = "/doc/value";
    state.activeTransaction = UndoJournalRootState::TransactionState{
        .owner          = std::this_thread::get_id(),
        .depth          = 1,
        .dirty          = true,
        .pendingEntries = {entry},
    };

    auto result = Access::commitJournalTransaction(space, state);
    CHECK_FALSE(result.has_value());
    CHECK(result.error().code == Error::Code::UnknownError);

    std::filesystem::permissions(roDir, originalPerms, ec);
    CHECK_FALSE(ec);
    std::filesystem::remove_all(tempRoot, ec);
}
#endif

TEST_SUITE_END();
