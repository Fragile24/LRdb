#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lrdb {

constexpr uint32_t kTombstoneMask = uint32_t{1} << 31;
constexpr uint32_t kMaxEncodedValueLength = kTombstoneMask - 1;

enum class RecordKind : uint8_t {
  Value,
  Tombstone,
};

struct DecodedValueHeader {
  uint32_t length = 0;
  RecordKind kind = RecordKind::Value;
};

constexpr RecordKind RecordKindFromDeletedFlag(bool is_deleted) noexcept {
  return is_deleted ? RecordKind::Tombstone : RecordKind::Value;
}

constexpr bool IsTombstone(RecordKind kind) noexcept {
  return kind == RecordKind::Tombstone;
}

constexpr uint32_t EncodeValueHeader(uint32_t value_length,
                                     RecordKind kind) noexcept {
  return value_length | (IsTombstone(kind) ? kTombstoneMask : uint32_t{0});
}

constexpr DecodedValueHeader
DecodeValueHeader(uint32_t encoded_header) noexcept {
  const bool is_tombstone = (encoded_header & kTombstoneMask) != 0;
  return DecodedValueHeader{
      encoded_header & ~kTombstoneMask,
      is_tombstone ? RecordKind::Tombstone : RecordKind::Value,
  };
}

struct Entry {
  std::string key;
  std::vector<uint8_t> value;
  bool deleted = false;
};

} // namespace lrdb
