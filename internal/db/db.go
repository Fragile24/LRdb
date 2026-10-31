package db

import (
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"sync"

	"github.com/ViMinhThang/LRdb/internal/memtable"
	"github.com/ViMinhThang/LRdb/internal/record"
	"github.com/ViMinhThang/LRdb/internal/sstable"
	"github.com/ViMinhThang/LRdb/internal/wal"
)

const (
	defaultMemTableSizeLimit = 4 * 1024 * 1024
	defaultSSTableBlockSize  = 4096
	compactionThreshold      = 4
)

type DB struct {
	memTable   *memtable.SkipList
	immutable  *memtable.SkipList
	wal        *wal.WAL
	dir        string
	nextID     uint64
	sstables   []*sstable.Reader
	maxLevel   int
	compacting bool
	mu         sync.RWMutex
}

// OpenDB opens (or creates) a database stored alongside walPath.
func OpenDB(walPath string, maxLevel int) (*DB, error) {
	mem := memtable.NewSkipList(maxLevel)
	if err := wal.Replay(walPath, mem.Put); err != nil {
		return nil, err
	}

	dir := filepath.Dir(walPath)
	sstables, nextID, err := loadSSTables(dir)
	if err != nil {
		return nil, err
	}

	w, err := wal.NewWAL(walPath)
	if err != nil {
		return nil, err
	}

	return &DB{
		memTable: mem,
		wal:      w,
		dir:      dir,
		nextID:   nextID,
		sstables: sstables,
		maxLevel: maxLevel,
	}, nil
}

// loadSSTables reads SSTables from dir, removing leftover temp files.
func loadSSTables(dir string) ([]*sstable.Reader, uint64, error) {
	temps, _ := filepath.Glob(filepath.Join(dir, "*.sst.tmp"))
	for _, path := range temps {
		_ = os.Remove(path)
	}

	paths, _ := filepath.Glob(filepath.Join(dir, "*.sst"))
	sort.Strings(paths)

	var readers []*sstable.Reader
	var nextID uint64
	for _, path := range paths {
		var id uint64
		if _, err := fmt.Sscanf(filepath.Base(path), "%d.sst", &id); err == nil && id >= nextID {
			nextID = id + 1
		}

		reader, err := sstable.Open(path)
		if err != nil {
			return nil, 0, err
		}
		readers = append(readers, reader)
	}
	return readers, nextID, nil
}

func (db *DB) Put(key string, value []byte) error {
	entry := record.Entry{Key: key, Value: value}

	db.mu.Lock()
	defer db.mu.Unlock()

	if err := db.wal.Write(entry); err != nil {
		return err
	}

	db.memTable.Put(entry)
	if db.memTable.Size() >= defaultMemTableSizeLimit && db.immutable == nil {
		db.immutable = db.memTable
		db.memTable = memtable.NewSkipList(db.maxLevel)
		// A failed flush is recoverable: the WAL still has the data.
		go db.flush()
	}
	return nil
}

func (db *DB) Get(key string) ([]byte, bool) {
	db.mu.RLock()
	defer db.mu.RUnlock()

	if entry, found := db.memTable.Get(key); found {
		if entry.Deleted {
			return nil, false
		}
		return entry.Value, true
	}

	if db.immutable != nil {
		if entry, found := db.immutable.Get(key); found {
			if entry.Deleted {
				return nil, false
			}
			return entry.Value, true
		}
	}

	for i := len(db.sstables) - 1; i >= 0; i-- {
		entry, found, err := db.sstables[i].Get(key)
		if err != nil || !found {
			continue
		}
		if entry.Deleted {
			return nil, false
		}
		return entry.Value, true
	}
	return nil, false
}

