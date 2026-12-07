#include "http_server.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>
#include <limits>
#include <stdexcept>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace lrdb {

namespace {

constexpr size_t kMaxHeaderBytes = 64 * 1024;
constexpr size_t kMaxBodyBytes = 64 * 1024 * 1024;
constexpr int kIdleTimeoutMs = 30 * 1000;

#ifdef _WIN32
using NativeSocket = uintptr_t;

struct WinsockLifetime {
    WinsockLifetime() {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            throw std::runtime_error("WSAStartup failed");
        }
    }
    ~WinsockLifetime() { WSACleanup(); }
};

void EnsureSocketsInitialized() {
    static WinsockLifetime instance;
    (void)instance;
}

void CloseSocketHandle(NativeSocket fd) noexcept {
    ::closesocket(static_cast<SOCKET>(fd));
}

void SetNonBlocking(NativeSocket fd, bool non_blocking) noexcept {
    u_long mode = non_blocking ? 1UL : 0UL;
    ::ioctlsocket(static_cast<SOCKET>(fd), FIONBIO, &mode);
}

void ConfigureClientSocket(NativeSocket fd) noexcept {
    int nodelay = 1;
    ::setsockopt(
        static_cast<SOCKET>(fd),
        IPPROTO_TCP,
        TCP_NODELAY,
        reinterpret_cast<const char*>(&nodelay),
        sizeof(nodelay));
    SetNonBlocking(fd, false);
}
#else
using NativeSocket = int;

void EnsureSocketsInitialized() {
    std::signal(SIGPIPE, SIG_IGN);
}

void CloseSocketHandle(NativeSocket fd) noexcept {
    ::close(fd);
}

void SetNonBlocking(NativeSocket fd, bool non_blocking) noexcept {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        ::fcntl(fd, F_SETFL, non_blocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
    }
}

void ConfigureClientSocket(NativeSocket fd) noexcept {
    int nodelay = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    SetNonBlocking(fd, false);
}
#endif

enum class PollResult { kReady, kWakeup, kTimeout, kError };

PollResult PollReadable(NativeSocket fd, NativeSocket wake_fd, int timeout_ms) noexcept {
#ifdef _WIN32
    WSAPOLLFD pfds[2]{};
    pfds[0].fd = static_cast<SOCKET>(fd);
    pfds[0].events = POLLRDNORM;
    pfds[1].fd = static_cast<SOCKET>(wake_fd);
    pfds[1].events = POLLRDNORM;

    const int rc = ::WSAPoll(pfds, 2, timeout_ms);
    if (rc == 0) {
        return PollResult::kTimeout;
    }
    if (rc < 0) {
        return PollResult::kError;
    }
    if (pfds[1].revents != 0) {
        return PollResult::kWakeup;
    }
    if (pfds[0].revents != 0) {
        return PollResult::kReady;
    }
    return PollResult::kError;
#else
    struct pollfd pfds[2]{};
    pfds[0].fd = fd;
    pfds[0].events = POLLIN;
    pfds[1].fd = wake_fd;
    pfds[1].events = POLLIN;

    while (true) {
        const int rc = ::poll(pfds, 2, timeout_ms);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return PollResult::kError;
        }
        if (rc == 0) {
            return PollResult::kTimeout;
        }
        if (pfds[1].revents != 0) {
            return PollResult::kWakeup;
        }
        if (pfds[0].revents != 0) {
            return PollResult::kReady;
        }
        return PollResult::kError;
    }
#endif
}

inline char ToLowerChar(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

std::string ToLowerAscii(std::string_view input) {
    std::string out(input.size(), '\0');
    for (size_t i = 0; i < input.size(); ++i) {
        out[i] = ToLowerChar(input[i]);
    }
    return out;
}

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (ToLowerChar(a[i]) != ToLowerChar(b[i])) {
            return false;
        }
    }
    return true;
}

std::string_view TrimAscii(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
        sv.remove_suffix(1);
    }
    return sv;
}

// Matches a comma-separated RFC 9110 header token list (case-insensitive).
bool HasHeaderTokenIgnoreCase(std::string_view header_val, std::string_view token) noexcept {
    size_t pos = 0;
    while (pos <= header_val.size()) {
        const size_t comma = header_val.find(',', pos);
        const std::string_view part = (comma == std::string_view::npos)
                                          ? header_val.substr(pos)
                                          : header_val.substr(pos, comma - pos);
        if (EqualsIgnoreCaseAscii(TrimAscii(part), token)) {
            return true;
        }
        if (comma == std::string_view::npos) {
            break;
        }
        pos = comma + 1;
    }
    return false;
}

