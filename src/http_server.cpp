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
constexpr size_t kMaxChunkLineBytes = 1024;
constexpr int kIdleTimeoutMs = 30 * 1000;
constexpr int kMaxJsonNestingDepth = 64;
constexpr const char *kPlainTextUtf8 = "text/plain; charset=utf-8";

#ifdef _WIN32
using NativeSocket = uintptr_t;

inline SOCKET ToNativeSocket(NativeSocket handle) noexcept {
  return static_cast<SOCKET>(handle);
}

void EnsureSocketsInitialized() {
  struct WinsockRuntime {
    WinsockRuntime() {
      WSADATA data{};
      if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
        throw std::runtime_error("WSAStartup failed");
      }
    }
    ~WinsockRuntime() { WSACleanup(); }
  };
  static WinsockRuntime runtime;
  (void)runtime;
}

void CloseSocketHandle(NativeSocket handle) noexcept {
  ::closesocket(ToNativeSocket(handle));
}

void SetNonBlockingMode(NativeSocket handle, bool non_blocking) noexcept {
  u_long mode = non_blocking ? 1UL : 0UL;
  ::ioctlsocket(ToNativeSocket(handle), FIONBIO, &mode);
}
#else
using NativeSocket = int;

inline int ToNativeSocket(NativeSocket handle) noexcept { return handle; }

void EnsureSocketsInitialized() { std::signal(SIGPIPE, SIG_IGN); }

void CloseSocketHandle(NativeSocket handle) noexcept { ::close(handle); }

void SetNonBlockingMode(NativeSocket handle, bool non_blocking) noexcept {
  const int flags = ::fcntl(handle, F_GETFL, 0);
  if (flags < 0) {
    return;
  }
  const int updated_flags =
      non_blocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
  ::fcntl(handle, F_SETFL, updated_flags);
}
#endif

class SocketCloseGuard {
public:
  explicit SocketCloseGuard(NativeSocket handle) noexcept : handle_(handle) {}
  ~SocketCloseGuard() noexcept { CloseSocketHandle(handle_); }
  SocketCloseGuard(const SocketCloseGuard &) = delete;
  SocketCloseGuard &operator=(const SocketCloseGuard &) = delete;

private:
  NativeSocket handle_;
};

enum class PollResult : uint8_t {
  Ready,
  Wakeup,
  Timeout,
  Error,
};

PollResult PollReadable(NativeSocket socket_fd, NativeSocket wake_fd,
                        int timeout_ms) noexcept {
#ifdef _WIN32
  WSAPOLLFD descriptors[2]{
      {ToNativeSocket(socket_fd), POLLRDNORM, 0},
      {ToNativeSocket(wake_fd), POLLRDNORM, 0},
  };
  const int poll_count = ::WSAPoll(descriptors, 2, timeout_ms);
#else
  struct pollfd descriptors[2]{
      {socket_fd, POLLIN, 0},
      {wake_fd, POLLIN, 0},
  };
  int poll_count = 0;
  do {
    poll_count = ::poll(descriptors, 2, timeout_ms);
  } while (poll_count < 0 && errno == EINTR);
#endif
  if (poll_count == 0) {
    return PollResult::Timeout;
  }
  if (poll_count < 0) {
    return PollResult::Error;
  }
  if (descriptors[1].revents != 0) {
    return PollResult::Wakeup;
  }
  return descriptors[0].revents != 0 ? PollResult::Ready : PollResult::Error;
}

inline char ToLowerAsciiChar(char ch) noexcept {
  if (ch >= 'A' && ch <= 'Z') {
    return static_cast<char>(ch + ('a' - 'A'));
  }
  return ch;
}

std::string ToLowerAscii(std::string_view text) {
  std::string result(text);
  for (char &ch : result) {
    ch = ToLowerAsciiChar(ch);
  }
  return result;
}

bool EqualsIgnoreCase(std::string_view left, std::string_view right) noexcept {
  if (left.size() != right.size()) {
    return false;
  }
  for (size_t index = 0; index < left.size(); ++index) {
    if (ToLowerAsciiChar(left[index]) != ToLowerAsciiChar(right[index])) {
      return false;
    }
  }
  return true;
}

std::string_view TrimAsciiWhitespace(std::string_view text) noexcept {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' ||
                           text.front() == '\r')) {
    text.remove_prefix(1);
  }
  while (!text.empty() &&
         (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) {
    text.remove_suffix(1);
  }
  return text;
}

bool ContainsHeaderToken(std::string_view header_value,
                         std::string_view token) noexcept {
  size_t position = 0;
  while (position <= header_value.size()) {
    const size_t comma_position = header_value.find(',', position);
    const size_t segment_length = comma_position == std::string_view::npos
                                      ? header_value.size() - position
                                      : comma_position - position;
    const std::string_view candidate =
        TrimAsciiWhitespace(header_value.substr(position, segment_length));
    if (EqualsIgnoreCase(candidate, token)) {
      return true;
    }
    if (comma_position == std::string_view::npos) {
      break;
    }
    position = comma_position + 1;
  }
  return false;
}

inline int HexDigitValue(char ch) noexcept {
  if (ch >= '0' && ch <= '9') {
    return ch - '0';
  }
  if (ch >= 'a' && ch <= 'f') {
    return 10 + (ch - 'a');
  }
  if (ch >= 'A' && ch <= 'F') {
    return 10 + (ch - 'A');
  }
  return -1;
}

void AppendUtf8CodePoint(std::string &output, uint32_t code_point) {
  if (code_point <= 0x7FU) {
    output.push_back(static_cast<char>(code_point));
    return;
  }
  if (code_point <= 0x7FFU) {
    output.append({
        static_cast<char>(0xC0U | (code_point >> 6)),
        static_cast<char>(0x80U | (code_point & 0x3FU)),
    });
    return;
  }
  if (code_point <= 0xFFFFU) {
    output.append({
        static_cast<char>(0xE0U | (code_point >> 12)),
        static_cast<char>(0x80U | ((code_point >> 6) & 0x3FU)),
        static_cast<char>(0x80U | (code_point & 0x3FU)),
    });
    return;
  }
  if (code_point <= 0x10FFFFU) {
    output.append({
        static_cast<char>(0xF0U | (code_point >> 18)),
        static_cast<char>(0x80U | ((code_point >> 12) & 0x3FU)),
        static_cast<char>(0x80U | ((code_point >> 6) & 0x3FU)),
        static_cast<char>(0x80U | (code_point & 0x3FU)),
    });
    return;
  }
  throw std::runtime_error("invalid unicode code point");
}

