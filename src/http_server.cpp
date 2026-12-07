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
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace lrdb {

namespace {

constexpr size_t kMaxHeaderBytes = 64 * 1024;
constexpr size_t kMaxBodyBytes = 64 * 1024 * 1024;

#ifdef _WIN32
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

void CloseSocketHandle(uintptr_t fd) noexcept {
    ::closesocket(static_cast<SOCKET>(fd));
}

void ConfigureClientSocket(uintptr_t fd, bool set_timeout) noexcept {
    int nodelay = 1;
    ::setsockopt(
        static_cast<SOCKET>(fd),
        IPPROTO_TCP,
        TCP_NODELAY,
        reinterpret_cast<const char*>(&nodelay),
        sizeof(nodelay));
    if (set_timeout) {
        DWORD timeout_ms = 100;
        ::setsockopt(
            static_cast<SOCKET>(fd),
            SOL_SOCKET,
            SO_RCVTIMEO,
            reinterpret_cast<const char*>(&timeout_ms),
            sizeof(timeout_ms));
    }
}
#else
void EnsureSocketsInitialized() {
    std::signal(SIGPIPE, SIG_IGN);
}

void CloseSocketHandle(int fd) noexcept {
    ::close(fd);
}

void ConfigureClientSocket(int fd, bool set_timeout) noexcept {
    int nodelay = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    if (set_timeout) {
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 100000;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }
}
#endif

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

bool ContainsIgnoreCaseAscii(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0; i <= limit; ++i) {
        size_t j = 0;
        while (j < needle.size() && ToLowerChar(haystack[i + j]) == ToLowerChar(needle[j])) {
            ++j;
        }
        if (j == needle.size()) {
            return true;
        }
    }
    return false;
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

    // Zero-copy fast path for unescaped JSON strings; falls back to copying into scratch.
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
        default: return "Error";
    }
}

bool SendAll(
#ifdef _WIN32
    uintptr_t fd,
#else
    int fd,
#endif
    const char* data,
    size_t len) noexcept {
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

enum class RecvStatus { kOk, kTimeout, kClosed };

RecvStatus RecvSome(
#ifdef _WIN32
    uintptr_t fd,
#else
    int fd,
#endif
    char* buf,
    size_t len,
    size_t& bytes_read) noexcept {
#ifdef _WIN32
    const int chunk = static_cast<int>(
        std::min<size_t>(len, static_cast<size_t>(std::numeric_limits<int>::max())));
    const int n = ::recv(static_cast<SOCKET>(fd), buf, chunk, 0);
    if (n > 0) {
        bytes_read = static_cast<size_t>(n);
        return RecvStatus::kOk;
    }
    if (n < 0 && WSAGetLastError() == WSAETIMEDOUT) {
        bytes_read = 0;
        return RecvStatus::kTimeout;
    }
    bytes_read = 0;
    return RecvStatus::kClosed;
#else
    while (true) {
        const ssize_t n = ::recv(fd, buf, len, 0);
        if (n > 0) {
            bytes_read = static_cast<size_t>(n);
            return RecvStatus::kOk;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                bytes_read = 0;
                return RecvStatus::kTimeout;
            }
        }
        bytes_read = 0;
        return RecvStatus::kClosed;
    }
#endif
}

