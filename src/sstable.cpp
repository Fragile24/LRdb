#include "sstable.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <thread>
#include <utility>

namespace lrdb {

namespace {

constexpr uint64_t kSSTableV2Magic = 0x4C52444253535432ULL;  // "LRDBSST2"
constexpr size_t kV2FooterSize = 48;
constexpr size_t kBloomBlockBytes = 64;

inline uint64_t BloomBlockIndex(uint64_t hash, uint64_t num_blocks) noexcept {
    return (static_cast<uint64_t>(static_cast<uint32_t>(hash)) * num_blocks) >> 32;
}

inline uint64_t BloomBitMix(uint64_t hash) noexcept {
    uint64_t x = (hash >> 32) ^ (hash * 0x9e3779b97f4a7c15ULL);
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    return x;
}

inline void BloomInsert(uint8_t* bloom_data, uint64_t num_blocks, uint64_t hash) noexcept {
    const uint64_t blk_idx = BloomBlockIndex(hash, num_blocks);
    uint8_t* blk = bloom_data + blk_idx * kBloomBlockBytes;
    const uint64_t x = BloomBitMix(hash);
    for (int i = 0; i < 8; ++i) {
        uint64_t w = detail::ReadLE64Unaligned(blk + i * 8);
        w |= uint64_t{1} << ((x >> (i * 6)) & 63U);
        if constexpr (std::endian::native == std::endian::big) {
            w = detail::ByteSwap64(w);
        }
        std::memcpy(blk + i * 8, &w, 8);
    }
}

}  // namespace

// ======================== SSTableBuilder ========================

SSTableBuilder::SSTableBuilder(File file, uint64_t block_size_limit)
    : file_(std::move(file)), block_size_limit_(block_size_limit) {
    write_buf_.reserve(kWriteBufferSize + 4096);
}

std::unique_ptr<SSTableBuilder> SSTableBuilder::Open(
    const std::filesystem::path& file_path,
    uint64_t block_size_limit) {
    return std::unique_ptr<SSTableBuilder>(
        new SSTableBuilder(File::OpenTruncateWrite(file_path), block_size_limit));
}

void SSTableBuilder::FlushWriteBuffer() {
    if (!write_buf_.empty()) {
        file_.WriteAll(write_buf_.data(), write_buf_.size());
        write_buf_.clear();
    }
}

void SSTableBuilder::AppendBytes(const uint8_t* data, size_t len) {
    if (len == 0) {
        return;
    }
    if (write_buf_.size() + len > kWriteBufferSize) {
        FlushWriteBuffer();
        if (len >= kWriteBufferSize) {
            file_.WriteAll(data, len);
            return;
        }
    }
    const size_t base = write_buf_.size();
    write_buf_.resize(base + len);
    std::memcpy(write_buf_.data() + base, data, len);
}

void SSTableBuilder::AppendEntry(const Entry& entry) {
    AppendEntry(entry.key, entry.value.data(), entry.value.size(), entry.deleted);
}

void SSTableBuilder::AppendEntry(
    std::string_view key,
    const uint8_t* value,
    size_t value_len,
    bool deleted) {
    if (key.size() > std::numeric_limits<uint32_t>::max()) {
        throw std::runtime_error("key size exceeds limit");
    }
    if (value_len > static_cast<size_t>(kTombstoneMask - 1)) {
        throw std::runtime_error("value size exceeds limit");
    }

    if (!has_min_key_) {
        min_key_.assign(key.data(), key.size());
        has_min_key_ = true;
    }

    if (current_block_entries_ == 0) {
        current_block_start_offset_ = current_file_offset_;
        current_block_data_size_ = 0;
        current_block_restarts_.clear();
    }

    if (current_block_entries_ % kRestartInterval == 0) {
        current_block_restarts_.push_back(static_cast<uint32_t>(current_block_data_size_));
    }

    const uint32_t key_size = static_cast<uint32_t>(key.size());
    uint32_t encoded_value_size = static_cast<uint32_t>(value_len);
    if (deleted) {
        encoded_value_size |= kTombstoneMask;
    }

    const uint64_t entry_size = uint64_t{8} + key_size + value_len;
    uint8_t header[8];
    EncodeBE32(header, key_size);
    EncodeBE32(header + 4, encoded_value_size);

    AppendBytes(header, sizeof(header));
    if (key_size > 0) {
        AppendBytes(reinterpret_cast<const uint8_t*>(key.data()), key_size);
    }
    if (value_len > 0) {
        AppendBytes(value, value_len);
    }

    key_hashes_.push_back(HashKey64(key));
    current_block_last_key_.assign(key.data(), key.size());
    current_block_data_size_ += entry_size;
    current_file_offset_ += entry_size;
    ++current_block_entries_;

    if (current_block_data_size_ >= block_size_limit_) {
        FinishBlock();
    }
}

void SSTableBuilder::FinishBlock() {
    if (current_block_entries_ == 0) {
        return;
    }
    const size_t trailer_count = current_block_restarts_.size() + 1;
    const size_t trailer_bytes = trailer_count * 4;
    if (write_buf_.size() + trailer_bytes > kWriteBufferSize) {
        FlushWriteBuffer();
    }
    const size_t base = write_buf_.size();
    write_buf_.resize(base + trailer_bytes);
    uint8_t* dst = write_buf_.data() + base;
    for (uint32_t off : current_block_restarts_) {
        EncodeBE32(dst, off);
        dst += 4;
    }
    EncodeBE32(dst, static_cast<uint32_t>(current_block_restarts_.size()));

    current_file_offset_ += trailer_bytes;
    index_.push_back(SSTableIndexEntry{
        current_block_last_key_,
        current_block_start_offset_,
        current_block_data_size_ + trailer_bytes});

    current_block_entries_ = 0;
    current_block_data_size_ = 0;
    current_block_restarts_.clear();
}

void SSTableBuilder::Finish() {
    FinishBlock();

    const uint64_t index_offset = current_file_offset_;
    for (const auto& entry : index_) {
        if (entry.last_key.size() > std::numeric_limits<uint32_t>::max()) {
            throw std::runtime_error("index key size exceeds limit");
        }
        uint8_t buf[20];
        EncodeBE64(buf, entry.offset);
        EncodeBE64(buf + 8, entry.size);
        EncodeBE32(buf + 16, static_cast<uint32_t>(entry.last_key.size()));

        AppendBytes(buf, sizeof(buf));
        if (!entry.last_key.empty()) {
            AppendBytes(
                reinterpret_cast<const uint8_t*>(entry.last_key.data()),
                entry.last_key.size());
        }
        current_file_offset_ += 20 + entry.last_key.size();
    }
    const uint64_t index_size = current_file_offset_ - index_offset;

    const uint64_t bloom_offset = current_file_offset_;
    uint64_t bloom_num_blocks = 0;
    if (!key_hashes_.empty()) {
        bloom_num_blocks = std::max<uint64_t>(1, (key_hashes_.size() * 12 + 511) / 512);
        std::vector<uint8_t> bloom(static_cast<size_t>(bloom_num_blocks * kBloomBlockBytes), 0);
        for (uint64_t h : key_hashes_) {
            BloomInsert(bloom.data(), bloom_num_blocks, h);
        }
        AppendBytes(bloom.data(), bloom.size());
        current_file_offset_ += bloom.size();
    }

    const uint64_t meta_offset = current_file_offset_;
    {
        uint8_t len_buf[4];
        EncodeBE32(len_buf, static_cast<uint32_t>(min_key_.size()));
        AppendBytes(len_buf, sizeof(len_buf));
        if (!min_key_.empty()) {
            AppendBytes(reinterpret_cast<const uint8_t*>(min_key_.data()), min_key_.size());
        }
        current_file_offset_ += 4 + min_key_.size();
    }

    uint8_t footer[kV2FooterSize];
    EncodeBE64(footer + 0, index_offset);
    EncodeBE64(footer + 8, index_size);
    EncodeBE64(footer + 16, bloom_offset);
    EncodeBE64(footer + 24, bloom_num_blocks);
    EncodeBE64(footer + 32, meta_offset);
    EncodeBE64(footer + 40, kSSTableV2Magic);
    AppendBytes(footer, sizeof(footer));

    FlushWriteBuffer();
    file_.Sync();
    file_.Close();
}

void SSTableBuilder::Close() {
    file_.Close();
}

// ======================== SSTableReader ========================

SSTableReader::ReaderGuard::ReaderGuard(const SSTableReader& reader) noexcept
    : reader_(reader), stripe_(StackStripe(this)), active_(false) {
    reader_.reader_stripes_[stripe_].count.fetch_add(1, std::memory_order_seq_cst);
    if (reader_.closing_.load(std::memory_order_seq_cst)) {
        reader_.reader_stripes_[stripe_].count.fetch_sub(1, std::memory_order_release);
        return;
    }
    active_ = true;
}

SSTableReader::ReaderGuard::~ReaderGuard() noexcept {
    if (active_) {
        reader_.reader_stripes_[stripe_].count.fetch_sub(1, std::memory_order_release);
    }
}

SSTableReader::~SSTableReader() noexcept {
    Close();
}

std::shared_ptr<SSTableReader> SSTableReader::Open(const std::filesystem::path& file_path) {
    auto reader = std::shared_ptr<SSTableReader>(
        new SSTableReader(MappedFile::OpenReadOnly(file_path), file_path));
    reader->LoadMetadata();
    return reader;
}

void SSTableReader::Close() {
    bool expected = false;
    if (!closing_.compare_exchange_strong(expected, true, std::memory_order_seq_cst)) {
        return;
    }
    while (true) {
        int64_t total = 0;
        for (size_t i = 0; i < kNumReaderStripes; ++i) {
            total += reader_stripes_[i].count.load(std::memory_order_seq_cst);
        }
        if (total == 0) {
            break;
        }
        std::this_thread::yield();
    }
    bloom_data_ = nullptr;
    bloom_num_blocks_ = 0;
    mmap_.Close();
}

void SSTableReader::LoadMetadata() {
    const uint8_t* const data = mmap_.Data();
    const size_t file_size = mmap_.Size();
    if (file_size < 16) {
        throw std::runtime_error("sstable too small to contain footer: " + file_path_.string());
    }

    uint64_t index_offset = 0;
    uint64_t index_size = 0;

    if (file_size >= kV2FooterSize && DecodeBE64(data + file_size - 8) == kSSTableV2Magic) {
        is_v2_ = true;
        const uint8_t* footer = data + file_size - kV2FooterSize;
        index_offset = DecodeBE64(footer + 0);
        index_size = DecodeBE64(footer + 8);
        const uint64_t bloom_offset = DecodeBE64(footer + 16);
        const uint64_t bloom_blocks = DecodeBE64(footer + 24);
        const uint64_t meta_offset = DecodeBE64(footer + 32);

        const uint64_t payload_end = file_size - kV2FooterSize;
        if (index_offset > payload_end || index_size > payload_end - index_offset) {
            throw std::runtime_error("corrupt sstable v2 index bounds: " + file_path_.string());
        }
        const uint64_t bloom_bytes = bloom_blocks * kBloomBlockBytes;
        if (bloom_offset > payload_end || bloom_bytes > payload_end - bloom_offset) {
            throw std::runtime_error("corrupt sstable v2 bloom bounds: " + file_path_.string());
        }
        if (meta_offset + 4 > payload_end) {
            throw std::runtime_error("corrupt sstable v2 meta bounds: " + file_path_.string());
        }
        const uint32_t min_key_len = DecodeBE32(data + meta_offset);
        if (min_key_len > payload_end - (meta_offset + 4)) {
            throw std::runtime_error("corrupt sstable v2 min_key: " + file_path_.string());
        }
        min_key_.assign(reinterpret_cast<const char*>(data + meta_offset + 4), min_key_len);

        if (bloom_blocks > 0) {
            bloom_data_ = data + bloom_offset;
            bloom_num_blocks_ = bloom_blocks;
        }
    } else {
        is_v2_ = false;
        const uint8_t* footer = data + file_size - 16;
        index_offset = DecodeBE64(footer);
        index_size = DecodeBE64(footer + 8);
        if (index_offset > file_size - 16 || index_size > (file_size - 16) - index_offset) {
            throw std::runtime_error("corrupt sstable footer: " + file_path_.string());
        }
    }

    const uint8_t* idx_ptr = data + index_offset;
    size_t cursor = 0;
    const size_t idx_end = static_cast<size_t>(index_size);
    index_keys_.reserve(idx_end);

    while (cursor < idx_end) {
        if (idx_end - cursor < 20) {
            throw std::runtime_error("truncated sstable index entry: " + file_path_.string());
        }
        const uint64_t offset = DecodeBE64(idx_ptr + cursor);
        const uint64_t size = DecodeBE64(idx_ptr + cursor + 8);
        const uint32_t key_size = DecodeBE32(idx_ptr + cursor + 16);
        cursor += 20;

        if (key_size > idx_end - cursor) {
            throw std::runtime_error("truncated sstable index key: " + file_path_.string());
        }
        if (offset > file_size || size > file_size - offset) {
            throw std::runtime_error("corrupt sstable block bounds: " + file_path_.string());
        }
        const std::string_view lk(reinterpret_cast<const char*>(idx_ptr + cursor), key_size);
        cursor += key_size;

        const uint32_t key_off = static_cast<uint32_t>(index_keys_.size());
        index_keys_.append(lk.data(), lk.size());
        index_.push_back(FlatIndexEntry{
            KeyPrefix(lk),
            offset,
            static_cast<uint32_t>(size),
            key_off,
            key_size});
    }

    if (!index_.empty()) {
        const auto& last = index_.back();
        max_key_.assign(index_keys_.data() + last.key_off, last.key_len);
        if (!is_v2_ && index_[0].size >= 8) {
            const uint8_t* first_blk = data + index_[0].offset;
            const uint32_t klen = DecodeBE32(first_blk);
            if (8 + klen <= index_[0].size) {
                min_key_.assign(reinterpret_cast<const char*>(first_blk + 8), klen);
            }
        }
        min_key_prefix_ = KeyPrefix(min_key_);
        max_key_prefix_ = KeyPrefix(max_key_);
    }
}

bool SSTableReader::BloomMayContain(uint64_t hash) const noexcept {
    if (bloom_data_ == nullptr || bloom_num_blocks_ == 0) {
        return true;
    }
    const uint64_t blk_idx = BloomBlockIndex(hash, bloom_num_blocks_);
    const uint8_t* blk = bloom_data_ + blk_idx * kBloomBlockBytes;
    const uint64_t x = BloomBitMix(hash);

    const uint64_t w0 = detail::ReadLE64Unaligned(blk + 0);
    const uint64_t w1 = detail::ReadLE64Unaligned(blk + 8);
    const uint64_t w2 = detail::ReadLE64Unaligned(blk + 16);
    const uint64_t w3 = detail::ReadLE64Unaligned(blk + 24);
    const uint64_t w4 = detail::ReadLE64Unaligned(blk + 32);
    const uint64_t w5 = detail::ReadLE64Unaligned(blk + 40);
    const uint64_t w6 = detail::ReadLE64Unaligned(blk + 48);
    const uint64_t w7 = detail::ReadLE64Unaligned(blk + 56);

    const uint64_t hit =
        (w0 >> ((x >> 0) & 63U)) &
        (w1 >> ((x >> 6) & 63U)) &
        (w2 >> ((x >> 12) & 63U)) &
        (w3 >> ((x >> 18) & 63U)) &
        (w4 >> ((x >> 24) & 63U)) &
        (w5 >> ((x >> 30) & 63U)) &
        (w6 >> ((x >> 36) & 63U)) &
        (w7 >> ((x >> 42) & 63U)) & 1ULL;
    return hit != 0;
}

bool SSTableReader::SearchBlockV2(
    const uint8_t* blk,
    size_t blk_size,
    std::string_view key,
    RawEntry& out) const {
    if (blk_size < 4) {
        return false;
    }
    const uint32_t num_restarts = DecodeBE32(blk + blk_size - 4);
    const size_t trailer_bytes = (static_cast<size_t>(num_restarts) + 1) * 4;
    if (num_restarts == 0 || trailer_bytes > blk_size) {
        throw std::runtime_error("corrupt sstable v2 block trailer");
    }
    const size_t data_end = blk_size - trailer_bytes;
    const uint8_t* restarts = blk + data_end;

    uint32_t lo = 0;
    uint32_t hi = num_restarts;
    while (lo < hi) {
        const uint32_t mid = lo + ((hi - lo) >> 1);
        const uint32_t off = DecodeBE32(restarts + static_cast<size_t>(mid) * 4);
        if (off + 8 > data_end) {
            throw std::runtime_error("corrupt sstable restart offset");
        }
        const uint32_t klen = DecodeBE32(blk + off);
        if (off + 8 + klen > data_end) {
            throw std::runtime_error("corrupt sstable key length");
        }
        const std::string_view rk(reinterpret_cast<const char*>(blk + off + 8), klen);
        const int cmp = rk.compare(key);
        if (cmp < 0) {
            lo = mid + 1;
        } else if (cmp > 0) {
            hi = mid;
        } else {
            const uint32_t enc_vlen = DecodeBE32(blk + off + 4);
            out.deleted = (enc_vlen & kTombstoneMask) != 0;
            out.val_len = enc_vlen & ~kTombstoneMask;
            if (static_cast<uint64_t>(off) + 8 + klen + out.val_len > data_end) {
                throw std::runtime_error("truncated sstable entry payload");
            }
            out.val_ptr = blk + off + 8 + klen;
            return true;
        }
    }

    if (lo == 0) {
        return false;
    }

    size_t cursor = DecodeBE32(restarts + static_cast<size_t>(lo - 1) * 4);
    while (cursor < data_end) {
        if (data_end - cursor < 8) {
            throw std::runtime_error("truncated sstable entry header");
        }
        const uint32_t klen = DecodeBE32(blk + cursor);
        const uint32_t enc_vlen = DecodeBE32(blk + cursor + 4);
        const bool deleted = (enc_vlen & kTombstoneMask) != 0;
        const uint32_t vlen = enc_vlen & ~kTombstoneMask;
        cursor += 8;
        if (static_cast<uint64_t>(klen) + static_cast<uint64_t>(vlen) > data_end - cursor) {
            throw std::runtime_error("truncated sstable entry payload");
        }
        const std::string_view ek(reinterpret_cast<const char*>(blk + cursor), klen);
        const int cmp = ek.compare(key);
        if (cmp == 0) {
            out.val_ptr = blk + cursor + klen;
            out.val_len = vlen;
            out.deleted = deleted;
            return true;
        }
        if (cmp > 0) {
            return false;
        }
        cursor += klen + vlen;
    }
    return false;
}

bool SSTableReader::SearchBlockV1(
    const uint8_t* blk,
    size_t blk_size,
    std::string_view key,
    RawEntry& out) const {
    size_t cursor = 0;
    while (cursor < blk_size) {
        if (blk_size - cursor < 8) {
            throw std::runtime_error("truncated sstable entry header");
        }
        const uint32_t klen = DecodeBE32(blk + cursor);
        const uint32_t enc_vlen = DecodeBE32(blk + cursor + 4);
        const bool deleted = (enc_vlen & kTombstoneMask) != 0;
        const uint32_t vlen = enc_vlen & ~kTombstoneMask;
        cursor += 8;
        if (static_cast<uint64_t>(klen) + static_cast<uint64_t>(vlen) > blk_size - cursor) {
            throw std::runtime_error("truncated sstable entry payload");
        }
        const std::string_view ek(reinterpret_cast<const char*>(blk + cursor), klen);
        const int cmp = ek.compare(key);
        if (cmp == 0) {
            out.val_ptr = blk + cursor + klen;
            out.val_len = vlen;
            out.deleted = deleted;
            return true;
        }
        if (cmp > 0) {
            return false;
        }
        cursor += klen + vlen;
    }
    return false;
}

bool SSTableReader::LookupRaw(
    std::string_view key,
    uint64_t hash,
    uint64_t key_prefix,
    RawEntry& out) const {
    if (index_.empty()) {
        return false;
    }
    if (key_prefix < min_key_prefix_ || (key_prefix == min_key_prefix_ && key < min_key_)) {
        return false;
    }
    if (key_prefix > max_key_prefix_ || (key_prefix == max_key_prefix_ && key > max_key_)) {
        return false;
    }
    if (bloom_data_ != nullptr && !BloomMayContain(hash)) {
        return false;
    }

    const char* const keys_base = index_keys_.data();
    size_t lo = 0;
    size_t hi = index_.size();
    while (lo < hi) {
        const size_t mid = lo + ((hi - lo) >> 1);
        const FlatIndexEntry& entry = index_[mid];
        bool less = false;
        if (entry.key_prefix != key_prefix) {
            less = entry.key_prefix < key_prefix;
        } else {
            const std::string_view lk(keys_base + entry.key_off, entry.key_len);
            less = lk < key;
        }
        if (less) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo == index_.size()) {
        return false;
    }

    const FlatIndexEntry& blk_entry = index_[lo];
    const uint8_t* blk = mmap_.Data() + blk_entry.offset;
    return is_v2_ ? SearchBlockV2(blk, blk_entry.size, key, out)
                  : SearchBlockV1(blk, blk_entry.size, key, out);
}

std::optional<Entry> SSTableReader::Get(std::string_view key) const {
    ReaderGuard guard(*this);
    if (!guard.Active()) {
        return std::nullopt;
    }
    RawEntry raw;
    if (!LookupRaw(key, HashKey64(key), KeyPrefix(key), raw)) {
        return std::nullopt;
    }
    Entry entry;
    entry.key.assign(key.data(), key.size());
    if (raw.val_len > 0) {
        entry.value.assign(raw.val_ptr, raw.val_ptr + raw.val_len);
    }
    entry.deleted = raw.deleted;
    return entry;
}

bool SSTableReader::GetValue(
    std::string_view key,
    std::vector<uint8_t>& out,
    bool& deleted) const {
    return GetValueWithHash(key, HashKey64(key), KeyPrefix(key), out, deleted);
}

bool SSTableReader::GetValueWithHash(
    std::string_view key,
    uint64_t hash,
    uint64_t key_prefix,
    std::vector<uint8_t>& out,
    bool& deleted) const {
    ReaderGuard guard(*this);
    if (!guard.Active()) {
        return false;
    }
    return GetValueLocked(key, hash, key_prefix, out, deleted);
}

bool SSTableReader::GetValueLocked(
    std::string_view key,
    uint64_t hash,
    uint64_t key_prefix,
    std::vector<uint8_t>& out,
    bool& deleted) const {
    RawEntry raw;
    if (!LookupRaw(key, hash, key_prefix, raw)) {
        return false;
    }
    deleted = raw.deleted;
    if (!deleted && raw.val_len > 0) {
        out.assign(raw.val_ptr, raw.val_ptr + raw.val_len);
    } else {
        out.clear();
    }
    return true;
}

bool SSTableReader::GetString(
    std::string_view key,
    std::string& out,
    bool& deleted) const {
    return GetStringWithHash(key, HashKey64(key), KeyPrefix(key), out, deleted);
}

bool SSTableReader::GetStringWithHash(
    std::string_view key,
    uint64_t hash,
    uint64_t key_prefix,
    std::string& out,
    bool& deleted) const {
    ReaderGuard guard(*this);
    if (!guard.Active()) {
        return false;
    }
    return GetStringLocked(key, hash, key_prefix, out, deleted);
}

bool SSTableReader::GetStringLocked(
    std::string_view key,
    uint64_t hash,
    uint64_t key_prefix,
    std::string& out,
    bool& deleted) const {
    RawEntry raw;
    if (!LookupRaw(key, hash, key_prefix, raw)) {
        return false;
    }
    deleted = raw.deleted;
    if (!deleted && raw.val_len > 0) {
        out.assign(reinterpret_cast<const char*>(raw.val_ptr), raw.val_len);
    } else {
        out.clear();
    }
    return true;
}

std::vector<Entry> SSTableReader::Entries() const {
    std::vector<Entry> entries;
    for (Cursor cur = NewCursor(); cur.Valid(); cur.Next()) {
        Entry e;
        e.key.assign(cur.Key().data(), cur.Key().size());
        if (cur.ValueLen() > 0) {
            e.value.assign(cur.ValuePtr(), cur.ValuePtr() + cur.ValueLen());
        }
        e.deleted = cur.Deleted();
        entries.push_back(std::move(e));
    }
    return entries;
}

// ======================== SSTableReader::Cursor ========================

SSTableReader::Cursor::Cursor(std::shared_ptr<const SSTableReader> reader)
    : reader_(std::move(reader)) {
    if (reader_ == nullptr) {
        return;
    }
    stripe_ = StackStripe(this);
    reader_->reader_stripes_[stripe_].count.fetch_add(1, std::memory_order_seq_cst);
    if (reader_->closing_.load(std::memory_order_seq_cst)) {
        reader_->reader_stripes_[stripe_].count.fetch_sub(1, std::memory_order_release);
        return;
    }
    guard_held_ = true;
    LoadBlock(0);
}

SSTableReader::Cursor::~Cursor() noexcept {
    ReleaseGuard();
}

void SSTableReader::Cursor::ReleaseGuard() noexcept {
    if (guard_held_ && reader_ != nullptr) {
        reader_->reader_stripes_[stripe_].count.fetch_sub(1, std::memory_order_release);
        guard_held_ = false;
    }
}

SSTableReader::Cursor::Cursor(Cursor&& other) noexcept
    : reader_(std::move(other.reader_)),
      stripe_(other.stripe_),
      guard_held_(std::exchange(other.guard_held_, false)),
      block_idx_(other.block_idx_),
      block_ptr_(other.block_ptr_),
      cursor_(other.cursor_),
      data_end_(other.data_end_),
      valid_(std::exchange(other.valid_, false)),
      key_(other.key_),
      val_ptr_(other.val_ptr_),
      val_len_(other.val_len_),
      deleted_(other.deleted_) {}

SSTableReader::Cursor& SSTableReader::Cursor::operator=(Cursor&& other) noexcept {
    if (this != &other) {
        ReleaseGuard();
        reader_ = std::move(other.reader_);
        stripe_ = other.stripe_;
        guard_held_ = std::exchange(other.guard_held_, false);
        block_idx_ = other.block_idx_;
        block_ptr_ = other.block_ptr_;
        cursor_ = other.cursor_;
        data_end_ = other.data_end_;
        valid_ = std::exchange(other.valid_, false);
        key_ = other.key_;
        val_ptr_ = other.val_ptr_;
        val_len_ = other.val_len_;
        deleted_ = other.deleted_;
    }
    return *this;
}

void SSTableReader::Cursor::LoadBlock(size_t block_idx) {
    while (block_idx < reader_->index_.size()) {
        const auto& idx = reader_->index_[block_idx];
        block_idx_ = block_idx;
        block_ptr_ = reader_->mmap_.Data() + idx.offset;
        cursor_ = 0;
        const size_t blk_size = static_cast<size_t>(idx.size);
        if (reader_->is_v2_) {
            if (blk_size < 4) {
                throw std::runtime_error("corrupt sstable v2 block");
            }
            const uint32_t num_restarts = DecodeBE32(block_ptr_ + blk_size - 4);
            const size_t trailer_bytes = (static_cast<size_t>(num_restarts) + 1) * 4;
            if (trailer_bytes > blk_size) {
                throw std::runtime_error("corrupt sstable v2 block trailer");
            }
            data_end_ = blk_size - trailer_bytes;
        } else {
            data_end_ = blk_size;
        }
        if (cursor_ < data_end_) {
            ParseCurrent();
            return;
        }
        ++block_idx;
    }
    valid_ = false;
}

void SSTableReader::Cursor::ParseCurrent() {
    if (data_end_ - cursor_ < 8) {
        throw std::runtime_error("truncated sstable entry header");
    }
    const uint32_t klen = DecodeBE32(block_ptr_ + cursor_);
    const uint32_t enc_vlen = DecodeBE32(block_ptr_ + cursor_ + 4);
    deleted_ = (enc_vlen & kTombstoneMask) != 0;
    val_len_ = enc_vlen & ~kTombstoneMask;
    cursor_ += 8;
    if (static_cast<uint64_t>(klen) + static_cast<uint64_t>(val_len_) > data_end_ - cursor_) {
        throw std::runtime_error("truncated sstable entry payload");
    }
    key_ = std::string_view(reinterpret_cast<const char*>(block_ptr_ + cursor_), klen);
    val_ptr_ = block_ptr_ + cursor_ + klen;
    cursor_ += klen + val_len_;
    valid_ = true;
}

void SSTableReader::Cursor::Next() {
    if (!valid_) {
        return;
    }
    if (cursor_ < data_end_) {
        ParseCurrent();
    } else {
        LoadBlock(block_idx_ + 1);
    }
}

}  // namespace lrdb
