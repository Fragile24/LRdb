# Implementation milestones

[Back to the implementation plan](../../DISTRIBUTED_KV_PLAN.md).

Status: planned; read the main plan for shared scope and defaults.

## Implementation milestones

Complete each gate before moving to the next. This order is part of the implementation plan.

### M1 — Storage lifecycle and application boundary

- Add safe read/error propagation, value ownership, serialized flush, background-error reporting, and idempotent coordinated close.
- Define command/result types and a concrete engine application function.
- Gate: existing storage tests pass; focused concurrency/error tests cover the new behavior.

### M2 — Durable Raft journal

- Implement framed writes, sync, replay, logical suffix replacement, and commit metadata.
- Add identity validation and fresh derived-engine replay.
- Gate: reopen reconstructs exact state; partial tails are repaired; corrupt records and committed-prefix changes are rejected.

### M3 — Deterministic Raft core

- Implement time-driven election and message-driven protocol transitions with injected ticks and message delivery.
- Implement current-term no-op, conflict repair, majority commitment, and sequential application.
- Gate: deterministic simulations pass without HTTP or sleep-based election assertions.

### M4 — Runtime and HTTP integration

- Add real timers, peer workers, validated configuration, client routing, status, and shutdown.
- Preserve standalone mode and add clustered delete/read/write behavior.
- Gate: three real processes replicate requests and successfully fail over after leader termination.

### M5 — Failure verification

- Add partition/heal, restart, delayed-message, disk-error, and client-history scenarios.
- Run the race detector on a supported runner and fix failures.
- Gate: every acknowledged write survives tested crashes; completed histories meet the strong-consistency checks below.

### M6 — CV presentation and reproducibility

- Add example configurations, a PowerShell local launcher, and documented manual commands usable on other platforms.
- Add a repeatable demo that discovers the leader, writes data, kills it, waits for replacement, verifies data, restarts the node, and verifies catch-up.
- Add benchmark results with methodology and architecture documentation.
- Gate: a clean checkout can follow the README to reproduce the tests and demonstration.
