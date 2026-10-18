# Architecture and Raft protocol

[Back to the implementation plan](../../DISTRIBUTED_KV_PLAN.md).

Status: planned; read the main plan for shared scope and defaults.

## Architecture and ownership

```text
Client HTTP request
        |
        v
Request validation / leader routing
        |
        v
Raft event loop ---- durable Raft journal
        |
        +---------- peer HTTP RPCs to the other two nodes
        |
        v
Committed entries, applied in index order
        |
        v
Existing LRdb engine ---- local WAL and SSTables
        |
        v
Client result after application
```

Suggested package boundaries:

- `internal/raft`: state transitions, journal, node runtime, RPC types and transport. Keep these together initially rather than creating a generic consensus framework.
- `internal/server`: HTTP client API, status, configuration, and the concrete engine-to-Raft command application function.
- `cmd/lrdb`: argument parsing, resource construction, startup and shutdown only.

Use one event loop to own term, vote, role, leader ID, log, commit/applied indexes, election timers, follower progress, and pending proposals. No other goroutine changes these fields directly.

Network workers send typed results back to that loop. Tag outgoing work with its term and request generation so late replies cannot update current replication progress. Process a higher valid response term before ignoring an otherwise stale reply.

For v1, durable journal writes and engine application may block the loop. This deliberately favors simple ordering over throughput. Measure the cost before introducing a separate persistence or apply pipeline. Use buffered one-result channels for client completion so canceled requests cannot block Raft.

Expose a small node API: submit a command with a context, obtain a status snapshot, and close the node. Keep transport/time injection limited to the seams required by deterministic tests.

## Raft protocol requirements

Use the extended Raft paper, especially Figure 2, as the implementation reference: <https://raft.github.io/raft.pdf>.

### State and entries

- Persist `currentTerm`, `votedFor`, and all log additions/replacements before sending replies that depend on them.
- Persist monotonic `commitIndex` before applying newly committed entries. Persisting commitment is an explicit recovery extension; it does not replace Raft's commitment rules.
- Track `lastApplied` in memory; reconstruct it on startup by replaying committed entries into a fresh engine.
- Each log entry contains index, term, and a command: `put`, `delete`, `get`, or `noop`. Indexes start at 1; index 0 is the sentinel with term 0.
- Track `nextIndex` and `matchIndex` per follower while leader. Match progress must never be inferred from a failed or stale response.

### Election

1. On election timeout, increment and persist the term and self-vote before sending vote requests.
2. A vote request includes candidate ID, term, last log index, and last log term.
3. Grant at most one vote per term, only to a candidate whose log is at least as up to date, comparing last term before last index.
4. Reset the election timer on starting an election, granting a vote, or receiving a recognized leader's AppendEntries in the current/higher term. Do not reset it merely because a stale RPC or rejected vote request arrived.
5. A majority of votes makes the candidate leader. Initialize follower progress and immediately append a current-term no-op.
6. Step down on a higher term, persisting the term and cleared vote before replying. A candidate receiving valid same-term AppendEntries becomes a follower.

### Replication and commitment

1. Leaders persist a proposed entry locally before replication.
2. AppendEntries includes term, leader ID, previous index/term, entries, and leader commit index. Heartbeats use the same consistency checks with an empty entries list.
3. Reject stale terms or a mismatching previous entry. When incoming entries conflict, replace only the conflicting uncommitted suffix. Never truncate merely because an incoming batch is shorter.
4. Sync the journal before acknowledging an accepted append. Duplicate delivery must not create duplicate indexes.
5. On rejection, decrement `nextIndex` and retry in bounded batches; optimize with conflict hints only in a later milestone.
6. Leaders advance commitment to an index replicated on a majority only if that entry belongs to the current term; earlier entries become committed with that prefix.
7. Followers advance commitment only through the prefix validated by the current successful AppendEntries, bounded by the leader commit index and the last matched index in that RPC. Never apply a divergent local suffix.
8. Apply every newly committed entry once in increasing index order during a running process. An attempt to overwrite a committed entry is a fatal invariant failure.

### Application and leadership changes

- Put/delete success requires majority commitment and successful local engine application.
- A get is a log entry. Capture a copy of its value or missing-key result exactly when applying that entry, before later entries can change the key.
- Replayed gets/no-ops do not mutate the engine or produce client replies.
- Pending requests are identified by their proposal term/index. Fail outstanding client waiters on leadership loss; later commitment remains possible.
- A deadline stops waiting, not the replicated operation. Never roll back a log entry because its HTTP request was canceled.
- An isolated former leader may continue believing it is leader until it hears a newer term; it must still be unable to complete new reads or writes without a majority.
