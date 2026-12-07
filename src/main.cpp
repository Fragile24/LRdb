#include "db.hpp"
#include "http_server.hpp"

#include <atomic>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

namespace {

std::atomic<lrdb::HttpServer*> g_server{nullptr};
std::atomic<int> g_signal_active{0};

void HandleSignal(int) {
    g_signal_active.fetch_add(1, std::memory_order_seq_cst);
    lrdb::HttpServer* srv = g_server.load(std::memory_order_seq_cst);
    if (srv != nullptr) {
        srv->Stop();
    }
    g_signal_active.fetch_sub(1, std::memory_order_release);
}

void DetachSignalHandler() noexcept {
    std::signal(SIGINT, SIG_DFL);
    std::signal(SIGTERM, SIG_DFL);
    g_server.store(nullptr, std::memory_order_seq_cst);
    while (g_signal_active.load(std::memory_order_seq_cst) > 0) {
        std::this_thread::yield();
    }
}

}  // namespace

int main() {
    std::unique_ptr<lrdb::DB> store;
    try {
        store = lrdb::DB::Open("wal.log", 10);
    } catch (const std::exception& e) {
        std::cerr << "failed to open database: " << e.what() << '\n';
        return 1;
    }

    lrdb::HttpServer server;

    server.Handle("POST", "/put", [&store](const lrdb::HttpRequest& req) -> lrdb::HttpResponse {
        lrdb::PutRequest put_req;
        try {
            put_req = lrdb::ParsePutRequest(req.body);
        } catch (const std::exception& e) {
            return lrdb::HttpResponse{400, "text/plain; charset=utf-8", std::string(e.what()) + "\n"};
        }
        if (put_req.key.empty()) {
            return lrdb::HttpResponse{400, "text/plain; charset=utf-8", "key cannot be empty\n"};
        }

        try {
            store->Put(std::string_view(put_req.key), std::string_view(put_req.value));
        } catch (const std::exception& e) {
            return lrdb::HttpResponse{500, "text/plain; charset=utf-8", std::string(e.what()) + "\n"};
        }
        return lrdb::HttpResponse{200, "text/plain; charset=utf-8", "OK\n"};
    });

    server.Handle("GET", "/get", [&store](const lrdb::HttpRequest& req) -> lrdb::HttpResponse {
        auto key = req.QueryParam("key");
        if (!key.has_value() || key->empty()) {
            return lrdb::HttpResponse{400, "text/plain; charset=utf-8", "missing key parameter\n"};
        }

        auto value = store->GetString(*key);
        if (!value.has_value()) {
            return lrdb::HttpResponse{404, "text/plain; charset=utf-8", "key not found\n"};
        }

        return lrdb::HttpResponse{200, "text/plain", std::move(*value)};
    });

    try {
        constexpr uint16_t kPort = 8080;
        server.Bind("0.0.0.0", kPort);

        g_server.store(&server, std::memory_order_seq_cst);
        std::signal(SIGINT, HandleSignal);
        std::signal(SIGTERM, HandleSignal);

        std::cout << "LRdb serving HTTP API on :" << kPort << std::endl;
        server.Serve();
        DetachSignalHandler();
    } catch (const std::exception& e) {
        DetachSignalHandler();
        std::cerr << "server error: " << e.what() << '\n';
        store->Close();
        return 1;
    }

    try {
        store->Close();
    } catch (const std::exception& e) {
        std::cerr << "failed to close database: " << e.what() << '\n';
        return 1;
    }
    return 0;
}
