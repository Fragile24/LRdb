#pragma once

#include "io.hpp"
#include "record.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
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
        const std::filesystem::path& file_path,
        uint64_t block_size_limit);

    void AppendEntry(const Entry& entry);
    void AppendEntry(std::string_view key, const uint8_t* value, size_t value_len, bool deleted);
    void Finish();
    void Close();

private:
    static constexpr uint32_t kRestartInterval = 2;
    static constexpr size_t kWriteBufferSize = 256 * 1024;

    SSTableBuilder(File file, uint64_t block_size_limit);

    void FlushWriteBuffer();
    void AppendBytes(const uint8_t* data, size_t len);
    void FinishBlock();

    File file_;
    std::vector<uint8_t> write_buf_;
    uint64_t current_file_offset_ = 0;
    uint64_t current_block_start_offset_ = 0;
    uint64_t current_block_data_size_ = 0;
    uint32_t current_block_entries_ = 0;
    std::vector<uint32_t> current_block_restarts_;
    std::string current_block_last_key_;
    std::string min_key_;
    bool has_min_key_ = false;
    std::vector<SSTableIndexEntry> index_;
    std::vector<uint64_t> key_hashes_;
    uint64_t block_size_limit_ = 0;
};

class SSTableReader : public std::enable_shared_from_this<SSTableReader> {
public:
    enum class ReadMode { kMmap, kPread };

    static std::shared_ptr<SSTableReader> Open(
        const std::filesystem::path& file_path,
        ReadMode mode = ReadMode::kMmap);
    ~SSTableReader() noexcept;

    std::optional<Entry> Get(std::string_view key) const;
    bool GetValue(std::string_view key, std::vector<uint8_t>& out, bool& deleted) const;
    bool GetValueWithHash(
        std::string_view key,
        uint64_t hash,
        uint64_t key_prefix,
        std::vector<uint8_t>& out,
        bool& deleted) const;
    bool GetString(std::string_view key, std::string& out, bool& deleted) const;
    bool GetStringWithHash(
        std::string_view key,
        uint64_t hash,
        uint64_t key_prefix,
        std::string& out,
        bool& deleted) const;

    // Fast paths when caller externally guarantees Close() cannot run concurrently
    // (e.g. DB::Get holding std::shared_lock<std::shared_mutex>).
    bool GetValueLocked(
        std::string_view key,
        uint64_t hash,
        uint64_t key_prefix,
        std::vector<uint8_t>& out,
        bool& deleted) const;
    bool GetStringLocked(
        std::string_view key,
        uint64_t hash,
        uint64_t key_prefix,
        std::string& out,
        bool& deleted) const;

    std::vector<Entry> Entries() const;
    const std::filesystem::path& Path() const noexcept { return file_path_; }
    void Close();

    // Zero-copy sequential cursor over all entries in sorted key order.
    class Cursor {
    public:
        Cursor() noexcept = default;
        explicit Cursor(std::shared_ptr<const SSTableReader> reader);
        ~Cursor() noexcept;

        Cursor(const Cursor&) = delete;
        Cursor& operator=(const Cursor&) = delete;
        Cursor(Cursor&& other) noexcept;
        Cursor& operator=(Cursor&& other) noexcept;

        bool Valid() const noexcept { return valid_; }
        std::string_view Key() const noexcept { return key_; }
        const uint8_t* ValuePtr() const noexcept { return val_ptr_; }
        size_t ValueLen() const noexcept { return val_len_; }
        bool Deleted() const noexcept { return deleted_; }
        void Next();

    private:
        void LoadBlock(size_t block_idx);
        void ParseCurrent();
        void ReleaseGuard() noexcept;

        std::shared_ptr<const SSTableReader> reader_;
        size_t stripe_ = 0;
        bool guard_held_ = false;
        size_t block_idx_ = 0;
        const uint8_t* block_ptr_ = nullptr;
        std::vector<uint8_t> pread_block_;
        size_t cursor_ = 0;
        size_t data_end_ = 0;
        bool valid_ = false;
        std::string_view key_;
        const uint8_t* val_ptr_ = nullptr;
        size_t val_len_ = 0;
        bool deleted_ = false;
    };

    Cursor NewCursor() const { return Cursor(shared_from_this()); }

private:
    static constexpr size_t kNumReaderStripes = 32;

    struct FlatIndexEntry {
        uint64_t key_prefix = 0;
        uint64_t offset = 0;
        uint64_t size = 0;
        size_t key_off = 0;
        uint32_t key_len = 0;
    };

    struct alignas(64) ReaderStripe {
        std::atomic<int64_t> count{0};
    };

    class ReaderGuard {
    public:
        explicit ReaderGuard(const SSTableReader& reader) noexcept;
        ~ReaderGuard() noexcept;
        bool Active() const noexcept { return active_; }

    private:
        const SSTableReader& reader_;
        size_t stripe_;
        bool active_;
    };

    struct RawEntry {
        const uint8_t* val_ptr = nullptr;
        uint32_t val_len = 0;
        bool deleted = false;
    };

    SSTableReader(File file, MappedFile mmap, std::filesystem::path file_path) noexcept
        : file_(std::move(file)), mmap_(std::move(mmap)), file_path_(std::move(file_path)) {}

    void LoadMetadata();
    bool BloomMayContain(uint64_t hash) const noexcept;
    bool LookupRaw(
        std::string_view key,
        uint64_t hash,
        uint64_t key_prefix,
        RawEntry& out,
        std::vector<uint8_t>& scratch_block) const;
    bool SearchBlockV2(
        const uint8_t* blk,
        size_t blk_size,
        std::string_view key,
        RawEntry& out) const;
    bool SearchBlockV1(
        const uint8_t* blk,
        size_t blk_size,
        std::string_view key,
        RawEntry& out) const;

    static inline size_t StackStripe(const void* stack_ptr) noexcept {
        const uintptr_t p = reinterpret_cast<uintptr_t>(stack_ptr);
        return ((p >> 16) ^ (p >> 22)) & (kNumReaderStripes - 1);
    }

    static inline uint64_t KeyPrefix(std::string_view key) noexcept {
        if (key.size() >= 8) {
            return DecodeBE64(reinterpret_cast<const uint8_t*>(key.data()));
        }
        uint64_t prefix = 0;
        for (size_t i = 0; i < key.size(); ++i) {
            prefix |= static_cast<uint64_t>(static_cast<uint8_t>(key[i])) << (56 - i * 8);
        }
        return prefix;
    }

    File file_;
    MappedFile mmap_;
    std::filesystem::path file_path_;
    std::vector<FlatIndexEntry> index_;
    std::string index_keys_;
    std::string min_key_;
    std::string max_key_;
    uint64_t min_key_prefix_ = 0;
    uint64_t max_key_prefix_ = 0;
    std::vector<uint8_t> bloom_buf_;
    const uint8_t* bloom_data_ = nullptr;
    uint64_t bloom_num_blocks_ = 0;
    bool is_v2_ = false;

    std::mutex close_mu_;
    std::atomic<bool> closing_{false};
    mutable ReaderStripe reader_stripes_[kNumReaderStripes];
};

}  // namespace lrdb
