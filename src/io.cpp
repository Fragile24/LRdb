#include "io.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#ifndef _WIN32
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace lrdb {

namespace {

constexpr size_t kCrc32TableSize = 256;
constexpr int kBitsPerByte = 8;
constexpr uint32_t kCrc32ReflectedPolynomial = 0xEDB88320U;
constexpr uint32_t kCrc32Mask = 0xFFFFFFFFU;

constexpr std::array<uint32_t, kCrc32TableSize> MakeCrc32Table() noexcept {
  std::array<uint32_t, kCrc32TableSize> table{};
  for (uint32_t byte_value = 0; byte_value < kCrc32TableSize; ++byte_value) {
    uint32_t entry = byte_value;
    for (int bit = 0; bit < kBitsPerByte; ++bit) {
      if ((entry & 1U) != 0U) {
        entry = kCrc32ReflectedPolynomial ^ (entry >> 1);
      } else {
        entry >>= 1;
      }
    }
    table[byte_value] = entry;
  }
  return table;
}

constexpr auto kCrc32Table = MakeCrc32Table();

[[noreturn]] void ThrowSystemError(const std::string &context) {
#ifdef _WIN32
  const std::error_code error_code(static_cast<int>(GetLastError()),
                                   std::system_category());
#else
  const std::error_code error_code(errno, std::generic_category());
#endif
  throw std::runtime_error(context + ": " + error_code.message());
}

#ifdef _WIN32
DWORD DesiredAccessFor(FileOpenMode mode) noexcept {
  switch (mode) {
  case FileOpenMode::AppendWrite:
    return FILE_APPEND_DATA;
  case FileOpenMode::TruncateWrite:
    return GENERIC_WRITE;
  case FileOpenMode::ReadOnly:
    return GENERIC_READ;
  }
  return GENERIC_READ;
}

DWORD CreationDispositionFor(FileOpenMode mode) noexcept {
  switch (mode) {
  case FileOpenMode::AppendWrite:
    return OPEN_ALWAYS;
  case FileOpenMode::TruncateWrite:
    return CREATE_ALWAYS;
  case FileOpenMode::ReadOnly:
    return OPEN_EXISTING;
  }
  return OPEN_EXISTING;
}

DWORD ClampWin32ChunkSize(size_t remaining_bytes) noexcept {
  return static_cast<DWORD>(
      std::min<size_t>(remaining_bytes, std::numeric_limits<DWORD>::max()));
}
#else
int OpenFlagsFor(FileOpenMode mode) noexcept {
  switch (mode) {
  case FileOpenMode::AppendWrite:
    return O_CREAT | O_APPEND | O_WRONLY;
  case FileOpenMode::TruncateWrite:
    return O_CREAT | O_TRUNC | O_WRONLY;
  case FileOpenMode::ReadOnly:
    return O_RDONLY;
  }
  return O_RDONLY;
}
#endif

} // namespace

uint32_t Crc32Update(uint32_t running_crc, const uint8_t *data,
                     size_t length) noexcept {
  uint32_t crc = running_crc ^ kCrc32Mask;
  for (size_t index = 0; index < length; ++index) {
    const uint8_t table_index =
        static_cast<uint8_t>((crc ^ data[index]) & 0xFFU);
    crc = kCrc32Table[table_index] ^ (crc >> kBitsPerByte);
  }
  return crc ^ kCrc32Mask;
}

uint32_t Crc32IEEE(const uint8_t *data, size_t length) noexcept {
  return Crc32Update(0, data, length);
}

File::~File() noexcept {
  try {
    Close();
  } catch (...) {
  }
}

void File::MoveHandleFrom(File &&other) noexcept {
#ifdef _WIN32
  handle_ = std::exchange(other.handle_, INVALID_HANDLE_VALUE);
#else
  fd_ = std::exchange(other.fd_, -1);
#endif
  state_ = std::exchange(other.state_, FileState::Closed);
}

File::File(File &&other) noexcept { MoveHandleFrom(std::move(other)); }

File &File::operator=(File &&other) noexcept {
  if (this != &other) {
    try {
      Close();
    } catch (...) {
    }
    MoveHandleFrom(std::move(other));
  }
  return *this;
}

void File::EnsureOpen(const char *operation) const {
  if (state_ != FileState::Open) {
    throw std::runtime_error(std::string(operation) + ": file is closed");
  }
}

File File::OpenWithMode(const std::filesystem::path &path, FileOpenMode mode) {
  File file;
#ifdef _WIN32
  constexpr DWORD kShareMode =
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  file.handle_ =
      CreateFileW(path.c_str(), DesiredAccessFor(mode), kShareMode, nullptr,
                  CreationDispositionFor(mode), FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file.handle_ == INVALID_HANDLE_VALUE) {
    ThrowSystemError("open " + path.string());
  }
#else
  constexpr mode_t kDefaultFilePermissions = 0644;
  file.fd_ = ::open(path.c_str(), OpenFlagsFor(mode), kDefaultFilePermissions);
  if (file.fd_ < 0) {
    ThrowSystemError("open " + path.string());
  }
#endif
  file.state_ = FileState::Open;
  return file;
}

File File::OpenAppendWrite(const std::filesystem::path &path) {
  return OpenWithMode(path, FileOpenMode::AppendWrite);
}

File File::OpenTruncateWrite(const std::filesystem::path &path) {
  return OpenWithMode(path, FileOpenMode::TruncateWrite);
}

File File::OpenReadOnly(const std::filesystem::path &path) {
  return OpenWithMode(path, FileOpenMode::ReadOnly);
}

void File::WriteAll(const uint8_t *data, size_t length) {
  if (length == 0) {
    return;
  }
  EnsureOpen("write file");
  size_t bytes_written_total = 0;
  while (bytes_written_total < length) {
    const size_t remaining_bytes = length - bytes_written_total;
#ifdef _WIN32
    DWORD bytes_written = 0;
    if (!WriteFile(handle_, data + bytes_written_total,
                   ClampWin32ChunkSize(remaining_bytes), &bytes_written,
                   nullptr)) {
      ThrowSystemError("write file");
    }
    if (bytes_written == 0) {
      throw std::runtime_error("write file: zero bytes written");
    }
    bytes_written_total += bytes_written;
#else
    const ssize_t bytes_written =
        ::write(fd_, data + bytes_written_total, remaining_bytes);
    if (bytes_written < 0) {
      if (errno == EINTR) {
        continue;
      }
      ThrowSystemError("write file");
    }
    if (bytes_written == 0) {
      throw std::runtime_error("write file: zero bytes written");
    }
    bytes_written_total += static_cast<size_t>(bytes_written);
#endif
  }
}

size_t File::ReadFull(uint8_t *buffer, size_t length) {
  if (length == 0) {
    return 0;
  }
  EnsureOpen("read file");
  size_t bytes_read_total = 0;
  while (bytes_read_total < length) {
    const size_t remaining_bytes = length - bytes_read_total;
#ifdef _WIN32
    DWORD bytes_read = 0;
    if (!ReadFile(handle_, buffer + bytes_read_total,
                  ClampWin32ChunkSize(remaining_bytes), &bytes_read, nullptr)) {
      ThrowSystemError("read file");
    }
    if (bytes_read == 0) {
      break;
    }
    bytes_read_total += bytes_read;
#else
    const ssize_t bytes_read =
        ::read(fd_, buffer + bytes_read_total, remaining_bytes);
    if (bytes_read < 0) {
      if (errno == EINTR) {
        continue;
      }
      ThrowSystemError("read file");
    }
    if (bytes_read == 0) {
      break;
    }
    bytes_read_total += static_cast<size_t>(bytes_read);
#endif
  }
  return bytes_read_total;
}

void File::ReadAt(uint8_t *buffer, size_t length, uint64_t offset) const {
  if (length == 0) {
    return;
  }
  EnsureOpen("read file at offset");
#ifdef _WIN32
  std::lock_guard<std::mutex> lock(read_mutex_);
  LARGE_INTEGER seek_position{};
  seek_position.QuadPart = static_cast<LONGLONG>(offset);
  if (!SetFilePointerEx(handle_, seek_position, nullptr, FILE_BEGIN)) {
    ThrowSystemError("seek file");
  }
  size_t bytes_read_total = 0;
  while (bytes_read_total < length) {
    const size_t remaining_bytes = length - bytes_read_total;
    DWORD bytes_read = 0;
    if (!ReadFile(handle_, buffer + bytes_read_total,
                  ClampWin32ChunkSize(remaining_bytes), &bytes_read, nullptr)) {
      ThrowSystemError("read file");
    }
    if (bytes_read == 0) {
      throw std::runtime_error("unexpected EOF while reading file");
    }
    bytes_read_total += bytes_read;
  }
#else
  size_t bytes_read_total = 0;
  while (bytes_read_total < length) {
    const ssize_t bytes_read =
        ::pread(fd_, buffer + bytes_read_total, length - bytes_read_total,
                static_cast<off_t>(offset + bytes_read_total));
    if (bytes_read < 0) {
      if (errno == EINTR) {
        continue;
      }
      ThrowSystemError("pread file");
    }
    if (bytes_read == 0) {
      throw std::runtime_error("unexpected EOF while reading file");
    }
    bytes_read_total += static_cast<size_t>(bytes_read);
  }
#endif
}

uint64_t File::Size() const {
  EnsureOpen("get file size");
#ifdef _WIN32
  LARGE_INTEGER file_size{};
  if (!GetFileSizeEx(handle_, &file_size)) {
    ThrowSystemError("get file size");
  }
  return static_cast<uint64_t>(file_size.QuadPart);
#else
  struct stat file_stat{};
  if (::fstat(fd_, &file_stat) != 0) {
    ThrowSystemError("fstat file");
  }
  return static_cast<uint64_t>(file_stat.st_size);
#endif
}

void File::Sync() {
  EnsureOpen("sync file");
#ifdef _WIN32
  if (!FlushFileBuffers(handle_)) {
    ThrowSystemError("sync file");
  }
#else
  if (::fsync(fd_) != 0) {
    ThrowSystemError("fsync file");
  }
#endif
}

void File::Close() {
  if (state_ == FileState::Closed) {
    return;
  }
  state_ = FileState::Closed;
#ifdef _WIN32
  const HANDLE handle_to_close = std::exchange(handle_, INVALID_HANDLE_VALUE);
  if (!CloseHandle(handle_to_close)) {
    ThrowSystemError("close file");
  }
#else
  const int fd_to_close = std::exchange(fd_, -1);
  if (::close(fd_to_close) != 0) {
    ThrowSystemError("close file");
  }
#endif
}

} // namespace lrdb