inline int HexDigitValue(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

void AppendUtf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7FU) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFU) {
        out.push_back(static_cast<char>(0xC0U | (cp >> 6)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0xFFFFU) {
        out.push_back(static_cast<char>(0xE0U | (cp >> 12)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0x10FFFFU) {
        out.push_back(static_cast<char>(0xF0U | (cp >> 18)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else {
        throw std::runtime_error("invalid unicode code point");
    }
}

class JsonParser {
public:
    explicit JsonParser(std::string_view input) : input_(input) {}

    PutRequest ParsePut() {
        SkipWhitespace();
        Expect('{');
        SkipWhitespace();

        PutRequest req;
        if (Peek() == '}') {
            ++pos_;
            SkipWhitespace();
            EnsureEnd();
            return req;
        }

        std::string field_buf;
        while (true) {
            SkipWhitespace();
            const std::string_view field = ParseStringViewOrCopy(field_buf);
            SkipWhitespace();
            Expect(':');
            SkipWhitespace();

            if (field == "key") {
                if (Peek() == 'n') {
                    ParseNull();
                    req.key.clear();
                } else {
                    ParseStringInto(req.key);
                }
            } else if (field == "value") {
                if (Peek() == 'n') {
                    ParseNull();
                    req.value.clear();
                } else {
                    ParseStringInto(req.value);
                }
            } else {
                SkipValue(0);
            }

            SkipWhitespace();
            if (Peek() == ',') {
                ++pos_;
                continue;
            }
            if (Peek() == '}') {
                ++pos_;
                break;
            }
            throw std::runtime_error("expected ',' or '}' in JSON object");
        }

        SkipWhitespace();
        EnsureEnd();
        return req;
    }

private:
    static constexpr int kMaxDepth = 64;

    char Peek() const {
        if (pos_ >= input_.size()) {
            throw std::runtime_error("unexpected end of JSON input");
        }
        return input_[pos_];
    }

    void Expect(char ch) {
        if (Peek() != ch) {
            throw std::runtime_error(std::string("expected '") + ch + "' in JSON");
        }
        ++pos_;
    }

    void SkipWhitespace() noexcept {
        while (pos_ < input_.size()) {
            const char c = input_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    void EnsureEnd() const {
        if (pos_ != input_.size()) {
            throw std::runtime_error("unexpected trailing data in JSON");
        }
    }

    uint16_t ParseHex4() {
        if (pos_ + 4 > input_.size()) {
            throw std::runtime_error("truncated unicode escape in JSON string");
        }
        uint16_t value = 0;
        for (int i = 0; i < 4; ++i) {
            const int d = HexDigitValue(input_[pos_++]);
            if (d < 0) {
                throw std::runtime_error("invalid hex digit in JSON unicode escape");
            }
            value = static_cast<uint16_t>((value << 4) | d);
        }
        return value;
    }

    std::string_view ParseStringViewOrCopy(std::string& scratch) {
        Expect('"');
        const size_t start = pos_;
        while (pos_ < input_.size()) {
            const unsigned char c = static_cast<unsigned char>(input_[pos_]);
            if (c == '"') {
                const std::string_view result = input_.substr(start, pos_ - start);
                ++pos_;
                return result;
            }
            if (c < 0x20U) {
                throw std::runtime_error("unescaped control character in JSON string");
            }
            if (c == '\\') {
                scratch.assign(input_.data() + start, pos_ - start);
                ParseStringEscapedTail(scratch);
                return scratch;
            }
            ++pos_;
        }
        throw std::runtime_error("unterminated JSON string");
    }

    void ParseStringInto(std::string& out) {
        Expect('"');
        out.clear();
        const size_t start = pos_;
        while (pos_ < input_.size()) {
            const unsigned char c = static_cast<unsigned char>(input_[pos_]);
            if (c == '"') {
                out.assign(input_.data() + start, pos_ - start);
                ++pos_;
                return;
            }
            if (c < 0x20U) {
                throw std::runtime_error("unescaped control character in JSON string");
            }
            if (c == '\\') {
                out.assign(input_.data() + start, pos_ - start);
                ParseStringEscapedTail(out);
                return;
            }
            ++pos_;
        }
        throw std::runtime_error("unterminated JSON string");
    }

    void ParseStringEscapedTail(std::string& out) {
        while (pos_ < input_.size()) {
            const size_t chunk_start = pos_;
            while (pos_ < input_.size()) {
                const unsigned char c = static_cast<unsigned char>(input_[pos_]);
                if (c == '"' || c == '\\' || c < 0x20U) {
                    break;
                }
                ++pos_;
            }
            if (pos_ > chunk_start) {
                out.append(input_.data() + chunk_start, pos_ - chunk_start);
            }
            if (pos_ >= input_.size()) {
                break;
            }
            const char c = input_[pos_++];
            if (c == '"') {
                return;
            }
            if (static_cast<unsigned char>(c) < 0x20U) {
                throw std::runtime_error("unescaped control character in JSON string");
            }
            if (pos_ >= input_.size()) {
                throw std::runtime_error("unterminated escape sequence in JSON string");
            }
            const char esc = input_[pos_++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = ParseHex4();
                    if (cp >= 0xD800U && cp <= 0xDBFFU) {
                        if (pos_ + 2 <= input_.size() &&
                            input_[pos_] == '\\' && input_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            const uint16_t low = ParseHex4();
                            if (low < 0xDC00U || low > 0xDFFFU) {
                                throw std::runtime_error("invalid UTF-16 low surrogate in JSON");
                            }
                            cp = 0x10000U + (((cp - 0xD800U) << 10) | (low - 0xDC00U));
                        } else {
                            throw std::runtime_error("unpaired UTF-16 high surrogate in JSON");
                        }
                    } else if (cp >= 0xDC00U && cp <= 0xDFFFU) {
                        throw std::runtime_error("unpaired UTF-16 low surrogate in JSON");
                    }
                    AppendUtf8(out, cp);
                    break;
                }
                default:
                    throw std::runtime_error("invalid escape sequence in JSON string");
            }
        }
        throw std::runtime_error("unterminated JSON string");
    }

    void SkipString() {
        std::string scratch;
        (void)ParseStringViewOrCopy(scratch);
    }

    void ParseNull() {
        if (input_.substr(pos_, 4) != "null") {
            throw std::runtime_error("invalid JSON literal");
        }
        pos_ += 4;
    }

    void SkipValue(int depth) {
        if (depth > kMaxDepth) {
            throw std::runtime_error("JSON nesting depth exceeded");
        }
        SkipWhitespace();
        const char c = Peek();
        if (c == '"') {
            SkipString();
        } else if (c == '{') {
            ++pos_;
            SkipWhitespace();
            if (Peek() == '}') {
                ++pos_;
                return;
            }
            while (true) {
                SkipWhitespace();
                SkipString();
                SkipWhitespace();
                Expect(':');
                SkipValue(depth + 1);
                SkipWhitespace();
                if (Peek() == ',') {
                    ++pos_;
                    continue;
                }
                Expect('}');
                return;
            }
        } else if (c == '[') {
            ++pos_;
            SkipWhitespace();
            if (Peek() == ']') {
                ++pos_;
                return;
            }
            while (true) {
                SkipValue(depth + 1);
                SkipWhitespace();
                if (Peek() == ',') {
                    ++pos_;
                    continue;
                }
                Expect(']');
                return;
            }
        } else if (c == 't') {
            if (input_.substr(pos_, 4) != "true") {
                throw std::runtime_error("invalid JSON literal");
            }
            pos_ += 4;
        } else if (c == 'f') {
            if (input_.substr(pos_, 5) != "false") {
                throw std::runtime_error("invalid JSON literal");
            }
            pos_ += 5;
        } else if (c == 'n') {
            ParseNull();
        } else if (c == '-' || (c >= '0' && c <= '9')) {
            SkipNumber();
        } else {
            throw std::runtime_error("unexpected character in JSON value");
        }
    }

    void SkipNumber() {
        if (pos_ < input_.size() && input_[pos_] == '-') {
            ++pos_;
        }
        if (pos_ >= input_.size()) {
            throw std::runtime_error("invalid JSON number");
        }
        if (input_[pos_] == '0') {
            ++pos_;
        } else if (input_[pos_] >= '1' && input_[pos_] <= '9') {
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
                ++pos_;
            }
        } else {
            throw std::runtime_error("invalid JSON number");
        }
        if (pos_ < input_.size() && input_[pos_] == '.') {
            ++pos_;
            if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
                throw std::runtime_error("invalid JSON fraction");
            }
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
                ++pos_;
            }
        }
        if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-')) {
                ++pos_;
            }
            if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
                throw std::runtime_error("invalid JSON exponent");
            }
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
                ++pos_;
            }
        }
    }

    std::string_view input_;
    size_t pos_ = 0;
};

