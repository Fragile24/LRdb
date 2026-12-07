#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>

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

namespace detail {

inline uint32_t ByteSwap32(uint32_t v) noexcept {
#if defined(_MSC_VER)
    return _byteswap_ulong(v);
#elif defined(__GNUC__) || defined(__clang__)
    return __builtin_bswap32(v);
#else
    return ((v & 0x000000FFU) << 24) |
           ((v & 0x0000FF00U) << 8) |
           ((v & 0x00FF0000U) >> 8) |
           ((v & 0xFF000000U) >> 24);
#endif
}

inline uint64_t ByteSwap64(uint64_t v) noexcept {
#if defined(_MSC_VER)
    return _byteswap_uint64(v);
#elif defined(__GNUC__) || defined(__clang__)
    return __builtin_bswap64(v);
#else
    return ((v & 0x00000000000000FFULL) << 56) |
           ((v & 0x000000000000FF00ULL) << 40) |
           ((v & 0x0000000000FF0000ULL) << 24) |
           ((v & 0x00000000FF000000ULL) << 8) |
           ((v & 0x000000FF00000000ULL) >> 8) |
           ((v & 0x0000FF0000000000ULL) >> 24) |
           ((v & 0x00FF000000000000ULL) >> 40) |
           ((v & 0xFF00000000000000ULL) >> 56);
#endif
}

inline uint64_t ReadLE64Unaligned(const uint8_t* p) noexcept {
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::big) {
        v = ByteSwap64(v);
    }
    return v;
}

inline uint32_t ReadLE32Unaligned(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::big) {
        v = ByteSwap32(v);
    }
    return v;
}

inline uint64_t Wymix(uint64_t a, uint64_t b) noexcept {
#if defined(__SIZEOF_INT128__)
    __uint128_t r = static_cast<__uint128_t>(a) * static_cast<__uint128_t>(b);
    return static_cast<uint64_t>(r) ^ static_cast<uint64_t>(r >> 64);
#else
    const uint64_t a_lo = a & 0xFFFFFFFFULL;
    const uint64_t a_hi = a >> 32;
    const uint64_t b_lo = b & 0xFFFFFFFFULL;
    const uint64_t b_hi = b >> 32;
    const uint64_t p0 = a_lo * b_lo;
    const uint64_t p1 = a_lo * b_hi;
    const uint64_t p2 = a_hi * b_lo;
    const uint64_t p3 = a_hi * b_hi;
    const uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFULL) + (p2 & 0xFFFFFFFFULL);
    const uint64_t lo = (p0 & 0xFFFFFFFFULL) | (mid << 32);
    const uint64_t hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
    return lo ^ hi;
#endif
}

}  // namespace detail

// Big-endian integer serialization helpers.
inline void EncodeBE32(uint8_t* dst, uint32_t value) noexcept {
    if constexpr (std::endian::native == std::endian::little) {
        value = detail::ByteSwap32(value);
    }
    std::memcpy(dst, &value, sizeof(value));
}

inline uint32_t DecodeBE32(const uint8_t* src) noexcept {
    uint32_t value = 0;
    std::memcpy(&value, src, sizeof(value));
    if constexpr (std::endian::native == std::endian::little) {
        value = detail::ByteSwap32(value);
    }
    return value;
}

inline void EncodeBE64(uint8_t* dst, uint64_t value) noexcept {
    if constexpr (std::endian::native == std::endian::little) {
        value = detail::ByteSwap64(value);
    }
    std::memcpy(dst, &value, sizeof(value));
}

inline uint64_t DecodeBE64(const uint8_t* src) noexcept {
    uint64_t value = 0;
    std::memcpy(&value, src, sizeof(value));
    if constexpr (std::endian::native == std::endian::little) {
        value = detail::ByteSwap64(value);
    }
    return value;
}

// Fast 64-bit hash (wyhash-style) for bloom filters and memtable index.
inline uint64_t HashKey64(std::string_view key) noexcept {
    constexpr uint64_t kS0 = 0xa0761d6478bd642fULL;
    constexpr uint64_t kS1 = 0xe7037ed1a0b428dbULL;
    constexpr uint64_t kS2 = 0x8ebc6af09c88c6e3ULL;
    constexpr uint64_t kS3 = 0x589965cc75374cc3ULL;

    const auto* p = reinterpret_cast<const uint8_t*>(key.data());
    const size_t len = key.size();
    uint64_t seed = kS0;
    uint64_t a = 0;
    uint64_t b = 0;

    if (len <= 16) {
        if (len >= 4) {
            a = (static_cast<uint64_t>(detail::ReadLE32Unaligned(p)) << 32) |
                detail::ReadLE32Unaligned(p + ((len >> 3) << 2));
            b = (static_cast<uint64_t>(detail::ReadLE32Unaligned(p + len - 4)) << 32) |
                detail::ReadLE32Unaligned(p + len - 4 - ((len >> 3) << 2));
        } else if (len > 0) {
            a = (static_cast<uint64_t>(p[0]) << 16) |
                (static_cast<uint64_t>(p[len >> 1]) << 8) |
                static_cast<uint64_t>(p[len - 1]);
            b = 0;
        }
    } else {
        size_t i = len;
        if (i > 48) {
            uint64_t see1 = seed;
            uint64_t see2 = seed;
            do {
                seed = detail::Wymix(
                    detail::ReadLE64Unaligned(p) ^ kS1,
                    detail::ReadLE64Unaligned(p + 8) ^ seed);
                see1 = detail::Wymix(
                    detail::ReadLE64Unaligned(p + 16) ^ kS2,
                    detail::ReadLE64Unaligned(p + 24) ^ see1);
                see2 = detail::Wymix(
                    detail::ReadLE64Unaligned(p + 32) ^ kS3,
                    detail::ReadLE64Unaligned(p + 40) ^ see2);
                p += 48;
                i -= 48;
            } while (i > 48);
            seed ^= see1 ^ see2;
        }
        while (i > 16) {
            seed = detail::Wymix(
                detail::ReadLE64Unaligned(p) ^ kS1,
                detail::ReadLE64Unaligned(p + 8) ^ seed);
            p += 16;
            i -= 16;
        }
        a = detail::ReadLE64Unaligned(p + i - 16);
        b = detail::ReadLE64Unaligned(p + i - 8);
    }
    return detail::Wymix(kS1 ^ len, detail::Wymix(a ^ kS1, b ^ seed));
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

// Cross-platform read-only memory-mapped file for lock-free zero-syscall reads.
class MappedFile {
public:
    MappedFile() noexcept = default;
    ~MappedFile() noexcept;

    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    MappedFile(MappedFile&& other) noexcept;
    MappedFile& operator=(MappedFile&& other) noexcept;

    static MappedFile OpenReadOnly(const std::filesystem::path& path);

    const uint8_t* Data() const noexcept { return data_; }
    size_t Size() const noexcept { return size_; }
    bool IsOpen() const noexcept { return is_open_; }
    void Close() noexcept;

private:
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
    bool is_open_ = false;
#ifdef _WIN32
    HANDLE file_handle_ = INVALID_HANDLE_VALUE;
    HANDLE map_handle_ = nullptr;
#else
    int fd_ = -1;
#endif
};

}  // namespace lrdb
