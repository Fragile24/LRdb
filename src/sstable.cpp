#include "sstable.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace lrdb {

namespace {

constexpr size_t kEntryHeaderSize = 8;
constexpr size_t kIndexEntryHeaderSize = 20;
constexpr size_t kFooterSize = 16;

struct RawBlockEntry {
  std::string_view key;
  const uint8_t *value_ptr = nullptr;
  size_t value_length = 0;
  RecordKind kind = RecordKind::Value;
};

RawBlockEntry DecodeBlockEntry(const std::vector<uint8_t> &block,
                               size_t &position) {
  if (block.size() - position < kEntryHeaderSize) {
    throw std::runtime_error("truncated sstable entry header");
  }

  const uint32_t key_length = DecodeBE32(block.data() + position);
  const DecodedValueHeader value_header =
      DecodeValueHeader(DecodeBE32(block.data() + position + 4));
  position += kEntryHeaderSize;

  const uint64_t payload_bytes = static_cast<uint64_t>(key_length) +
                                 static_cast<uint64_t>(value_header.length);
  if (payload_bytes > block.size() - position) {
    throw std::runtime_error("truncated sstable entry payload");
  }

  const uint8_t *payload = block.data() + position;
  position += static_cast<size_t>(payload_bytes);
  return RawBlockEntry{
      std::string_view(reinterpret_cast<const char *>(payload), key_length),
      payload + key_length,
      value_header.length,
      value_header.kind,
  };
}

Entry MaterializeEntry(std::string_view key, const uint8_t *value_ptr,
                       size_t value_length, bool is_deleted) {
  std::vector<uint8_t> value;
  if (value_length > 0) {
    value.assign(value_ptr, value_ptr + value_length);
  }
  return Entry{std::string(key), std::move(value), is_deleted};
}

} // namespace

SSTableBuilder::SSTableBuilder(File file, uint64_t block_size_limit)
    : file_(std::move(file)), block_size_limit_(block_size_limit) {
  write_buffer_.reserve(kWriteBufferSize + kWriteBufferExtraCapacity);
}

std::unique_ptr<SSTableBuilder>
SSTableBuilder::Open(const std::filesystem::path &file_path,
                     uint64_t block_size_limit) {
  return std::unique_ptr<SSTableBuilder>(
      new SSTableBuilder(File::OpenTruncateWrite(file_path), block_size_limit));
}

void SSTableBuilder::EnsureWriting(const char *operation) const {
  switch (builder_state_) {
  case BuilderState::Writing:
    return;
  case BuilderState::Finished:
    throw std::runtime_error(std::string(operation) +
                             ": sstable builder already finished");
  case BuilderState::Closed:
    throw std::runtime_error(std::string(operation) +
                             ": sstable builder is closed");
  }
}

void SSTableBuilder::FlushWriteBuffer() {
  if (write_buffer_.empty()) {
    return;
  }
  file_.WriteAll(write_buffer_.data(), write_buffer_.size());
  write_buffer_.clear();
}

void SSTableBuilder::AppendBytes(const uint8_t *data, size_t length) {
  if (length == 0) {
    return;
  }
  if (write_buffer_.size() + length > kWriteBufferSize) {
    FlushWriteBuffer();
    if (length >= kWriteBufferSize) {
      file_.WriteAll(data, length);
      return;
    }
  }
  const size_t base_offset = write_buffer_.size();
  write_buffer_.resize(base_offset + length);
  std::memcpy(write_buffer_.data() + base_offset, data, length);
}

void SSTableBuilder::AppendEntry(const Entry &entry) {
  AppendEntry(entry.key, entry.value.data(), entry.value.size(), entry.deleted);
}

void SSTableBuilder::AppendEntry(std::string_view key, const uint8_t *value,
                                 size_t value_length, bool is_deleted) {
  EnsureWriting("append sstable entry");
  if (key.size() > std::numeric_limits<uint32_t>::max() ||
      value_length > static_cast<size_t>(kMaxEncodedValueLength)) {
    throw std::runtime_error("sstable entry size exceeds limit");
  }

  if (block_state_ == BlockState::Empty) {
    block_start_ = file_offset_;
    block_state_ = BlockState::Accumulating;
  }

  const RecordKind kind = RecordKindFromDeletedFlag(is_deleted);
  uint8_t header[kEntryHeaderSize];
  EncodeBE32(header, static_cast<uint32_t>(key.size()));
  EncodeBE32(header + 4,
             EncodeValueHeader(static_cast<uint32_t>(value_length), kind));
  AppendBytes(header, sizeof(header));
  AppendBytes(reinterpret_cast<const uint8_t *>(key.data()), key.size());
  AppendBytes(value, value_length);

  const uint64_t entry_bytes =
      static_cast<uint64_t>(kEntryHeaderSize) + key.size() + value_length;
  block_last_key_.assign(key.data(), key.size());
  block_size_ += entry_bytes;
  file_offset_ += entry_bytes;
  if (block_size_ >= block_size_limit_) {
    FinishBlock();
  }
}

