#include "http_server.hpp"

#include <algorithm>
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
inline SOCKET AsSock(NativeSocket fd) noexcept { return static_cast<SOCKET>(fd); }
void EnsureSocketsInitialized() {
    struct Wsa {
        Wsa() { WSADATA w{}; if (WSAStartup(MAKEWORD(2, 2), &w) != 0) throw std::runtime_error("WSAStartup failed"); }
        ~Wsa() { WSACleanup(); }
    };
    static Wsa wsa;
    (void)wsa;
}
void CloseSock(NativeSocket fd) noexcept { ::closesocket(AsSock(fd)); }
void SetNonBlocking(NativeSocket fd, bool nb) noexcept { u_long m = nb ? 1UL : 0UL; ::ioctlsocket(AsSock(fd), FIONBIO, &m); }
#else
using NativeSocket = int;
inline int AsSock(NativeSocket fd) noexcept { return fd; }
void EnsureSocketsInitialized() { std::signal(SIGPIPE, SIG_IGN); }
void CloseSock(NativeSocket fd) noexcept { ::close(fd); }
void SetNonBlocking(NativeSocket fd, bool nb) noexcept {
    int f = ::fcntl(fd, F_GETFL, 0);
    if (f >= 0) ::fcntl(fd, F_SETFL, nb ? (f | O_NONBLOCK) : (f & ~O_NONBLOCK));
}
#endif

enum class PollResult { kReady, kWakeup, kTimeout, kError };

PollResult PollReadable(NativeSocket fd, NativeSocket wake_fd, int timeout_ms) noexcept {
#ifdef _WIN32
    WSAPOLLFD pfds[2]{{AsSock(fd), POLLRDNORM, 0}, {AsSock(wake_fd), POLLRDNORM, 0}};
    const int rc = ::WSAPoll(pfds, 2, timeout_ms);
#else
    struct pollfd pfds[2]{{fd, POLLIN, 0}, {wake_fd, POLLIN, 0}};
    int rc = 0;
    do { rc = ::poll(pfds, 2, timeout_ms); } while (rc < 0 && errno == EINTR);
#endif
    if (rc == 0) return PollResult::kTimeout;
    if (rc < 0) return PollResult::kError;
    if (pfds[1].revents != 0) return PollResult::kWakeup;
    return pfds[0].revents != 0 ? PollResult::kReady : PollResult::kError;
}

inline char ToLower(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; }

std::string ToLowerAscii(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = ToLower(c);
    return out;
}

bool EqIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) if (ToLower(a[i]) != ToLower(b[i])) return false;
    return true;
}

std::string_view TrimAscii(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) sv.remove_suffix(1);
    return sv;
}

bool HasHeaderToken(std::string_view val, std::string_view token) noexcept {
    for (size_t pos = 0; pos <= val.size();) {
        const size_t c = val.find(',', pos);
        if (EqIgnoreCase(TrimAscii(val.substr(pos, c == std::string_view::npos ? val.size() - pos : c - pos)), token)) {
            return true;
        }
        if (c == std::string_view::npos) break;
        pos = c + 1;
    }
    return false;
}

inline int HexVal(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

void AppendUtf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7FU) { out.push_back(static_cast<char>(cp)); return; }
    if (cp <= 0x7FFU) {
        out.append({static_cast<char>(0xC0U | (cp >> 6)), static_cast<char>(0x80U | (cp & 0x3FU))});
    } else if (cp <= 0xFFFFU) {
        out.append({static_cast<char>(0xE0U | (cp >> 12)), static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)),
                    static_cast<char>(0x80U | (cp & 0x3FU))});
    } else if (cp <= 0x10FFFFU) {
        out.append({static_cast<char>(0xF0U | (cp >> 18)), static_cast<char>(0x80U | ((cp >> 12) & 0x3FU)),
                    static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)), static_cast<char>(0x80U | (cp & 0x3FU))});
    } else {
        throw std::runtime_error("invalid unicode code point");
    }
}

class JsonParser {
public:
    explicit JsonParser(std::string_view in) : in_(in) {}

