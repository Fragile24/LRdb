package wal

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"os"

	"github.com/ViMinhThang/LRdb/internal/record"
)

const maxRecordSize = 64 * 1024 * 1024

type WAL struct {
	file *os.File
}

type Record = record.Entry

func NewWAL(path string) (*WAL, error) {
	file, err := os.OpenFile(path, os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0644)
	if err != nil {
		return nil, err
	}
	return &WAL{file: file}, nil
}

func (w *WAL) Write(entry Record) error {
	key := []byte(entry.Key)
	if len(entry.Value) > int(record.TombstoneMask-1) {
		return fmt.Errorf("value size exceeds limit")
	}

	buf := make([]byte, 12+len(key)+len(entry.Value))
	binary.BigEndian.PutUint32(buf[4:8], uint32(len(key)))

	valueSize := uint32(len(entry.Value))
	if entry.Deleted {
		valueSize |= record.TombstoneMask
	}
	binary.BigEndian.PutUint32(buf[8:12], valueSize)

	copy(buf[12:], key)
	copy(buf[12+len(key):], entry.Value)
	binary.BigEndian.PutUint32(buf[0:4], crc32.ChecksumIEEE(buf[4:]))

	if _, err := w.file.Write(buf); err != nil {
		return err
	}
	return w.file.Sync()
}

// Replay calls apply for every valid record in path. A missing WAL is empty.
func Replay(path string, apply func(Record)) error {
	file, err := os.Open(path)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return nil
		}
		return err
	}
	defer file.Close()

	header := make([]byte, 12)
	for recordIndex := 0; ; recordIndex++ {
		if _, err := io.ReadFull(file, header); err != nil {
			if isEOF(err) {
				return nil
			}
			return err
		}

		checksum := binary.BigEndian.Uint32(header[0:4])
		keySize := binary.BigEndian.Uint32(header[4:8])
		valueSize := binary.BigEndian.Uint32(header[8:12])
		deleted := valueSize&record.TombstoneMask != 0
		valueSize &^= record.TombstoneMask

		if uint64(keySize)+uint64(valueSize) > maxRecordSize {
			return fmt.Errorf("record size exceeds limit")
		}

		data := make([]byte, keySize+valueSize)
		if _, err := io.ReadFull(file, data); err != nil {
			if isEOF(err) {
				return nil
			}
			return err
		}

		hasher := crc32.NewIEEE()
		hasher.Write(header[4:12])
		hasher.Write(data)
		if hasher.Sum32() != checksum {
			return fmt.Errorf("corruption detected at record %d", recordIndex)
		}

		apply(Record{
			Key:     string(data[:keySize]),
			Value:   data[keySize:],
			Deleted: deleted,
		})
	}
}

func isEOF(err error) bool {
	return errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF)
}

func (w *WAL) Close() error {
	return w.file.Close()
}
