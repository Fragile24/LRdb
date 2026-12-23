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

PutRequest ParsePutRequest(std::string_view json);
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
    kIdle,
    kBound,
    kServing,
    kStopping,
    kStopped,
  };

  using Handler = std::function<HttpResponse(const HttpRequest &)>;

  HttpServer();
  ~HttpServer() noexcept;
  HttpServer(const HttpServer &) = delete;
  HttpServer &operator=(const HttpServer &) = delete;

  void Handle(std::string method, std::string path, Handler handler);
  uint16_t Bind(const std::string &host, uint16_t port);
  void Serve();
  void Stop() noexcept;
  ServerState State() const noexcept {
    return state_.load(std::memory_order_acquire);
  }

private:
#ifdef _WIN32
  using SocketHandle = uintptr_t;
  static constexpr SocketHandle kInvalidSocket = ~SocketHandle{0};
#else
  using SocketHandle = int;
  static constexpr SocketHandle kInvalidSocket = -1;
#endif

  static constexpr size_t kMaxPendingClients = 1024;

  enum class WorkerPoolState : uint8_t {
    Running,
    Stopping,
  };

  enum class ServeStartOutcome : uint8_t {
    Started,
    AlreadyStopping,
    InvalidState,
  };

  struct Route {
    std::string method;
    std::string path;
    Handler handler;
  };

  void InitWakeChannel();
  void DrainWakeChannel() noexcept;
  void SignalWakeChannel() noexcept;
  void CloseWakeChannel() noexcept;
  void CloseListenSocket() noexcept;
  void TransitionToBound() noexcept;
  ServeStartOutcome TryTransitionToServing() noexcept;
  void TransitionToStopping() noexcept;
  bool IsStopping() const noexcept;
  void StartWorkers();
  void StopAndJoinWorkers();
  void AcceptReadyClients(SocketHandle listen_fd);
  void EnqueueOrRejectClient(SocketHandle client_fd);
  void WorkerLoop();
  void HandleClient(SocketHandle client_fd);
  HttpResponse Dispatch(const HttpRequest &request) const;

  std::vector<Route> routes_;
  std::atomic<SocketHandle> listen_fd_{kInvalidSocket};
  std::atomic<ServerState> state_{ServerState::kIdle};
  std::atomic<SocketHandle> wake_read_fd_{kInvalidSocket};
  std::atomic<SocketHandle> wake_write_fd_{kInvalidSocket};

  std::mutex queue_mutex_;
  std::condition_variable queue_cv_;
  std::queue<SocketHandle> client_queue_;
  WorkerPoolState worker_pool_state_ = WorkerPoolState::Running;
  std::vector<std::thread> workers_;
};

} // namespace lrdb
