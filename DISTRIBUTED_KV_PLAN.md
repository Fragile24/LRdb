# LRdb distributed key-value store: implementation plan

Status: planned; this document does not imply the features are implemented.

## 1. Goal and completion criteria

Build a CV project that demonstrates an original Go implementation of Raft integrated with LRdb's existing storage engine. The first release is one fixed three-node replication group. Every node stores every key.

The release is complete when a reproducible demonstration can:

1. Start three independent processes with separate data directories and addresses.
2. Elect one leader and perform put, get, and delete operations through it.
3. Stop the leader, elect a replacement, and continue operations with the remaining majority.
4. Restart the old leader and bring its data into agreement with the cluster.
5. Restart the entire cluster without losing any acknowledged writes or deletions.
6. Demonstrate that a minority partition cannot successfully complete client reads or writes.
7. Pass automated protocol, persistence, integration, and race tests.

This is an educational implementation with demonstrated guarantees, not a claim of production readiness. Favor clear state transitions and reproducible evidence over speculative optimization.

## 2. Current repository baseline

The repository uses Go and currently has no third-party module dependencies.

| Component | Current behavior | Work needed for this milestone |
| --- | --- | --- |
| `cmd/lrdb/main.go` | Single HTTP process; hardcoded `wal.log` and `:8080`; `/put` and `/get` | Configurable standalone/cluster startup, routing through Raft, delete/status endpoints, graceful shutdown |
| `internal/engine` | Skip-list memtable, immutable memtable, SSTables, background flush and compaction | Safe lifecycle, error propagation, reliable serialized application |
| `internal/wal` | Local put/delete records with checksums and sync per write | Keep as engine WAL; use a separate journal for Raft metadata and log edits |
| `internal/sstable` | Table building, indexed reads, full-table compaction inputs | Preserve format; address errors and concurrency needed by the integration |
| `tests` | Storage tests and benchmarks | Keep baseline; add protocol and multi-node verification |

Inspection findings to account for:

- `DB.Get` currently hides SSTable read errors, making corruption look like a missing key.
- Background flush errors are ignored, and `Close` does not wait for background work.
- Multiple callers of `Flush` can select the same immutable memtable.
- The engine WAL is retained and replayed; there is no persisted Raft applied index or snapshot interface.
- There is an existing user edit to a comment in `internal/sstable/builder.go`; preserve it.
- `go test ./...` passed during planning with a writable temporary Go build cache. Race checks have not yet been run.

## 3. Fixed scope and defaults

### Included

- Custom Raft leader election, replication, persistence, conflict repair, and majority commitment.
- Strongly consistent single-key put/get/delete operations.
- Fixed membership, restart recovery, follower catch-up, status information, automated failure tests, and a local demo.
- Go standard-library HTTP/JSON transport and testing tools. No consensus library.

### Deferred

- Sharding, membership changes, snapshots, log compaction, transactions, compare-and-swap, TTLs, range scans, and watches.
- Request deduplication and exactly-once execution.
- Read leases, ReadIndex, pipelined replication, batching client proposals, pre-vote, and leadership transfer.
- Authentication, TLS, Kubernetes deployment, a dashboard, and production operations tooling.

### Operational defaults

| Setting | Default |
| --- | --- |
| Cluster members | Exactly three voting nodes, supplied in configuration |
| Heartbeat interval | 100 ms |
| Election timeout | Independently randomized between 500 and 1,000 ms each reset |
| Peer RPC deadline | 300 ms |
| Client operation deadline | 5 seconds |
| Concurrent append RPCs | At most one in flight per follower |
| Append batch | At most 64 entries and approximately 1 MiB; permit one larger valid entry |
| Key/value limits | Nonempty key up to 4 KiB; value up to 1 MiB |
| HTTP request body limit | 2 MiB for clients; 4 MiB for peer RPCs |

Timing is injectable in tests. These local-demo defaults are not throughput or failover guarantees.

## Detailed plans

Read the documents below in order for the full design. Use the milestone document as the implementation checklist; architecture, persistence, and API documents define the required behavior, and the test plan defines acceptance.

- [Architecture and Raft protocol](docs/distributed-kv/01-architecture-and-raft.md).
- [Persistence, recovery, and storage integration](docs/distributed-kv/02-persistence-and-recovery.md).
- [Configuration, APIs, and process lifecycle](docs/distributed-kv/03-configuration-and-api.md).
- [Implementation milestones](docs/distributed-kv/04-implementation-milestones.md).
- [Testing and acceptance criteria](docs/distributed-kv/05-testing-and-acceptance.md).
- [Demonstration, measurements, and limitations](docs/distributed-kv/06-demo-and-limitations.md).

These documents are one coordinated plan. Implement the agreed core-Raft milestone first; deferred features remain outside its completion criteria. No implementation code has been changed by this planning work.