    PutRequest ParsePut() {
        SkipWs(); Expect('{'); SkipWs();
        PutRequest req;
        if (Peek() == '}') { ++pos_; SkipWs(); EnsureEnd(); return req; }
        while (true) {
            SkipWs();
            const std::string field = ParseString();
            SkipWs(); Expect(':'); SkipWs();
            if (field == "key" || field == "value") {
                std::string& dst = (field == "key") ? req.key : req.value;
                if (Peek() == 'n') { ExpectLit("null"); dst.clear(); }
                else dst = ParseString();
            } else {
                SkipValue(0);
            }
            SkipWs();
            if (Peek() == ',') { ++pos_; continue; }
            Expect('}');
            break;
        }
        SkipWs(); EnsureEnd();
        return req;
    }

private:
    char Peek() const { if (pos_ >= in_.size()) throw std::runtime_error("unexpected end of JSON"); return in_[pos_]; }
    void Expect(char ch) { if (Peek() != ch) throw std::runtime_error(std::string("expected '") + ch + "'"); ++pos_; }
    void ExpectLit(std::string_view lit) { if (in_.substr(pos_, lit.size()) != lit) throw std::runtime_error("invalid literal"); pos_ += lit.size(); }
    void EnsureEnd() const { if (pos_ != in_.size()) throw std::runtime_error("trailing JSON data"); }
    void SkipWs() noexcept {
        while (pos_ < in_.size() && (in_[pos_] == ' ' || in_[pos_] == '\t' || in_[pos_] == '\r' || in_[pos_] == '\n')) ++pos_;
    }
    uint16_t ParseHex4() {
        if (pos_ + 4 > in_.size()) throw std::runtime_error("truncated unicode escape");
        uint16_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const int d = HexVal(in_[pos_++]);
            if (d < 0) throw std::runtime_error("invalid hex digit");
            v = static_cast<uint16_t>((v << 4) | d);
        }
        return v;
    }
    std::string ParseString() {
        Expect('"');
        std::string out;
        while (pos_ < in_.size()) {
            const char c = in_[pos_++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20U) throw std::runtime_error("unescaped control char");
            if (c != '\\') { out.push_back(c); continue; }
            if (pos_ >= in_.size()) throw std::runtime_error("unterminated escape");
            switch (in_[pos_++]) {
                case '"': out.push_back('"'); break;  case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;  case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break; case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break; case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = ParseHex4();
                    if (cp >= 0xD800U && cp <= 0xDBFFU) {
                        if (pos_ + 2 > in_.size() || in_[pos_] != '\\' || in_[pos_ + 1] != 'u') throw std::runtime_error("unpaired high surrogate");
                        pos_ += 2;
                        const uint16_t lo = ParseHex4();
                        if (lo < 0xDC00U || lo > 0xDFFFU) throw std::runtime_error("invalid low surrogate");
                        cp = 0x10000U + (((cp - 0xD800U) << 10) | (lo - 0xDC00U));
                    } else if (cp >= 0xDC00U && cp <= 0xDFFFU) {
                        throw std::runtime_error("unpaired low surrogate");
                    }
                    AppendUtf8(out, cp);
                    break;
                }
                default: throw std::runtime_error("invalid escape sequence");
            }
        }
        throw std::runtime_error("unterminated JSON string");
    }
    void SkipDigits() {
        const size_t s = pos_;
        while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') ++pos_;
        if (pos_ == s) throw std::runtime_error("invalid JSON number");
    }
    void SkipValue(int depth) {
        if (depth > 64) throw std::runtime_error("JSON nesting depth exceeded");
        SkipWs();
        const char c = Peek();
        if (c == '"') { (void)ParseString(); }
        else if (c == '{' || c == '[') {
            const char close = (c == '{') ? '}' : ']';
            ++pos_; SkipWs();
            if (Peek() == close) { ++pos_; return; }
            while (true) {
                SkipWs();
                if (c == '{') { (void)ParseString(); SkipWs(); Expect(':'); }
                SkipValue(depth + 1);
                SkipWs();
                if (Peek() == ',') { ++pos_; continue; }
                Expect(close);
                return;
            }
        } else if (c == 't') ExpectLit("true");
        else if (c == 'f') ExpectLit("false");
        else if (c == 'n') ExpectLit("null");
        else if (c == '-' || (c >= '0' && c <= '9')) {
            if (c == '-') ++pos_;
            if (Peek() == '0') ++pos_; else SkipDigits();
            if (pos_ < in_.size() && in_[pos_] == '.') { ++pos_; SkipDigits(); }
            if (pos_ < in_.size() && (in_[pos_] == 'e' || in_[pos_] == 'E')) {
                ++pos_;
                if (pos_ < in_.size() && (in_[pos_] == '+' || in_[pos_] == '-')) ++pos_;
                SkipDigits();
            }
        } else throw std::runtime_error("unexpected JSON token");
    }

    std::string_view in_;
    size_t pos_ = 0;
};

