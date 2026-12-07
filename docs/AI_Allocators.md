# PathSpace — Allocator Guide

How to give a `PathSpace` its own `std::pmr::memory_resource`, what that covers, and the rules the resource has to follow. Architecture summary: "Allocator integration" in `docs/AI_Architecture.md`. Measurements: `docs/Optimization.md`.

## Quick start
```cpp
#include <pathspace/PathSpace.hpp>
#include <pathspace/core/LockedMemoryResource.hpp>
#include <memory_resource>

// Declare the resource before the space: it is destroyed after it.
std::pmr::monotonic_buffer_resource arena{1 << 20};   // grows from new/delete when the block is used up
SP::LockedMemoryResource            shared{&arena};   // PathSpace allocates from concurrent operations
SP::PathSpace                       space{shared};

space.insert("/sensors/a", 42);
auto value = space.read<int>("/sensors/a");
```
`space.memoryResource()` returns the resource the space allocates from. A space built the usual way (`PathSpace space;`) allocates from `std::pmr::get_default_resource()`, which is `new`/`delete` unless the process changed it.

The same resource can be attached to a shared context for spaces that share one: `context->setMemoryResource(&res)` (null is rejected with `InvalidError`), then `PathSpace{context, prefix}`. Spaces read the context's resource when they are constructed.

## What allocates from the resource
Everything a space stores for its tree and values:
- The `Node` objects below the root (about 2 KB each) and the children map of every node (map entries and path component names). Child nodes get the same resource as their parent. The root node is part of the `PathSpace` object itself.
- Generic payloads: the `NodeData` object, its serialized byte buffer (`SlidingBuffer`), its type, task, future and value-size queues and its nested-space slots.
- POD fast-path lanes (`PodPayload<T>`, used for trivially copyable values such as `int`): the lane object, its `shared_ptr` control block and its element buffers (1,024 elements at first, doubled on growth), plus the staging buffer used when a lane is moved to generic storage.
- Copies: `PathSpace(PathSpace const&)`, `clone()` and the nested spaces a copy creates use the source's resource. Assigning (`a = b`) keeps `a`'s own resource.

With the default resource (`std::pmr::new_delete_resource()`), freed `Node` blocks are kept on a process-wide free list and reused, as before (it saves about 2% of the instructions of building a tree). Any other resource sees every `Node` allocation and deallocation.

## What stays on the global heap, and why
A counting resource in front of a space sees every allocation above; `tests/heap/test_PathSpaceGlobalHeap.cpp` counts what still goes to `operator new` on the calling thread. Inserting, reading and taking values (POD, `std::string`, trivially copyable structs) on new and existing paths makes no global allocation. What remains:

| Allocation | When | Why it is not on the space's resource |
|---|---|---|
| Liveness flag, `PathSpaceContext`, its wait registry and waker (4 allocations) | Constructing a space, copy, clone | Shared by reference with nested spaces, tasks and handles that can outlive the space (a nested space taken out of its parent keeps the context). Their storage must not depend on the resource's lifetime. |
| Wait registry entries | A blocking read/take registers a waiter | The registry belongs to the context and is shared across all spaces of that context, each of which can have a different resource. |
| `Task` objects and their control blocks, executor queues | Inserting a callable | Created by `InputData` before the space sees them and shared with the executor (`TaskPool`), which serves many spaces. The space's queue of task handles is on the resource. |
| Alpaca serialization buffer | Inserting or taking a value serialized through Alpaca (e.g. `std::vector<int>`) | Temporary, freed before the call returns. |
| Path strings for nested spaces | Each operation forwarded into a nested space, notification paths of mounted spaces | Temporary per call. |
| Error messages, `InsertReturn` vectors | Failed operations, inserts that mount spaces | Returned to the caller (or temporary). |
| Values returned to the caller | Reading a `std::string`, container or `unique_ptr` | Owned by the caller, not by the space. |
| Per-thread in-flight stack | First operation of a thread (and each deeper nesting level) | `thread_local`, shared by every space the thread touches; grows once. |
| Snapshot buffers | `clone()`, copies, history journal | Temporary while copying. |
| `TaskPool::Instance()` | First space without an explicit pool | Process-wide singleton. |
| Symlink table (`LinkTable`) entries and resolved paths | `link`, and operations whose path crosses a link | Small, rarely changed; resolved paths are temporary per call. Spaces without links allocate nothing for it. |