const char* StatusReason(int status) noexcept {
    switch (status) {
        case 200: return "OK";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 413: return "Payload Too Large";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
        default: return "Error";
    }
}

bool SendAll(NativeSocket fd, const char* data, size_t len) noexcept {
    size_t sent_total = 0;
    while (sent_total < len) {
#ifdef _WIN32
        const int chunk = static_cast<int>(
            std::min<size_t>(len - sent_total, static_cast<size_t>(std::numeric_limits<int>::max())));
        const int n = ::send(static_cast<SOCKET>(fd), data + sent_total, chunk, 0);
        if (n <= 0) {
            return false;
        }
        sent_total += static_cast<size_t>(n);
#else
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags = MSG_NOSIGNAL;
#endif
        const ssize_t n = ::send(fd, data + sent_total, len - sent_total, flags);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        sent_total += static_cast<size_t>(n);
#endif
    }
    return true;
}

bool RecvWithPoll(
    NativeSocket fd,
    NativeSocket wake_fd,
    char* buf,
    size_t len,
    size_t& bytes_read) noexcept {
    const PollResult pr = PollReadable(fd, wake_fd, kIdleTimeoutMs);
    if (pr != PollResult::kReady) {
        bytes_read = 0;
        return false;
    }
#ifdef _WIN32
    const int chunk = static_cast<int>(
        std::min<size_t>(len, static_cast<size_t>(std::numeric_limits<int>::max())));
    const int n = ::recv(static_cast<SOCKET>(fd), buf, chunk, 0);
    if (n > 0) {
        bytes_read = static_cast<size_t>(n);
        return true;
    }
    bytes_read = 0;
    return false;
#else
    while (true) {
        const ssize_t n = ::recv(fd, buf, len, 0);
        if (n > 0) {
            bytes_read = static_cast<size_t>(n);
            return true;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        bytes_read = 0;
        return false;
    }
#endif
}

bool SendResponse(
    NativeSocket fd,
    const HttpResponse& resp,
    bool keep_alive,
    std::string& out_buf) noexcept {
    out_buf.clear();
    out_buf.reserve(128 + resp.content_type.size() + resp.body.size());

    out_buf.append("HTTP/1.1 ");
    char num_buf[32];
    auto [p1, ec1] = std::to_chars(num_buf, num_buf + sizeof(num_buf), resp.status);
    (void)ec1;
    out_buf.append(num_buf, static_cast<size_t>(p1 - num_buf));
    out_buf.push_back(' ');
    out_buf.append(StatusReason(resp.status));
    out_buf.append("\r\nContent-Type: ");
    out_buf.append(resp.content_type);
    out_buf.append("\r\nContent-Length: ");
    auto [p2, ec2] = std::to_chars(num_buf, num_buf + sizeof(num_buf), resp.body.size());
    (void)ec2;
    out_buf.append(num_buf, static_cast<size_t>(p2 - num_buf));
    out_buf.append(keep_alive ? "\r\nConnection: keep-alive\r\n\r\n" : "\r\nConnection: close\r\n\r\n");
    out_buf.append(resp.body);

    return SendAll(fd, out_buf.data(), out_buf.size());
}

// Explicit Finite State Machine for HTTP/1.1 chunked transfer-encoding decoding.
enum class ChunkedState : uint8_t {
    kReadSizeLine,
    kReadChunkData,
    kReadTrailers,
    kDone,
    kError,
};

bool ReadChunkedBody(
    NativeSocket fd,
    NativeSocket wake_fd,
    std::string& buffer,
    std::string& out_body) {
    out_body.clear();
    char temp[4096];

    auto recv_more = [&]() -> bool {
        size_t n = 0;
        if (!RecvWithPoll(fd, wake_fd, temp, sizeof(temp), n)) {
            return false;
        }
        buffer.append(temp, n);
        return true;
    };

    ChunkedState state = ChunkedState::kReadSizeLine;
    size_t chunk_size = 0;
    size_t trailer_bytes = 0;

    while (state != ChunkedState::kDone && state != ChunkedState::kError) {
        switch (state) {
            case ChunkedState::kReadSizeLine: {
                size_t crlf = buffer.find("\r\n");
                while (crlf == std::string::npos) {
                    if (buffer.size() > 1024 || !recv_more()) {
                        state = ChunkedState::kError;
                        break;
                    }
                    crlf = buffer.find("\r\n");
                }
                if (state == ChunkedState::kError || crlf > 1024) {
                    state = ChunkedState::kError;
                    break;
                }
                std::string_view size_line(buffer.data(), crlf);
                const size_t semi = size_line.find(';');
                if (semi != std::string_view::npos) {
                    size_line = size_line.substr(0, semi);
                }
                size_line = TrimAscii(size_line);

                chunk_size = 0;
                const auto [ptr, ec] = std::from_chars(
                    size_line.data(), size_line.data() + size_line.size(), chunk_size, 16);
                if (ec != std::errc{} || ptr != size_line.data() + size_line.size()) {
                    state = ChunkedState::kError;
                    break;
                }
                buffer.erase(0, crlf + 2);
                if (chunk_size == 0) {
                    state = ChunkedState::kReadTrailers;
                } else if (chunk_size > kMaxBodyBytes || out_body.size() > kMaxBodyBytes - chunk_size) {
                    state = ChunkedState::kError;
                } else {
                    state = ChunkedState::kReadChunkData;
                }
                break;
            }
            case ChunkedState::kReadChunkData: {
                const size_t needed = chunk_size + 2;
                while (buffer.size() < needed) {
                    if (!recv_more()) {
                        state = ChunkedState::kError;
                        break;
                    }
                }
                if (state == ChunkedState::kError) {
                    break;
                }
                if (buffer[chunk_size] != '\r' || buffer[chunk_size + 1] != '\n') {
                    state = ChunkedState::kError;
                    break;
                }
                out_body.append(buffer.data(), chunk_size);
                buffer.erase(0, needed);
                state = ChunkedState::kReadSizeLine;
                break;
            }
            case ChunkedState::kReadTrailers: {
                size_t line_end = buffer.find("\r\n");
                while (line_end == std::string::npos) {
                    if (trailer_bytes + buffer.size() > kMaxHeaderBytes || !recv_more()) {
                        state = ChunkedState::kError;
                        break;
                    }
                    line_end = buffer.find("\r\n");
                }
                if (state == ChunkedState::kError) {
                    break;
                }
                if (line_end == 0) {
                    buffer.erase(0, 2);
                    state = ChunkedState::kDone;
                    break;
                }
                trailer_bytes += line_end + 2;
                if (trailer_bytes > kMaxHeaderBytes) {
                    state = ChunkedState::kError;
                    break;
                }
                buffer.erase(0, line_end + 2);
                break;
            }
            case ChunkedState::kDone:
            case ChunkedState::kError:
                break;
        }
    }
    return state == ChunkedState::kDone;
}

// Explicit Finite State Machine for HTTP/1.1 connection handling.
enum class ConnState : uint8_t {
    kReadHeaders,
    kParseHeaders,
    kSendContinue,
    kReadFixedBody,
    kReadChunkedBody,
    kDispatch,
    kWriteResponse,
    kClose,
};

}  // namespace