void SSTableBuilder::FinishBlock() {
  if (block_state_ != BlockState::Accumulating) {
    return;
  }
  index_.push_back(
      SSTableIndexEntry{block_last_key_, block_start_, block_size_});
  block_last_key_.clear();
  block_size_ = 0;
  block_state_ = BlockState::Empty;
}

void SSTableBuilder::WriteIndexEntries() {
  for (const SSTableIndexEntry &entry : index_) {
    uint8_t header[kIndexEntryHeaderSize];
    EncodeBE64(header, entry.offset);
    EncodeBE64(header + 8, entry.size);
    EncodeBE32(header + 16, static_cast<uint32_t>(entry.last_key.size()));
    AppendBytes(header, sizeof(header));
    AppendBytes(reinterpret_cast<const uint8_t *>(entry.last_key.data()),
                entry.last_key.size());
    file_offset_ += kIndexEntryHeaderSize + entry.last_key.size();
  }
}

void SSTableBuilder::WriteFooter(uint64_t index_offset, uint64_t index_size) {
  uint8_t footer[kFooterSize];
  EncodeBE64(footer, index_offset);
  EncodeBE64(footer + 8, index_size);
  AppendBytes(footer, sizeof(footer));
}

void SSTableBuilder::Finish() {
  EnsureWriting("finish sstable");
  FinishBlock();

  const uint64_t index_offset = file_offset_;
  WriteIndexEntries();
  WriteFooter(index_offset, file_offset_ - index_offset);

  FlushWriteBuffer();
  file_.Sync();
  file_.Close();
  builder_state_ = BuilderState::Finished;
}

void SSTableBuilder::Close() {
  if (builder_state_ != BuilderState::Writing) {
    return;
  }
  builder_state_ = BuilderState::Closed;
  file_.Close();
}

std::shared_ptr<SSTableReader>
SSTableReader::Open(const std::filesystem::path &file_path, ReadMode mode) {
  (void)mode;
  auto reader = std::shared_ptr<SSTableReader>(
      new SSTableReader(File::OpenReadOnly(file_path), file_path));
  reader->LoadMetadata();
  return reader;
}

void SSTableReader::Close() {
  std::unique_lock<std::shared_mutex> lock(close_mutex_);
  if (state_ == ReaderState::Closed) {
    return;
  }
  state_ = ReaderState::Closed;
  file_.Close();
}

void SSTableReader::LoadMetadata() {
  const uint64_t file_size = file_.Size();
  if (file_size < kFooterSize) {
    throw std::runtime_error("sstable too small: " + file_path_.string());
  }

  uint8_t footer[kFooterSize]{};
  file_.ReadAt(footer, sizeof(footer), file_size - kFooterSize);
  const uint64_t index_offset = DecodeBE64(footer);
  const uint64_t index_size = DecodeBE64(footer + 8);
  const uint64_t data_region_limit = file_size - kFooterSize;
  if (index_offset > data_region_limit ||
      index_size > data_region_limit - index_offset ||
      index_size > std::numeric_limits<size_t>::max()) {
    throw std::runtime_error("corrupt sstable footer: " + file_path_.string());
  }

  std::vector<uint8_t> index_bytes(static_cast<size_t>(index_size));
  if (!index_bytes.empty()) {
    file_.ReadAt(index_bytes.data(), index_bytes.size(), index_offset);
  }

  size_t position = 0;
  while (position < index_bytes.size()) {
    if (index_bytes.size() - position < kIndexEntryHeaderSize) {
      throw std::runtime_error("truncated sstable index");
    }
    const uint64_t block_offset = DecodeBE64(index_bytes.data() + position);
    const uint64_t block_size = DecodeBE64(index_bytes.data() + position + 8);
    const uint32_t key_length = DecodeBE32(index_bytes.data() + position + 16);
    position += kIndexEntryHeaderSize;

    if (key_length > index_bytes.size() - position ||
        block_offset > file_size || block_size > file_size - block_offset ||
        block_size > std::numeric_limits<size_t>::max()) {
      throw std::runtime_error("corrupt sstable index entry");
    }

    std::string last_key(
        reinterpret_cast<const char *>(index_bytes.data() + position),
        key_length);
    index_.push_back(
        SSTableIndexEntry{std::move(last_key), block_offset, block_size});
    position += key_length;
  }
}

