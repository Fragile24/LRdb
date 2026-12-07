#include "sstable.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>

namespace lrdb {

std::unique_ptr<SSTableBuilder> SSTableBuilder::Open(
    const std::filesystem::path& file_path,
    uint64_t block_size_limit) {
    return std::unique_ptr<SSTableBuilder>(
        new SSTableBuilder(File::OpenTruncateWrite(file_path), block_size_limit));
}

void SSTableBuilder::AppendEntry(const Entry& entry) {
    if (entry.key.size() > std::numeric_limits<uint32_t>::max()) {
        throw std::runtime_error("key size exceeds limit");
    }
    if (entry.value.size() > static_cast<size_t>(kTombstoneMask - 1)) {
        throw std::runtime_error("value size exceeds limit");
    }

    const uint32_t key_size = static_cast<uint32_t>(entry.key.size());
    const uint32_t value_size = static_cast<uint32_t>(entry.value.size());
    if (current_block_size_ == 0) {
        index_.push_back(SSTableIndexEntry{"", current_file_offset_, 0});
    }

    const uint64_t entry_size = uint64_t{8} + key_size + value_size;
    std::array<uint8_t, 8> header{};
    EncodeBE32(header.data(), key_size);

    uint32_t encoded_value_size = value_size;
    if (entry.deleted) {
        encoded_value_size |= kTombstoneMask;
    }
    EncodeBE32(header.data() + 4, encoded_value_size);

    file_.WriteAll(header.data(), header.size());
    if (!entry.key.empty()) {
        file_.WriteAll(
            reinterpret_cast<const uint8_t*>(entry.key.data()),
            entry.key.size());
    }
    if (!entry.value.empty()) {
        file_.WriteAll(entry.value.data(), entry.value.size());
    }

    SSTableIndexEntry& current = index_.back();
    current.last_key = entry.key;
    current.size += entry_size;

    current_file_offset_ += entry_size;
    current_block_size_ += entry_size;
    if (current_block_size_ >= block_size_limit_) {
        current_block_size_ = 0;
    }
}

void SSTableBuilder::Finish() {
    const uint64_t index_offset = current_file_offset_;

    for (const auto& entry : index_) {
        if (entry.last_key.size() > std::numeric_limits<uint32_t>::max()) {
            throw std::runtime_error("index key size exceeds limit");
        }
        std::array<uint8_t, 20> buf{};
        EncodeBE64(buf.data(), entry.offset);
        EncodeBE64(buf.data() + 8, entry.size);
        EncodeBE32(buf.data() + 16, static_cast<uint32_t>(entry.last_key.size()));

        file_.WriteAll(buf.data(), buf.size());
        if (!entry.last_key.empty()) {
            file_.WriteAll(
                reinterpret_cast<const uint8_t*>(entry.last_key.data()),
                entry.last_key.size());
        }
        current_file_offset_ += 20 + entry.last_key.size();
    }

    const uint64_t index_size = current_file_offset_ - index_offset;
    std::array<uint8_t, 16> footer{};
    EncodeBE64(footer.data(), index_offset);
    EncodeBE64(footer.data() + 8, index_size);
    file_.WriteAll(footer.data(), footer.size());

    file_.Sync();
    file_.Close();
}

void SSTableBuilder::Close() {
    file_.Close();
}

std::shared_ptr<SSTableReader> SSTableReader::Open(const std::filesystem::path& file_path) {
    auto reader = std::shared_ptr<SSTableReader>(
        new SSTableReader(File::OpenReadOnly(file_path), file_path));
    reader->index_ = reader->ReadIndex();
    return reader;
}

void SSTableReader::Close() {
    file_.Close();
}

std::vector<SSTableIndexEntry> SSTableReader::ReadIndex() const {
    const uint64_t file_size = file_.Size();
    if (file_size < 16) {
        throw std::runtime_error("sstable too small to contain footer: " + file_path_.string());
    }

    std::array<uint8_t, 16> footer{};
    file_.ReadAt(footer.data(), footer.size(), file_size - 16);

    const uint64_t index_offset = DecodeBE64(footer.data());
    const uint64_t index_size = DecodeBE64(footer.data() + 8);
    if (index_offset > file_size - 16 || index_size > (file_size - 16) - index_offset) {
        throw std::runtime_error("corrupt sstable footer: " + file_path_.string());
    }

    std::vector<uint8_t> buf(static_cast<size_t>(index_size));
    if (!buf.empty()) {
        file_.ReadAt(buf.data(), buf.size(), index_offset);
    }

    std::vector<SSTableIndexEntry> index;
    size_t cursor = 0;
    while (cursor < buf.size()) {
        if (buf.size() - cursor < 20) {
            throw std::runtime_error("truncated sstable index entry: " + file_path_.string());
        }
        const uint64_t offset = DecodeBE64(buf.data() + cursor);
        const uint64_t size = DecodeBE64(buf.data() + cursor + 8);
        const uint32_t key_size = DecodeBE32(buf.data() + cursor + 16);
        cursor += 20;

        if (key_size > buf.size() - cursor) {
            throw std::runtime_error("truncated sstable index key: " + file_path_.string());
        }
        std::string last_key(reinterpret_cast<const char*>(buf.data() + cursor), key_size);
        cursor += key_size;

        index.push_back(SSTableIndexEntry{std::move(last_key), offset, size});
    }
    return index;
}

std::optional<Entry> SSTableReader::Get(std::string_view key) const {
    auto it = std::lower_bound(
        index_.begin(),
        index_.end(),
        key,
        [](const SSTableIndexEntry& entry, std::string_view target) {
            return entry.last_key < target;
        });
    if (it == index_.end()) {
        return std::nullopt;
    }

    const std::vector<Entry> entries = ReadBlock(*it);
    for (const auto& entry : entries) {
        if (entry.key == key) {
            return entry;
        }
        if (entry.key > key) {
            break;
        }
    }
    return std::nullopt;
}

std::vector<Entry> SSTableReader::Entries() const {
    std::vector<Entry> entries;
    for (const auto& idx : index_) {
        std::vector<Entry> block = ReadBlock(idx);
        entries.insert(
            entries.end(),
            std::make_move_iterator(block.begin()),
            std::make_move_iterator(block.end()));
    }
    return entries;
}

std::vector<Entry> SSTableReader::ReadBlock(const SSTableIndexEntry& index) const {
    std::vector<uint8_t> buf(static_cast<size_t>(index.size));
    if (!buf.empty()) {
        file_.ReadAt(buf.data(), buf.size(), index.offset);
    }
    return ParseBlockEntries(buf);
}

std::vector<Entry> SSTableReader::ParseBlockEntries(const std::vector<uint8_t>& buf) {
    std::vector<Entry> entries;
    size_t cursor = 0;
    while (cursor < buf.size()) {
        if (buf.size() - cursor < 8) {
            throw std::runtime_error("truncated sstable entry header");
        }
        const uint32_t key_size = DecodeBE32(buf.data() + cursor);
        const uint32_t encoded_value_size = DecodeBE32(buf.data() + cursor + 4);
        const bool deleted = (encoded_value_size & kTombstoneMask) != 0;
        const uint32_t value_size = encoded_value_size & ~kTombstoneMask;
        cursor += 8;

        if (static_cast<uint64_t>(key_size) + static_cast<uint64_t>(value_size) >
            buf.size() - cursor) {
            throw std::runtime_error("truncated sstable entry payload");
        }

        std::string key(reinterpret_cast<const char*>(buf.data() + cursor), key_size);
        cursor += key_size;

        std::vector<uint8_t> value(
            buf.begin() + static_cast<std::ptrdiff_t>(cursor),
            buf.begin() + static_cast<std::ptrdiff_t>(cursor + value_size));
        cursor += value_size;

        entries.push_back(Entry{std::move(key), std::move(value), deleted});
    }
    return entries;
}

}  // namespace lrdb