bool SendResponse(
#ifdef _WIN32
    uintptr_t fd,
#else
    int fd,
#endif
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

bool ReadChunkedBody(
#ifdef _WIN32
    uintptr_t fd,
#else
    int fd,
#endif
    const std::atomic<bool>& stopping,
    std::string& buffer,
    std::string& out_body) {
    out_body.clear();
    char temp[4096];

    auto recv_more = [&]() -> bool {
        while (!stopping.load(std::memory_order_relaxed)) {
            size_t n = 0;
            const RecvStatus st = RecvSome(fd, temp, sizeof(temp), n);
            if (st == RecvStatus::kOk) {
                buffer.append(temp, n);
                return true;
            }
            if (st == RecvStatus::kClosed) {
                return false;
            }
        }
        return false;
    };

    auto ensure_bytes = [&](size_t needed) -> bool {
        while (buffer.size() < needed) {
            if (!recv_more()) {
                return false;
            }
        }
        return true;
    };

    while (true) {
        size_t crlf = buffer.find("\r\n");
        while (crlf == std::string::npos) {
            if (buffer.size() > 1024) {
                return false;
            }
            if (!recv_more()) {
                return false;
            }
            crlf = buffer.find("\r\n");
        }

        std::string_view size_line(buffer.data(), crlf);
        const size_t semi = size_line.find(';');
        if (semi != std::string_view::npos) {
            size_line = size_line.substr(0, semi);
        }
        size_line = TrimAscii(size_line);

        size_t chunk_size = 0;
        const auto [ptr, ec] =
            std::from_chars(size_line.data(), size_line.data() + size_line.size(), chunk_size, 16);
        if (ec != std::errc{} || ptr != size_line.data() + size_line.size()) {
            return false;
        }
        buffer.erase(0, crlf + 2);

        if (chunk_size == 0) {
            if (buffer.size() >= 2 && buffer[0] == '\r' && buffer[1] == '\n') {
                buffer.erase(0, 2);
            }
            return true;
        }
        if (chunk_size > kMaxBodyBytes || out_body.size() > kMaxBodyBytes - chunk_size) {
            return false;
        }
        if (!ensure_bytes(chunk_size + 2)) {
            return false;
        }
        if (buffer[chunk_size] != '\r' || buffer[chunk_size + 1] != '\n') {
            return false;
        }
        out_body.append(buffer.data(), chunk_size);
        buffer.erase(0, chunk_size + 2);
    }
}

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

HttpServer::HttpServer() {
    EnsureSocketsInitialized();
}

HttpServer::~HttpServer() noexcept {
    Stop();
}

void HttpServer::Handle(std::string method, std::string path, Handler handler) {
    routes_.push_back(Route{std::move(method), std::move(path), std::move(handler)});
}

uint16_t HttpServer::Bind(const std::string& host, uint16_t port) {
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

    stopping_.store(false);
    listen_fd_.store(fd);
    return ntohs(bound.sin_port);
}

void HttpServer::Serve() {
    if (listen_fd_.load() == kInvalidSocket) {
        if (stopping_.load()) {
            return;
        }
        throw std::runtime_error("HttpServer::Serve called before Bind()");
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

    while (!stopping_.load()) {
        const SocketHandle lfd = listen_fd_.load();
        if (lfd == kInvalidSocket) {
            break;
        }
        sockaddr_in client_addr{};
        socklen_t client_len = sizeof(client_addr);
        const SocketHandle cfd =
#ifdef _WIN32
            static_cast<SocketHandle>(::accept(
                static_cast<SOCKET>(lfd),
                reinterpret_cast<sockaddr*>(&client_addr),
                &client_len));
        if (cfd == static_cast<SocketHandle>(INVALID_SOCKET)) {
            if (stopping_.load()) {
                break;
            }
            continue;
        }
#else
            ::accept(lfd, reinterpret_cast<sockaddr*>(&client_addr), &client_len);
        if (cfd < 0) {
            if (stopping_.load() || errno == EBADF || errno == EINVAL) {
                break;
            }
            continue;
        }
#endif
        ConfigureClientSocket(cfd, true);
        {
            std::lock_guard<std::mutex> lock(queue_mu_);
            client_queue_.push(cfd);
        }
        queue_cv_.notify_one();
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
}

void HttpServer::Stop() {
    stopping_.store(true);
    const SocketHandle fd = listen_fd_.exchange(kInvalidSocket);
    if (fd != kInvalidSocket) {
#ifdef _WIN32
        ::shutdown(static_cast<SOCKET>(fd), SD_BOTH);
#else
        ::shutdown(fd, SHUT_RDWR);
#endif
        CloseSocketHandle(fd);
    }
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

    std::string raw;
    raw.reserve(4096);
    std::string resp_buf;
    resp_buf.reserve(4096);
    HttpRequest req;
    char buf[8192];

    // Up to 30 seconds idle timeout on keep-alive connections (300 * 100ms).
    constexpr int kMaxIdleTimeouts = 300;

    while (!stopping_.load(std::memory_order_relaxed)) {
        size_t header_end = raw.find("\r\n\r\n");
        int idle_timeouts = 0;

        while (header_end == std::string::npos) {
            if (stopping_.load(std::memory_order_relaxed)) {
                return;
            }
            size_t n = 0;
            const RecvStatus st = RecvSome(client_fd, buf, sizeof(buf), n);
            if (st == RecvStatus::kClosed) {
                return;
            }
            if (st == RecvStatus::kTimeout) {
                if (++idle_timeouts >= kMaxIdleTimeouts) {
                    return;
                }
                continue;
            }
            idle_timeouts = 0;
            const size_t prev_size = raw.size();
            raw.append(buf, n);
            const size_t search_from = prev_size >= 3 ? prev_size - 3 : 0;
            header_end = raw.find("\r\n\r\n", search_from);
            if (header_end == std::string::npos && raw.size() > kMaxHeaderBytes) {
                SendResponse(
                    client_fd,
                    HttpResponse{400, "text/plain; charset=utf-8", "request headers too large\n"},
                    false,
                    resp_buf);
                return;
            }
        }

        const std::string_view header_block(raw.data(), header_end);
        const size_t first_crlf = header_block.find("\r\n");
        const std::string_view req_line =
            (first_crlf == std::string_view::npos) ? header_block : header_block.substr(0, first_crlf);

        const size_t sp1 = req_line.find(' ');
        const size_t sp2 = (sp1 == std::string_view::npos) ? std::string_view::npos : req_line.find(' ', sp1 + 1);
        if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
            SendResponse(
                client_fd,
                HttpResponse{400, "text/plain; charset=utf-8", "malformed request line\n"},
                false,
                resp_buf);
            return;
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

        bool has_content_length = false;
        size_t content_length = 0;
        bool invalid_content_length = false;
        bool is_chunked = false;
        bool expect_continue = false;
        bool keep_alive = false;

        if (first_crlf != std::string_view::npos) {
            size_t pos = first_crlf + 2;
            while (pos < header_block.size()) {
                const size_t next = header_block.find("\r\n", pos);
                const std::string_view line = (next == std::string_view::npos)
                                                  ? header_block.substr(pos)
                                                  : header_block.substr(pos, next - pos);
                const size_t colon = line.find(':');
                if (colon != std::string_view::npos) {
                    const std::string_view raw_k = TrimAscii(line.substr(0, colon));
                    const std::string_view raw_v = TrimAscii(line.substr(colon + 1));

                    if (EqualsIgnoreCaseAscii(raw_k, "content-length")) {
                        has_content_length = true;
                        const auto [ptr, ec] =
                            std::from_chars(raw_v.data(), raw_v.data() + raw_v.size(), content_length);
                        if (ec != std::errc{} || ptr != raw_v.data() + raw_v.size()) {
                            invalid_content_length = true;
                        }
                    } else if (EqualsIgnoreCaseAscii(raw_k, "connection")) {
                        if (ContainsIgnoreCaseAscii(raw_v, "keep-alive") &&
                            !ContainsIgnoreCaseAscii(raw_v, "close")) {
                            keep_alive = true;
                        } else if (ContainsIgnoreCaseAscii(raw_v, "close")) {
                            keep_alive = false;
                        }
                    } else if (EqualsIgnoreCaseAscii(raw_k, "transfer-encoding")) {
                        if (ContainsIgnoreCaseAscii(raw_v, "chunked")) {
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

        if (expect_continue) {
            constexpr std::string_view kContinue = "HTTP/1.1 100 Continue\r\n\r\n";
            if (!SendAll(client_fd, kContinue.data(), kContinue.size())) {
                return;
            }
        }

        const size_t body_start = header_end + 4;
        if (is_chunked) {
            raw.erase(0, body_start);
            if (!ReadChunkedBody(client_fd, stopping_, raw, req.body)) {
                SendResponse(
                    client_fd,
                    HttpResponse{400, "text/plain; charset=utf-8", "invalid chunked body\n"},
                    false,
                    resp_buf);
                return;
            }
        } else if (has_content_length) {
            if (invalid_content_length) {
                SendResponse(
                    client_fd,
                    HttpResponse{400, "text/plain; charset=utf-8", "invalid Content-Length\n"},
                    false,
                    resp_buf);
                return;
            }
            if (content_length > kMaxBodyBytes) {
                SendResponse(
                    client_fd,
                    HttpResponse{413, "text/plain; charset=utf-8", "payload too large\n"},
                    false,
                    resp_buf);
                return;
            }
            const size_t available = raw.size() - body_start;
            if (available >= content_length) {
                req.body.assign(raw.data() + body_start, content_length);
                const size_t consumed = body_start + content_length;
                if (consumed == raw.size()) {
                    raw.clear();
                } else {
                    raw.erase(0, consumed);
                }
            } else {
                req.body.resize(content_length);
                if (available > 0) {
                    std::memcpy(req.body.data(), raw.data() + body_start, available);
                }
                raw.clear();
                size_t got = available;
                while (got < content_length) {
                    if (stopping_.load(std::memory_order_relaxed)) {
                        return;
                    }
                    size_t n = 0;
                    const RecvStatus st =
                        RecvSome(client_fd, req.body.data() + got, content_length - got, n);
                    if (st == RecvStatus::kClosed) {
                        return;
                    }
                    if (st == RecvStatus::kTimeout) {
                        continue;
                    }
                    got += n;
                }
            }
        } else {
            if (body_start == raw.size()) {
                raw.clear();
            } else {
                raw.erase(0, body_start);
            }
        }

        HttpResponse resp;
        try {
            resp = Dispatch(req);
        } catch (const std::exception& e) {
            resp = HttpResponse{500, "text/plain; charset=utf-8", std::string(e.what()) + "\n"};
        }
        if (!SendResponse(client_fd, resp, keep_alive, resp_buf)) {
            return;
        }
        if (!keep_alive) {
            return;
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
