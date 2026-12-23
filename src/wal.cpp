#include "wal.hpp"

#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>

namespace lrdb {

namespace {

constexpr size_t kChecksumOffset = 0;
constexpr size_t kKeyLengthOffset = 4;
constexpr size_t kValueHeaderOffset = 8;
constexpr size_t kRecordHeaderSize = 12;
constexpr size_t kChecksumCoveredOffset = kKeyLengthOffset;
constexpr size_t kChecksumCoveredHeaderSize =
    kRecordHeaderSize - kChecksumCoveredOffset;

enum class WalRecordDecodeStatus : uint8_t {
  Ok,
  TruncatedTail,
  RecordTooLarge,
  ChecksumMismatch,
};

struct DecodedWalRecord {
  WalRecordDecodeStatus status = WalRecordDecodeStatus::TruncatedTail;
  std::string_view key;
  const uint8_t *value = nullptr;
  size_t value_length = 0;
  RecordKind kind = RecordKind::Value;
  size_t total_bytes = 0;
};

DecodedWalRecord MakeDecodeFailure(WalRecordDecodeStatus status) noexcept {
  return DecodedWalRecord{status, {}, nullptr, 0, RecordKind::Value, 0};
}

DecodedWalRecord DecodeNextRecord(const uint8_t *buffer, size_t total_bytes,
                                  size_t offset) noexcept {
  const size_t remaining_bytes = total_bytes - offset;
  if (remaining_bytes < kRecordHeaderSize) {
    return MakeDecodeFailure(WalRecordDecodeStatus::TruncatedTail);
  }

  const uint8_t *header = buffer + offset;
  const uint32_t expected_checksum = DecodeBE32(header + kChecksumOffset);
  const uint32_t key_length = DecodeBE32(header + kKeyLengthOffset);
  const DecodedValueHeader value_header =
      DecodeValueHeader(DecodeBE32(header + kValueHeaderOffset));

  const uint64_t payload_bytes = static_cast<uint64_t>(key_length) +
                                 static_cast<uint64_t>(value_header.length);
  if (payload_bytes > WAL::kMaxRecordSize) {
    return MakeDecodeFailure(WalRecordDecodeStatus::RecordTooLarge);
  }
  if (remaining_bytes - kRecordHeaderSize < payload_bytes) {
    return MakeDecodeFailure(WalRecordDecodeStatus::TruncatedTail);
  }

  const size_t covered_bytes =
      kChecksumCoveredHeaderSize + static_cast<size_t>(payload_bytes);
  const uint32_t actual_checksum =
      Crc32IEEE(header + kChecksumCoveredOffset, covered_bytes);
  if (actual_checksum != expected_checksum) {
    return MakeDecodeFailure(WalRecordDecodeStatus::ChecksumMismatch);
  }

  const uint8_t *payload = header + kRecordHeaderSize;
  return DecodedWalRecord{
      WalRecordDecodeStatus::Ok,
      std::string_view(reinterpret_cast<const char *>(payload), key_length),
      payload + key_length,
      value_header.length,
      value_header.kind,
      kRecordHeaderSize + static_cast<size_t>(payload_bytes),
  };
}

} // namespace

std::unique_ptr<WAL> WAL::Open(const std::filesystem::path &path) {
  return std::unique_ptr<WAL>(new WAL(File::OpenAppendWrite(path)));
}

std::unique_ptr<WAL> WAL::OpenTruncate(const std::filesystem::path &path) {
  return std::unique_ptr<WAL>(new WAL(File::OpenTruncateWrite(path)));
}

void WAL::ValidateRecordSize(size_t key_length, size_t value_length) {
  if (key_length > std::numeric_limits<uint32_t>::max()) {
    throw std::runtime_error("key size exceeds limit");
  }
  if (value_length > static_cast<size_t>(kMaxEncodedValueLength)) {
    throw std::runtime_error("value size exceeds limit");
  }
  const uint64_t payload_bytes =
      static_cast<uint64_t>(key_length) + static_cast<uint64_t>(value_length);
  if (payload_bytes > kMaxRecordSize) {
    throw std::runtime_error("record size exceeds limit");
  }
}

void WAL::EncodeRecord(std::vector<uint8_t> &output, std::string_view key,
                       const uint8_t *value, size_t value_length,
                       bool is_deleted) {
  ValidateRecordSize(key.size(), value_length);

  const RecordKind kind = RecordKindFromDeletedFlag(is_deleted);
  const uint32_t encoded_value_header =
      EncodeValueHeader(static_cast<uint32_t>(value_length), kind);

  const size_t base_offset = output.size();
  const size_t record_bytes = kRecordHeaderSize + key.size() + value_length;
  output.resize(base_offset + record_bytes);
  uint8_t *destination = output.data() + base_offset;

  EncodeBE32(destination + kKeyLengthOffset, static_cast<uint32_t>(key.size()));
  EncodeBE32(destination + kValueHeaderOffset, encoded_value_header);

  uint8_t *payload = destination + kRecordHeaderSize;
  if (!key.empty()) {
    std::memcpy(payload, key.data(), key.size());
  }
  if (value_length > 0) {
    std::memcpy(payload + key.size(), value, value_length);
  }

  const uint32_t checksum = Crc32IEEE(destination + kChecksumCoveredOffset,
                                      record_bytes - kChecksumCoveredOffset);
  EncodeBE32(destination + kChecksumOffset, checksum);
}

void WAL::Write(const Entry &entry) {
  write_buffer_.clear();
  EncodeRecord(write_buffer_, entry.key, entry.value.data(), entry.value.size(),
               entry.deleted);
  WriteRaw(write_buffer_.data(), write_buffer_.size(), true);
}

void WAL::WriteRaw(const uint8_t *data, size_t length, bool sync_to_disk) {
  if (length > 0) {
    file_.WriteAll(data, length);
  }
  if (sync_to_disk) {
    file_.Sync();
  }
}

void WAL::ReplayRaw(const std::filesystem::path &path,
                    const std::function<void(std::string_view, const uint8_t *,
                                             size_t, bool)> &apply) {
  std::error_code error_code;
  const bool wal_exists = std::filesystem::exists(path, error_code);
  if (error_code) {
    throw std::runtime_error("stat WAL " + path.string() + ": " +
                             error_code.message());
  }
  if (!wal_exists) {
    return;
  }

  File file = File::OpenReadOnly(path);
  const uint64_t file_size = file.Size();
  if (file_size > std::numeric_limits<size_t>::max()) {
    throw std::runtime_error("WAL exceeds address space");
  }

  std::vector<uint8_t> buffer(static_cast<size_t>(file_size));
  const size_t total_bytes = file.ReadFull(buffer.data(), buffer.size());

  uint64_t record_index = 0;
  size_t offset = 0;
  while (offset < total_bytes) {
    const DecodedWalRecord record =
        DecodeNextRecord(buffer.data(), total_bytes, offset);
    switch (record.status) {
    case WalRecordDecodeStatus::TruncatedTail:
      return;
    case WalRecordDecodeStatus::RecordTooLarge:
      throw std::runtime_error("record size exceeds limit");
    case WalRecordDecodeStatus::ChecksumMismatch:
      throw std::runtime_error("corruption detected at record " +
                               std::to_string(record_index));
    case WalRecordDecodeStatus::Ok:
      apply(record.key, record.value, record.value_length,
            IsTombstone(record.kind));
      offset += record.total_bytes;
      ++record_index;
      break;
    }
  }
}

void WAL::Replay(const std::filesystem::path &path,
                 const std::function<void(Entry)> &apply) {
  ReplayRaw(path, [&apply](std::string_view key, const uint8_t *value,
                           size_t value_length, bool is_deleted) {
    std::vector<uint8_t> copied_value;
    if (value_length > 0) {
      copied_value.assign(value, value + value_length);
    }
    apply(Entry{std::string(key), std::move(copied_value), is_deleted});
  });
}

} // namespace lrdb
