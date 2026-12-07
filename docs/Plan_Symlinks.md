# PathSpace Symlinks

Status: implemented (core API, PathView re-checks, doctests). Code: `src/pathspace/core/LinkTable.*`, the link hooks in `src/pathspace/PathSpace.cpp`, `src/pathspace/layer/PathView.cpp`. Tests: `tests/unit/pathspace/test_PathSpaceSymlink.cpp` (suites `core.symlink.*`).

A symlink makes one path of a `PathSpace` an alias of another, so a node can appear under several paths. The typical use is an observability mirror: components publish under their own subtrees (`/system/net/diagnostics/...`) and a link (`/diagnostics/net`) makes all of them readable in one place, without copying values or teaching producers about the mirror.

## API

```cpp
PathSpace space;
space.link("/diagnostics/net", "/system/net/diagnostics");   // Expected<void>
space.readLink("/diagnostics/net");                           // Expected<std::string>: "/system/net/diagnostics"
space.resolveLinks("/diagnostics/net/errors");                // Expected<std::string>: "/system/net/diagnostics/errors"
space.unlink("/diagnostics/net");                             // Expected<void>
PathSpace::MaxLinkHops;                                       // 40
```

- `link(linkPath, targetPath)`: creates the link. `linkPath` is absolute and concrete; each component is a plain name (no globs, indices, escapes, `.` or `..`); the root cannot be a link. `targetPath` is absolute, or relative to the link's parent (`.`/`..` applied lexically, never above the root); it may address a nested space by index (`/mount[1]/x`) but may not contain globs. The target need not exist.
- `unlink(linkPath)`: removes the link; the target is not touched.
- `readLink(linkPath)`: the stored absolute target.
- `resolveLinks(path)` (virtual on `PathSpaceBase`, identity by default): where an operation on `path` really lands, following links in this space and in the nested spaces the path reaches. Returns `path` verbatim when no link is crossed.
- Links are not values: `insert`/`read`/`take` never create, return or remove a link.

Errors (`Error::Code`):

| Code | When |
| --- | --- |
| `InvalidPath` | malformed link path or target, the root as link path, a link already exists at the path, the link path (or a node below it) holds data, or the link would land inside an indexed nested space |
| `LinkLoop` | `link`: the target is the link itself or below it. Any operation: resolution produced a path it already produced (a cycle such as `/a -> /b`, `/b -> /a`) |
| `LinkDepthExceeded` | resolution crossed more than `MaxLinkHops` (40) links: very long chains, or cycles that grow the path (`/a -> /b/x`, `/b -> /a`) and so never repeat |
| `DanglingLink` | a non-blocking `read`/`take` found no node and the last link it crossed points to a path that does not exist |
| `NotFound` | `unlink`/`readLink` of a path that is not a link |

## Storage and lifecycle

- Links live in a per-space `LinkTable` beside the trie (an ordered map from canonical link path to absolute target, guarded by a reader/writer lock). The trie never contains a link node. This reuses the `PathAlias` model (rewrite the path, then forward) inside the space instead of adding a node kind that every trie walk (`Leaf`, visit, JSON export, copy) would have to understand.
- Each nested space has its own table. A path that reaches a nested space is forwarded as today and the nested space resolves the rest with its own links; absolute targets inside a nested space are relative to that space's root, so its links cannot leave its mount.
- `link` follows links in the parent of the link path, like POSIX: `link("/dir/y", ...)` where `/dir -> /real` creates `/real/y`. `unlink`/`readLink` find the link the same way.
- A link never hides data: `link` fails with `InvalidPath` when the node at the link path, or a node below it, holds a value, a task or a nested space. A drained node (values taken) can become a link. The check is best effort against a concurrent insert at the same path; such an insert lands in the trie and is unreachable through this space until the link is removed.
- `clear()` and `shutdown()` drop all links. Copies and `clone()` copy the link tables (nested spaces included); the copies are independent.
- Links are not covered by the space's memory resource (see "Allocator integration" in `docs/AI_Architecture.md`) and are not recorded by `UndoableSpace` history.

## Resolution

- Every operation resolves its path once at entry: `in`, `out` (read/take, blocking or not), span packs, pack inserts, `listChildren`, `read<FutureAny>`, and the notification path recorded on tasks.
- Order: scan the components left to right; at the first prefix that is a link, replace that prefix by the link's target and start again from the left. Stop when no prefix is a link. A target may itself contain links; they are followed on the next pass.
- Globs never follow links: scanning stops at the first glob (or indexed/escaped) component. `/m/*` with `/m -> /t` reads `/t/*`, but `/[m]/v` only matches real children, and `**` never descends through a link (no cycles in recursive globs).
- Loop detection: a resolution remembers every path it produced; producing one again is `LinkLoop`. Independently, crossing more than `MaxLinkHops` links is `LinkDepthExceeded`. A path may legitimately cross the same link twice (`/top -> /`: `/top/top/a` resolves to `/a`).
- Loops do not wait: a blocking read on a looping path returns `LinkLoop` at once.
- Spaces without links pay one atomic load per operation.

## Interaction with operations

- `insert` through a link writes at the target and notifies the target path. Inserting through a dangling link creates the target (like writing through a dangling POSIX symlink).
- `read`/`take` act on the target. A non-blocking call that fails with `NoSuchPath` reports `DanglingLink` instead when the last link crossed points to a missing node; a missing path below an existing target stays `NoSuchPath`, an existing but empty target stays `NoObjectFound`.
- `listChildren` (`read<Children>`) through a link lists the target. Links are listed by name in their parent directory, dangling or not.
- Executions inserted through a link record the target as their notification path, so their completion wakes readers waiting at the target or through any link to it.
- `visit` and the JSON exporter walk the trie and do not show or follow links.

## Wait/notify

- Waiters and notifications meet on resolved paths: a blocking read through `/mirror/x` (`/mirror -> /source`) waits on `/source/x`, and an insert at `/source/x` (or through any link to it) notifies `/source/x`. No notification fan-out to link paths is needed.
- Link changes are seen by blocked readers. `link` notifies the new link path, `unlink` notifies the link path and its old target. Every change bumps a generation counter; a blocked read compares it on each attempt and resolves its path again when it changed (keeping its deadline). So a reader blocked on `/later/x` follows a link `/later -> /source` created while it waits, and a reader blocked through a link that is removed waits on the link path itself afterwards.
- Blocking span-pack takes resolve their lanes once per call and keep waiting on those lanes.

## Security (PathView)

- `PathView` checks the requested path as before, then asks the underlying space for `resolveLinks` of it. When a link was crossed it checks the permission callback again on the resolved path (read for `out`, write and, for executions, execute for `in`) and forwards the resolved path. A link therefore never grants access the view would refuse for the target.
- With a view root, the resolved path must stay under the root; a link leading outside it fails with `InvalidPermissions` ("Link resolves outside the view"). `PathView::resolveLinks` maps the result into view coordinates.
- `resolveLinks` descends into nested spaces, so links inside a mounted space are checked too.
- Links are created through the `PathSpace` API only; a `PathView` does not expose `link`/`unlink`. Whoever can create links in the underlying space is trusted: a link created between the view's check and the forwarded operation (which resolves again) is not re-checked.

## Limitations / follow-ups

- Links are invisible to `visit`, the JSON exporter and `UndoableSpace` history/persistence.
- A blocking span-pack take does not re-resolve when links change while it waits.
- A blocked read forwarded through a `PathView` keeps the path the view resolved and checked; it does not follow later link changes.
- No `PathAlias`/`PathSpaceTrellis` specific handling: they forward to their upstream space, which resolves its own links.
