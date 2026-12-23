#pragma once

#include "io.hpp"
#include "record.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

namespace lrdb {

class WAL {
public:
  static constexpr uint64_t kMaxRecordSize = 64ULL * 1024ULL * 1024ULL;

  static std::unique_ptr<WAL> Open(const std::filesystem::path &path);
  static std::unique_ptr<WAL> OpenTruncate(const std::filesystem::path &path);
  static void ValidateRecordSize(size_t key_length, size_t value_length);
  static void EncodeRecord(std::vector<uint8_t> &output, std::string_view key,
                           const uint8_t *value, size_t value_length,
                           bool is_deleted);

  bool IsOpen() const noexcept { return file_.IsOpen(); }
  void Write(const Entry &entry);
  void WriteRaw(const uint8_t *data, size_t length, bool sync_to_disk = true);
  void Close() { file_.Close(); }

  static void Replay(const std::filesystem::path &path,
                     const std::function<void(Entry)> &apply);
  static void ReplayRaw(
      const std::filesystem::path &path,
      const std::function<void(std::string_view, const uint8_t *, size_t, bool)>
          &apply);

private:
  explicit WAL(File file) noexcept : file_(std::move(file)) {}

  File file_;
  std::vector<uint8_t> write_buffer_;
};

} // namespace lrdb
