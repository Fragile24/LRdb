# Demonstration, measurements, and limitations

[Back to the implementation plan](../../DISTRIBUTED_KV_PLAN.md).

Status: planned; read the main plan for shared scope and defaults.

## Demonstration, measurements, and documentation

The README should explain:

- The distinction between LRdb's local WAL and the authoritative Raft journal.
- The path of a write from request to majority durability to application to response.
- Why reads are logged and why an isolated leader cannot safely serve them locally.
- How restart replay and conflicting uncommitted suffixes work.
- How to start, inspect, stop, restart, and deliberately fail a node.
- The fixed-membership, full-replay, unlimited-history, and trusted-network limitations.

Measure standalone and three-node performance under the same workload. Report hardware/OS/Go version, value size, key count, client concurrency, duration, successful throughput, latency percentiles, errors, and whether all nodes ran on one machine. Measure failover from process termination to the first successful operation through the replacement leader. Do not invent performance claims or extrapolate a local benchmark into production capacity.

Use structured event logs for term/role changes, elected leader, peer failures, recovery duration, and fatal persistence errors. Avoid per-heartbeat logging by default. A full monitoring stack is deferred.

The strongest CV evidence is a runnable failure demonstration plus documented invariants and test results. Any resume statement should describe only capabilities implemented and verified by this milestone.

## Known costs and next milestone

- Physical journal size grows with writes, reads, no-ops, and superseded log suffixes. There is no disk-use bound in v1.
- Restart reconstructs the logical log and replays all committed mutations. Startup time and memory use grow with history.
- Logged reads pay replication latency and consume disk space. Journal sync and engine sync both contribute to latency.
- Synchronous application may delay heartbeats under heavy disk load; this is a measured performance limitation, not permission to relax durability.
- Repeating a timed-out put/delete can execute it again after intervening writes. Idempotent-looking operations do not provide exactly-once semantics.

After the first release is verified, the next planned design topic is snapshots and atomic snapshot installation, including an engine checkpoint tied to a Raft index/term. ReadIndex, deduplication, and dynamic membership should each be separate subsequent changes with their own correctness tests.
