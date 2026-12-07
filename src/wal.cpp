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
    std::vector<uint8_t>& out, std::string_view key,
    const uint8_t* value, size_t value_len, bool deleted) {
    ValidateRecordSize(key.size(), value_len);

    uint32_t enc_val = static_cast<uint32_t>(value_len) | (deleted ? kTombstoneMask : 0U);
    const size_t base = out.size();
    const size_t record_len = 12 + key.size() + value_len;
    out.resize(base + record_len);
    uint8_t* dst = out.data() + base;

    EncodeBE32(dst + 4, static_cast<uint32_t>(key.size()));
    EncodeBE32(dst + 8, enc_val);
    if (!key.empty()) std::memcpy(dst + 12, key.data(), key.size());
    if (value_len > 0) std::memcpy(dst + 12 + key.size(), value, value_len);
    EncodeBE32(dst, Crc32IEEE(dst + 4, record_len - 4));
}

void WAL::Write(const Entry& entry) {
    write_buf_.clear();
    EncodeRecord(write_buf_, entry.key, entry.value.data(), entry.value.size(), entry.deleted);
    WriteRaw(write_buf_.data(), write_buf_.size(), true);
}

void WAL::WriteRaw(const uint8_t* data, size_t len, bool sync) {
    if (len > 0) file_.WriteAll(data, len);
    if (sync) file_.Sync();
}

void WAL::ReplayRaw(
    const std::filesystem::path& path,
    const std::function<void(std::string_view, const uint8_t*, size_t, bool)>& apply) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (ec) throw std::runtime_error("stat WAL " + path.string() + ": " + ec.message());
        return;
    }

    File f = File::OpenReadOnly(path);
    const uint64_t sz = f.Size();
    if (sz > std::numeric_limits<size_t>::max()) {
        throw std::runtime_error("WAL exceeds address space");
    }
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    const size_t total = f.ReadFull(buf.data(), buf.size());

    for (uint64_t idx = 0, off = 0; off < total; ++idx) {
        if (total - off < 12) return;
        const uint8_t* hdr = buf.data() + off;
        const uint32_t checksum = DecodeBE32(hdr);
        const uint32_t klen = DecodeBE32(hdr + 4);
        uint32_t vlen = DecodeBE32(hdr + 8);
        const bool deleted = (vlen & kTombstoneMask) != 0;
        vlen &= ~kTombstoneMask;

        const uint64_t payload = static_cast<uint64_t>(klen) + static_cast<uint64_t>(vlen);
        if (payload > kMaxRecordSize) throw std::runtime_error("record size exceeds limit");
        if (total - off - 12 < payload) return;

        if (Crc32IEEE(hdr + 4, static_cast<size_t>(8 + payload)) != checksum) {
            throw std::runtime_error("corruption detected at record " + std::to_string(idx));
        }
        const uint8_t* p = hdr + 12;
        apply(std::string_view(reinterpret_cast<const char*>(p), klen), p + klen, vlen, deleted);
        off += 12 + payload;
    }
}

void WAL::Replay(const std::filesystem::path& path, const std::function<void(Entry)>& apply) {
    ReplayRaw(path, [&apply](std::string_view k, const uint8_t* v, size_t n, bool del) {
        apply(Entry{std::string(k), n > 0 ? std::vector<uint8_t>(v, v + n) : std::vector<uint8_t>{}, del});
    });
}

}  // namespace lrdb
