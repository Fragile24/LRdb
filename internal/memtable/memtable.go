package memtable

import "github.com/ViMinhThang/LRdb/internal/record"

type node struct {
	key     string
	value   []byte
	deleted bool
	forward []*node
}

type Entry = record.Entry

type SkipList struct {
	head     *node
	maxLevel int
	level    int
	size     int64
	rng      uint64
}

func NewSkipList(maxLevel int) *SkipList {
	return &SkipList{
		head:     &node{forward: make([]*node, maxLevel)},
		maxLevel: maxLevel,
		level:    1,
		rng:      0x9e3779b97f4a7c15,
	}
}

// randomLevel picks a skip-list height: level 1 is 50%, level 2 is 25%, and so on.
func (sl *SkipList) randomLevel() int {
	lvl := 1
	for lvl < sl.maxLevel {
		sl.rng ^= sl.rng << 13
		sl.rng ^= sl.rng >> 7
		sl.rng ^= sl.rng << 17
		if sl.rng&1 == 0 {
			break
		}
		lvl++
	}
	return lvl
}

func (sl *SkipList) Put(entry Entry) {
	update := make([]*node, sl.maxLevel)
	curr := sl.findLessThan(entry.Key, update).forward[0]

	if curr != nil && curr.key == entry.Key {
		sl.size += int64(len(entry.Value)) - int64(len(curr.value))
		curr.value = entry.Value
		curr.deleted = entry.Deleted
		return
	}

	newLevel := sl.randomLevel()
	if newLevel > sl.level {
		for i := sl.level; i < newLevel; i++ {
			update[i] = sl.head
		}
		sl.level = newLevel
	}

	newNode := &node{
		key:     entry.Key,
		value:   entry.Value,
		deleted: entry.Deleted,
		forward: make([]*node, newLevel),
	}
	for i := 0; i < newLevel; i++ {
		newNode.forward[i] = update[i].forward[i]
		update[i].forward[i] = newNode
	}
	sl.size += int64(len(entry.Key) + len(entry.Value))
}

func (sl *SkipList) Get(key string) (Entry, bool) {
	curr := sl.findLessThan(key, nil).forward[0]
	if curr != nil && curr.key == key {
		return Entry{Key: curr.key, Value: curr.value, Deleted: curr.deleted}, true
	}
	return Entry{}, false
}

func (sl *SkipList) findLessThan(key string, update []*node) *node {
	curr := sl.head
	for i := sl.level - 1; i >= 0; i-- {
		for curr.forward[i] != nil && curr.forward[i].key < key {
			curr = curr.forward[i]
		}
		if update != nil {
			update[i] = curr
		}
	}
	return curr
}

func (sl *SkipList) Entries() []Entry {
	var entries []Entry
	for n := sl.head.forward[0]; n != nil; n = n.forward[0] {
		entries = append(entries, Entry{Key: n.key, Value: n.value, Deleted: n.deleted})
	}
	return entries
}

func (sl *SkipList) Size() int64 {
	return sl.size
}
