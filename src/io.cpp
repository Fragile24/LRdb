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

constexpr std::array<uint32_t, 256> MakeCrc32Table() noexcept {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int j = 0; j < 8; ++j) c = (c & 1U) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        t[i] = c;
    }
    return t;
}

constexpr auto kCrc32Table = MakeCrc32Table();

[[noreturn]] void ThrowSys(const std::string& ctx) {
#ifdef _WIN32
    std::error_code ec(static_cast<int>(GetLastError()), std::system_category());
#else
    std::error_code ec(errno, std::generic_category());
#endif
    throw std::runtime_error(ctx + ": " + ec.message());
}

}  // namespace

uint32_t Crc32Update(uint32_t crc, const uint8_t* data, size_t len) noexcept {
    uint32_t c = crc ^ 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) c = kCrc32Table[(c ^ data[i]) & 0xFFU] ^ (c >> 8);
    return c ^ 0xFFFFFFFFU;
}

uint32_t Crc32IEEE(const uint8_t* data, size_t len) noexcept { return Crc32Update(0, data, len); }

File::~File() noexcept { try { Close(); } catch (...) {} }

File::File(File&& other) noexcept {
#ifdef _WIN32
    handle_ = std::exchange(other.handle_, INVALID_HANDLE_VALUE);
#else
    fd_ = std::exchange(other.fd_, -1);
#endif
}

File& File::operator=(File&& other) noexcept {
    if (this != &other) {
        try { Close(); } catch (...) {}
#ifdef _WIN32
        handle_ = std::exchange(other.handle_, INVALID_HANDLE_VALUE);
#else
        fd_ = std::exchange(other.fd_, -1);
#endif
    }
    return *this;
}

bool File::IsOpen() const noexcept {
#ifdef _WIN32
    return handle_ != INVALID_HANDLE_VALUE;
#else
    return fd_ >= 0;
#endif
}

File File::OpenMode(const std::filesystem::path& path, int mode) {
    File f;
#ifdef _WIN32
    const DWORD access = mode == 0 ? FILE_APPEND_DATA : (mode == 1 ? GENERIC_WRITE : GENERIC_READ);
    const DWORD disp = mode == 0 ? OPEN_ALWAYS : (mode == 1 ? CREATE_ALWAYS : OPEN_EXISTING);
    f.handle_ = CreateFileW(path.c_str(), access,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, disp, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f.handle_ == INVALID_HANDLE_VALUE) ThrowSys("open " + path.string());
#else
    const int flags = mode == 0 ? (O_CREAT | O_APPEND | O_WRONLY)
                    : (mode == 1 ? (O_CREAT | O_TRUNC | O_WRONLY) : O_RDONLY);
    f.fd_ = ::open(path.c_str(), flags, 0644);
    if (f.fd_ < 0) ThrowSys("open " + path.string());
#endif
    return f;
}

File File::OpenAppendWrite(const std::filesystem::path& p) { return OpenMode(p, 0); }
File File::OpenTruncateWrite(const std::filesystem::path& p) { return OpenMode(p, 1); }
File File::OpenReadOnly(const std::filesystem::path& p) { return OpenMode(p, 2); }

void File::WriteAll(const uint8_t* data, size_t len) {
    for (size_t done = 0; done < len;) {
#ifdef _WIN32
        DWORD n = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - done, std::numeric_limits<DWORD>::max()));
        if (!WriteFile(handle_, data + done, chunk, &n, nullptr)) ThrowSys("write file");
        if (n == 0) throw std::runtime_error("write file: zero bytes written");
        done += n;
#else
        const ssize_t n = ::write(fd_, data + done, len - done);
        if (n < 0) { if (errno == EINTR) continue; ThrowSys("write file"); }
        if (n == 0) throw std::runtime_error("write file: zero bytes written");
        done += static_cast<size_t>(n);
#endif
    }
}

size_t File::ReadFull(uint8_t* buf, size_t len) {
    size_t done = 0;
    while (done < len) {
#ifdef _WIN32
        DWORD n = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - done, std::numeric_limits<DWORD>::max()));
        if (!ReadFile(handle_, buf + done, chunk, &n, nullptr)) ThrowSys("read file");
        if (n == 0) break;
        done += n;
#else
        const ssize_t n = ::read(fd_, buf + done, len - done);
        if (n < 0) { if (errno == EINTR) continue; ThrowSys("read file"); }
        if (n == 0) break;
        done += static_cast<size_t>(n);
#endif
    }
    return done;
}

void File::ReadAt(uint8_t* buf, size_t len, uint64_t offset) const {
    if (len == 0) return;
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(read_mu_);
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(handle_, pos, nullptr, FILE_BEGIN)) ThrowSys("seek file");
    for (size_t done = 0; done < len;) {
        DWORD n = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - done, std::numeric_limits<DWORD>::max()));
        if (!ReadFile(handle_, buf + done, chunk, &n, nullptr)) ThrowSys("read file");
        if (n == 0) throw std::runtime_error("unexpected EOF while reading file");
        done += n;
    }
#else
    for (size_t done = 0; done < len;) {
        const ssize_t n = ::pread(fd_, buf + done, len - done, static_cast<off_t>(offset + done));
        if (n < 0) { if (errno == EINTR) continue; ThrowSys("pread file"); }
        if (n == 0) throw std::runtime_error("unexpected EOF while reading file");
        done += static_cast<size_t>(n);
    }
#endif
}

uint64_t File::Size() const {
#ifdef _WIN32
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(handle_, &sz)) ThrowSys("get file size");
    return static_cast<uint64_t>(sz.QuadPart);
#else
    struct stat st{};
    if (::fstat(fd_, &st) != 0) ThrowSys("fstat file");
    return static_cast<uint64_t>(st.st_size);
#endif
}

void File::Sync() {
#ifdef _WIN32
    if (!FlushFileBuffers(handle_)) ThrowSys("sync file");
#else
    if (::fsync(fd_) != 0) ThrowSys("fsync file");
#endif
}

void File::Close() {
#ifdef _WIN32
    if (handle_ != INVALID_HANDLE_VALUE && !CloseHandle(std::exchange(handle_, INVALID_HANDLE_VALUE))) {
        ThrowSys("close file");
    }
#else
    if (fd_ >= 0 && ::close(std::exchange(fd_, -1)) != 0) ThrowSys("close file");
#endif
}

}  // namespace lrdb