PutRequest ParsePutRequest(std::string_view json) {
    JsonParser parser(json);
    return parser.ParsePut();
}

std::string UrlDecode(std::string_view encoded) {
    const size_t first_special = encoded.find_first_of("+%");
    if (first_special == std::string_view::npos) {
        return std::string(encoded);
    }
    std::string out;
    out.reserve(encoded.size());
    out.append(encoded.data(), first_special);
    for (size_t i = first_special; i < encoded.size(); ++i) {
        if (encoded[i] == '+') {
            out.push_back(' ');
        } else if (encoded[i] == '%' && i + 2 < encoded.size()) {
            const int hi = HexDigitValue(encoded[i + 1]);
            const int lo = HexDigitValue(encoded[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
            } else {
                out.push_back(encoded[i]);
            }
        } else {
            out.push_back(encoded[i]);
        }
    }
    return out;
}

std::optional<std::string> HttpRequest::QueryParam(std::string_view name) const {
    size_t start = 0;
    while (start <= query.size()) {
        const size_t amp = query.find('&', start);
        const std::string_view pair = (amp == std::string::npos)
                                          ? std::string_view(query).substr(start)
                                          : std::string_view(query).substr(start, amp - start);
        if (!pair.empty()) {
            const size_t eq = pair.find('=');
            const std::string_view raw_key =
                (eq == std::string_view::npos) ? pair : pair.substr(0, eq);
            const bool matched = (raw_key.find_first_of("+%") == std::string_view::npos)
                                     ? (raw_key == name)
                                     : (UrlDecode(raw_key) == name);
            if (matched) {
                if (eq == std::string_view::npos) {
                    return std::string{};
                }
                return UrlDecode(pair.substr(eq + 1));
            }
        }
        if (amp == std::string::npos) {
            break;
        }
        start = amp + 1;
    }
    return std::nullopt;
}

void HttpServer::InitWakeChannel() {
    if (wake_read_fd_.load(std::memory_order_acquire) != kInvalidSocket) {
        return;
    }
#ifdef _WIN32
    SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) {
        throw std::runtime_error("wake socket() failed");
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(listener, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listener, 1) != 0) {
        ::closesocket(listener);
        throw std::runtime_error("wake bind/listen failed");
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::closesocket(listener);
        throw std::runtime_error("wake getsockname failed");
    }
    SOCKET writer = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (writer == INVALID_SOCKET ||
        ::connect(writer, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (writer != INVALID_SOCKET) {
            ::closesocket(writer);
        }
        ::closesocket(listener);
        throw std::runtime_error("wake connect failed");
    }
    SOCKET reader = ::accept(listener, nullptr, nullptr);
    ::closesocket(listener);
    if (reader == INVALID_SOCKET) {
        ::closesocket(writer);
        throw std::runtime_error("wake accept failed");
    }
    int nodelay = 1;
    ::setsockopt(writer, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    SetNonBlocking(static_cast<SocketHandle>(reader), true);
    SetNonBlocking(static_cast<SocketHandle>(writer), true);
    wake_read_fd_.store(static_cast<SocketHandle>(reader), std::memory_order_release);
    wake_write_fd_.store(static_cast<SocketHandle>(writer), std::memory_order_release);
#else
    int fds[2] = {-1, -1};
#if defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    if (::pipe2(fds, O_NONBLOCK | O_CLOEXEC) != 0) {
        throw std::runtime_error("pipe2() failed");
    }
#else
    if (::pipe(fds) != 0) {
        throw std::runtime_error("pipe() failed");
    }
    for (int fd : fds) {
        SetNonBlocking(fd, true);
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
#endif
    wake_read_fd_.store(fds[0], std::memory_order_release);
    wake_write_fd_.store(fds[1], std::memory_order_release);
#endif
}

void HttpServer::DrainWakeChannel() noexcept {
    const SocketHandle rfd = wake_read_fd_.load(std::memory_order_acquire);
    if (rfd == kInvalidSocket) {
        return;
    }
    char drain[64];
#ifdef _WIN32
    while (::recv(static_cast<SOCKET>(rfd), drain, sizeof(drain), 0) > 0) {
    }
#else
    while (::read(rfd, drain, sizeof(drain)) > 0) {
    }
#endif
}

void HttpServer::SignalWakeChannel() noexcept {
    const SocketHandle wfd = wake_write_fd_.load(std::memory_order_acquire);
    if (wfd == kInvalidSocket) {
        return;
    }
    const char byte = 1;
#ifdef _WIN32
    (void)::send(static_cast<SOCKET>(wfd), &byte, 1, 0);
#else
    // POSIX write() on a non-blocking pipe2 fd is async-signal-safe.
    const ssize_t ignored = ::write(wfd, &byte, 1);
    (void)ignored;
#endif
}

void HttpServer::CloseWakeChannel() noexcept {
    const SocketHandle wfd = wake_write_fd_.exchange(kInvalidSocket, std::memory_order_acq_rel);
    if (wfd != kInvalidSocket) {
        CloseSocketHandle(wfd);
    }
    const SocketHandle rfd = wake_read_fd_.exchange(kInvalidSocket, std::memory_order_acq_rel);
    if (rfd != kInvalidSocket) {
        CloseSocketHandle(rfd);
    }
}

HttpServer::HttpServer() {
    EnsureSocketsInitialized();
    InitWakeChannel();
}

HttpServer::~HttpServer() noexcept {
    Stop();
    const SocketHandle lfd = listen_fd_.exchange(kInvalidSocket, std::memory_order_acq_rel);
    if (lfd != kInvalidSocket) {
        CloseSocketHandle(lfd);
    }
    CloseWakeChannel();
}

void HttpServer::Handle(std::string method, std::string path, Handler handler) {
    routes_.push_back(Route{std::move(method), std::move(path), std::move(handler)});
}

uint16_t HttpServer::Bind(const std::string& host, uint16_t port) {
    InitWakeChannel();
    DrainWakeChannel();

    const SocketHandle fd =
#ifdef _WIN32
        static_cast<SocketHandle>(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (fd == static_cast<SocketHandle>(INVALID_SOCKET)) {
        throw std::runtime_error("socket() failed");
    }
#else
        ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        throw std::runtime_error("socket() failed");
    }
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif

    int reuse = 1;
    ::setsockopt(
#ifdef _WIN32
        static_cast<SOCKET>(fd),
#else
        fd,
#endif
        SOL_SOCKET,
        SO_REUSEADDR,
        reinterpret_cast<const char*>(&reuse),
        sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (host.empty() || host == "0.0.0.0") {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        CloseSocketHandle(fd);
        throw std::runtime_error("invalid bind host: " + host);
    }

    if (::bind(
#ifdef _WIN32
            static_cast<SOCKET>(fd),
#else
            fd,
#endif
            reinterpret_cast<const sockaddr*>(&addr),
            sizeof(addr)) != 0) {
        CloseSocketHandle(fd);
        throw std::runtime_error("bind() failed on port " + std::to_string(port));
    }

    if (::listen(
#ifdef _WIN32
            static_cast<SOCKET>(fd),
#else
            fd,
#endif
            SOMAXCONN) != 0) {
        CloseSocketHandle(fd);
        throw std::runtime_error("listen() failed");
    }

    sockaddr_in bound{};
    socklen_t bound_len = sizeof(bound);
    if (::getsockname(
#ifdef _WIN32
            static_cast<SOCKET>(fd),
#else
            fd,
#endif
            reinterpret_cast<sockaddr*>(&bound),
            &bound_len) != 0) {
        CloseSocketHandle(fd);
        throw std::runtime_error("getsockname() failed");
    }

    SetNonBlocking(fd, true);
    const SocketHandle prev_fd = listen_fd_.exchange(fd, std::memory_order_acq_rel);
    if (prev_fd != kInvalidSocket) {
        CloseSocketHandle(prev_fd);
    }

    // Lock-free atomic state transition: kIdle/kStopped/kBound -> kBound.
    ServerState expected = state_.load(std::memory_order_acquire);
    while (expected == ServerState::kIdle ||
           expected == ServerState::kStopped ||
           expected == ServerState::kBound) {
        if (state_.compare_exchange_weak(
                expected, ServerState::kBound, std::memory_order_acq_rel)) {
            break;
        }
    }
    return ntohs(bound.sin_port);
}

void HttpServer::Serve() {
    ServerState expected = ServerState::kBound;
    if (!state_.compare_exchange_strong(
            expected, ServerState::kServing, std::memory_order_acq_rel)) {
        if (expected == ServerState::kStopping || expected == ServerState::kStopped) {
            const SocketHandle lfd = listen_fd_.exchange(kInvalidSocket, std::memory_order_acq_rel);
            if (lfd != kInvalidSocket) {
                CloseSocketHandle(lfd);
            }
            state_.store(ServerState::kStopped, std::memory_order_release);
            return;
        }
        throw std::runtime_error("HttpServer::Serve called before Bind()");
    }

    const SocketHandle lfd = listen_fd_.load(std::memory_order_acquire);
    const SocketHandle wake_rfd = wake_read_fd_.load(std::memory_order_acquire);
    if (lfd == kInvalidSocket || wake_rfd == kInvalidSocket) {
        state_.store(ServerState::kStopped, std::memory_order_release);
        throw std::runtime_error("HttpServer::Serve missing listen or wakeup descriptor");
    }

    {
        std::lock_guard<std::mutex> lock(queue_mu_);
        workers_stop_ = false;
    }

    const unsigned hw = std::thread::hardware_concurrency();
    const unsigned worker_count = std::max(8U, hw > 0 ? hw * 2U : 8U);
    workers_.reserve(worker_count);
    for (unsigned i = 0; i < worker_count; ++i) {
        workers_.emplace_back([this]() { WorkerLoop(); });
    }

    while (state_.load(std::memory_order_acquire) == ServerState::kServing) {
        const PollResult pr = PollReadable(lfd, wake_rfd, -1);
        if (pr == PollResult::kWakeup || pr == PollResult::kError) {
            break;
        }
        if (pr != PollResult::kReady) {
            continue;
        }

        // Drain all ready incoming connections on the non-blocking listening socket.
        while (state_.load(std::memory_order_acquire) == ServerState::kServing) {
            sockaddr_in client_addr{};
            socklen_t client_len = sizeof(client_addr);
#ifdef _WIN32
            const SocketHandle cfd = static_cast<SocketHandle>(::accept(
                static_cast<SOCKET>(lfd),
                reinterpret_cast<sockaddr*>(&client_addr),
                &client_len));
            if (cfd == static_cast<SocketHandle>(INVALID_SOCKET)) {
                break;
            }
#elif defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
            const SocketHandle cfd = ::accept4(
                lfd,
                reinterpret_cast<sockaddr*>(&client_addr),
                &client_len,
                SOCK_CLOEXEC);
            if (cfd < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
#else
            const SocketHandle cfd = ::accept(
                lfd,
                reinterpret_cast<sockaddr*>(&client_addr),
                &client_len);
            if (cfd < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            ::fcntl(cfd, F_SETFD, FD_CLOEXEC);
#endif
            ConfigureClientSocket(cfd);
            bool enqueued = false;
            {
                std::lock_guard<std::mutex> lock(queue_mu_);
                if (client_queue_.size() < kMaxPendingClients) {
                    client_queue_.push(cfd);
                    enqueued = true;
                }
            }
            if (enqueued) {
                queue_cv_.notify_one();
            } else {
                std::string busy_buf;
                SendResponse(
                    cfd,
                    HttpResponse{503, "text/plain; charset=utf-8", "server busy\n"},
                    false,
                    busy_buf);
                CloseSocketHandle(cfd);
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(queue_mu_);
        workers_stop_ = true;
    }
    queue_cv_.notify_all();
    for (auto& worker : workers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
    workers_.clear();

    const SocketHandle close_lfd = listen_fd_.exchange(kInvalidSocket, std::memory_order_acq_rel);
    if (close_lfd != kInvalidSocket) {
        CloseSocketHandle(close_lfd);
    }
    state_.store(ServerState::kStopped, std::memory_order_release);
}

void HttpServer::Stop() noexcept {
    // Lock-free atomic state transition (async-signal-safe).
    ServerState expected = state_.load(std::memory_order_acquire);
    while (expected != ServerState::kStopping && expected != ServerState::kStopped) {
        if (state_.compare_exchange_weak(
                expected, ServerState::kStopping, std::memory_order_acq_rel)) {
            break;
        }
    }
    SignalWakeChannel();
}

void HttpServer::WorkerLoop() {
    while (true) {
        SocketHandle client_fd = kInvalidSocket;
        {
            std::unique_lock<std::mutex> lock(queue_mu_);
            queue_cv_.wait(lock, [this]() { return !client_queue_.empty() || workers_stop_; });
            if (client_queue_.empty() && workers_stop_) {
                return;
            }
            client_fd = client_queue_.front();
            client_queue_.pop();
        }
        HandleClient(client_fd);
    }
}

void HttpServer::HandleClient(SocketHandle client_fd) {
    struct SocketGuard {
        SocketHandle fd;
        ~SocketGuard() { CloseSocketHandle(fd); }
    } guard{client_fd};

    const SocketHandle wake_rfd = wake_read_fd_.load(std::memory_order_acquire);

    std::string raw;
    raw.reserve(4096);
    std::string resp_buf;
    resp_buf.reserve(4096);
    HttpRequest req;
    HttpResponse resp;
    char buf[8192];

    ConnState state = ConnState::kReadHeaders;
    size_t header_end = std::string::npos;
    size_t body_start = 0;
    bool has_content_length = false;
    size_t content_length = 0;
    bool invalid_content_length = false;
    bool is_chunked = false;
    bool expect_continue = false;
    bool keep_alive = false;

    while (state != ConnState::kClose) {
        if (IsStopping() && state != ConnState::kWriteResponse) {
            state = ConnState::kClose;
            break;
        }

        switch (state) {
            case ConnState::kReadHeaders: {
                header_end = raw.find("\r\n\r\n");
                while (header_end == std::string::npos) {
                    if (IsStopping()) {
                        state = ConnState::kClose;
                        break;
                    }
                    size_t n = 0;
                    if (!RecvWithPoll(client_fd, wake_rfd, buf, sizeof(buf), n)) {
                        state = ConnState::kClose;
                        break;
                    }
                    const size_t prev_size = raw.size();
                    raw.append(buf, n);
                    const size_t search_from = prev_size >= 3 ? prev_size - 3 : 0;
                    header_end = raw.find("\r\n\r\n", search_from);
                    if (header_end == std::string::npos && raw.size() > kMaxHeaderBytes) {
                        resp = HttpResponse{
                            400, "text/plain; charset=utf-8", "request headers too large\n"};
                        keep_alive = false;
                        state = ConnState::kWriteResponse;
                        break;
                    }
                }
                if (state != ConnState::kReadHeaders) {
                    break;
                }
                if (header_end > kMaxHeaderBytes) {
                    resp = HttpResponse{
                        400, "text/plain; charset=utf-8", "request headers too large\n"};
                    keep_alive = false;
                    state = ConnState::kWriteResponse;
                    break;
                }
                state = ConnState::kParseHeaders;
                break;
            }

            case ConnState::kParseHeaders: {
                const std::string_view header_block(raw.data(), header_end);
                const size_t first_crlf = header_block.find("\r\n");
                const std::string_view req_line =
                    (first_crlf == std::string_view::npos)
                        ? header_block
                        : header_block.substr(0, first_crlf);

                const size_t sp1 = req_line.find(' ');
                const size_t sp2 =
                    (sp1 == std::string_view::npos) ? std::string_view::npos : req_line.find(' ', sp1 + 1);
                if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
                    resp = HttpResponse{400, "text/plain; charset=utf-8", "malformed request line\n"};
                    keep_alive = false;
                    state = ConnState::kWriteResponse;
                    break;
                }

                req.method.assign(req_line.data(), sp1);
                const std::string_view target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
                const size_t qmark = target.find('?');
                if (qmark == std::string_view::npos) {
                    req.path.assign(target.data(), target.size());
                    req.query.clear();
                } else {
                    req.path.assign(target.data(), qmark);
                    req.query.assign(target.data() + qmark + 1, target.size() - qmark - 1);
                }
                req.headers.clear();
                req.body.clear();

                has_content_length = false;
                content_length = 0;
                invalid_content_length = false;
                is_chunked = false;
                expect_continue = false;
                keep_alive = false;

                if (first_crlf != std::string_view::npos) {
                    size_t pos = first_crlf + 2;
                    while (pos < header_block.size()) {
                        const size_t next = header_block.find("\r\n", pos);
                        const std::string_view line =
                            (next == std::string_view::npos)
                                ? header_block.substr(pos)
                                : header_block.substr(pos, next - pos);
                        const size_t colon = line.find(':');
                        if (colon != std::string_view::npos) {
                            const std::string_view raw_k = TrimAscii(line.substr(0, colon));
                            const std::string_view raw_v = TrimAscii(line.substr(colon + 1));

                            if (EqualsIgnoreCaseAscii(raw_k, "content-length")) {
                                size_t parsed_len = 0;
                                const auto [ptr, ec] = std::from_chars(
                                    raw_v.data(), raw_v.data() + raw_v.size(), parsed_len);
                                if (ec != std::errc{} || ptr != raw_v.data() + raw_v.size()) {
                                    invalid_content_length = true;
                                } else if (has_content_length && parsed_len != content_length) {
                                    invalid_content_length = true;
                                } else {
                                    content_length = parsed_len;
                                }
                                has_content_length = true;
                            } else if (EqualsIgnoreCaseAscii(raw_k, "connection")) {
                                if (HasHeaderTokenIgnoreCase(raw_v, "close")) {
                                    keep_alive = false;
                                } else if (HasHeaderTokenIgnoreCase(raw_v, "keep-alive")) {
                                    keep_alive = true;
                                }
                            } else if (EqualsIgnoreCaseAscii(raw_k, "transfer-encoding")) {
                                if (HasHeaderTokenIgnoreCase(raw_v, "chunked")) {
                                    is_chunked = true;
                                }
                            } else if (EqualsIgnoreCaseAscii(raw_k, "expect")) {
                                if (EqualsIgnoreCaseAscii(raw_v, "100-continue")) {
                                    expect_continue = true;
                                }
                            }
                            req.headers.emplace(ToLowerAscii(raw_k), std::string(raw_v));
                        }
                        if (next == std::string_view::npos) {
                            break;
                        }
                        pos = next + 2;
                    }
                }

                body_start = header_end + 4;
                if (!is_chunked && has_content_length) {
                    if (invalid_content_length) {
                        resp = HttpResponse{
                            400, "text/plain; charset=utf-8", "invalid Content-Length\n"};
                        keep_alive = false;
                        state = ConnState::kWriteResponse;
                        break;
                    }
                    if (content_length > kMaxBodyBytes) {
                        resp = HttpResponse{413, "text/plain; charset=utf-8", "payload too large\n"};
                        keep_alive = false;
                        state = ConnState::kWriteResponse;
                        break;
                    }
                }

                if (expect_continue) {
                    state = ConnState::kSendContinue;
                } else if (is_chunked) {
                    state = ConnState::kReadChunkedBody;
                } else if (has_content_length) {
                    state = ConnState::kReadFixedBody;
                } else {
                    if (body_start == raw.size()) {
                        raw.clear();
                    } else {
                        raw.erase(0, body_start);
                    }
                    state = ConnState::kDispatch;
                }
                break;
            }

            case ConnState::kSendContinue: {
                constexpr std::string_view kContinue = "HTTP/1.1 100 Continue\r\n\r\n";
                if (!SendAll(client_fd, kContinue.data(), kContinue.size())) {
                    state = ConnState::kClose;
                    break;
                }
                if (is_chunked) {
                    state = ConnState::kReadChunkedBody;
                } else if (has_content_length) {
                    state = ConnState::kReadFixedBody;
                } else {
                    if (body_start == raw.size()) {
                        raw.clear();
                    } else {
                        raw.erase(0, body_start);
                    }
                    state = ConnState::kDispatch;
                }
                break;
            }

            case ConnState::kReadChunkedBody: {
                raw.erase(0, body_start);
                if (!ReadChunkedBody(client_fd, wake_rfd, raw, req.body)) {
                    resp = HttpResponse{400, "text/plain; charset=utf-8", "invalid chunked body\n"};
                    keep_alive = false;
                    state = ConnState::kWriteResponse;
                    break;
                }
                state = ConnState::kDispatch;
                break;
            }

            case ConnState::kReadFixedBody: {
                const size_t available = raw.size() - body_start;
                if (available >= content_length) {
                    req.body.assign(raw.data() + body_start, content_length);
                    const size_t consumed = body_start + content_length;
                    if (consumed == raw.size()) {
                        raw.clear();
                    } else {
                        raw.erase(0, consumed);
                    }
                    state = ConnState::kDispatch;
                    break;
                }

                req.body.resize(content_length);
                if (available > 0) {
                    std::memcpy(req.body.data(), raw.data() + body_start, available);
                }
                raw.clear();
                size_t got = available;
                while (got < content_length) {
                    if (IsStopping()) {
                        state = ConnState::kClose;
                        break;
                    }
                    size_t n = 0;
                    if (!RecvWithPoll(
                            client_fd, wake_rfd, req.body.data() + got, content_length - got, n)) {
                        state = ConnState::kClose;
                        break;
                    }
                    got += n;
                }
                if (state == ConnState::kReadFixedBody) {
                    state = ConnState::kDispatch;
                }
                break;
            }

            case ConnState::kDispatch: {
                try {
                    resp = Dispatch(req);
                } catch (const std::exception& e) {
                    resp = HttpResponse{
                        500, "text/plain; charset=utf-8", std::string(e.what()) + "\n"};
                }
                state = ConnState::kWriteResponse;
                break;
            }

            case ConnState::kWriteResponse: {
                if (!SendResponse(client_fd, resp, keep_alive, resp_buf) ||
                    !keep_alive ||
                    IsStopping()) {
                    state = ConnState::kClose;
                } else {
                    state = ConnState::kReadHeaders;
                }
                break;
            }

            case ConnState::kClose:
                break;
        }
    }
}

HttpResponse HttpServer::Dispatch(const HttpRequest& req) const {
    bool path_matched = false;
    for (const auto& route : routes_) {
        if (route.path == req.path) {
            path_matched = true;
            if (route.method == req.method) {
                return route.handler(req);
            }
        }
    }
    if (path_matched) {
        return HttpResponse{405, "text/plain; charset=utf-8", "method not allowed\n"};
    }
    return HttpResponse{404, "text/plain; charset=utf-8", "404 page not found\n"};
}

}  // namespace lrdb