const char* StatusReason(int s) noexcept {
    switch (s) {
        case 200: return "OK"; case 400: return "Bad Request"; case 404: return "Not Found";
        case 405: return "Method Not Allowed"; case 413: return "Payload Too Large";
        case 500: return "Internal Server Error"; case 503: return "Service Unavailable";
        default: return "Error";
    }
}

bool SendAll(NativeSocket fd, const char* data, size_t len) noexcept {
    for (size_t done = 0; done < len;) {
#ifdef _WIN32
        const int n = ::send(AsSock(fd), data + done, static_cast<int>(std::min<size_t>(len - done, std::numeric_limits<int>::max())), 0);
        if (n <= 0) return false;
#else
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags = MSG_NOSIGNAL;
#endif
        const ssize_t n = ::send(fd, data + done, len - done, flags);
        if (n < 0) { if (errno == EINTR) continue; return false; }
        if (n == 0) return false;
#endif
        done += static_cast<size_t>(n);
    }
    return true;
}

bool RecvWithPoll(NativeSocket fd, NativeSocket wake_fd, char* buf, size_t len, size_t& out_n) noexcept {
    out_n = 0;
    if (PollReadable(fd, wake_fd, kIdleTimeoutMs) != PollResult::kReady) return false;
#ifdef _WIN32
    const int n = ::recv(AsSock(fd), buf, static_cast<int>(std::min<size_t>(len, std::numeric_limits<int>::max())), 0);
    if (n <= 0) return false;
    out_n = static_cast<size_t>(n);
    return true;
#else
    while (true) {
        const ssize_t n = ::recv(fd, buf, len, 0);
        if (n > 0) { out_n = static_cast<size_t>(n); return true; }
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
#endif
}

bool SendResponse(NativeSocket fd, const HttpResponse& resp, bool keep_alive, std::string& out) noexcept {
    out.clear();
    char num[32];
    auto add_num = [&](auto v) { auto [p, ec] = std::to_chars(num, num + sizeof(num), v); (void)ec; out.append(num, static_cast<size_t>(p - num)); };
    out.append("HTTP/1.1 "); add_num(resp.status); out.push_back(' '); out.append(StatusReason(resp.status));
    out.append("\r\nContent-Type: "); out.append(resp.content_type);
    out.append("\r\nContent-Length: "); add_num(resp.body.size());
    out.append(keep_alive ? "\r\nConnection: keep-alive\r\n\r\n" : "\r\nConnection: close\r\n\r\n");
    out.append(resp.body);
    return SendAll(fd, out.data(), out.size());
}

enum class ChunkedState : uint8_t { kReadSizeLine, kReadChunkData, kReadTrailers, kDone, kError };

bool ReadChunkedBody(NativeSocket fd, NativeSocket wake_fd, std::string& buf, std::string& body) {
    body.clear();
    char tmp[4096];
    auto recv_more = [&]() {
        size_t n = 0;
        if (!RecvWithPoll(fd, wake_fd, tmp, sizeof(tmp), n)) return false;
        buf.append(tmp, n);
        return true;
    };
    ChunkedState st = ChunkedState::kReadSizeLine;
    size_t chunk_size = 0, trailer_bytes = 0;
    while (st != ChunkedState::kDone && st != ChunkedState::kError) {
        if (st == ChunkedState::kReadSizeLine) {
            size_t crlf = buf.find("\r\n");
            while (crlf == std::string::npos) {
                if (buf.size() > 1024 || !recv_more()) { st = ChunkedState::kError; break; }
                crlf = buf.find("\r\n");
            }
            if (st == ChunkedState::kError || crlf > 1024) { st = ChunkedState::kError; break; }
            std::string_view line(buf.data(), crlf);
            if (const size_t semi = line.find(';'); semi != std::string_view::npos) line = line.substr(0, semi);
            line = TrimAscii(line);
            const auto [ptr, ec] = std::from_chars(line.data(), line.data() + line.size(), chunk_size, 16);
            if (ec != std::errc{} || ptr != line.data() + line.size()) { st = ChunkedState::kError; break; }
            buf.erase(0, crlf + 2);
            if (chunk_size == 0) st = ChunkedState::kReadTrailers;
            else if (chunk_size > kMaxBodyBytes || body.size() > kMaxBodyBytes - chunk_size) st = ChunkedState::kError;
            else st = ChunkedState::kReadChunkData;
        } else if (st == ChunkedState::kReadChunkData) {
            while (buf.size() < chunk_size + 2) if (!recv_more()) { st = ChunkedState::kError; break; }
            if (st == ChunkedState::kError) break;
            if (buf[chunk_size] != '\r' || buf[chunk_size + 1] != '\n') { st = ChunkedState::kError; break; }
            body.append(buf.data(), chunk_size);
            buf.erase(0, chunk_size + 2);
            st = ChunkedState::kReadSizeLine;
        } else if (st == ChunkedState::kReadTrailers) {
            size_t end = buf.find("\r\n");
            while (end == std::string::npos) {
                if (trailer_bytes + buf.size() > kMaxHeaderBytes || !recv_more()) { st = ChunkedState::kError; break; }
                end = buf.find("\r\n");
            }
            if (st == ChunkedState::kError) break;
            buf.erase(0, end + 2);
            if (end == 0) st = ChunkedState::kDone;
            else if ((trailer_bytes += end + 2) > kMaxHeaderBytes) st = ChunkedState::kError;
        }
    }
    return st == ChunkedState::kDone;
}

enum class ConnState : uint8_t {
    kReadHeaders, kParseHeaders, kSendContinue, kReadFixedBody,
    kReadChunkedBody, kDispatch, kWriteResponse, kClose
};

}  // namespace