class JsonParser {
public:
  explicit JsonParser(std::string_view input) : input_(input) {}

  PutRequest ParsePut() {
    SkipWhitespace();
    Expect('{');
    SkipWhitespace();

    PutRequest request;
    if (Peek() == '}') {
      ++position_;
      SkipWhitespace();
      EnsureEnd();
      return request;
    }

    while (true) {
      SkipWhitespace();
      const std::string field_name = ParseString();
      SkipWhitespace();
      Expect(':');
      SkipWhitespace();
      ParsePutField(request, field_name);
      SkipWhitespace();
      if (Peek() == ',') {
        ++position_;
        continue;
      }
      Expect('}');
      break;
    }

    SkipWhitespace();
    EnsureEnd();
    return request;
  }

private:
  enum class StringParseState : uint8_t {
    Normal,
    Escape,
  };

  char Peek() const {
    if (position_ >= input_.size()) {
      throw std::runtime_error("unexpected end of JSON");
    }
    return input_[position_];
  }

  void Expect(char expected) {
    if (Peek() != expected) {
      throw std::runtime_error(std::string("expected '") + expected + "'");
    }
    ++position_;
  }

  void ExpectLiteral(std::string_view literal) {
    if (input_.substr(position_, literal.size()) != literal) {
      throw std::runtime_error("invalid literal");
    }
    position_ += literal.size();
  }

  void EnsureEnd() const {
    if (position_ != input_.size()) {
      throw std::runtime_error("trailing JSON data");
    }
  }

  void SkipWhitespace() noexcept {
    while (position_ < input_.size()) {
      const char ch = input_[position_];
      if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') {
        break;
      }
      ++position_;
    }
  }

  void ParsePutField(PutRequest &request, std::string_view field_name) {
    if (field_name != "key" && field_name != "value") {
      SkipValue(0);
      return;
    }
    std::string &target = (field_name == "key") ? request.key : request.value;
    if (Peek() == 'n') {
      ExpectLiteral("null");
      target.clear();
      return;
    }
    target = ParseString();
  }

  uint16_t ParseHex4() {
    if (position_ + 4 > input_.size()) {
      throw std::runtime_error("truncated unicode escape");
    }
    uint16_t value = 0;
    for (int index = 0; index < 4; ++index) {
      const int digit = HexDigitValue(input_[position_++]);
      if (digit < 0) {
        throw std::runtime_error("invalid hex digit");
      }
      value = static_cast<uint16_t>((value << 4) | digit);
    }
    return value;
  }

  void AppendUnicodeEscape(std::string &output) {
    uint32_t code_point = ParseHex4();
    const bool is_high_surrogate =
        code_point >= 0xD800U && code_point <= 0xDBFFU;
    const bool is_low_surrogate =
        code_point >= 0xDC00U && code_point <= 0xDFFFU;
    if (is_high_surrogate) {
      if (position_ + 2 > input_.size() || input_[position_] != '\\' ||
          input_[position_ + 1] != 'u') {
        throw std::runtime_error("unpaired high surrogate");
      }
      position_ += 2;
      const uint16_t low_surrogate = ParseHex4();
      if (low_surrogate < 0xDC00U || low_surrogate > 0xDFFFU) {
        throw std::runtime_error("invalid low surrogate");
      }
      const uint32_t high_bits = (code_point - 0xD800U) << 10;
      const uint32_t low_bits = low_surrogate - 0xDC00U;
      code_point = 0x10000U + (high_bits | low_bits);
    } else if (is_low_surrogate) {
      throw std::runtime_error("unpaired low surrogate");
    }
    AppendUtf8CodePoint(output, code_point);
  }

  void AppendEscapedCharacter(std::string &output, char escape_code) {
    switch (escape_code) {
    case '"':
      output.push_back('"');
      return;
    case '\\':
      output.push_back('\\');
      return;
    case '/':
      output.push_back('/');
      return;
    case 'b':
      output.push_back('\b');
      return;
    case 'f':
      output.push_back('\f');
      return;
    case 'n':
      output.push_back('\n');
      return;
    case 'r':
      output.push_back('\r');
      return;
    case 't':
      output.push_back('\t');
      return;
    case 'u':
      AppendUnicodeEscape(output);
      return;
    default:
      throw std::runtime_error("invalid escape sequence");
    }
  }

  std::string ParseString() {
    Expect('"');
    std::string output;
    StringParseState parse_state = StringParseState::Normal;
    while (position_ < input_.size()) {
      const char ch = input_[position_++];
      switch (parse_state) {
      case StringParseState::Normal:
        if (ch == '"') {
          return output;
        }
        if (static_cast<unsigned char>(ch) < 0x20U) {
          throw std::runtime_error("unescaped control char");
        }
        if (ch == '\\') {
          parse_state = StringParseState::Escape;
        } else {
          output.push_back(ch);
        }
        break;
      case StringParseState::Escape:
        AppendEscapedCharacter(output, ch);
        parse_state = StringParseState::Normal;
        break;
      }
    }
    if (parse_state == StringParseState::Escape) {
      throw std::runtime_error("unterminated escape");
    }
    throw std::runtime_error("unterminated JSON string");
  }

  void SkipDigits() {
    const size_t start_position = position_;
    while (position_ < input_.size() && input_[position_] >= '0' &&
           input_[position_] <= '9') {
      ++position_;
    }
    if (position_ == start_position) {
      throw std::runtime_error("invalid JSON number");
    }
  }

  void SkipContainer(char opening_brace, char closing_brace, int depth) {
    ++position_;
    SkipWhitespace();
    if (Peek() == closing_brace) {
      ++position_;
      return;
    }
    while (true) {
      SkipWhitespace();
      if (opening_brace == '{') {
        (void)ParseString();
        SkipWhitespace();
        Expect(':');
      }
      SkipValue(depth + 1);
      SkipWhitespace();
      if (Peek() == ',') {
        ++position_;
        continue;
      }
      Expect(closing_brace);
      return;
    }
  }

  void SkipNumber() {
    if (Peek() == '-') {
      ++position_;
    }
    if (Peek() == '0') {
      ++position_;
    } else {
      SkipDigits();
    }
    if (position_ < input_.size() && input_[position_] == '.') {
      ++position_;
      SkipDigits();
    }
    if (position_ < input_.size() &&
        (input_[position_] == 'e' || input_[position_] == 'E')) {
      ++position_;
      if (position_ < input_.size() &&
          (input_[position_] == '+' || input_[position_] == '-')) {
        ++position_;
      }
      SkipDigits();
    }
  }

  void SkipValue(int depth) {
    if (depth > kMaxJsonNestingDepth) {
      throw std::runtime_error("JSON nesting depth exceeded");
    }
    SkipWhitespace();
    const char ch = Peek();
    if (ch == '"') {
      (void)ParseString();
      return;
    }
    if (ch == '{') {
      SkipContainer('{', '}', depth);
      return;
    }
    if (ch == '[') {
      SkipContainer('[', ']', depth);
      return;
    }
    if (ch == 't') {
      ExpectLiteral("true");
      return;
    }
    if (ch == 'f') {
      ExpectLiteral("false");
      return;
    }
    if (ch == 'n') {
      ExpectLiteral("null");
      return;
    }
    if (ch == '-' || (ch >= '0' && ch <= '9')) {
      SkipNumber();
      return;
    }
    throw std::runtime_error("unexpected JSON token");
  }

  std::string_view input_;
  size_t position_ = 0;
};

