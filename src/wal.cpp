#include "wal.hpp"

#include <array>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace lrdb {

std::unique_ptr<WAL> WAL::Open(const std::filesystem::path& path) {
    return std::unique_ptr<WAL>(new WAL(File::OpenAppendWrite(path)));
}

void WAL::Write(const Entry& entry) {
    if (entry.key.size() > std::numeric_limits<uint32_t>::max()) {
        throw std::runtime_error("key size exceeds limit");
    }
    if (entry.value.size() > static_cast<size_t>(kTombstoneMask - 1)) {
        throw std::runtime_error("value size exceeds limit");
    }

    const uint32_t key_size = static_cast<uint32_t>(entry.key.size());
    uint32_t value_size = static_cast<uint32_t>(entry.value.size());
    if (entry.deleted) {
        value_size |= kTombstoneMask;
    }

    std::vector<uint8_t> buf(12 + entry.key.size() + entry.value.size());
    EncodeBE32(buf.data() + 4, key_size);
    EncodeBE32(buf.data() + 8, value_size);
    if (!entry.key.empty()) {
        std::memcpy(buf.data() + 12, entry.key.data(), entry.key.size());
    }
    if (!entry.value.empty()) {
        std::memcpy(buf.data() + 12 + entry.key.size(), entry.value.data(), entry.value.size());
    }
    EncodeBE32(buf.data(), Crc32IEEE(buf.data() + 4, buf.size() - 4));

    file_.WriteAll(buf.data(), buf.size());
    file_.Sync();
}

void WAL::Replay(
    const std::filesystem::path& path,
    const std::function<void(Entry)>& apply) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (ec) {
            throw std::runtime_error("stat WAL " + path.string() + ": " + ec.message());
        }
        return;
    }

    File file = File::OpenReadOnly(path);
    std::array<uint8_t, 12> header{};

    for (uint64_t record_index = 0;; ++record_index) {
        const size_t header_read = file.ReadFull(header.data(), header.size());
        if (header_read < header.size()) {
            return;
        }

        const uint32_t checksum = DecodeBE32(header.data());
        const uint32_t key_size = DecodeBE32(header.data() + 4);
        uint32_t value_size = DecodeBE32(header.data() + 8);
        const bool deleted = (value_size & kTombstoneMask) != 0;
        value_size &= ~kTombstoneMask;

        if (static_cast<uint64_t>(key_size) + static_cast<uint64_t>(value_size) > kMaxRecordSize) {
            throw std::runtime_error("record size exceeds limit");
        }

        const size_t payload_size = static_cast<size_t>(key_size) + static_cast<size_t>(value_size);
        std::vector<uint8_t> data(payload_size);
        if (payload_size > 0) {
            const size_t data_read = file.ReadFull(data.data(), data.size());
            if (data_read < data.size()) {
                return;
            }
        }

        uint32_t computed = Crc32Update(0, header.data() + 4, 8);
        if (!data.empty()) {
            computed = Crc32Update(computed, data.data(), data.size());
        }
        if (computed != checksum) {
            throw std::runtime_error(
                "corruption detected at record " + std::to_string(record_index));
        }

        Entry entry;
        entry.key.assign(reinterpret_cast<const char*>(data.data()), key_size);
        entry.value.assign(data.begin() + key_size, data.end());
        entry.deleted = deleted;
        apply(std::move(entry));
    }
}

void WAL::Close() {
    file_.Close();
}

}  // namespace lrdb
