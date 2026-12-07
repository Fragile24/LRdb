#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace lrdb {

struct PutRequest {
    std::string key;
    std::string value;
};

// Parses a JSON object matching {"key": "...", "value": "..."}.
// Throws std::runtime_error on invalid JSON or invalid field types.
PutRequest ParsePutRequest(std::string_view json);

// Decodes a URL query component (+ -> space, %XX -> byte).
std::string UrlDecode(std::string_view encoded);

struct HttpRequest {
    std::string method;
    std::string path;
    std::string query;
    std::unordered_map<std::string, std::string> headers;
    std::string body;

    std::optional<std::string> QueryParam(std::string_view name) const;
};

struct HttpResponse {
    int status = 200;
    std::string content_type = "text/plain; charset=utf-8";
    std::string body;
};

class HttpServer {
public:
    enum class ServerState : uint8_t {
        kIdle = 0,
        kBound = 1,
        kServing = 2,
        kStopping = 3,
        kStopped = 4,
    };

    using Handler = std::function<HttpResponse(const HttpRequest&)>;

    HttpServer();
    ~HttpServer() noexcept;

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    void Handle(std::string method, std::string path, Handler handler);

    // Binds and starts listening. Pass port = 0 for an ephemeral port.
    // Returns the bound port number.
    uint16_t Bind(const std::string& host, uint16_t port);

    // Runs the poll()-driven accept loop until Stop() is called, then joins all workers.
    void Serve();

    // Async-signal-safe lock-free state transition + pipe2/wakeup signal to stop Serve().
    void Stop() noexcept;

    ServerState State() const noexcept { return state_.load(std::memory_order_acquire); }

private:
#ifdef _WIN32
    using SocketHandle = uintptr_t;
    static constexpr SocketHandle kInvalidSocket = ~SocketHandle{0};
#else
    using SocketHandle = int;
    static constexpr SocketHandle kInvalidSocket = -1;
#endif

    static constexpr size_t kMaxPendingClients = 1024;

    struct Route {
        std::string method;
        std::string path;
        Handler handler;
    };

    void InitWakeChannel();
    void DrainWakeChannel() noexcept;
    void SignalWakeChannel() noexcept;
    void CloseWakeChannel() noexcept;

    bool IsStopping() const noexcept {
        const ServerState s = state_.load(std::memory_order_acquire);
        return s == ServerState::kStopping || s == ServerState::kStopped;
    }

    void WorkerLoop();
    void HandleClient(SocketHandle client_fd);
    HttpResponse Dispatch(const HttpRequest& req) const;

    std::vector<Route> routes_;
    std::atomic<SocketHandle> listen_fd_{kInvalidSocket};
    std::atomic<ServerState> state_{ServerState::kIdle};

    // Async-signal-safe shutdown wakeup channel (POSIX pipe2 / Windows loopback socketpair).
    std::atomic<SocketHandle> wake_read_fd_{kInvalidSocket};
    std::atomic<SocketHandle> wake_write_fd_{kInvalidSocket};

    std::mutex queue_mu_;
    std::condition_variable queue_cv_;
    std::queue<SocketHandle> client_queue_;
    bool workers_stop_ = false;
    std::vector<std::thread> workers_;
};

}  // namespace lrdb