PutRequest ParsePutRequest(std::string_view json) { return JsonParser(json).ParsePut(); }

std::string UrlDecode(std::string_view enc) {
    std::string out;
    out.reserve(enc.size());
    for (size_t i = 0; i < enc.size(); ++i) {
        if (enc[i] == '+') out.push_back(' ');
        else if (enc[i] == '%' && i + 2 < enc.size() && HexVal(enc[i + 1]) >= 0 && HexVal(enc[i + 2]) >= 0) {
            out.push_back(static_cast<char>((HexVal(enc[i + 1]) << 4) | HexVal(enc[i + 2])));
            i += 2;
        } else out.push_back(enc[i]);
    }
    return out;
}

std::optional<std::string> HttpRequest::QueryParam(std::string_view name) const {
    for (size_t s = 0; s <= query.size();) {
        const size_t amp = query.find('&', s);
        const std::string_view pair = std::string_view(query).substr(s, amp == std::string::npos ? query.size() - s : amp - s);
        if (!pair.empty()) {
            const size_t eq = pair.find('=');
            if (UrlDecode(pair.substr(0, eq)) == name) {
                return eq == std::string_view::npos ? std::string{} : UrlDecode(pair.substr(eq + 1));
            }
        }
        if (amp == std::string::npos) break;
        s = amp + 1;
    }
    return std::nullopt;
}