const char *StatusReason(int status_code) noexcept {
  switch (status_code) {
  case 200:
    return "OK";
  case 400:
    return "Bad Request";
  case 404:
    return "Not Found";
  case 405:
    return "Method Not Allowed";
  case 413:
    return "Payload Too Large";
  case 500:
    return "Internal Server Error";
  case 503:
    return "Service Unavailable";
  default:
    return "Error";
  }
}

bool SendAll(NativeSocket socket_fd, const char *data, size_t length) noexcept {
  size_t bytes_sent_total = 0;
  while (bytes_sent_total < length) {
    const size_t remaining_bytes = length - bytes_sent_total;
#ifdef _WIN32
    const int chunk_size = static_cast<int>(
        std::min<size_t>(remaining_bytes, std::numeric_limits<int>::max()));
    const int bytes_sent = ::send(ToNativeSocket(socket_fd),
                                  data + bytes_sent_total, chunk_size, 0);
    if (bytes_sent <= 0) {
      return false;
    }
#else
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    const ssize_t bytes_sent =
        ::send(socket_fd, data + bytes_sent_total, remaining_bytes, flags);
    if (bytes_sent < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (bytes_sent == 0) {
      return false;
    }
#endif
    bytes_sent_total += static_cast<size_t>(bytes_sent);
  }
  return true;
}

bool RecvWithPoll(NativeSocket socket_fd, NativeSocket wake_fd, char *buffer,
                  size_t length, size_t &bytes_received_out) noexcept {
  bytes_received_out = 0;
  if (PollReadable(socket_fd, wake_fd, kIdleTimeoutMs) != PollResult::Ready) {
    return false;
  }
#ifdef _WIN32
  const int chunk_size = static_cast<int>(
      std::min<size_t>(length, std::numeric_limits<int>::max()));
  const int bytes_received =
      ::recv(ToNativeSocket(socket_fd), buffer, chunk_size, 0);
  if (bytes_received <= 0) {
    return false;
  }
  bytes_received_out = static_cast<size_t>(bytes_received);
  return true;
#else
  while (true) {
    const ssize_t bytes_received = ::recv(socket_fd, buffer, length, 0);
    if (bytes_received > 0) {
      bytes_received_out = static_cast<size_t>(bytes_received);
      return true;
    }
    if (bytes_received < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
#endif
}

enum class ConnectionPersistence : uint8_t {
  Close,
  KeepAlive,
};

void AppendUnsigned(std::string &output, size_t value) {
  char buffer[32];
  const auto [end_ptr, error_code] =
      std::to_chars(buffer, buffer + sizeof(buffer), value);
  (void)error_code;
  output.append(buffer, static_cast<size_t>(end_ptr - buffer));
}

bool SendResponse(NativeSocket socket_fd, const HttpResponse &response,
                  ConnectionPersistence persistence,
                  std::string &output_buffer) noexcept {
  output_buffer.clear();
  output_buffer.append("HTTP/1.1 ");
  AppendUnsigned(output_buffer, static_cast<size_t>(response.status));
  output_buffer.push_back(' ');
  output_buffer.append(StatusReason(response.status));
  output_buffer.append("\r\nContent-Type: ");
  output_buffer.append(response.content_type);
  output_buffer.append("\r\nContent-Length: ");
  AppendUnsigned(output_buffer, response.body.size());
  const char *connection_header =
      persistence == ConnectionPersistence::KeepAlive
          ? "\r\nConnection: keep-alive\r\n\r\n"
          : "\r\nConnection: close\r\n\r\n";
  output_buffer.append(connection_header);
  output_buffer.append(response.body);
  return SendAll(socket_fd, output_buffer.data(), output_buffer.size());
}

enum class ChunkedState : uint8_t {
  ReadSizeLine,
  ReadChunkData,
  ReadTrailers,
  Done,
  Error,
};

struct ChunkedBodyContext {
  NativeSocket socket_fd;
  NativeSocket wake_fd;
  std::string &read_buffer;
  std::string &body_output;
  ChunkedState state = ChunkedState::ReadSizeLine;
  size_t current_chunk_size = 0;
  size_t trailer_bytes = 0;
  char recv_scratch[4096]{};

  bool ReceiveMore() noexcept {
    size_t bytes_received = 0;
    if (!RecvWithPoll(socket_fd, wake_fd, recv_scratch, sizeof(recv_scratch),
                      bytes_received)) {
      return false;
    }
    read_buffer.append(recv_scratch, bytes_received);
    return true;
  }
};

void StepChunkSizeLine(ChunkedBodyContext &context) {
  size_t crlf_position = context.read_buffer.find("\r\n");
  while (crlf_position == std::string::npos) {
    if (context.read_buffer.size() > kMaxChunkLineBytes ||
        !context.ReceiveMore()) {
      context.state = ChunkedState::Error;
      return;
    }
    crlf_position = context.read_buffer.find("\r\n");
  }
  if (crlf_position > kMaxChunkLineBytes) {
    context.state = ChunkedState::Error;
    return;
  }

  std::string_view size_line(context.read_buffer.data(), crlf_position);
  if (const size_t extension_pos = size_line.find(';');
      extension_pos != std::string_view::npos) {
    size_line = size_line.substr(0, extension_pos);
  }
  size_line = TrimAsciiWhitespace(size_line);

  const auto [end_ptr, error_code] =
      std::from_chars(size_line.data(), size_line.data() + size_line.size(),
                      context.current_chunk_size, 16);
  if (error_code != std::errc{} ||
      end_ptr != size_line.data() + size_line.size()) {
    context.state = ChunkedState::Error;
    return;
  }

  context.read_buffer.erase(0, crlf_position + 2);
  if (context.current_chunk_size == 0) {
    context.state = ChunkedState::ReadTrailers;
    return;
  }
  if (context.current_chunk_size > kMaxBodyBytes ||
      context.body_output.size() > kMaxBodyBytes - context.current_chunk_size) {
    context.state = ChunkedState::Error;
    return;
  }
  context.state = ChunkedState::ReadChunkData;
}

void StepChunkPayload(ChunkedBodyContext &context) {
  const size_t required_bytes = context.current_chunk_size + 2;
  while (context.read_buffer.size() < required_bytes) {
    if (!context.ReceiveMore()) {
      context.state = ChunkedState::Error;
      return;
    }
  }
  if (context.read_buffer[context.current_chunk_size] != '\r' ||
      context.read_buffer[context.current_chunk_size + 1] != '\n') {
    context.state = ChunkedState::Error;
    return;
  }
  context.body_output.append(context.read_buffer.data(),
                             context.current_chunk_size);
  context.read_buffer.erase(0, required_bytes);
  context.state = ChunkedState::ReadSizeLine;
}

void StepChunkTrailers(ChunkedBodyContext &context) {
  size_t line_end = context.read_buffer.find("\r\n");
  while (line_end == std::string::npos) {
    if (context.trailer_bytes + context.read_buffer.size() > kMaxHeaderBytes ||
        !context.ReceiveMore()) {
      context.state = ChunkedState::Error;
      return;
    }
    line_end = context.read_buffer.find("\r\n");
  }

  context.read_buffer.erase(0, line_end + 2);
  if (line_end == 0) {
    context.state = ChunkedState::Done;
    return;
  }
  context.trailer_bytes += line_end + 2;
  if (context.trailer_bytes > kMaxHeaderBytes) {
    context.state = ChunkedState::Error;
  }
}

bool ReadChunkedBody(NativeSocket socket_fd, NativeSocket wake_fd,
                     std::string &read_buffer, std::string &body_output) {
  body_output.clear();
  ChunkedBodyContext context{socket_fd, wake_fd, read_buffer, body_output};
  while (context.state != ChunkedState::Done &&
         context.state != ChunkedState::Error) {
    switch (context.state) {
    case ChunkedState::ReadSizeLine:
      StepChunkSizeLine(context);
      break;
    case ChunkedState::ReadChunkData:
      StepChunkPayload(context);
      break;
    case ChunkedState::ReadTrailers:
      StepChunkTrailers(context);
      break;
    case ChunkedState::Done:
    case ChunkedState::Error:
      break;
    }
  }
  return context.state == ChunkedState::Done;
}

enum class ConnState : uint8_t {
  ReadHeaders,
  ParseHeaders,
  SendContinue,
  ReadFixedBody,
  ReadChunkedBody,
  Dispatch,
  WriteResponse,
  Close,
};

enum class ContentLengthState : uint8_t {
  Absent,
  Valid,
  Invalid,
};

enum class BodyFraming : uint8_t {
  None,
  FixedLength,
  InvalidContentLength,
  Chunked,
};

enum class ContinueExpectation : uint8_t {
  None,
  Send100Continue,
};

enum class RouteMatch : uint8_t {
  Matched,
  MethodNotAllowed,
  NotFound,
};

BodyFraming
ResolveBodyFraming(bool is_chunked,
                   ContentLengthState content_length_state) noexcept {
  if (is_chunked) {
    return BodyFraming::Chunked;
  }
  switch (content_length_state) {
  case ContentLengthState::Absent:
    return BodyFraming::None;
  case ContentLengthState::Valid:
    return BodyFraming::FixedLength;
  case ContentLengthState::Invalid:
    return BodyFraming::InvalidContentLength;
  }
  return BodyFraming::None;
}

struct ConnectionContext {
  ConnectionContext(NativeSocket client_socket,
                    NativeSocket wake_socket) noexcept
      : client_fd(client_socket), wake_fd(wake_socket) {}

  NativeSocket client_fd;
  NativeSocket wake_fd;
  std::string raw_buffer;
  std::string response_buffer;
  HttpRequest request;
  HttpResponse response;
  char recv_scratch[8192]{};
  ConnState state = ConnState::ReadHeaders;
  size_t header_end = std::string::npos;
  size_t body_start = 0;
  size_t content_length = 0;
  BodyFraming body_framing = BodyFraming::None;
  ContinueExpectation continue_expectation = ContinueExpectation::None;
  ConnectionPersistence persistence = ConnectionPersistence::Close;

  void Fail(int status_code, const char *message) {
    response = HttpResponse{status_code, kPlainTextUtf8, message};
    persistence = ConnectionPersistence::Close;
    state = ConnState::WriteResponse;
  }

  void EnterBodyPhase() {
    switch (body_framing) {
    case BodyFraming::Chunked:
      state = ConnState::ReadChunkedBody;
      return;
    case BodyFraming::FixedLength:
      state = ConnState::ReadFixedBody;
      return;
    case BodyFraming::None:
      raw_buffer.erase(0, body_start);
      state = ConnState::Dispatch;
      return;
    case BodyFraming::InvalidContentLength:
      Fail(400, "invalid Content-Length\n");
      return;
    }
  }
};

void ParseContentLengthHeader(std::string_view value,
                              ContentLengthState &content_length_state,
                              size_t &content_length) noexcept {
  size_t parsed_length = 0;
  const auto [end_ptr, error_code] =
      std::from_chars(value.data(), value.data() + value.size(), parsed_length);
  const bool valid_integer =
      error_code == std::errc{} && end_ptr == value.data() + value.size();
  const bool conflicts_with_previous =
      content_length_state == ContentLengthState::Valid &&
      parsed_length != content_length;
  if (!valid_integer || conflicts_with_previous ||
      content_length_state == ContentLengthState::Invalid) {
    content_length_state = ContentLengthState::Invalid;
    return;
  }
  content_length = parsed_length;
  content_length_state = ContentLengthState::Valid;
}

void StepReadHeaders(ConnectionContext &context, bool is_stopping) {
  context.header_end = context.raw_buffer.find("\r\n\r\n");
  while (context.header_end == std::string::npos) {
    size_t bytes_received = 0;
    if (is_stopping ||
        !RecvWithPoll(context.client_fd, context.wake_fd, context.recv_scratch,
                      sizeof(context.recv_scratch), bytes_received)) {
      context.state = ConnState::Close;
      return;
    }
    const size_t previous_size = context.raw_buffer.size();
    context.raw_buffer.append(context.recv_scratch, bytes_received);
    const size_t search_start = previous_size >= 3 ? previous_size - 3 : 0;
    context.header_end = context.raw_buffer.find("\r\n\r\n", search_start);
    if (context.header_end == std::string::npos &&
        context.raw_buffer.size() > kMaxHeaderBytes) {
      context.Fail(400, "headers too large\n");
      return;
    }
  }
  if (context.header_end > kMaxHeaderBytes) {
    context.Fail(400, "headers too large\n");
    return;
  }
  context.state = ConnState::ParseHeaders;
}

void StepParseHeaders(ConnectionContext &context) {
  const std::string_view headers_block(context.raw_buffer.data(),
                                       context.header_end);
  const size_t first_line_end = headers_block.find("\r\n");
  const std::string_view request_line =
      first_line_end == std::string_view::npos
          ? headers_block
          : headers_block.substr(0, first_line_end);

  const size_t first_space = request_line.find(' ');
  const size_t second_space = first_space == std::string_view::npos
                                  ? std::string_view::npos
                                  : request_line.find(' ', first_space + 1);
  if (first_space == std::string_view::npos ||
      second_space == std::string_view::npos) {
    context.Fail(400, "malformed request line\n");
    return;
  }

  context.request.method.assign(request_line.data(), first_space);
  const std::string_view target =
      request_line.substr(first_space + 1, second_space - first_space - 1);
  const size_t query_pos = target.find('?');
  context.request.path.assign(target.data(), query_pos == std::string_view::npos
                                                 ? target.size()
                                                 : query_pos);
  context.request.query = query_pos == std::string_view::npos
                              ? std::string{}
                              : std::string(target.substr(query_pos + 1));
  context.request.headers.clear();
  context.request.body.clear();

  ContentLengthState content_length_state = ContentLengthState::Absent;
  bool is_chunked = false;
  context.content_length = 0;
  context.continue_expectation = ContinueExpectation::None;
  context.persistence = ConnectionPersistence::Close;

  if (first_line_end != std::string_view::npos) {
    size_t position = first_line_end + 2;
    while (position < headers_block.size()) {
      const size_t next_line_end = headers_block.find("\r\n", position);
      const size_t line_length = next_line_end == std::string_view::npos
                                     ? headers_block.size() - position
                                     : next_line_end - position;
      const std::string_view line = headers_block.substr(position, line_length);
      if (const size_t colon_pos = line.find(':');
          colon_pos != std::string_view::npos) {
        const std::string_view key =
            TrimAsciiWhitespace(line.substr(0, colon_pos));
        const std::string_view value =
            TrimAsciiWhitespace(line.substr(colon_pos + 1));
        if (EqualsIgnoreCase(key, "content-length")) {
          ParseContentLengthHeader(value, content_length_state,
                                   context.content_length);
        } else if (EqualsIgnoreCase(key, "connection")) {
          if (ContainsHeaderToken(value, "close")) {
            context.persistence = ConnectionPersistence::Close;
          } else if (ContainsHeaderToken(value, "keep-alive")) {
            context.persistence = ConnectionPersistence::KeepAlive;
          }
        } else if (EqualsIgnoreCase(key, "transfer-encoding") &&
                   ContainsHeaderToken(value, "chunked")) {
          is_chunked = true;
        } else if (EqualsIgnoreCase(key, "expect") &&
                   EqualsIgnoreCase(value, "100-continue")) {
          context.continue_expectation = ContinueExpectation::Send100Continue;
        }
        context.request.headers.emplace(ToLowerAscii(key), std::string(value));
      }
      if (next_line_end == std::string_view::npos) {
        break;
      }
      position = next_line_end + 2;
    }
  }

  context.body_start = context.header_end + 4;
  context.body_framing = ResolveBodyFraming(is_chunked, content_length_state);
  if (context.body_framing == BodyFraming::InvalidContentLength) {
    context.Fail(400, "invalid Content-Length\n");
    return;
  }
  if (context.body_framing == BodyFraming::FixedLength &&
      context.content_length > kMaxBodyBytes) {
    context.Fail(413, "payload too large\n");
    return;
  }

  if (context.continue_expectation == ContinueExpectation::Send100Continue) {
    context.state = ConnState::SendContinue;
  } else {
    context.EnterBodyPhase();
  }
}

void StepSendContinue(ConnectionContext &context) {
  constexpr std::string_view kContinueResponse =
      "HTTP/1.1 100 Continue\r\n\r\n";
  if (!SendAll(context.client_fd, kContinueResponse.data(),
               kContinueResponse.size())) {
    context.state = ConnState::Close;
    return;
  }
  context.EnterBodyPhase();
}

void StepReadChunkedBody(ConnectionContext &context) {
  context.raw_buffer.erase(0, context.body_start);
  if (!ReadChunkedBody(context.client_fd, context.wake_fd, context.raw_buffer,
                       context.request.body)) {
    context.Fail(400, "invalid chunked body\n");
    return;
  }
  context.state = ConnState::Dispatch;
}

void StepReadFixedBody(ConnectionContext &context, bool is_stopping) {
  const size_t available_bytes = context.raw_buffer.size() - context.body_start;
  if (available_bytes >= context.content_length) {
    context.request.body.assign(context.raw_buffer.data() + context.body_start,
                                context.content_length);
    context.raw_buffer.erase(0, context.body_start + context.content_length);
    context.state = ConnState::Dispatch;
    return;
  }

  context.request.body.resize(context.content_length);
  if (available_bytes > 0) {
    std::memcpy(context.request.body.data(),
                context.raw_buffer.data() + context.body_start,
                available_bytes);
  }
  context.raw_buffer.clear();

  size_t bytes_received_total = available_bytes;
  while (bytes_received_total < context.content_length) {
    size_t bytes_received = 0;
    if (is_stopping ||
        !RecvWithPoll(context.client_fd, context.wake_fd,
                      context.request.body.data() + bytes_received_total,
                      context.content_length - bytes_received_total,
                      bytes_received)) {
      context.state = ConnState::Close;
      return;
    }
    bytes_received_total += bytes_received;
  }
  context.state = ConnState::Dispatch;
}

bool HasValidPercentEscape(std::string_view encoded, size_t index) noexcept {
  return encoded[index] == '%' && index + 2 < encoded.size() &&
         HexDigitValue(encoded[index + 1]) >= 0 &&
         HexDigitValue(encoded[index + 2]) >= 0;
}

} // namespace

PutRequest ParsePutRequest(std::string_view json) {
  return JsonParser(json).ParsePut();
}

std::string UrlDecode(std::string_view encoded) {
  std::string decoded;
  decoded.reserve(encoded.size());
  for (size_t index = 0; index < encoded.size(); ++index) {
    if (encoded[index] == '+') {
      decoded.push_back(' ');
    } else if (HasValidPercentEscape(encoded, index)) {
      const int high_nibble = HexDigitValue(encoded[index + 1]);
      const int low_nibble = HexDigitValue(encoded[index + 2]);
      decoded.push_back(static_cast<char>((high_nibble << 4) | low_nibble));
      index += 2;
    } else {
      decoded.push_back(encoded[index]);
    }
  }
  return decoded;
}

std::optional<std::string>
HttpRequest::QueryParam(std::string_view name) const {
  size_t start_pos = 0;
  while (start_pos <= query.size()) {
    const size_t ampersand_pos = query.find('&', start_pos);
    const size_t pair_length = ampersand_pos == std::string::npos
                                   ? query.size() - start_pos
                                   : ampersand_pos - start_pos;
    const std::string_view pair =
        std::string_view(query).substr(start_pos, pair_length);
    if (!pair.empty()) {
      const size_t equals_pos = pair.find('=');
      if (UrlDecode(pair.substr(0, equals_pos)) == name) {
        if (equals_pos == std::string_view::npos) {
          return std::string{};
        }
        return UrlDecode(pair.substr(equals_pos + 1));
      }
    }
    if (ampersand_pos == std::string::npos) {
      break;
    }
    start_pos = ampersand_pos + 1;
  }
  return std::nullopt;
}

bool HttpServer::IsStopping() const noexcept {
  const ServerState current = state_.load(std::memory_order_acquire);
  return current == ServerState::kStopping || current == ServerState::kStopped;
}

void HttpServer::TransitionToBound() noexcept {
  ServerState expected = state_.load(std::memory_order_acquire);
  while (expected == ServerState::kIdle || expected == ServerState::kStopped ||
         expected == ServerState::kBound) {
    if (state_.compare_exchange_weak(expected, ServerState::kBound,
                                     std::memory_order_acq_rel)) {
      return;
    }
  }
}

HttpServer::ServeStartOutcome HttpServer::TryTransitionToServing() noexcept {
  ServerState expected = ServerState::kBound;
  if (state_.compare_exchange_strong(expected, ServerState::kServing,
                                     std::memory_order_acq_rel)) {
    return ServeStartOutcome::Started;
  }
  if (expected == ServerState::kStopping || expected == ServerState::kStopped) {
    return ServeStartOutcome::AlreadyStopping;
  }
  return ServeStartOutcome::InvalidState;
}

void HttpServer::TransitionToStopping() noexcept {
  ServerState expected = state_.load(std::memory_order_acquire);
  while (expected != ServerState::kStopping &&
         expected != ServerState::kStopped) {
    if (state_.compare_exchange_weak(expected, ServerState::kStopping,
                                     std::memory_order_acq_rel)) {
      return;
    }
  }
}

void HttpServer::CloseListenSocket() noexcept {
  const SocketHandle old_fd =
      listen_fd_.exchange(kInvalidSocket, std::memory_order_acq_rel);
  if (old_fd != kInvalidSocket) {
    CloseSocketHandle(old_fd);
  }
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
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t address_length = sizeof(address);
  if (::bind(listener, reinterpret_cast<const sockaddr *>(&address),
             sizeof(address)) != 0 ||
      ::listen(listener, 1) != 0 ||
      ::getsockname(listener, reinterpret_cast<sockaddr *>(&address),
                    &address_length) != 0) {
    ::closesocket(listener);
    throw std::runtime_error("wake bind/listen failed");
  }
  SOCKET writer = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (writer == INVALID_SOCKET ||
      ::connect(writer, reinterpret_cast<const sockaddr *>(&address),
                sizeof(address)) != 0) {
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
  int disable_nagle = 1;
  ::setsockopt(writer, IPPROTO_TCP, TCP_NODELAY,
               reinterpret_cast<const char *>(&disable_nagle),
               sizeof(disable_nagle));
  SetNonBlockingMode(static_cast<SocketHandle>(reader), true);
  SetNonBlockingMode(static_cast<SocketHandle>(writer), true);
  wake_read_fd_.store(static_cast<SocketHandle>(reader),
                      std::memory_order_release);
  wake_write_fd_.store(static_cast<SocketHandle>(writer),
                       std::memory_order_release);
#else
  int pipe_fds[2] = {-1, -1};
#if defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__) ||       \
    defined(__OpenBSD__)
  if (::pipe2(pipe_fds, O_NONBLOCK | O_CLOEXEC) != 0) {
    throw std::runtime_error("pipe2() failed");
  }
#else
  if (::pipe(pipe_fds) != 0) {
    throw std::runtime_error("pipe() failed");
  }
  for (int fd : pipe_fds) {
    SetNonBlockingMode(fd, true);
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
  }
#endif
  wake_read_fd_.store(pipe_fds[0], std::memory_order_release);
  wake_write_fd_.store(pipe_fds[1], std::memory_order_release);
#endif
}

void HttpServer::DrainWakeChannel() noexcept {
  const SocketHandle read_fd = wake_read_fd_.load(std::memory_order_acquire);
  if (read_fd == kInvalidSocket) {
    return;
  }
  char discard_buffer[64];
#ifdef _WIN32
  while (::recv(ToNativeSocket(read_fd), discard_buffer, sizeof(discard_buffer),
                0) > 0) {
  }
#else
  while (::read(read_fd, discard_buffer, sizeof(discard_buffer)) > 0) {
  }
#endif
}

void HttpServer::SignalWakeChannel() noexcept {
  const SocketHandle write_fd = wake_write_fd_.load(std::memory_order_acquire);
  if (write_fd == kInvalidSocket) {
    return;
  }
  const char wake_byte = 1;
#ifdef _WIN32
  (void)::send(ToNativeSocket(write_fd), &wake_byte, 1, 0);
#else
  const ssize_t ignored = ::write(write_fd, &wake_byte, 1);
  (void)ignored;
#endif
}

void HttpServer::CloseWakeChannel() noexcept {
  const SocketHandle write_fd =
      wake_write_fd_.exchange(kInvalidSocket, std::memory_order_acq_rel);
  if (write_fd != kInvalidSocket) {
    CloseSocketHandle(write_fd);
  }
  const SocketHandle read_fd =
      wake_read_fd_.exchange(kInvalidSocket, std::memory_order_acq_rel);
  if (read_fd != kInvalidSocket) {
    CloseSocketHandle(read_fd);
  }
}

HttpServer::HttpServer() {
  EnsureSocketsInitialized();
  InitWakeChannel();
}

HttpServer::~HttpServer() noexcept {
  Stop();
  CloseListenSocket();
  CloseWakeChannel();
}

void HttpServer::Handle(std::string method, std::string path, Handler handler) {
  routes_.push_back(
      Route{std::move(method), std::move(path), std::move(handler)});
}

uint16_t HttpServer::Bind(const std::string &host, uint16_t port) {
  InitWakeChannel();
  DrainWakeChannel();
#ifdef _WIN32
  const SocketHandle socket_fd =
      static_cast<SocketHandle>(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
  if (socket_fd == static_cast<SocketHandle>(INVALID_SOCKET)) {
    throw std::runtime_error("socket() failed");
  }
#else
  const SocketHandle socket_fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (socket_fd < 0) {
    throw std::runtime_error("socket() failed");
  }
  ::fcntl(socket_fd, F_SETFD, FD_CLOEXEC);
#endif
  int reuse_address = 1;
  ::setsockopt(ToNativeSocket(socket_fd), SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char *>(&reuse_address),
               sizeof(reuse_address));

  sockaddr_in bind_address{};
  sockaddr_in bound_address{};
  bind_address.sin_family = AF_INET;
  bind_address.sin_port = htons(port);
  if (host.empty() || host == "0.0.0.0") {
    bind_address.sin_addr.s_addr = htonl(INADDR_ANY);
  } else if (::inet_pton(AF_INET, host.c_str(), &bind_address.sin_addr) != 1) {
    CloseSocketHandle(socket_fd);
    throw std::runtime_error("invalid bind host: " + host);
  }

  socklen_t bound_length = sizeof(bound_address);
  if (::bind(ToNativeSocket(socket_fd),
             reinterpret_cast<const sockaddr *>(&bind_address),
             sizeof(bind_address)) != 0 ||
      ::listen(ToNativeSocket(socket_fd), SOMAXCONN) != 0 ||
      ::getsockname(ToNativeSocket(socket_fd),
                    reinterpret_cast<sockaddr *>(&bound_address),
                    &bound_length) != 0) {
    CloseSocketHandle(socket_fd);
    throw std::runtime_error("bind/listen failed");
  }

  SetNonBlockingMode(socket_fd, true);
  const SocketHandle previous_fd =
      listen_fd_.exchange(socket_fd, std::memory_order_acq_rel);
  if (previous_fd != kInvalidSocket) {
    CloseSocketHandle(previous_fd);
  }
  TransitionToBound();
  return ntohs(bound_address.sin_port);
}

void HttpServer::StartWorkers() {
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    worker_pool_state_ = WorkerPoolState::Running;
  }
  const unsigned hardware_threads = std::thread::hardware_concurrency();
  const unsigned worker_count =
      std::max(8U, hardware_threads > 0 ? hardware_threads * 2U : 8U);
  workers_.reserve(worker_count);
  for (unsigned index = 0; index < worker_count; ++index) {
    workers_.emplace_back([this]() { WorkerLoop(); });
  }
}

void HttpServer::StopAndJoinWorkers() {
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    worker_pool_state_ = WorkerPoolState::Stopping;
  }
  queue_cv_.notify_all();
  for (std::thread &worker : workers_) {
    if (worker.joinable()) {
      worker.join();
    }
  }
  workers_.clear();
}

void HttpServer::EnqueueOrRejectClient(SocketHandle client_fd) {
  bool enqueued = false;
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (client_queue_.size() < kMaxPendingClients) {
      client_queue_.push(client_fd);
      enqueued = true;
    }
  }
  if (enqueued) {
    queue_cv_.notify_one();
    return;
  }
  std::string busy_response_buffer;
  SendResponse(client_fd, HttpResponse{503, kPlainTextUtf8, "server busy\n"},
               ConnectionPersistence::Close, busy_response_buffer);
  CloseSocketHandle(client_fd);
}

void HttpServer::AcceptReadyClients(SocketHandle listen_fd) {
  while (state_.load(std::memory_order_acquire) == ServerState::kServing) {
    sockaddr_in client_address{};
    socklen_t client_length = sizeof(client_address);
#ifdef _WIN32
    const SocketHandle client_fd = static_cast<SocketHandle>(::accept(
        ToNativeSocket(listen_fd),
        reinterpret_cast<sockaddr *>(&client_address), &client_length));
    if (client_fd == static_cast<SocketHandle>(INVALID_SOCKET)) {
      return;
    }
#elif defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__) ||     \
    defined(__OpenBSD__)
    const SocketHandle client_fd =
        ::accept4(listen_fd, reinterpret_cast<sockaddr *>(&client_address),
                  &client_length, SOCK_CLOEXEC);
    if (client_fd < 0) {
      if (errno == EINTR) {
        continue;
      }
      return;
    }
#else
    const SocketHandle client_fd =
        ::accept(listen_fd, reinterpret_cast<sockaddr *>(&client_address),
                 &client_length);
    if (client_fd < 0) {
      if (errno == EINTR) {
        continue;
      }
      return;
    }
    ::fcntl(client_fd, F_SETFD, FD_CLOEXEC);
#endif
    int disable_nagle = 1;
    ::setsockopt(ToNativeSocket(client_fd), IPPROTO_TCP, TCP_NODELAY,
                 reinterpret_cast<const char *>(&disable_nagle),
                 sizeof(disable_nagle));
    SetNonBlockingMode(client_fd, false);
    EnqueueOrRejectClient(client_fd);
  }
}

void HttpServer::Serve() {
  switch (TryTransitionToServing()) {
  case ServeStartOutcome::Started:
    break;
  case ServeStartOutcome::AlreadyStopping:
    CloseListenSocket();
    state_.store(ServerState::kStopped, std::memory_order_release);
    return;
  case ServeStartOutcome::InvalidState:
    throw std::runtime_error("HttpServer::Serve called before Bind()");
  }

  const SocketHandle listen_fd = listen_fd_.load(std::memory_order_acquire);
  const SocketHandle wake_read_fd =
      wake_read_fd_.load(std::memory_order_acquire);
  if (listen_fd == kInvalidSocket || wake_read_fd == kInvalidSocket) {
    state_.store(ServerState::kStopped, std::memory_order_release);
    throw std::runtime_error("HttpServer::Serve missing descriptors");
  }

  StartWorkers();

  while (state_.load(std::memory_order_acquire) == ServerState::kServing) {
    const PollResult poll_result = PollReadable(listen_fd, wake_read_fd, -1);
    if (poll_result == PollResult::Wakeup || poll_result == PollResult::Error) {
      break;
    }
    if (poll_result == PollResult::Ready) {
      AcceptReadyClients(listen_fd);
    }
  }

  StopAndJoinWorkers();
  CloseListenSocket();
  state_.store(ServerState::kStopped, std::memory_order_release);
}

void HttpServer::Stop() noexcept {
  TransitionToStopping();
  SignalWakeChannel();
}

void HttpServer::WorkerLoop() {
  while (true) {
    SocketHandle client_fd = kInvalidSocket;
    {
      std::unique_lock<std::mutex> lock(queue_mutex_);
      queue_cv_.wait(lock, [this]() {
        return !client_queue_.empty() ||
               worker_pool_state_ == WorkerPoolState::Stopping;
      });
      if (client_queue_.empty() &&
          worker_pool_state_ == WorkerPoolState::Stopping) {
        return;
      }
      client_fd = client_queue_.front();
      client_queue_.pop();
    }
    HandleClient(client_fd);
  }
}

void HttpServer::HandleClient(SocketHandle client_fd) {
  SocketCloseGuard close_guard(client_fd);
  ConnectionContext context(client_fd,
                            wake_read_fd_.load(std::memory_order_acquire));

  while (context.state != ConnState::Close) {
    const bool stopping = IsStopping();
    if (stopping && context.state != ConnState::WriteResponse) {
      return;
    }
    switch (context.state) {
    case ConnState::ReadHeaders:
      StepReadHeaders(context, stopping);
      break;
    case ConnState::ParseHeaders:
      StepParseHeaders(context);
      break;
    case ConnState::SendContinue:
      StepSendContinue(context);
      break;
    case ConnState::ReadChunkedBody:
      StepReadChunkedBody(context);
      break;
    case ConnState::ReadFixedBody:
      StepReadFixedBody(context, stopping);
      break;
    case ConnState::Dispatch:
      try {
        context.response = Dispatch(context.request);
      } catch (const std::exception &error) {
        context.response =
            HttpResponse{500, kPlainTextUtf8, std::string(error.what()) + "\n"};
      }
      context.state = ConnState::WriteResponse;
      break;
    case ConnState::WriteResponse: {
      const bool sent =
          SendResponse(context.client_fd, context.response, context.persistence,
                       context.response_buffer);
      const bool should_reuse_connection =
          sent && context.persistence == ConnectionPersistence::KeepAlive &&
          !IsStopping();
      context.state =
          should_reuse_connection ? ConnState::ReadHeaders : ConnState::Close;
      break;
    }
    case ConnState::Close:
      break;
    }
  }
}

HttpResponse HttpServer::Dispatch(const HttpRequest &request) const {
  RouteMatch match_result = RouteMatch::NotFound;
  for (const Route &route : routes_) {
    if (route.path == request.path) {
      match_result = RouteMatch::MethodNotAllowed;
      if (route.method == request.method) {
        return route.handler(request);
      }
    }
  }
  switch (match_result) {
  case RouteMatch::MethodNotAllowed:
    return HttpResponse{405, kPlainTextUtf8, "method not allowed\n"};
  case RouteMatch::NotFound:
  case RouteMatch::Matched:
    return HttpResponse{404, kPlainTextUtf8, "404 page not found\n"};
  }
  return HttpResponse{404, kPlainTextUtf8, "404 page not found\n"};
}

} // namespace lrdb
