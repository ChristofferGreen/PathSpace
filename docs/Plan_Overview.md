# PathSpace Plans Overview

Index of planning documents. Shipped work is archived under `docs/finished/`.

## Active Plans
- `Plan_Symlinks.md` — symlink semantics and API (implemented; follow-ups listed under "Limitations").
- `Plan_Reflection_Serialization.md` (P3) — replace Alpaca with a C++26 static-reflection codec; prototype behind `PATHSPACE_REFLECTION_SERIALIZATION` (default OFF), default flips when the listed compiler/CI triggers hold.

## Archived Plans (`docs/finished/`)
- Core: `Plan_PathSpace_Finished.md`, `Plan_PathSpaceMinimalCore_Finished.md`, `Plan_PathSpace_POD_FastPath.md`, `Plan_PathSpaceTrellis_Finished.md`, `Plan_PathSpace_FanIn_Abandoned.md`
- History / undo: `Plan_PathSpace_UndoHistory_Finished.md`, `Plan_PathSpace_UndoJournal_Rewrite_Finished.md`
- Distributed mounts: `Plan_Distributed_PathSpace_Finished.md`, `Plan_DistributedTypedPayloads_Finished.md`
- JSON export: `Plan_PathSpaceJsonExport_Finished.md` plus the `Hierarchy`, `Minimal`, `Slim`, and `Slim_ExactDump` follow-ups
- Cleanup: `Plan_RemoveRelocateSubtree_Finished.md`, `Plan_RemoveSerializedNodeData_Finished.md`, `Plan_RemoveTypedPayloadHelpers_Finished.md`
- Completed task backlog: `AI_Tasks_Done_Finished.task`

The renderer, UI, widget, inspector and web-server plans were removed together with their code; recover them from git history if needed.

## Supporting Documents
- `docs/AI_Architecture.md` — core PathSpace architecture reference.
- `docs/AI_Allocators.md` — custom `std::pmr::memory_resource` usage, lifetimes and thread-safety rules.
- `docs/AI_Paths.md` — canonical path namespaces and layout conventions.
- `docs/AI_Todo.task` — backlog items; keep plans and backlog consistent.
- `docs/History_Journal_Wiring.md` — undo journal wiring notes.
- `docs/Optimization.md` — benchmark recipe and optimization experiment log.
- `docs/State_Machine_Audit.md` — audit of implicit state machines: deficiencies, regression tests, fix status and open decisions.

## Updating This Index
When a plan is added, retired or re-prioritized, update the lists above.
