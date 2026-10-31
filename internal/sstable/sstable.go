package sstable

import (
	"encoding/binary"
	"fmt"
	"io"
	"os"
	"sort"

	"github.com/ViMinhThang/LRdb/internal/record"
)

type Entry = record.Entry

type indexEntry struct {
	lastKey string
	offset  uint64
	size    uint64
}

type Builder struct {
	file              *os.File
	currentBlockSize  uint64
	currentFileOffset uint64
	index             []indexEntry
	blockSizeLimit    uint64
}

func NewBuilder(filePath string, blockSizeLimit uint64) (*Builder, error) {
	file, err := os.OpenFile(filePath, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0644)
	if err != nil {
		return nil, err
	}
	return &Builder{file: file, blockSizeLimit: blockSizeLimit}, nil
}

func (b *Builder) AppendEntry(entry Entry) error {
	if len(entry.Value) > int(record.TombstoneMask-1) {
		return fmt.Errorf("value size exceeds limit")
	}

	keySize := uint32(len(entry.Key))
	valueSize := uint32(len(entry.Value))
	if b.currentBlockSize == 0 {
		b.index = append(b.index, indexEntry{offset: b.currentFileOffset})
	}

	entrySize := uint64(8) + uint64(keySize) + uint64(valueSize)
	header := make([]byte, 8)
	binary.BigEndian.PutUint32(header[0:4], keySize)

	encodedValueSize := valueSize
	if entry.Deleted {
		encodedValueSize |= record.TombstoneMask
	}
	binary.BigEndian.PutUint32(header[4:8], encodedValueSize)

	if _, err := b.file.Write(header); err != nil {
		return err
	}
	if _, err := b.file.Write([]byte(entry.Key)); err != nil {
		return err
	}
	if _, err := b.file.Write(entry.Value); err != nil {
		return err
	}

	current := &b.index[len(b.index)-1]
	current.lastKey = entry.Key
	current.size += entrySize

	b.currentFileOffset += entrySize
	b.currentBlockSize += entrySize
	if b.currentBlockSize >= b.blockSizeLimit {
		b.currentBlockSize = 0
	}
	return nil
}

func (b *Builder) Finish() error {
	indexOffset := b.currentFileOffset

	for _, entry := range b.index {
		key := []byte(entry.lastKey)
		buf := make([]byte, 20)
		binary.BigEndian.PutUint64(buf[0:8], entry.offset)
		binary.BigEndian.PutUint64(buf[8:16], entry.size)
		binary.BigEndian.PutUint32(buf[16:20], uint32(len(key)))

		if _, err := b.file.Write(buf); err != nil {
			return err
		}
		if _, err := b.file.Write(key); err != nil {
			return err
		}
		b.currentFileOffset += uint64(20 + len(key))
	}

	indexSize := b.currentFileOffset - indexOffset
	footer := make([]byte, 16)
	binary.BigEndian.PutUint64(footer[0:8], indexOffset)
	binary.BigEndian.PutUint64(footer[8:16], indexSize)
	if _, err := b.file.Write(footer); err != nil {
		return err
	}

	if err := b.file.Sync(); err != nil {
		return err
	}
	return b.file.Close()
}

func (b *Builder) Close() error {
	return b.file.Close()
}

type Reader struct {
	file     *os.File
	filePath string
	index    []indexEntry
}

func Open(filePath string) (*Reader, error) {
	file, err := os.Open(filePath)
	if err != nil {
		return nil, err
	}

	reader := &Reader{file: file, filePath: filePath}
	if reader.index, err = reader.readIndex(); err != nil {
		file.Close()
		return nil, err
	}
	return reader, nil
}

func (r *Reader) Close() error {
	return r.file.Close()
}

func (r *Reader) Path() string {
	return r.filePath
}

func (r *Reader) readIndex() ([]indexEntry, error) {
	if _, err := r.file.Seek(-16, io.SeekEnd); err != nil {
		return nil, err
	}
	footer := make([]byte, 16)
	if _, err := io.ReadFull(r.file, footer); err != nil {
		return nil, err
	}

	indexOffset := binary.BigEndian.Uint64(footer[0:8])
	indexSize := binary.BigEndian.Uint64(footer[8:16])
	if _, err := r.file.Seek(int64(indexOffset), io.SeekStart); err != nil {
		return nil, err
	}

	buf := make([]byte, indexSize)
	if _, err := io.ReadFull(r.file, buf); err != nil {
		return nil, err
	}

	var index []indexEntry
	for cursor := 0; cursor < len(buf); {
		offset := binary.BigEndian.Uint64(buf[cursor : cursor+8])
		size := binary.BigEndian.Uint64(buf[cursor+8 : cursor+16])
		keySize := binary.BigEndian.Uint32(buf[cursor+16 : cursor+20])
		cursor += 20

		lastKey := string(buf[cursor : cursor+int(keySize)])
		cursor += int(keySize)
		index = append(index, indexEntry{lastKey: lastKey, offset: offset, size: size})
	}
	return index, nil
}

func (r *Reader) Get(key string) (Entry, bool, error) {
	i := sort.Search(len(r.index), func(i int) bool { return key <= r.index[i].lastKey })
	if i == len(r.index) {
		return Entry{}, false, nil
	}

	entries, err := r.readBlock(r.index[i])
	if err != nil {
		return Entry{}, false, err
	}
	for _, entry := range entries {
		if entry.Key == key {
			return entry, true, nil
		}
		if entry.Key > key {
			break
		}
	}
	return Entry{}, false, nil
}

func (r *Reader) Entries() ([]Entry, error) {
	var entries []Entry
	for _, index := range r.index {
		block, err := r.readBlock(index)
		if err != nil {
			return nil, err
		}
		entries = append(entries, block...)
	}
	return entries, nil
}

func (r *Reader) readBlock(index indexEntry) ([]Entry, error) {
	buf := make([]byte, index.size)
	if _, err := r.file.ReadAt(buf, int64(index.offset)); err != nil {
		return nil, err
	}
	return parseBlockEntries(buf), nil
}

func parseBlockEntries(buf []byte) []Entry {
	var entries []Entry
	for cursor := 0; cursor < len(buf); {
		keySize := binary.BigEndian.Uint32(buf[cursor : cursor+4])
		encodedValueSize := binary.BigEndian.Uint32(buf[cursor+4 : cursor+8])
		deleted := encodedValueSize&record.TombstoneMask != 0
		valueSize := encodedValueSize &^ record.TombstoneMask
		cursor += 8

		key := string(buf[cursor : cursor+int(keySize)])
		cursor += int(keySize)

		value := buf[cursor : cursor+int(valueSize)]
		cursor += int(valueSize)

		entries = append(entries, Entry{Key: key, Value: value, Deleted: deleted})
	}
	return entries
}
