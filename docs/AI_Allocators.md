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

## Rules for the resource
1. **Lifetime.** The caller owns the resource. It must outlive the space and everything allocated from it, including copies and clones. Declare it before the space (or keep it in a longer-lived scope). The context stores a raw pointer only.
2. **Thread safety.** Insert/read/take run concurrently and allocate from several threads at once. The resource must be thread-safe. `std::pmr::monotonic_buffer_resource` and `std::pmr::unsynchronized_pool_resource` are not: wrap them in `SP::LockedMemoryResource` (serializes with one mutex) or use `std::pmr::synchronized_pool_resource`. Skip the wrapper only for a space that one thread uses from construction to destruction.
3. **Not null.** The constructor takes a reference and the context rejects null.
4. **Fixed at construction.** A space's tree keeps the resource it was built with. Changing a context's resource later only affects spaces constructed afterwards. A space mounted as a nested space (`insert("/mount", std::make_unique<PathSpace>(res))`) keeps its own resource; give nested spaces the same resource explicitly when you want one arena for the whole tree.
5. **Failure.** If the resource throws (`std::bad_alloc`, an exhausted `null_memory_resource` upstream) the exception propagates out of the operation that allocated. Back arenas with a growing upstream unless the size is known.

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