// flush writes the immutable memtable to disk.
func (db *DB) flush() error {
	db.mu.Lock()
	if db.immutable == nil {
		db.mu.Unlock()
		return nil
	}
	mem := db.immutable
	sstPath := filepath.Join(db.dir, fmt.Sprintf("%05d.sst", db.nextID))
	db.nextID++
	db.mu.Unlock()

	reader, err := writeSSTableAtomically(sstPath, mem.Entries())
	if err != nil {
		return err
	}

	db.mu.Lock()
	db.sstables = append(db.sstables, reader)
	if db.immutable == mem {
		db.immutable = nil
	}
	db.mu.Unlock()

	return db.maybeCompact()
}

func (db *DB) maybeCompact() error {
	db.mu.Lock()
	if len(db.sstables) < compactionThreshold || db.compacting {
		db.mu.Unlock()
		return nil
	}

	readers := append([]*sstable.Reader(nil), db.sstables...)
	sstPath := filepath.Join(db.dir, fmt.Sprintf("%05d.sst", db.nextID))
	db.nextID++
	db.compacting = true
	db.mu.Unlock()

	defer func() {
		db.mu.Lock()
		db.compacting = false
		db.mu.Unlock()
	}()

	return db.compactSSTables(readers, sstPath)
}

func (db *DB) compactSSTables(readers []*sstable.Reader, sstPath string) error {
	latest := make(map[string]sstable.Entry)
	for _, reader := range readers {
		entries, err := reader.Entries()
		if err != nil {
			return err
		}
		for _, entry := range entries {
			latest[entry.Key] = entry
		}
	}

	entries := make([]sstable.Entry, 0, len(latest))
	for _, entry := range latest {
		if !entry.Deleted {
			entries = append(entries, entry)
		}
	}
	sort.Slice(entries, func(i, j int) bool { return entries[i].Key < entries[j].Key })

	var newReader *sstable.Reader
	if len(entries) > 0 {
		reader, err := writeSSTableAtomically(sstPath, entries)
		if err != nil {
			_ = os.Remove(sstPath)
			return err
		}
		newReader = reader
	}

	compacted := make(map[*sstable.Reader]struct{}, len(readers))
	for _, reader := range readers {
		compacted[reader] = struct{}{}
	}

	db.mu.Lock()
	var remaining []*sstable.Reader
	for _, reader := range db.sstables {
		if _, ok := compacted[reader]; !ok {
			remaining = append(remaining, reader)
		}
	}
	if newReader != nil {
		db.sstables = append([]*sstable.Reader{newReader}, remaining...)
	} else {
		db.sstables = remaining
	}
	db.mu.Unlock()

	var firstErr error
	for _, reader := range readers {
		if err := reader.Close(); err != nil && firstErr == nil {
			firstErr = err
		}
		if err := os.Remove(reader.Path()); err != nil && !os.IsNotExist(err) && firstErr == nil {
			firstErr = err
		}
	}
	return firstErr
}

func writeSSTableAtomically(sstPath string, entries []sstable.Entry) (*sstable.Reader, error) {
	tmpPath := sstPath + ".tmp"
	_ = os.Remove(tmpPath)

	builder, err := sstable.NewBuilder(tmpPath, defaultSSTableBlockSize)
	if err != nil {
		return nil, err
	}

	closed := false
	defer func() {
		if !closed {
			_ = builder.Close()
		}
		_ = os.Remove(tmpPath)
	}()

	for _, entry := range entries {
		if err := builder.AppendEntry(entry); err != nil {
			return nil, err
		}
	}
	if err := builder.Finish(); err != nil {
		return nil, err
	}
	closed = true

	if err := os.Rename(tmpPath, sstPath); err != nil {
		return nil, err
	}
	return sstable.Open(sstPath)
}

// Close releases database resources.
func (db *DB) Close() error {
	db.mu.Lock()
	defer db.mu.Unlock()

	if err := db.wal.Close(); err != nil {
		return err
	}
	for _, reader := range db.sstables {
		if err := reader.Close(); err != nil {
			return err
		}
	}
	return nil
}
