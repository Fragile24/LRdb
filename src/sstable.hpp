#pragma once

#include "io.hpp"
#include "record.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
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
    void Finish();
    void Close();

private:
    SSTableBuilder(File file, uint64_t block_size_limit) noexcept
        : file_(std::move(file)), block_size_limit_(block_size_limit) {}

    File file_;
    uint64_t current_block_size_ = 0;
    uint64_t current_file_offset_ = 0;
    std::vector<SSTableIndexEntry> index_;
    uint64_t block_size_limit_ = 0;
};

class SSTableReader {
public:
    static std::shared_ptr<SSTableReader> Open(const std::filesystem::path& file_path);

    std::optional<Entry> Get(std::string_view key) const;
    std::vector<Entry> Entries() const;
    const std::filesystem::path& Path() const noexcept { return file_path_; }
    void Close();

private:
    SSTableReader(File file, std::filesystem::path file_path) noexcept
        : file_(std::move(file)), file_path_(std::move(file_path)) {}

    std::vector<SSTableIndexEntry> ReadIndex() const;
    std::vector<Entry> ReadBlock(const SSTableIndexEntry& index) const;
    static std::vector<Entry> ParseBlockEntries(const std::vector<uint8_t>& buf);

    File file_;
    std::filesystem::path file_path_;
    std::vector<SSTableIndexEntry> index_;
};

}  // namespace lrdb
