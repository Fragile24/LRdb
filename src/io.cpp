#include "io.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>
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
    std::array<uint32_t, 256> table{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int j = 0; j < 8; ++j) {
            c = (c & 1U) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        }
        table[i] = c;
    }
    return table;
}

constexpr auto kCrc32Table = MakeCrc32Table();

#ifdef _WIN32
std::string FormatLastError(const std::string& context) {
    DWORD code = GetLastError();
    std::error_code ec(static_cast<int>(code), std::system_category());
    return context + ": " + ec.message();
}
#else
std::string FormatErrno(const std::string& context, int err) {
    std::error_code ec(err, std::generic_category());
    return context + ": " + ec.message();
}
#endif

}  // namespace

uint32_t Crc32Update(uint32_t running_crc, const uint8_t* data, size_t len) noexcept {
    uint32_t c = running_crc ^ 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        c = kCrc32Table[(c ^ data[i]) & 0xFFU] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFU;
}

uint32_t Crc32IEEE(const uint8_t* data, size_t len) noexcept {
    return Crc32Update(0, data, len);
}

File::~File() noexcept {
    try {
        Close();
    } catch (...) {
    }
}

File::File(File&& other) noexcept {
#ifdef _WIN32
    handle_ = std::exchange(other.handle_, INVALID_HANDLE_VALUE);
#else
    fd_ = std::exchange(other.fd_, -1);
#endif
}

File& File::operator=(File&& other) noexcept {
    if (this != &other) {
        try {
            Close();
        } catch (...) {
        }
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

File File::OpenAppendWrite(const std::filesystem::path& path) {
    File f;
#ifdef _WIN32
    f.handle_ = CreateFileW(
        path.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (f.handle_ == INVALID_HANDLE_VALUE) {
        throw std::runtime_error(FormatLastError("open append " + path.string()));
    }
#else
    f.fd_ = ::open(path.c_str(), O_CREAT | O_APPEND | O_WRONLY, 0644);
    if (f.fd_ < 0) {
        throw std::runtime_error(FormatErrno("open append " + path.string(), errno));
    }
#endif
    return f;
}

File File::OpenTruncateWrite(const std::filesystem::path& path) {
    File f;
#ifdef _WIN32
    f.handle_ = CreateFileW(
        path.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (f.handle_ == INVALID_HANDLE_VALUE) {
        throw std::runtime_error(FormatLastError("open write " + path.string()));
    }
#else
    f.fd_ = ::open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (f.fd_ < 0) {
        throw std::runtime_error(FormatErrno("open write " + path.string(), errno));
    }
#endif
    return f;
}

File File::OpenReadOnly(const std::filesystem::path& path) {
    File f;
#ifdef _WIN32
    f.handle_ = CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (f.handle_ == INVALID_HANDLE_VALUE) {
        throw std::runtime_error(FormatLastError("open read " + path.string()));
    }
#else
    f.fd_ = ::open(path.c_str(), O_RDONLY);
    if (f.fd_ < 0) {
        throw std::runtime_error(FormatErrno("open read " + path.string(), errno));
    }
#endif
    return f;
}

void File::WriteAll(const uint8_t* data, size_t len) {
    size_t written_total = 0;
    while (written_total < len) {
#ifdef _WIN32
        DWORD chunk = static_cast<DWORD>(
            std::min<size_t>(len - written_total, std::numeric_limits<DWORD>::max()));
        DWORD written = 0;
        if (!WriteFile(handle_, data + written_total, chunk, &written, nullptr)) {
            throw std::runtime_error(FormatLastError("write file"));
        }
        if (written == 0) {
            throw std::runtime_error("write file: zero bytes written");
        }
        written_total += written;
#else
        ssize_t n = ::write(fd_, data + written_total, len - written_total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::runtime_error(FormatErrno("write file", errno));
        }
        written_total += static_cast<size_t>(n);
#endif
    }
}

size_t File::ReadFull(uint8_t* buf, size_t len) {
    size_t read_total = 0;
    while (read_total < len) {
#ifdef _WIN32
        DWORD chunk = static_cast<DWORD>(
            std::min<size_t>(len - read_total, std::numeric_limits<DWORD>::max()));
        DWORD n = 0;
        if (!ReadFile(handle_, buf + read_total, chunk, &n, nullptr)) {
            throw std::runtime_error(FormatLastError("read file"));
        }
        if (n == 0) {
            break;
        }
        read_total += n;
#else
        ssize_t n = ::read(fd_, buf + read_total, len - read_total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::runtime_error(FormatErrno("read file", errno));
        }
        if (n == 0) {
            break;
        }
        read_total += static_cast<size_t>(n);
#endif
    }
    return read_total;
}

void File::ReadAt(uint8_t* buf, size_t len, uint64_t offset) const {
    if (len == 0) {
        return;
    }
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(read_mu_);
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(handle_, pos, nullptr, FILE_BEGIN)) {
        throw std::runtime_error(FormatLastError("seek file"));
    }
    size_t read_total = 0;
    while (read_total < len) {
        DWORD chunk = static_cast<DWORD>(
            std::min<size_t>(len - read_total, std::numeric_limits<DWORD>::max()));
        DWORD n = 0;
        if (!ReadFile(handle_, buf + read_total, chunk, &n, nullptr)) {
            throw std::runtime_error(FormatLastError("read file"));
        }
        if (n == 0) {
            throw std::runtime_error("unexpected EOF while reading file");
        }
        read_total += n;
    }
#else
    size_t read_total = 0;
    while (read_total < len) {
        ssize_t n = ::pread(
            fd_,
            buf + read_total,
            len - read_total,
            static_cast<off_t>(offset + read_total));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::runtime_error(FormatErrno("pread file", errno));
        }
        if (n == 0) {
            throw std::runtime_error("unexpected EOF while reading file");
        }
        read_total += static_cast<size_t>(n);
    }
#endif
}

uint64_t File::Size() const {
#ifdef _WIN32
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle_, &size)) {
        throw std::runtime_error(FormatLastError("get file size"));
    }
    return static_cast<uint64_t>(size.QuadPart);
#else
    struct stat st{};
    if (::fstat(fd_, &st) != 0) {
        throw std::runtime_error(FormatErrno("fstat file", errno));
    }
    return static_cast<uint64_t>(st.st_size);
#endif
}

void File::Sync() {
#ifdef _WIN32
    if (!FlushFileBuffers(handle_)) {
        throw std::runtime_error(FormatLastError("sync file"));
    }
#else
    if (::fsync(fd_) != 0) {
        throw std::runtime_error(FormatErrno("fsync file", errno));
    }
#endif
}

void File::Close() {
#ifdef _WIN32
    if (handle_ != INVALID_HANDLE_VALUE) {
        HANDLE h = std::exchange(handle_, INVALID_HANDLE_VALUE);
        if (!CloseHandle(h)) {
            throw std::runtime_error(FormatLastError("close file"));
        }
    }
#else
    if (fd_ >= 0) {
        int fd = std::exchange(fd_, -1);
        if (::close(fd) != 0) {
            throw std::runtime_error(FormatErrno("close file", errno));
        }
    }
#endif
}

}  // namespace lrdb
