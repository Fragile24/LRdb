#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>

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

// Big-endian integer serialization helpers.
inline void EncodeBE32(uint8_t* dst, uint32_t value) noexcept {
    dst[0] = static_cast<uint8_t>((value >> 24) & 0xFFU);
    dst[1] = static_cast<uint8_t>((value >> 16) & 0xFFU);
    dst[2] = static_cast<uint8_t>((value >> 8) & 0xFFU);
    dst[3] = static_cast<uint8_t>(value & 0xFFU);
}

inline uint32_t DecodeBE32(const uint8_t* src) noexcept {
    return (static_cast<uint32_t>(src[0]) << 24) |
           (static_cast<uint32_t>(src[1]) << 16) |
           (static_cast<uint32_t>(src[2]) << 8) |
           static_cast<uint32_t>(src[3]);
}

inline void EncodeBE64(uint8_t* dst, uint64_t value) noexcept {
    dst[0] = static_cast<uint8_t>((value >> 56) & 0xFFU);
    dst[1] = static_cast<uint8_t>((value >> 48) & 0xFFU);
    dst[2] = static_cast<uint8_t>((value >> 40) & 0xFFU);
    dst[3] = static_cast<uint8_t>((value >> 32) & 0xFFU);
    dst[4] = static_cast<uint8_t>((value >> 24) & 0xFFU);
    dst[5] = static_cast<uint8_t>((value >> 16) & 0xFFU);
    dst[6] = static_cast<uint8_t>((value >> 8) & 0xFFU);
    dst[7] = static_cast<uint8_t>(value & 0xFFU);
}

inline uint64_t DecodeBE64(const uint8_t* src) noexcept {
    return (static_cast<uint64_t>(src[0]) << 56) |
           (static_cast<uint64_t>(src[1]) << 48) |
           (static_cast<uint64_t>(src[2]) << 40) |
           (static_cast<uint64_t>(src[3]) << 32) |
           (static_cast<uint64_t>(src[4]) << 24) |
           (static_cast<uint64_t>(src[5]) << 16) |
           (static_cast<uint64_t>(src[6]) << 8) |
           static_cast<uint64_t>(src[7]);
}

// IEEE 802.3 CRC32 (matches Go's hash/crc32.IEEE).
uint32_t Crc32Update(uint32_t running_crc, const uint8_t* data, size_t len) noexcept;
uint32_t Crc32IEEE(const uint8_t* data, size_t len) noexcept;

// Cross-platform RAII file wrapper supporting durable Sync() and thread-safe ReadAt().
class File {
public:
    File() noexcept = default;
    ~File() noexcept;

    File(const File&) = delete;
    File& operator=(const File&) = delete;

    File(File&& other) noexcept;
    File& operator=(File&& other) noexcept;

    static File OpenAppendWrite(const std::filesystem::path& path);
    static File OpenTruncateWrite(const std::filesystem::path& path);
    static File OpenReadOnly(const std::filesystem::path& path);

    bool IsOpen() const noexcept;
    void WriteAll(const uint8_t* data, size_t len);
    // Reads up to len bytes sequentially, returning fewer than len only on EOF.
    size_t ReadFull(uint8_t* buf, size_t len);
    // Thread-safe positional read of exactly len bytes at offset.
    void ReadAt(uint8_t* buf, size_t len, uint64_t offset) const;
    uint64_t Size() const;
    void Sync();
    void Close();

private:
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    mutable std::mutex read_mu_;
#else
    int fd_ = -1;
#endif
};

}  // namespace lrdb
