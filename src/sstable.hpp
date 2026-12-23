#pragma once

#include "io.hpp"
#include "record.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

namespace lrdb {

struct SSTableIndexEntry {
  std::string last_key;
  uint64_t offset = 0;
  uint64_t size = 0;
};

class SSTableBuilder {
public:
  enum class BuilderState : uint8_t {
    Writing,
    Finished,
    Closed,
  };

  enum class BlockState : uint8_t {
    Empty,
    Accumulating,
  };

  static std::unique_ptr<SSTableBuilder>
  Open(const std::filesystem::path &file_path, uint64_t block_size_limit);

  BuilderState State() const noexcept { return builder_state_; }
  void AppendEntry(const Entry &entry);
  void AppendEntry(std::string_view key, const uint8_t *value,
                   size_t value_length, bool is_deleted);
  void Finish();
  void Close();

private:
  static constexpr size_t kWriteBufferSize = 256 * 1024;
  static constexpr size_t kWriteBufferExtraCapacity = 4096;

  SSTableBuilder(File file, uint64_t block_size_limit);
  void EnsureWriting(const char *operation) const;
  void FlushWriteBuffer();
  void AppendBytes(const uint8_t *data, size_t length);
  void FinishBlock();
  void WriteIndexEntries();
  void WriteFooter(uint64_t index_offset, uint64_t index_size);

  File file_;
  BuilderState builder_state_ = BuilderState::Writing;
  BlockState block_state_ = BlockState::Empty;
  std::vector<uint8_t> write_buffer_;
  uint64_t file_offset_ = 0;
  uint64_t block_start_ = 0;
  uint64_t block_size_ = 0;
  std::string block_last_key_;
  std::vector<SSTableIndexEntry> index_;
  uint64_t block_size_limit_ = 0;
};

class SSTableReader : public std::enable_shared_from_this<SSTableReader> {
public:
  enum class ReadMode : uint8_t { kMmap, kPread };

  enum class ReaderState : uint8_t {
    Open,
    Closed,
  };

  static std::shared_ptr<SSTableReader>
  Open(const std::filesystem::path &file_path,
       ReadMode mode = ReadMode::kPread);
  ~SSTableReader() noexcept { Close(); }

  std::optional<Entry> Get(std::string_view key) const;
  std::vector<Entry> Entries() const;
  const std::filesystem::path &Path() const noexcept { return file_path_; }
  void Close();

  class Cursor {
  public:
    enum class CursorState : uint8_t {
      Uninitialized,
      Positioned,
      Exhausted,
    };

    Cursor() noexcept = default;
    explicit Cursor(std::shared_ptr<const SSTableReader> reader);
    Cursor(const Cursor &) = delete;
    Cursor &operator=(const Cursor &) = delete;
    Cursor(Cursor &&) noexcept = default;
    Cursor &operator=(Cursor &&) noexcept = default;

    CursorState State() const noexcept { return cursor_state_; }
    bool Valid() const noexcept {
      return cursor_state_ == CursorState::Positioned;
    }
    std::string_view Key() const noexcept { return key_; }
    const uint8_t *ValuePtr() const noexcept { return value_ptr_; }
    size_t ValueLen() const noexcept { return value_length_; }
    bool Deleted() const noexcept { return deleted_; }
    void Next();

  private:
    void LoadNextNonEmptyBlock(size_t start_block_index);
    void ParseCurrentEntry();
    void MarkExhausted() noexcept;

    std::shared_ptr<const SSTableReader> reader_;
    std::shared_lock<std::shared_mutex> close_lock_;
    CursorState cursor_state_ = CursorState::Uninitialized;
    size_t block_index_ = 0;
    std::vector<uint8_t> block_bytes_;
    size_t block_offset_ = 0;
    std::string_view key_;
    const uint8_t *value_ptr_ = nullptr;
    size_t value_length_ = 0;
    bool deleted_ = false;
  };

  Cursor NewCursor() const { return Cursor(shared_from_this()); }

private:
  SSTableReader(File file, std::filesystem::path file_path) noexcept
      : file_(std::move(file)), file_path_(std::move(file_path)) {}

  void LoadMetadata();

  File file_;
  ReaderState state_ = ReaderState::Open;
  std::filesystem::path file_path_;
  std::vector<SSTableIndexEntry> index_;
  mutable std::shared_mutex close_mutex_;
};

} // namespace lrdb
