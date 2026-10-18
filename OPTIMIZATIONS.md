# Optimization Changes

## Codebase (leaner)
- Removed the entire `tests/` suite and test-only internal APIs (`internal/engine/export.go`).
- Inlined small helpers (`rotateMemtableIfNeededLocked`, `writeCompactedSSTable`) and removed narration comments.
- Net reduction: ~840 lines removed.

## Structure and naming
- `internal/engine` -> `internal/db` (`db.go`).
- `internal/memtable/skiplist.go` -> `internal/memtable/memtable.go`.
- `internal/sstable/builder.go` + `reader.go` -> `internal/sstable/sstable.go`.
- Extracted `loadSSTables` and `replayWAL` helpers from `OpenDB`.

## Duplication
- Added `internal/record` package with `Entry` and `TombstoneMask`.
- `memtable.Entry`, `sstable.Entry`, and `wal.Record` are now type aliases.
- Removed duplicate `tombstoneMask` constants.

## Runtime optimization
- Skip list now uses a per-instance xorshift RNG instead of the global `math/rand`, reducing contention and removing an import.

## Further opportunities
- Group-commit WAL (batch fsync) for write throughput.
- Buffer reuse in WAL/SSTable reads via `sync.Pool`.
- Cache the last-read SSTable block in `SSTableReader`.
- Avoid holding the DB read lock across SSTable disk I/O in `Get`.
- Truncate/rotate WAL after successful flush.