void HttpServer::InitWakeChannel() {
    if (wake_read_fd_.load(std::memory_order_acquire) != kInvalidSocket) return;
#ifdef _WIN32
    SOCKET lst = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (lst == INVALID_SOCKET) throw std::runtime_error("wake socket() failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    if (::bind(lst, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(lst, 1) != 0 || ::getsockname(lst, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::closesocket(lst); throw std::runtime_error("wake bind/listen failed");
    }
    SOCKET w = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (w == INVALID_SOCKET || ::connect(w, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (w != INVALID_SOCKET) ::closesocket(w);
        ::closesocket(lst); throw std::runtime_error("wake connect failed");
    }
    SOCKET r = ::accept(lst, nullptr, nullptr);
    ::closesocket(lst);
    if (r == INVALID_SOCKET) { ::closesocket(w); throw std::runtime_error("wake accept failed"); }
    int one = 1;
    ::setsockopt(w, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
    SetNonBlocking(static_cast<SocketHandle>(r), true);
    SetNonBlocking(static_cast<SocketHandle>(w), true);
    wake_read_fd_.store(static_cast<SocketHandle>(r), std::memory_order_release);
    wake_write_fd_.store(static_cast<SocketHandle>(w), std::memory_order_release);
#else
    int fds[2] = {-1, -1};
#if defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    if (::pipe2(fds, O_NONBLOCK | O_CLOEXEC) != 0) throw std::runtime_error("pipe2() failed");
#else
    if (::pipe(fds) != 0) throw std::runtime_error("pipe() failed");
    for (int fd : fds) { SetNonBlocking(fd, true); ::fcntl(fd, F_SETFD, FD_CLOEXEC); }
#endif
    wake_read_fd_.store(fds[0], std::memory_order_release);
    wake_write_fd_.store(fds[1], std::memory_order_release);
#endif
}

void HttpServer::DrainWakeChannel() noexcept {
    const SocketHandle rfd = wake_read_fd_.load(std::memory_order_acquire);
    if (rfd == kInvalidSocket) return;
    char d[64];
#ifdef _WIN32
    while (::recv(AsSock(rfd), d, sizeof(d), 0) > 0) {}
#else
    while (::read(rfd, d, sizeof(d)) > 0) {}
#endif
}

void HttpServer::SignalWakeChannel() noexcept {
    const SocketHandle wfd = wake_write_fd_.load(std::memory_order_acquire);
    if (wfd == kInvalidSocket) return;
    const char b = 1;
#ifdef _WIN32
    (void)::send(AsSock(wfd), &b, 1, 0);
#else
    const ssize_t ignored = ::write(wfd, &b, 1);
    (void)ignored;
#endif
}

void HttpServer::CloseWakeChannel() noexcept {
    if (auto w = wake_write_fd_.exchange(kInvalidSocket, std::memory_order_acq_rel); w != kInvalidSocket) CloseSock(w);
    if (auto r = wake_read_fd_.exchange(kInvalidSocket, std::memory_order_acq_rel); r != kInvalidSocket) CloseSock(r);
}

HttpServer::HttpServer() { EnsureSocketsInitialized(); InitWakeChannel(); }

HttpServer::~HttpServer() noexcept {
    Stop();
    if (auto lfd = listen_fd_.exchange(kInvalidSocket, std::memory_order_acq_rel); lfd != kInvalidSocket) CloseSock(lfd);
    CloseWakeChannel();
}

void HttpServer::Handle(std::string method, std::string path, Handler handler) {
    routes_.push_back(Route{std::move(method), std::move(path), std::move(handler)});
}

uint16_t HttpServer::Bind(const std::string& host, uint16_t port) {
    InitWakeChannel();
    DrainWakeChannel();
#ifdef _WIN32
    const SocketHandle fd = static_cast<SocketHandle>(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (fd == static_cast<SocketHandle>(INVALID_SOCKET)) throw std::runtime_error("socket() failed");
#else
    const SocketHandle fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) throw std::runtime_error("socket() failed");
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
    int reuse = 1;
    ::setsockopt(AsSock(fd), SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in addr{}, bound{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (host.empty() || host == "0.0.0.0") addr.sin_addr.s_addr = htonl(INADDR_ANY);
    else if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        CloseSock(fd); throw std::runtime_error("invalid bind host: " + host);
    }

    socklen_t blen = sizeof(bound);
    if (::bind(AsSock(fd), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(AsSock(fd), SOMAXCONN) != 0 ||
        ::getsockname(AsSock(fd), reinterpret_cast<sockaddr*>(&bound), &blen) != 0) {
        CloseSock(fd); throw std::runtime_error("bind/listen failed");
    }

    SetNonBlocking(fd, true);
    if (auto prev = listen_fd_.exchange(fd, std::memory_order_acq_rel); prev != kInvalidSocket) CloseSock(prev);

    ServerState exp = state_.load(std::memory_order_acquire);
    while (exp == ServerState::kIdle || exp == ServerState::kStopped || exp == ServerState::kBound) {
        if (state_.compare_exchange_weak(exp, ServerState::kBound, std::memory_order_acq_rel)) break;
    }
    return ntohs(bound.sin_port);
}

void HttpServer::Serve() {
    ServerState exp = ServerState::kBound;
    if (!state_.compare_exchange_strong(exp, ServerState::kServing, std::memory_order_acq_rel)) {
        if (exp == ServerState::kStopping || exp == ServerState::kStopped) {
            if (auto lfd = listen_fd_.exchange(kInvalidSocket, std::memory_order_acq_rel); lfd != kInvalidSocket) CloseSock(lfd);
            state_.store(ServerState::kStopped, std::memory_order_release);
            return;
        }
        throw std::runtime_error("HttpServer::Serve called before Bind()");
    }

    const SocketHandle lfd = listen_fd_.load(std::memory_order_acquire);
    const SocketHandle wake_rfd = wake_read_fd_.load(std::memory_order_acquire);
    if (lfd == kInvalidSocket || wake_rfd == kInvalidSocket) {
        state_.store(ServerState::kStopped, std::memory_order_release);
        throw std::runtime_error("HttpServer::Serve missing descriptors");
    }

    { std::lock_guard<std::mutex> lock(queue_mu_); workers_stop_ = false; }
    const unsigned hw = std::thread::hardware_concurrency();
    const unsigned nworkers = std::max(8U, hw > 0 ? hw * 2U : 8U);
    workers_.reserve(nworkers);
    for (unsigned i = 0; i < nworkers; ++i) workers_.emplace_back([this]() { WorkerLoop(); });

    while (state_.load(std::memory_order_acquire) == ServerState::kServing) {
        const PollResult pr = PollReadable(lfd, wake_rfd, -1);
        if (pr == PollResult::kWakeup || pr == PollResult::kError) break;
        if (pr != PollResult::kReady) continue;

        while (state_.load(std::memory_order_acquire) == ServerState::kServing) {
            sockaddr_in ca{};
            socklen_t clen = sizeof(ca);
#ifdef _WIN32
            const SocketHandle cfd = static_cast<SocketHandle>(::accept(AsSock(lfd), reinterpret_cast<sockaddr*>(&ca), &clen));
            if (cfd == static_cast<SocketHandle>(INVALID_SOCKET)) break;
#elif defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
            const SocketHandle cfd = ::accept4(lfd, reinterpret_cast<sockaddr*>(&ca), &clen, SOCK_CLOEXEC);
            if (cfd < 0) { if (errno == EINTR) continue; break; }
#else
            const SocketHandle cfd = ::accept(lfd, reinterpret_cast<sockaddr*>(&ca), &clen);
            if (cfd < 0) { if (errno == EINTR) continue; break; }
            ::fcntl(cfd, F_SETFD, FD_CLOEXEC);
#endif
            int one = 1;
            ::setsockopt(AsSock(cfd), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
            SetNonBlocking(cfd, false);

            bool enqueued = false;
            {
                std::lock_guard<std::mutex> lock(queue_mu_);
                if (client_queue_.size() < kMaxPendingClients) { client_queue_.push(cfd); enqueued = true; }
            }
            if (enqueued) queue_cv_.notify_one();
            else {
                std::string busy;
                SendResponse(cfd, {503, "text/plain; charset=utf-8", "server busy\n"}, false, busy);
                CloseSock(cfd);
            }
        }
    }

    { std::lock_guard<std::mutex> lock(queue_mu_); workers_stop_ = true; }
    queue_cv_.notify_all();
    for (auto& w : workers_) if (w.joinable()) w.join();
    workers_.clear();

    if (auto c = listen_fd_.exchange(kInvalidSocket, std::memory_order_acq_rel); c != kInvalidSocket) CloseSock(c);
    state_.store(ServerState::kStopped, std::memory_order_release);
}

void HttpServer::Stop() noexcept {
    ServerState exp = state_.load(std::memory_order_acquire);
    while (exp != ServerState::kStopping && exp != ServerState::kStopped) {
        if (state_.compare_exchange_weak(exp, ServerState::kStopping, std::memory_order_acq_rel)) break;
    }
    SignalWakeChannel();
}

void HttpServer::WorkerLoop() {
    while (true) {
        SocketHandle fd = kInvalidSocket;
        {
            std::unique_lock<std::mutex> lock(queue_mu_);
            queue_cv_.wait(lock, [this]() { return !client_queue_.empty() || workers_stop_; });
            if (client_queue_.empty() && workers_stop_) return;
            fd = client_queue_.front();
            client_queue_.pop();
        }
        HandleClient(fd);
    }
}

void HttpServer::HandleClient(SocketHandle client_fd) {
    struct Guard { SocketHandle fd; ~Guard() { CloseSock(fd); } } guard{client_fd};
    const SocketHandle wake_rfd = wake_read_fd_.load(std::memory_order_acquire);

    std::string raw, resp_buf;
    HttpRequest req;
    HttpResponse resp;
    char buf[8192];

    ConnState state = ConnState::kReadHeaders;
    size_t header_end = std::string::npos, body_start = 0, content_length = 0;
    bool has_cl = false, bad_cl = false, is_chunked = false, expect_100 = false, keep_alive = false;

    auto fail = [&](int code, const char* msg) {
        resp = {code, "text/plain; charset=utf-8", msg};
        keep_alive = false;
        state = ConnState::kWriteResponse;
    };
    auto enter_body = [&]() {
        if (is_chunked) state = ConnState::kReadChunkedBody;
        else if (has_cl) state = ConnState::kReadFixedBody;
        else { raw.erase(0, body_start); state = ConnState::kDispatch; }
    };

    while (state != ConnState::kClose) {
        if (IsStopping() && state != ConnState::kWriteResponse) break;
        switch (state) {
            case ConnState::kReadHeaders: {
                header_end = raw.find("\r\n\r\n");
                while (header_end == std::string::npos) {
                    size_t n = 0;
                    if (IsStopping() || !RecvWithPoll(client_fd, wake_rfd, buf, sizeof(buf), n)) { state = ConnState::kClose; break; }
                    const size_t prev = raw.size();
                    raw.append(buf, n);
                    header_end = raw.find("\r\n\r\n", prev >= 3 ? prev - 3 : 0);
                    if (header_end == std::string::npos && raw.size() > kMaxHeaderBytes) { fail(400, "headers too large\n"); break; }
                }
                if (state != ConnState::kReadHeaders) break;
                if (header_end > kMaxHeaderBytes) { fail(400, "headers too large\n"); break; }
                state = ConnState::kParseHeaders;
                break;
            }
            case ConnState::kParseHeaders: {
                const std::string_view hdrs(raw.data(), header_end);
                const size_t crlf = hdrs.find("\r\n");
                const std::string_view rl = (crlf == std::string_view::npos) ? hdrs : hdrs.substr(0, crlf);
                const size_t sp1 = rl.find(' '), sp2 = (sp1 == std::string_view::npos) ? std::string_view::npos : rl.find(' ', sp1 + 1);
                if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) { fail(400, "malformed request line\n"); break; }
                req.method.assign(rl.data(), sp1);
                const std::string_view tgt = rl.substr(sp1 + 1, sp2 - sp1 - 1);
                const size_t qm = tgt.find('?');
                req.path.assign(tgt.data(), qm == std::string_view::npos ? tgt.size() : qm);
                req.query = (qm == std::string_view::npos) ? std::string{} : std::string(tgt.substr(qm + 1));
                req.headers.clear(); req.body.clear();
                has_cl = bad_cl = is_chunked = expect_100 = keep_alive = false;
                content_length = 0;

                if (crlf != std::string_view::npos) {
                    for (size_t pos = crlf + 2; pos < hdrs.size();) {
                        const size_t nxt = hdrs.find("\r\n", pos);
                        const std::string_view line = hdrs.substr(pos, nxt == std::string_view::npos ? hdrs.size() - pos : nxt - pos);
                        if (const size_t col = line.find(':'); col != std::string_view::npos) {
                            const std::string_view k = TrimAscii(line.substr(0, col)), v = TrimAscii(line.substr(col + 1));
                            if (EqIgnoreCase(k, "content-length")) {
                                size_t parsed = 0;
                                const auto [p, ec] = std::from_chars(v.data(), v.data() + v.size(), parsed);
                                if (ec != std::errc{} || p != v.data() + v.size() || (has_cl && parsed != content_length)) bad_cl = true;
                                else content_length = parsed;
                                has_cl = true;
                            } else if (EqIgnoreCase(k, "connection")) {
                                if (HasHeaderToken(v, "close")) keep_alive = false;
                                else if (HasHeaderToken(v, "keep-alive")) keep_alive = true;
                            } else if (EqIgnoreCase(k, "transfer-encoding") && HasHeaderToken(v, "chunked")) {
                                is_chunked = true;
                            } else if (EqIgnoreCase(k, "expect") && EqIgnoreCase(v, "100-continue")) {
                                expect_100 = true;
                            }
                            req.headers.emplace(ToLowerAscii(k), std::string(v));
                        }
                        if (nxt == std::string_view::npos) break;
                        pos = nxt + 2;
                    }
                }
                body_start = header_end + 4;
                if (!is_chunked && has_cl) {
                    if (bad_cl) { fail(400, "invalid Content-Length\n"); break; }
                    if (content_length > kMaxBodyBytes) { fail(413, "payload too large\n"); break; }
                }
                if (expect_100) state = ConnState::kSendContinue; else enter_body();
                break;
            }
            case ConnState::kSendContinue: {
                constexpr std::string_view kCont = "HTTP/1.1 100 Continue\r\n\r\n";
                if (!SendAll(client_fd, kCont.data(), kCont.size())) state = ConnState::kClose;
                else enter_body();
                break;
            }
            case ConnState::kReadChunkedBody: {
                raw.erase(0, body_start);
                if (!ReadChunkedBody(client_fd, wake_rfd, raw, req.body)) fail(400, "invalid chunked body\n");
                else state = ConnState::kDispatch;
                break;
            }
            case ConnState::kReadFixedBody: {
                const size_t avail = raw.size() - body_start;
                if (avail >= content_length) {
                    req.body.assign(raw.data() + body_start, content_length);
                    raw.erase(0, body_start + content_length);
                    state = ConnState::kDispatch;
                    break;
                }
                req.body.resize(content_length);
                if (avail > 0) std::memcpy(req.body.data(), raw.data() + body_start, avail);
                raw.clear();
                for (size_t got = avail; got < content_length;) {
                    size_t n = 0;
                    if (IsStopping() || !RecvWithPoll(client_fd, wake_rfd, req.body.data() + got, content_length - got, n)) {
                        state = ConnState::kClose; break;
                    }
                    got += n;
                }
                if (state == ConnState::kReadFixedBody) state = ConnState::kDispatch;
                break;
            }
            case ConnState::kDispatch: {
                try { resp = Dispatch(req); }
                catch (const std::exception& e) { resp = {500, "text/plain; charset=utf-8", std::string(e.what()) + "\n"}; }
                state = ConnState::kWriteResponse;
                break;
            }
            case ConnState::kWriteResponse: {
                const bool ok = SendResponse(client_fd, resp, keep_alive, resp_buf);
                state = (ok && keep_alive && !IsStopping()) ? ConnState::kReadHeaders : ConnState::kClose;
                break;
            }
            case ConnState::kClose: break;
        }
    }
}

HttpResponse HttpServer::Dispatch(const HttpRequest& req) const {
    bool path_matched = false;
    for (const auto& r : routes_) {
        if (r.path == req.path) {
            path_matched = true;
            if (r.method == req.method) return r.handler(req);
        }
    }
    return path_matched ? HttpResponse{405, "text/plain; charset=utf-8", "method not allowed\n"}
                        : HttpResponse{404, "text/plain; charset=utf-8", "404 page not found\n"};
}

}  // namespace lrdb