## Rules for the resource
1. **Lifetime.** The caller owns the resource. It must outlive the space and everything allocated from it, including copies and clones. Declare it before the space (or keep it in a longer-lived scope). The context stores a raw pointer only.
2. **Thread safety.** Insert/read/take run concurrently and allocate from several threads at once. The resource must be thread-safe. `std::pmr::monotonic_buffer_resource` and `std::pmr::unsynchronized_pool_resource` are not: wrap them in `SP::LockedMemoryResource` (serializes with one mutex) or use `std::pmr::synchronized_pool_resource`. Skip the wrapper only for a space that one thread uses from construction to destruction.
3. **Not null.** The constructor takes a reference and the context rejects null.
4. **Fixed at construction.** A space's tree keeps the resource it was built with. Changing a context's resource later only affects spaces constructed afterwards. A space mounted as a nested space (`insert("/mount", std::make_unique<PathSpace>(res))`) keeps its own resource; give nested spaces the same resource explicitly when you want one arena for the whole tree.
5. **Failure.** An allocation failure (`std::bad_alloc`, e.g. from an exhausted arena over `std::pmr::null_memory_resource()`) inside an insert, read or take is reported as `Error::Code::OutOfMemory` and leaves the space consistent; see "Allocation failure" below. Any other exception a resource throws propagates unchanged. Back arenas with a growing upstream unless the size is known.

## Allocation failure
Where `std::bad_alloc` becomes an error:

| Entry point | Result | What happened to the space |
|---|---|---|
| `insert` (single value, execution, nested space) | `InsertReturn::errors` holds `OutOfMemory` | Nothing of this value was stored. A nested space that could not be mounted stays with the caller (the `unique_ptr` passed in is not consumed). Intermediate nodes created before the failing step may remain, empty, as after other failed inserts. |
| `insert<"/a", "/b", ...>` (pack) and span pack inserts | `OutOfMemory` in `errors` | Nothing published; the lane reservations made so far are rolled back, so the lanes stay usable. |
| `read`, `take` (blocking or not) | `std::unexpected(Error{OutOfMemory})` | Unchanged. Reads allocate only when they move a POD lane to generic storage, forward into a nested space or register a waiter. |

How each step stays consistent:
- New child nodes: the map entry, its key and the `Node` are allocated before the children map is touched (`Node::getOrCreateChild`, using an adopting constructor in the map policy), because phmap reserves a table slot before it constructs an entry and does not undo that.
- Generic payloads: `NodeData::serialize` and `append` record the queue sizes first and cut the queues and the byte buffer back if a step throws. A nested space is moved out of the caller's pointer only after its slot and type entry exist; an execution is submitted only after all its queue entries exist.
- POD lanes: buffer growth happens before a slot is claimed. Moving a lane to generic storage allocates its staging buffer, the new `NodeData` and a spare lane with room for every value before it takes the values out; if serialization then fails the values go into the spare lane, in order.
- Locks, in-flight counts and wait registrations are scope guards, so an exception leaves none behind. Values stored before the failure in the same call (none for single inserts) are notified as usual.

Not translated: allocation failures in the caller-side templates before the space is entered (building the `InputData`, creating a `Task` for a callable), in `clone()`, copies, `visit()`, the history layer and the JSON exporter. They propagate as `std::bad_alloc`. Under a real global out-of-memory condition, reporting the error itself may need the global heap (the `errors` vector); if that fails too, `std::bad_alloc` propagates. Only `std::bad_alloc` (including `std::bad_array_new_length`) is caught; other exceptions from a resource, which indicate a bug in it, propagate.

Tests: `tests/unit/pathspace/test_PathSpaceAllocationFailure.cpp` sweeps the failure over every allocation of each kind of insert (`tests/unit/FailingMemoryResource.hpp` fails on demand) and checks the space afterwards and that every allocation was returned.

## Choosing a resource
| Resource | Fits | Watch out for |
|---|---|---|
| default (`new`/`delete`) | General use | None; one virtual call per allocation |
| `synchronized_pool_resource` | Many small nodes freed and reused | Pool internals take locks; measure under your thread count |
| `monotonic_buffer_resource` + `LockedMemoryResource` | Build a tree, use it, drop it as a unit (per-frame or per-request spaces) | Memory is only returned when the arena is released; `take`, `clear` and erased nodes do not give memory back |

## Verifying allocation behaviour
`tests/unit/CountingMemoryResource.hpp` counts allocations, deallocations and live bytes with atomics. Typical assertion: build a space on it, run the workload, destroy the space, and check `liveAllocations() == 0`. The tests in `tests/unit/pathspace/test_PathSpaceAllocator.cpp` show stress, concurrency and arena-outlives-space patterns.

## Benchmarks
Measured in the hierarchy benchmark, default, pool and monotonic resources are within a few percent of each other in instructions and cycles; pick a resource for lifetime and locality reasons (release everything at once, bound or count memory), not for speed. `PathSpaceBench --resource default|pool|monotonic|counting` runs the hierarchy scenarios on each resource (single-threaded, so the pool and arena are used unsynchronized); `counting` also prints allocation counts and peak bytes. See `docs/Optimization.md` for the recipe and the recorded A/B numbers.
