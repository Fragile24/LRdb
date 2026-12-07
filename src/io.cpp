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
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace lrdb {

namespace {

constexpr std::array<std::array<uint32_t, 256>, 16> MakeCrc32Slice16Tables() noexcept {
    std::array<std::array<uint32_t, 256>, 16> tables{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int j = 0; j < 8; ++j) {
            c = (c & 1U) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        }
        tables[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = tables[0][i];
        for (size_t t = 1; t < 16; ++t) {
            c = tables[0][c & 0xFFU] ^ (c >> 8);
            tables[t][i] = c;
        }
    }
    return tables;
}

constexpr auto kCrc32Tables = MakeCrc32Slice16Tables();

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
    size_t i = 0;

    while (len - i >= 16) {
        const uint32_t w0 = detail::ReadLE32Unaligned(data + i) ^ c;
        const uint32_t w1 = detail::ReadLE32Unaligned(data + i + 4);
        const uint32_t w2 = detail::ReadLE32Unaligned(data + i + 8);
        const uint32_t w3 = detail::ReadLE32Unaligned(data + i + 12);
        c = kCrc32Tables[15][w0 & 0xFFU] ^
            kCrc32Tables[14][(w0 >> 8) & 0xFFU] ^
            kCrc32Tables[13][(w0 >> 16) & 0xFFU] ^
            kCrc32Tables[12][(w0 >> 24) & 0xFFU] ^
            kCrc32Tables[11][w1 & 0xFFU] ^
            kCrc32Tables[10][(w1 >> 8) & 0xFFU] ^
            kCrc32Tables[9][(w1 >> 16) & 0xFFU] ^
            kCrc32Tables[8][(w1 >> 24) & 0xFFU] ^
            kCrc32Tables[7][w2 & 0xFFU] ^
            kCrc32Tables[6][(w2 >> 8) & 0xFFU] ^
            kCrc32Tables[5][(w2 >> 16) & 0xFFU] ^
            kCrc32Tables[4][(w2 >> 24) & 0xFFU] ^
            kCrc32Tables[3][w3 & 0xFFU] ^
            kCrc32Tables[2][(w3 >> 8) & 0xFFU] ^
            kCrc32Tables[1][(w3 >> 16) & 0xFFU] ^
            kCrc32Tables[0][(w3 >> 24) & 0xFFU];
        i += 16;
    }

    while (len - i >= 8) {
        const uint32_t lo = detail::ReadLE32Unaligned(data + i) ^ c;
        const uint32_t hi = detail::ReadLE32Unaligned(data + i + 4);
        c = kCrc32Tables[7][lo & 0xFFU] ^
            kCrc32Tables[6][(lo >> 8) & 0xFFU] ^
            kCrc32Tables[5][(lo >> 16) & 0xFFU] ^
            kCrc32Tables[4][(lo >> 24) & 0xFFU] ^
            kCrc32Tables[3][hi & 0xFFU] ^
            kCrc32Tables[2][(hi >> 8) & 0xFFU] ^
            kCrc32Tables[1][(hi >> 16) & 0xFFU] ^
            kCrc32Tables[0][(hi >> 24) & 0xFFU];
        i += 8;
    }

    while (i < len) {
        c = kCrc32Tables[0][(c ^ data[i]) & 0xFFU] ^ (c >> 8);
        ++i;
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
        if (n == 0) {
            throw std::runtime_error("write file: zero bytes written");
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

// MappedFile implementation.
MappedFile::~MappedFile() noexcept {
    Close();
}

MappedFile::MappedFile(MappedFile&& other) noexcept
    : data_(std::exchange(other.data_, nullptr)),
      size_(std::exchange(other.size_, 0)),
      is_open_(std::exchange(other.is_open_, false))
#ifdef _WIN32
      ,
      file_handle_(std::exchange(other.file_handle_, INVALID_HANDLE_VALUE)),
      map_handle_(std::exchange(other.map_handle_, nullptr))
#else
      ,
      fd_(std::exchange(other.fd_, -1))
#endif
{
}

MappedFile& MappedFile::operator=(MappedFile&& other) noexcept {
    if (this != &other) {
        Close();
        data_ = std::exchange(other.data_, nullptr);
        size_ = std::exchange(other.size_, 0);
        is_open_ = std::exchange(other.is_open_, false);
#ifdef _WIN32
        file_handle_ = std::exchange(other.file_handle_, INVALID_HANDLE_VALUE);
        map_handle_ = std::exchange(other.map_handle_, nullptr);
#else
        fd_ = std::exchange(other.fd_, -1);
#endif
    }
    return *this;
}

MappedFile MappedFile::OpenReadOnly(const std::filesystem::path& path) {
    MappedFile mf;
#ifdef _WIN32
    mf.file_handle_ = CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS,
        nullptr);
    if (mf.file_handle_ == INVALID_HANDLE_VALUE) {
        throw std::runtime_error(FormatLastError("mmap open " + path.string()));
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(mf.file_handle_, &size)) {
        CloseHandle(mf.file_handle_);
        mf.file_handle_ = INVALID_HANDLE_VALUE;
        throw std::runtime_error(FormatLastError("mmap size " + path.string()));
    }
    if (size.QuadPart < 0 ||
        static_cast<uint64_t>(size.QuadPart) > std::numeric_limits<size_t>::max()) {
        CloseHandle(mf.file_handle_);
        mf.file_handle_ = INVALID_HANDLE_VALUE;
        throw std::runtime_error("mmap file size exceeds address space: " + path.string());
    }
    mf.size_ = static_cast<size_t>(size.QuadPart);
    mf.is_open_ = true;
    if (mf.size_ > 0) {
        mf.map_handle_ = CreateFileMappingW(
            mf.file_handle_,
            nullptr,
            PAGE_READONLY,
            0,
            0,
            nullptr);
        if (mf.map_handle_ == nullptr) {
            CloseHandle(mf.file_handle_);
            mf.file_handle_ = INVALID_HANDLE_VALUE;
            mf.is_open_ = false;
            throw std::runtime_error(FormatLastError("CreateFileMapping " + path.string()));
        }
        void* view = MapViewOfFile(mf.map_handle_, FILE_MAP_READ, 0, 0, 0);
        if (view == nullptr) {
            CloseHandle(mf.map_handle_);
            CloseHandle(mf.file_handle_);
            mf.map_handle_ = nullptr;
            mf.file_handle_ = INVALID_HANDLE_VALUE;
            mf.is_open_ = false;
            throw std::runtime_error(FormatLastError("MapViewOfFile " + path.string()));
        }
        mf.data_ = static_cast<const uint8_t*>(view);
    }
#else
    mf.fd_ = ::open(path.c_str(), O_RDONLY);
    if (mf.fd_ < 0) {
        throw std::runtime_error(FormatErrno("mmap open " + path.string(), errno));
    }
    struct stat st{};
    if (::fstat(mf.fd_, &st) != 0) {
        const int err = errno;
        ::close(mf.fd_);
        mf.fd_ = -1;
        throw std::runtime_error(FormatErrno("mmap fstat " + path.string(), err));
    }
    if (st.st_size < 0 ||
        static_cast<uint64_t>(st.st_size) > std::numeric_limits<size_t>::max()) {
        ::close(mf.fd_);
        mf.fd_ = -1;
        throw std::runtime_error("mmap file size exceeds address space: " + path.string());
    }
    mf.size_ = static_cast<size_t>(st.st_size);
    mf.is_open_ = true;
    if (mf.size_ > 0) {
        void* view = ::mmap(nullptr, mf.size_, PROT_READ, MAP_SHARED, mf.fd_, 0);
        if (view == MAP_FAILED) {
            const int err = errno;
            ::close(mf.fd_);
            mf.fd_ = -1;
            mf.is_open_ = false;
            throw std::runtime_error(FormatErrno("mmap " + path.string(), err));
        }
        mf.data_ = static_cast<const uint8_t*>(view);
    }
#endif
    return mf;
}

void MappedFile::Close() noexcept {
#ifdef _WIN32
    if (data_ != nullptr) {
        UnmapViewOfFile(data_);
        data_ = nullptr;
    }
    if (map_handle_ != nullptr) {
        CloseHandle(map_handle_);
        map_handle_ = nullptr;
    }
    if (file_handle_ != INVALID_HANDLE_VALUE) {
        CloseHandle(file_handle_);
        file_handle_ = INVALID_HANDLE_VALUE;
    }
#else
    if (data_ != nullptr && size_ > 0) {
        ::munmap(const_cast<uint8_t*>(data_), size_);
        data_ = nullptr;
    }
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
#endif
    size_ = 0;
    is_open_ = false;
}

}  // namespace lrdb
