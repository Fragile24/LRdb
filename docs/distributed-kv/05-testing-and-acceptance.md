# Testing and acceptance criteria

[Back to the implementation plan](../../DISTRIBUTED_KV_PLAN.md).

Status: planned; read the main plan for shared scope and defaults.

## Test matrix and acceptance criteria

| Area | Required scenarios | Acceptance |
| --- | --- | --- |
| Elections | Initial election, split vote, candidate restart, delayed votes | One leader per term; retries converge after communication stabilizes |
| Voting | Stale candidate, repeat request, crash after persisting vote | No double vote in a term; stale logs cannot win |
| Replication | Duplicate batches, mismatching prefix, shorter batch, delayed rejection | Matching prefix preserved; no accidental suffix deletion or progress regression |
| Commitment | Two of three acknowledgments, one of three, old-term entry | Only a valid majority/current-term rule advances leader commitment |
| Application | Put/delete/get interleavings and overwritten keys | Apply in index order; read captures the value at its own position |
| Partitions | Isolated leader; isolated follower; heal after new writes | Minority completes no new operations; healed replicas converge |
| Recovery | Individual restart, full restart, uncommitted tail | Acknowledged values survive; uncommitted commands are not exposed |
| Persistence | Short write, sync failure, truncated tail, bad checksum | No success dependent on failed durability; recoverable tail repaired; corruption fails closed |
| API | Missing keys, empty values, malformed input, redirects, timeouts | Correct status/body; unknown write outcome documented |
| Lifecycle | Close during flush/compaction/application; canceled client | No use-after-close, deadlock, goroutine leak, or blocked completion channel |

Use a deterministic in-memory transport with controllable drop, delay, duplication, partition, and delivery order. Inspect protocol state through test-only helpers, not production mutation endpoints.

For small concurrent histories, implement a bounded backtracking checker against a sequential single-key map model. Enforce real-time ordering when one request completes before another begins. Timed-out operations are indeterminate and may have taken effect; do not incorrectly classify them as definite failures. Use this checker on short targeted histories, not unbounded benchmark traffic.

Use subprocess tests for actual kill/restart behavior. Obtain unused listener ports from the OS and use temporary data directories. Discover roles through status and poll with deadlines instead of relying on fixed sleeps. Keep simulated partition tests deterministic; real-process tests primarily validate persistence and transport wiring.

Required commands: `go test ./...`, `go vet ./...`, and `go test -race ./...` on a supported environment. Use a writable temporary `GOCACHE` if the host's default cache is inaccessible. Add a Linux CI job for the race detector if the Windows toolchain lacks its prerequisites.
