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

inline void EncodeBE32(uint8_t* d, uint32_t v) noexcept {
    d[0] = static_cast<uint8_t>(v >> 24);
    d[1] = static_cast<uint8_t>(v >> 16);
    d[2] = static_cast<uint8_t>(v >> 8);
    d[3] = static_cast<uint8_t>(v);
}

inline uint32_t DecodeBE32(const uint8_t* s) noexcept {
    return (uint32_t{s[0]} << 24) | (uint32_t{s[1]} << 16) | (uint32_t{s[2]} << 8) | uint32_t{s[3]};
}

inline void EncodeBE64(uint8_t* d, uint64_t v) noexcept {
    EncodeBE32(d, static_cast<uint32_t>(v >> 32));
    EncodeBE32(d + 4, static_cast<uint32_t>(v));
}

inline uint64_t DecodeBE64(const uint8_t* s) noexcept {
    return (uint64_t{DecodeBE32(s)} << 32) | uint64_t{DecodeBE32(s + 4)};
}

uint32_t Crc32Update(uint32_t running_crc, const uint8_t* data, size_t len) noexcept;
uint32_t Crc32IEEE(const uint8_t* data, size_t len) noexcept;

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
    size_t ReadFull(uint8_t* buf, size_t len);
    void ReadAt(uint8_t* buf, size_t len, uint64_t offset) const;
    uint64_t Size() const;
    void Sync();
    void Close();

private:
    static File OpenMode(const std::filesystem::path& path, int mode);
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    mutable std::mutex read_mu_;
#else
    int fd_ = -1;
#endif
};

}  // namespace lrdb
