#include "db.hpp"
#include "http_server.hpp"

#include <atomic>
#include <csignal>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

namespace {

constexpr const char *kWalPath = "wal.log";
constexpr int kMaxSkipListLevel = 10;
constexpr const char *kListenHost = "0.0.0.0";
constexpr uint16_t kListenPort = 8080;
constexpr const char *kPlainTextUtf8 = "text/plain; charset=utf-8";

std::atomic<lrdb::HttpServer *> g_active_server{nullptr};
std::atomic<int> g_in_flight_signals{0};

void HandleTerminationSignal(int) {
  g_in_flight_signals.fetch_add(1, std::memory_order_seq_cst);
  if (lrdb::HttpServer *server =
          g_active_server.load(std::memory_order_seq_cst)) {
    server->Stop();
  }
  g_in_flight_signals.fetch_sub(1, std::memory_order_release);
}

class SignalHandlerRegistration {
public:
  explicit SignalHandlerRegistration(lrdb::HttpServer &server) noexcept {
    g_active_server.store(&server, std::memory_order_seq_cst);
    std::signal(SIGINT, HandleTerminationSignal);
    std::signal(SIGTERM, HandleTerminationSignal);
  }

  ~SignalHandlerRegistration() noexcept {
    std::signal(SIGINT, SIG_DFL);
    std::signal(SIGTERM, SIG_DFL);
    g_active_server.store(nullptr, std::memory_order_seq_cst);
    while (g_in_flight_signals.load(std::memory_order_seq_cst) > 0) {
      std::this_thread::yield();
    }
  }

  SignalHandlerRegistration(const SignalHandlerRegistration &) = delete;
  SignalHandlerRegistration &
  operator=(const SignalHandlerRegistration &) = delete;
};

void RegisterRoutes(lrdb::HttpServer &server, lrdb::DB &store) {
  server.Handle(
      "POST", "/put",
      [&store](const lrdb::HttpRequest &request) -> lrdb::HttpResponse {
        lrdb::PutRequest put_request;
        try {
          put_request = lrdb::ParsePutRequest(request.body);
        } catch (const std::exception &error) {
          return lrdb::HttpResponse{400, kPlainTextUtf8,
                                    std::string(error.what()) + "\n"};
        }
        if (put_request.key.empty()) {
          return lrdb::HttpResponse{400, kPlainTextUtf8,
                                    "key cannot be empty\n"};
        }
        try {
          store.Put(std::string_view(put_request.key),
                    std::string_view(put_request.value));
        } catch (const std::exception &error) {
          return lrdb::HttpResponse{500, kPlainTextUtf8,
                                    std::string(error.what()) + "\n"};
        }
        return lrdb::HttpResponse{200, kPlainTextUtf8, "OK\n"};
      });

  server.Handle(
      "GET", "/get",
      [&store](const lrdb::HttpRequest &request) -> lrdb::HttpResponse {
        const std::optional<std::string> key = request.QueryParam("key");
        if (!key.has_value() || key->empty()) {
          return lrdb::HttpResponse{400, kPlainTextUtf8,
                                    "missing key parameter\n"};
        }
        std::optional<std::string> value = store.GetString(*key);
        if (!value.has_value()) {
          return lrdb::HttpResponse{404, kPlainTextUtf8, "key not found\n"};
        }
        return lrdb::HttpResponse{200, "text/plain", std::move(*value)};
      });
}

} // namespace

int main() {
  std::unique_ptr<lrdb::DB> store;
  try {
    store = lrdb::DB::Open(kWalPath, kMaxSkipListLevel);
  } catch (const std::exception &error) {
    std::cerr << "failed to open database: " << error.what() << '\n';
    return 1;
  }

  lrdb::HttpServer server;
  RegisterRoutes(server, *store);

  try {
    server.Bind(kListenHost, kListenPort);
    SignalHandlerRegistration signal_registration(server);
    std::cout << "LRdb serving HTTP API on :" << kListenPort << std::endl;
    server.Serve();
    store->Close();
  } catch (const std::exception &error) {
    std::cerr << "server error: " << error.what() << '\n';
    try {
      store->Close();
    } catch (...) {
    }
    return 1;
  }
  return 0;
}
