package record

const TombstoneMask uint32 = 1 << 31

type Entry struct {
	Key     string
	Value   []byte
	Deleted bool
}