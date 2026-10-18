# Persistence, recovery, and storage integration

[Back to the implementation plan](../../DISTRIBUTED_KV_PLAN.md).

Status: planned; read the main plan for shared scope and defaults.

## Durable journal and restart design

### Node directory

```text
node-data/
  identity.json       # cluster ID, node ID, fixed peer identities and addresses
  raft.journal        # authoritative Raft state and complete operation history
  engine/             # derived local WAL and SSTables, rebuilt at startup
```

Cluster mode never adopts an existing standalone database implicitly. Require a fresh dedicated directory for first initialization. Persist and verify identity on every later startup. Reject mismatched membership, node ID, cluster ID, or configured addresses; changing them requires a future explicit migration feature.

Acquire both configured listening sockets before accessing mutable node data, and keep addresses fixed in persisted identity. This prevents two normal starts of the same node configuration from opening the same directory concurrently. Do not support sharing a node data directory across machines or manually bypassing configuration checks.

### Record format

Use a versioned file header followed by bounded length-prefixed, CRC32-protected JSON records. A record describes one logical state update and can contain:

- A new term and vote.
- A log suffix replacement starting at a specified index, including the replacement entries.
- An increased commit index.

Combining related changes in one frame makes a follower's term/log/commit update recoverable as a complete unit. A suffix replacement is an append to the physical journal, not an in-place rewrite of old frames. Replay interprets replacements to reconstruct the logical log.

Set a 4 MiB maximum frame payload and validate lengths before allocating. Check for short writes and sync after each durable transition. On any write/sync failure, mark the node failed and stop consensus participation and successful client service.

### Recovery sequence

1. Validate configuration and persisted identity; claim listening sockets without accepting application traffic yet.
2. Read the journal header and frames; verify checksums, bounds, contiguous indexes, term/vote transitions, and commit monotonicity.
3. If EOF interrupts the final frame, truncate to the last complete valid frame and sync before appending again. A complete frame with an invalid checksum or invalid contents is corruption: fail startup, including when it is the last frame.
4. Verify the recovered commit index does not exceed the recovered log. Reject updates that conflict with a committed prefix.
5. Reset only the derived `engine/` directory inside the validated node directory. Refuse symlinks/reparse points and paths escaping that directory. Never delete identity, the Raft journal, standalone files, or other nodes' directories.
6. Open a new engine and replay committed put/delete entries in order. Advance `lastApplied` across read/no-op entries as well.
7. Start as a follower and begin accepting RPCs/client traffic after successful replay. Keep any uncommitted log suffix available for Raft to reconcile.

If a follower crashes before learning a leader's latest commit index, it may initially replay a shorter prefix. It must learn commitment through Raft before serving a successful read. A new leader's current-term no-op establishes commitment of any preceding entries it inherited.

The engine WAL and SSTables are derived state in cluster mode. This avoids coordinating an engine checkpoint with a Raft applied-index checkpoint in v1. The cost is full replay at restart and duplicate disk writes during application.

## Storage engine integration

- Add an error-returning read method used by the cluster path. Preserve the existing `Get` signature for current callers if needed, but never hide read errors in distributed requests.
- Copy values crossing the engine boundary so callers cannot mutate stored data through shared byte slices.
- Serialize flush selection/publication and retain the selected immutable memtable until successful publication.
- Track background work explicitly. Closing rejects new operations, waits for background work, then closes the WAL and readers; repeated close is safe.
- Record and surface the first background storage error; cluster application or status must observe it promptly and stop successful service.
- Verify compaction publication and concurrent flush preserve newest-value precedence. The clustered restart path rebuilds SSTables, so a complete redesign of standalone compaction crash recovery is outside this milestone.
- Keep the existing WAL/SSTable formats. Do not repurpose the engine WAL for Raft votes or conflicting uncommitted commands.
