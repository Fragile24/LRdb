#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace lrdb {

inline void EncodeBE32(uint8_t *destination, uint32_t value) noexcept {
  destination[0] = static_cast<uint8_t>(value >> 24);
  destination[1] = static_cast<uint8_t>(value >> 16);
  destination[2] = static_cast<uint8_t>(value >> 8);
  destination[3] = static_cast<uint8_t>(value);
}

inline uint32_t DecodeBE32(const uint8_t *source) noexcept {
  return (uint32_t{source[0]} << 24) | (uint32_t{source[1]} << 16) |
         (uint32_t{source[2]} << 8) | uint32_t{source[3]};
}

inline void EncodeBE64(uint8_t *destination, uint64_t value) noexcept {
  EncodeBE32(destination, static_cast<uint32_t>(value >> 32));
  EncodeBE32(destination + 4, static_cast<uint32_t>(value));
}

inline uint64_t DecodeBE64(const uint8_t *source) noexcept {
  return (uint64_t{DecodeBE32(source)} << 32) |
         uint64_t{DecodeBE32(source + 4)};
}

uint32_t Crc32Update(uint32_t running_crc, const uint8_t *data,
                     size_t length) noexcept;
uint32_t Crc32IEEE(const uint8_t *data, size_t length) noexcept;

enum class FileOpenMode : uint8_t {
  AppendWrite,
  TruncateWrite,
  ReadOnly,
};

enum class FileState : uint8_t {
  Closed,
  Open,
};

class File {
public:
  File() noexcept = default;
  ~File() noexcept;
  File(const File &) = delete;
  File &operator=(const File &) = delete;
  File(File &&other) noexcept;
  File &operator=(File &&other) noexcept;

  static File OpenAppendWrite(const std::filesystem::path &path);
  static File OpenTruncateWrite(const std::filesystem::path &path);
  static File OpenReadOnly(const std::filesystem::path &path);

  FileState State() const noexcept { return state_; }
  bool IsOpen() const noexcept { return state_ == FileState::Open; }
  void WriteAll(const uint8_t *data, size_t length);
  size_t ReadFull(uint8_t *buffer, size_t length);
  void ReadAt(uint8_t *buffer, size_t length, uint64_t offset) const;
  uint64_t Size() const;
  void Sync();
  void Close();

private:
  static File OpenWithMode(const std::filesystem::path &path,
                           FileOpenMode mode);
  void EnsureOpen(const char *operation) const;
  void MoveHandleFrom(File &&other) noexcept;

  FileState state_ = FileState::Closed;
#ifdef _WIN32
  HANDLE handle_ = INVALID_HANDLE_VALUE;
  mutable std::mutex read_mutex_;
#else
  int fd_ = -1;
#endif
};

} // namespace lrdb
