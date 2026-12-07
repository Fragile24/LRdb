#include "sstable.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace lrdb {

namespace {

struct RawBlockEntry {
    std::string_view key;
    const uint8_t* val_ptr = nullptr;
    size_t val_len = 0;
    bool deleted = false;
};

RawBlockEntry DecodeBlockEntry(const std::vector<uint8_t>& blk, size_t& pos) {
    if (blk.size() - pos < 8) throw std::runtime_error("truncated sstable entry header");
    const uint32_t klen = DecodeBE32(blk.data() + pos);
    const uint32_t enc = DecodeBE32(blk.data() + pos + 4);
    const bool deleted = (enc & kTombstoneMask) != 0;
    const uint32_t vlen = enc & ~kTombstoneMask;
    pos += 8;
    if (static_cast<uint64_t>(klen) + static_cast<uint64_t>(vlen) > blk.size() - pos) {
        throw std::runtime_error("truncated sstable entry payload");
    }
    RawBlockEntry e{
        std::string_view(reinterpret_cast<const char*>(blk.data() + pos), klen),
        blk.data() + pos + klen, vlen, deleted};
    pos += static_cast<size_t>(klen) + static_cast<size_t>(vlen);
    return e;
}

}  // namespace

SSTableBuilder::SSTableBuilder(File file, uint64_t block_size_limit)
    : file_(std::move(file)), block_size_limit_(block_size_limit) {
    write_buf_.reserve(kWriteBufferSize + 4096);
}

std::unique_ptr<SSTableBuilder> SSTableBuilder::Open(
    const std::filesystem::path& file_path, uint64_t block_size_limit) {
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
    if (len == 0) return;
    if (write_buf_.size() + len > kWriteBufferSize) {
        FlushWriteBuffer();
        if (len >= kWriteBufferSize) { file_.WriteAll(data, len); return; }
    }
    const size_t base = write_buf_.size();
    write_buf_.resize(base + len);
    std::memcpy(write_buf_.data() + base, data, len);
}

void SSTableBuilder::AppendEntry(const Entry& e) {
    AppendEntry(e.key, e.value.data(), e.value.size(), e.deleted);
}

void SSTableBuilder::AppendEntry(
    std::string_view key, const uint8_t* value, size_t value_len, bool deleted) {
    if (key.size() > std::numeric_limits<uint32_t>::max() ||
        value_len > static_cast<size_t>(kTombstoneMask - 1)) {
        throw std::runtime_error("sstable entry size exceeds limit");
    }
    if (block_size_ == 0) block_start_ = file_offset_;

    uint8_t hdr[8];
    EncodeBE32(hdr, static_cast<uint32_t>(key.size()));
    EncodeBE32(hdr + 4, static_cast<uint32_t>(value_len) | (deleted ? kTombstoneMask : 0U));
    AppendBytes(hdr, sizeof(hdr));
    AppendBytes(reinterpret_cast<const uint8_t*>(key.data()), key.size());
    AppendBytes(value, value_len);

    const uint64_t entry_size = uint64_t{8} + key.size() + value_len;
    block_last_key_.assign(key.data(), key.size());
    block_size_ += entry_size;
    file_offset_ += entry_size;
    if (block_size_ >= block_size_limit_) FinishBlock();
}

void SSTableBuilder::FinishBlock() {
    if (block_size_ == 0) return;
    index_.push_back(SSTableIndexEntry{block_last_key_, block_start_, block_size_});
    block_size_ = 0;
}

void SSTableBuilder::Finish() {
    FinishBlock();
    const uint64_t index_offset = file_offset_;
    for (const auto& entry : index_) {
        uint8_t buf[20];
        EncodeBE64(buf, entry.offset);
        EncodeBE64(buf + 8, entry.size);
        EncodeBE32(buf + 16, static_cast<uint32_t>(entry.last_key.size()));
        AppendBytes(buf, sizeof(buf));
        AppendBytes(reinterpret_cast<const uint8_t*>(entry.last_key.data()), entry.last_key.size());
        file_offset_ += 20 + entry.last_key.size();
    }
    uint8_t footer[16];
    EncodeBE64(footer, index_offset);
    EncodeBE64(footer + 8, file_offset_ - index_offset);
    AppendBytes(footer, sizeof(footer));
    FlushWriteBuffer();
    file_.Sync();
    file_.Close();
}

std::shared_ptr<SSTableReader> SSTableReader::Open(
    const std::filesystem::path& file_path, ReadMode /*mode*/) {
    auto reader = std::shared_ptr<SSTableReader>(
        new SSTableReader(File::OpenReadOnly(file_path), file_path));
    reader->LoadMetadata();
    return reader;
}

