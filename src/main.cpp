#include "db.hpp"
#include "http_server.hpp"

#include <csignal>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace {

lrdb::HttpServer* g_server = nullptr;

void HandleSignal(int) {
    if (g_server != nullptr) {
        g_server->Stop();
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

        std::vector<uint8_t> value(put_req.value.begin(), put_req.value.end());
        try {
            store->Put(std::move(put_req.key), std::move(value));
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

        auto value = store->Get(*key);
        if (!value.has_value()) {
            return lrdb::HttpResponse{404, "text/plain; charset=utf-8", "key not found\n"};
        }

        std::string body(value->begin(), value->end());
        return lrdb::HttpResponse{200, "text/plain", std::move(body)};
    });

    try {
        constexpr uint16_t kPort = 8080;
        server.Bind("0.0.0.0", kPort);

        g_server = &server;
        std::signal(SIGINT, HandleSignal);
        std::signal(SIGTERM, HandleSignal);

        std::cout << "LRdb serving HTTP API on :" << kPort << std::endl;
        server.Serve();
        g_server = nullptr;
    } catch (const std::exception& e) {
        g_server = nullptr;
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