std::optional<Entry> SSTableReader::Get(std::string_view key) const {
  std::shared_lock<std::shared_mutex> lock(close_mutex_);
  if (state_ != ReaderState::Open || index_.empty()) {
    return std::nullopt;
  }

  const auto candidate_block = std::lower_bound(
      index_.begin(), index_.end(), key,
      [](const SSTableIndexEntry &entry, std::string_view target_key) noexcept {
        return entry.last_key < target_key;
      });
  if (candidate_block == index_.end()) {
    return std::nullopt;
  }

  std::vector<uint8_t> block(static_cast<size_t>(candidate_block->size));
  file_.ReadAt(block.data(), block.size(), candidate_block->offset);

  size_t position = 0;
  while (position < block.size()) {
    const RawBlockEntry entry = DecodeBlockEntry(block, position);
    const int comparison = entry.key.compare(key);
    if (comparison == 0) {
      return MaterializeEntry(entry.key, entry.value_ptr, entry.value_length,
                              IsTombstone(entry.kind));
    }
    if (comparison > 0) {
      return std::nullopt;
    }
  }
  return std::nullopt;
}

std::vector<Entry> SSTableReader::Entries() const {
  std::vector<Entry> entries;
  for (Cursor cursor = NewCursor(); cursor.Valid(); cursor.Next()) {
    entries.push_back(MaterializeEntry(cursor.Key(), cursor.ValuePtr(),
                                       cursor.ValueLen(), cursor.Deleted()));
  }
  return entries;
}

SSTableReader::Cursor::Cursor(std::shared_ptr<const SSTableReader> reader)
    : reader_(std::move(reader)) {
  if (!reader_) {
    MarkExhausted();
    return;
  }
  close_lock_ = std::shared_lock<std::shared_mutex>(reader_->close_mutex_);
  if (reader_->state_ != ReaderState::Open) {
    MarkExhausted();
    return;
  }
  LoadNextNonEmptyBlock(0);
}

void SSTableReader::Cursor::MarkExhausted() noexcept {
  cursor_state_ = CursorState::Exhausted;
  key_ = {};
  value_ptr_ = nullptr;
  value_length_ = 0;
  deleted_ = false;
  block_bytes_.clear();
  if (close_lock_.owns_lock()) {
    close_lock_.unlock();
  }
  reader_.reset();
}

void SSTableReader::Cursor::LoadNextNonEmptyBlock(size_t start_block_index) {
  size_t candidate_index = start_block_index;
  while (candidate_index < reader_->index_.size()) {
    block_index_ = candidate_index;
    const SSTableIndexEntry &index_entry = reader_->index_[candidate_index];
    block_bytes_.resize(static_cast<size_t>(index_entry.size));
    reader_->file_.ReadAt(block_bytes_.data(), block_bytes_.size(),
                          index_entry.offset);
    block_offset_ = 0;
    if (block_offset_ < block_bytes_.size()) {
      ParseCurrentEntry();
      return;
    }
    ++candidate_index;
  }
  MarkExhausted();
}

void SSTableReader::Cursor::ParseCurrentEntry() {
  const RawBlockEntry entry = DecodeBlockEntry(block_bytes_, block_offset_);
  key_ = entry.key;
  value_ptr_ = entry.value_ptr;
  value_length_ = entry.value_length;
  deleted_ = IsTombstone(entry.kind);
  cursor_state_ = CursorState::Positioned;
}

void SSTableReader::Cursor::Next() {
  switch (cursor_state_) {
  case CursorState::Uninitialized:
  case CursorState::Exhausted:
    return;
  case CursorState::Positioned:
    if (block_offset_ < block_bytes_.size()) {
      ParseCurrentEntry();
    } else {
      LoadNextNonEmptyBlock(block_index_ + 1);
    }
    return;
  }
}

} // namespace lrdb