void SSTableReader::Close() {
    std::unique_lock<std::shared_mutex> lock(close_mu_);
    file_.Close();
}

void SSTableReader::LoadMetadata() {
    const uint64_t file_size = file_.Size();
    if (file_size < 16) throw std::runtime_error("sstable too small: " + file_path_.string());

    uint8_t footer[16]{};
    file_.ReadAt(footer, sizeof(footer), file_size - 16);
    const uint64_t index_offset = DecodeBE64(footer);
    const uint64_t index_size = DecodeBE64(footer + 8);
    if (index_offset > file_size - 16 || index_size > (file_size - 16) - index_offset ||
        index_size > std::numeric_limits<size_t>::max()) {
        throw std::runtime_error("corrupt sstable footer: " + file_path_.string());
    }

    std::vector<uint8_t> idx(static_cast<size_t>(index_size));
    if (!idx.empty()) file_.ReadAt(idx.data(), idx.size(), index_offset);

    for (size_t pos = 0; pos < idx.size();) {
        if (idx.size() - pos < 20) throw std::runtime_error("truncated sstable index");
        const uint64_t off = DecodeBE64(idx.data() + pos);
        const uint64_t sz = DecodeBE64(idx.data() + pos + 8);
        const uint32_t klen = DecodeBE32(idx.data() + pos + 16);
        pos += 20;
        if (klen > idx.size() - pos || off > file_size || sz > file_size - off ||
            sz > std::numeric_limits<size_t>::max()) {
            throw std::runtime_error("corrupt sstable index entry");
        }
        index_.push_back(SSTableIndexEntry{
            std::string(reinterpret_cast<const char*>(idx.data() + pos), klen), off, sz});
        pos += klen;
    }
}

std::optional<Entry> SSTableReader::Get(std::string_view key) const {
    std::shared_lock<std::shared_mutex> lock(close_mu_);
    if (!file_.IsOpen() || index_.empty()) return std::nullopt;

    const auto it = std::lower_bound(
        index_.begin(), index_.end(), key,
        [](const SSTableIndexEntry& e, std::string_view t) noexcept { return e.last_key < t; });
    if (it == index_.end()) return std::nullopt;

    std::vector<uint8_t> blk(static_cast<size_t>(it->size));
    file_.ReadAt(blk.data(), blk.size(), it->offset);

    for (size_t pos = 0; pos < blk.size();) {
        const auto e = DecodeBlockEntry(blk, pos);
        const int cmp = e.key.compare(key);
        if (cmp == 0) {
            return Entry{
                std::string(e.key),
                e.val_len > 0 ? std::vector<uint8_t>(e.val_ptr, e.val_ptr + e.val_len) : std::vector<uint8_t>{},
                e.deleted};
        }
        if (cmp > 0) return std::nullopt;
    }
    return std::nullopt;
}

std::vector<Entry> SSTableReader::Entries() const {
    std::vector<Entry> entries;
    for (Cursor cur = NewCursor(); cur.Valid(); cur.Next()) {
        entries.push_back(Entry{
            std::string(cur.Key()),
            cur.ValueLen() > 0 ? std::vector<uint8_t>(cur.ValuePtr(), cur.ValuePtr() + cur.ValueLen())
                               : std::vector<uint8_t>{},
            cur.Deleted()});
    }
    return entries;
}

SSTableReader::Cursor::Cursor(std::shared_ptr<const SSTableReader> reader)
    : reader_(std::move(reader)) {
    if (!reader_) return;
    lock_ = std::shared_lock<std::shared_mutex>(reader_->close_mu_);
    if (reader_->file_.IsOpen()) LoadBlock(0);
}

void SSTableReader::Cursor::LoadBlock(size_t idx) {
    while (idx < reader_->index_.size()) {
        block_idx_ = idx;
        const auto& e = reader_->index_[idx];
        block_.resize(static_cast<size_t>(e.size));
        reader_->file_.ReadAt(block_.data(), block_.size(), e.offset);
        cursor_ = 0;
        if (cursor_ < block_.size()) { ParseCurrent(); return; }
        ++idx;
    }
    valid_ = false;
}

void SSTableReader::Cursor::ParseCurrent() {
    const auto e = DecodeBlockEntry(block_, cursor_);
    key_ = e.key;
    val_ptr_ = e.val_ptr;
    val_len_ = e.val_len;
    deleted_ = e.deleted;
    valid_ = true;
}

void SSTableReader::Cursor::Next() {
    if (!valid_) return;
    if (cursor_ < block_.size()) ParseCurrent();
    else LoadBlock(block_idx_ + 1);
}

}  // namespace lrdb
