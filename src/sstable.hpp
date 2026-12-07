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
    static std::unique_ptr<SSTableBuilder> Open(
        const std::filesystem::path& file_path, uint64_t block_size_limit);

    void AppendEntry(const Entry& entry);
    void AppendEntry(std::string_view key, const uint8_t* value, size_t value_len, bool deleted);
    void Finish();
    void Close() { file_.Close(); }

private:
    static constexpr size_t kWriteBufferSize = 256 * 1024;

    SSTableBuilder(File file, uint64_t block_size_limit);
    void FlushWriteBuffer();
    void AppendBytes(const uint8_t* data, size_t len);
    void FinishBlock();

    File file_;
    std::vector<uint8_t> write_buf_;
    uint64_t file_offset_ = 0;
    uint64_t block_start_ = 0;
    uint64_t block_size_ = 0;
    std::string block_last_key_;
    std::vector<SSTableIndexEntry> index_;
    uint64_t block_size_limit_ = 0;
};

class SSTableReader : public std::enable_shared_from_this<SSTableReader> {
public:
    enum class ReadMode { kMmap, kPread };

    static std::shared_ptr<SSTableReader> Open(
        const std::filesystem::path& file_path, ReadMode mode = ReadMode::kPread);
    ~SSTableReader() noexcept { Close(); }

    std::optional<Entry> Get(std::string_view key) const;
    std::vector<Entry> Entries() const;
    const std::filesystem::path& Path() const noexcept { return file_path_; }
    void Close();

    class Cursor {
    public:
        Cursor() noexcept = default;
        explicit Cursor(std::shared_ptr<const SSTableReader> reader);
        Cursor(const Cursor&) = delete;
        Cursor& operator=(const Cursor&) = delete;
        Cursor(Cursor&&) noexcept = default;
        Cursor& operator=(Cursor&&) noexcept = default;

        bool Valid() const noexcept { return valid_; }
        std::string_view Key() const noexcept { return key_; }
        const uint8_t* ValuePtr() const noexcept { return val_ptr_; }
        size_t ValueLen() const noexcept { return val_len_; }
        bool Deleted() const noexcept { return deleted_; }
        void Next();

    private:
        void LoadBlock(size_t idx);
        void ParseCurrent();

        std::shared_ptr<const SSTableReader> reader_;
        std::shared_lock<std::shared_mutex> lock_;
        size_t block_idx_ = 0;
        std::vector<uint8_t> block_;
        size_t cursor_ = 0;
        bool valid_ = false;
        std::string_view key_;
        const uint8_t* val_ptr_ = nullptr;
        size_t val_len_ = 0;
        bool deleted_ = false;
    };

    Cursor NewCursor() const { return Cursor(shared_from_this()); }

private:
    SSTableReader(File file, std::filesystem::path path) noexcept
        : file_(std::move(file)), file_path_(std::move(path)) {}

    void LoadMetadata();

    File file_;
    std::filesystem::path file_path_;
    std::vector<SSTableIndexEntry> index_;
    mutable std::shared_mutex close_mu_;
};

}  // namespace lrdb
