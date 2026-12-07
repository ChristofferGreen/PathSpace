#include "task/Task.hpp"
#include "core/ExecutionCategory.hpp"
#include "third_party/doctest.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

using namespace SP;

namespace {

struct TaskCreateTag;
using Access = SP::Testing::PrivateAccess<TaskCreateTag>;

struct DummySink : NotificationSink {
    void notify(const std::string&) override {}
};

struct DummyExecutor : Executor {
    auto submit(std::weak_ptr<Task>&&) -> std::optional<Error> override { return std::nullopt; }
    auto shutdown() -> void override {}
    auto size() const -> size_t override { return 1; }
};

struct RecordingExecutor : Executor {
    using Executor::submit;

    auto submit(std::weak_ptr<Task>&& task) -> std::optional<Error> override {
        lastTask = std::move(task);
        return std::nullopt;
    }
    auto shutdown() -> void override {}
    auto size() const -> size_t override { return 1; }

    std::weak_ptr<Task> lastTask;
};

} // namespace

template <>
struct SP::Testing::PrivateAccess<TaskCreateTag> {
    static auto makeTask() -> std::shared_ptr<Task> {
        return std::shared_ptr<Task>(new Task{});
    }
    static auto space(Task& task) -> PathSpaceBase*& { return task.space; }
    static auto state(Task& task) -> TaskStateAtomic& { return task.state; }
    static auto function(Task& task) -> auto& { return task.function; }
    static auto resultCopyFn(Task& task) -> auto& { return task.resultCopyFn; }
    static auto result(Task& task) -> std::any& { return task.result; }
    static auto executionCategory(Task& task) -> ExecutionCategory& { return task.executionCategory; }
    static auto notifier(Task& task) -> std::weak_ptr<NotificationSink>& { return task.notifier; }
    static auto notificationPath(Task& task) -> std::string& { return task.notificationPath; }
    static auto executor(Task& task) -> Executor*& { return task.executor; }
};

TEST_SUITE("task.task_create") {
TEST_CASE("Task::Create wires notifier, path, and execution category") {
    auto sink = std::make_shared<DummySink>();
    auto task = Task::Create(std::weak_ptr<NotificationSink>(sink),
                             "/task/path",
                             [] { return 3; },
                             ExecutionCategory::Unknown);

    REQUIRE(task);
    CHECK(Access::notificationPath(*task) == "/task/path");
    CHECK_FALSE(Access::notifier(*task).expired());
    CHECK(Access::executionCategory(*task) == ExecutionCategory::Immediate);

    DummyExecutor exec;
    task->setExecutor(&exec);
    CHECK(Access::executor(*task) == &exec);

    REQUIRE(task->tryStart());
    REQUIRE(task->transitionToRunning());
    Access::function(*task)(*task, false);
    task->markCompleted();

    int out = 0;
    task->resultCopy(&out);
    CHECK(out == 3);
}

TEST_CASE("Task::category reflects provided category") {
    auto sink = std::make_shared<DummySink>();
    auto task = Task::Create(std::weak_ptr<NotificationSink>(sink),
                             "/task/lazy",
                             [] { return 7; },
                             ExecutionCategory::Lazy);

    REQUIRE(task);
    CHECK(task->category() == ExecutionCategory::Lazy);
}

TEST_CASE("Task::Create with PathSpaceBase wires space pointer and defaults category") {
    auto space = reinterpret_cast<PathSpaceBase*>(0x1234);
    auto task = Task::Create(space,
                             "/task/space",
                             [] { return 10; },
                             ExecutionCategory::Unknown);

    REQUIRE(task);
    CHECK(Access::space(*task) == space);
    CHECK(Access::notificationPath(*task) == "/task/space");
    CHECK(Access::executionCategory(*task) == ExecutionCategory::Immediate);
    CHECK(Access::notifier(*task).expired());

    task->setLabel("SpaceTask");
    CHECK(task->getLabel() == "SpaceTask");

    REQUIRE(task->tryStart());
    REQUIRE(task->transitionToRunning());
    Access::function(*task)(*task, false);
    task->markCompleted();

    int out = 0;
    task->resultCopy(&out);
    CHECK(out == 10);
}

TEST_CASE("Task::Create rejects non-callable inputs") {
    auto sink = std::make_shared<DummySink>();
    int nonCallable = 5;

    auto taskWithNotifier = Task::Create(std::weak_ptr<NotificationSink>(sink),
                                         "/task/bad",
                                         nonCallable,
                                         ExecutionCategory::Immediate);
    CHECK(taskWithNotifier == nullptr);

    auto taskWithSpace = Task::Create(static_cast<PathSpaceBase*>(nullptr),
                                      "/task/bad2",
                                      nonCallable,
                                      ExecutionCategory::Immediate);
    CHECK(taskWithSpace == nullptr);
}

TEST_CASE("Task::Create without PathSpaceBase keeps space null") {
    auto task = Task::Create([](Task&, bool) {});
    REQUIRE(task);
    CHECK(Access::space(*task) == nullptr);
    CHECK(Access::notificationPath(*task).empty());
    CHECK(static_cast<bool>(Access::function(*task)));
}

TEST_CASE("Task::resultCopy waits until completion") {
    auto task = Access::makeTask();
    Access::resultCopyFn(*task) = [](std::any const& from, void* const to) {
        *static_cast<int*>(to) = std::any_cast<int>(from);
    };

    REQUIRE(task->tryStart());
    REQUIRE(task->transitionToRunning());

    std::atomic<bool> started{false};
    std::thread finisher([&]() {
        started.store(true, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        Access::result(*task) = 7;
        task->markCompleted();
    });

    while (!started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }

    int out = 0;
    task->resultCopy(&out);
    finisher.join();

    CHECK(Access::state(*task).isCompleted());
    CHECK(out == 7);
}

TEST_CASE("Task state helpers expose failed transitions") {
    auto task = Task::Create([](Task&, bool) {});
    REQUIRE(task);
    CHECK(task->category() == ExecutionCategory::Unknown);
    CHECK_FALSE(task->hasStarted());
    CHECK_FALSE(task->isCompleted());

    CHECK(task->tryStart());
    CHECK(task->hasStarted());
    CHECK(task->transitionToRunning());

    task->markFailed();
    CHECK_FALSE(task->isCompleted());
    CHECK(Access::state(*task).isFailed());
}

TEST_CASE("Executor shared_ptr submit forwards to weak overload") {
    RecordingExecutor exec;
    auto task = Task::Create([](Task&, bool) {});

    auto err = exec.Executor::submit(task);
    CHECK_FALSE(err.has_value());
    CHECK_FALSE(exec.lastTask.expired());
}
}
