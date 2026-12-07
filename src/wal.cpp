#include "wal.hpp"

#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>

namespace lrdb {

std::unique_ptr<WAL> WAL::Open(const std::filesystem::path& path) {
    return std::unique_ptr<WAL>(new WAL(File::OpenAppendWrite(path)));
}

std::unique_ptr<WAL> WAL::OpenTruncate(const std::filesystem::path& path) {
    return std::unique_ptr<WAL>(new WAL(File::OpenTruncateWrite(path)));
}

void WAL::ValidateRecordSize(size_t key_len, size_t value_len) {
    if (key_len > std::numeric_limits<uint32_t>::max()) {
        throw std::runtime_error("key size exceeds limit");
    }
    if (value_len > static_cast<size_t>(kTombstoneMask - 1)) {
        throw std::runtime_error("value size exceeds limit");
    }
    if (static_cast<uint64_t>(key_len) + static_cast<uint64_t>(value_len) > kMaxRecordSize) {
        throw std::runtime_error("record size exceeds limit");
    }
}

void WAL::EncodeRecord(
    std::vector<uint8_t>& out,
    std::string_view key,
    const uint8_t* value,
    size_t value_len,
    bool deleted) {
    ValidateRecordSize(key.size(), value_len);

    const uint32_t key_size = static_cast<uint32_t>(key.size());
    uint32_t encoded_value_size = static_cast<uint32_t>(value_len);
    if (deleted) {
        encoded_value_size |= kTombstoneMask;
    }

    const size_t base = out.size();
    const size_t record_len = 12 + key.size() + value_len;
    out.resize(base + record_len);
    uint8_t* dst = out.data() + base;

    EncodeBE32(dst + 4, key_size);
    EncodeBE32(dst + 8, encoded_value_size);
    if (!key.empty()) {
        std::memcpy(dst + 12, key.data(), key.size());
    }
    if (value_len > 0) {
        std::memcpy(dst + 12 + key.size(), value, value_len);
    }
    EncodeBE32(dst, Crc32IEEE(dst + 4, record_len - 4));
}

void WAL::Write(const Entry& entry) {
    write_buf_.clear();
    EncodeRecord(write_buf_, entry.key, entry.value.data(), entry.value.size(), entry.deleted);
    WriteRaw(write_buf_.data(), write_buf_.size(), true);
}

void WAL::WriteRaw(const uint8_t* data, size_t len, bool sync) {
    if (len > 0) {
        file_.WriteAll(data, len);
    }
    if (sync) {
        file_.Sync();
    }
}

void WAL::ReplayRaw(
    const std::filesystem::path& path,
    const std::function<void(std::string_view, const uint8_t*, size_t, bool)>& apply) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (ec) {
            throw std::runtime_error("stat WAL " + path.string() + ": " + ec.message());
        }
        return;
    }

    MappedFile mf = MappedFile::OpenReadOnly(path);
    const uint8_t* const data = mf.Data();
    const size_t total_size = mf.Size();
    size_t offset = 0;

    for (uint64_t record_index = 0; offset < total_size; ++record_index) {
        if (total_size - offset < 12) {
            return;
        }
        const uint8_t* hdr = data + offset;
        const uint32_t checksum = DecodeBE32(hdr);
        const uint32_t key_size = DecodeBE32(hdr + 4);
        uint32_t value_size = DecodeBE32(hdr + 8);
        const bool deleted = (value_size & kTombstoneMask) != 0;
        value_size &= ~kTombstoneMask;

        const uint64_t payload_size_u64 =
            static_cast<uint64_t>(key_size) + static_cast<uint64_t>(value_size);
        if (payload_size_u64 > kMaxRecordSize) {
            throw std::runtime_error("record size exceeds limit");
        }
        const size_t payload_size = static_cast<size_t>(payload_size_u64);
        if (total_size - offset - 12 < payload_size) {
            return;
        }

        const uint32_t computed = Crc32IEEE(hdr + 4, 8 + payload_size);
        if (computed != checksum) {
            throw std::runtime_error(
                "corruption detected at record " + std::to_string(record_index));
        }

        const uint8_t* payload = hdr + 12;
        std::string_view key(reinterpret_cast<const char*>(payload), key_size);
        const uint8_t* val = payload + key_size;
        apply(key, val, value_size, deleted);

        offset += 12 + payload_size;
    }
}

void WAL::Replay(
    const std::filesystem::path& path,
    const std::function<void(Entry)>& apply) {
    ReplayRaw(path, [&apply](std::string_view key, const uint8_t* val, size_t val_len, bool deleted) {
        Entry entry;
        entry.key.assign(key.data(), key.size());
        if (val_len > 0) {
            entry.value.assign(val, val + val_len);
        }
        entry.deleted = deleted;
        apply(std::move(entry));
    });
}

void WAL::Close() {
    file_.Close();
}

}  // namespace lrdb
