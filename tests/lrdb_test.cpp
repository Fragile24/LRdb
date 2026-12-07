#include "db.hpp"
#include "http_server.hpp"
#include "io.hpp"
#include "memtable.hpp"
#include "sstable.hpp"
#include "wal.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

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
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

using namespace lrdb;

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::ostringstream oss;                                                         \
            oss << "CHECK failed at " << __FILE__ << ":" << __LINE__ << ": " << #cond;      \
            throw std::runtime_error(oss.str());                                            \
        }                                                                                   \
    } while (false)

std::vector<uint8_t> Bytes(std::string_view s) {
    return std::vector<uint8_t>(s.begin(), s.end());
}

std::string Str(const std::vector<uint8_t>& b) {
    return std::string(b.begin(), b.end());
}

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(const std::string& name) {
        auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("lrdb_test_" + name + "_" + std::to_string(stamp));
        std::filesystem::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::string SendRawHttp(uint16_t port, const std::string& request) {
#ifdef _WIN32
    SOCKET fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(fd != INVALID_SOCKET);
#else
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    CHECK(::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    CHECK(::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);

    size_t sent = 0;
    while (sent < request.size()) {
        auto n = ::send(fd, request.data() + sent, static_cast<int>(request.size() - sent), 0);
        CHECK(n > 0);
        sent += static_cast<size_t>(n);
    }

    std::string response;
    char buf[4096];
    while (true) {
        auto n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        response.append(buf, static_cast<size_t>(n));
    }

#ifdef _WIN32
    ::closesocket(fd);
#else
    ::close(fd);
#endif
    return response;
}

void TestEncodingAndCrc32() {
    uint8_t buf4[4]{};
    EncodeBE32(buf4, 0x12345678U);
    CHECK(buf4[0] == 0x12 && buf4[1] == 0x34 && buf4[2] == 0x56 && buf4[3] == 0x78);
    CHECK(DecodeBE32(buf4) == 0x12345678U);

    uint8_t buf8[8]{};
    EncodeBE64(buf8, 0x0102030405060708ULL);
    CHECK(DecodeBE64(buf8) == 0x0102030405060708ULL);

    const std::string sample = "123456789";
    const uint32_t crc = Crc32IEEE(
        reinterpret_cast<const uint8_t*>(sample.data()),
        sample.size());
    CHECK(crc == 0xCBF43926U);

    uint32_t inc = Crc32Update(0, reinterpret_cast<const uint8_t*>(sample.data()), 4);
    inc = Crc32Update(inc, reinterpret_cast<const uint8_t*>(sample.data() + 4), 5);
    CHECK(inc == 0xCBF43926U);

    // Also verify slice-by-16 path (>16 bytes) matches incremental byte-by-byte CRC32.
    std::string long_sample(100, '\0');
    for (size_t i = 0; i < long_sample.size(); ++i) {
        long_sample[i] = static_cast<char>('A' + (i % 26));
    }
    const uint32_t whole = Crc32IEEE(
        reinterpret_cast<const uint8_t*>(long_sample.data()),
        long_sample.size());
    uint32_t by_byte = 0;
    for (size_t i = 0; i < long_sample.size(); ++i) {
        by_byte = Crc32Update(
            by_byte,
            reinterpret_cast<const uint8_t*>(long_sample.data() + i),
            1);
    }
    CHECK(whole == by_byte);
}

void TestSkipList() {
    SkipList sl(10);
    CHECK(sl.Size() == 0);
    CHECK(!sl.Get("missing").has_value());

    sl.Put(Entry{"banana", Bytes("yellow"), false});
    sl.Put(Entry{"apple", Bytes("red"), false});
    sl.Put(Entry{"cherry", Bytes("dark-red"), false});
    CHECK(sl.Size() == static_cast<int64_t>(6 + 6 + 5 + 3 + 6 + 8));

    auto e = sl.Get("apple");
    CHECK(e.has_value() && Str(e->value) == "red" && !e->deleted);

    // Overwrite with larger value updates tracked size properly.
    sl.Put(Entry{"apple", Bytes("green-apple"), false});
    e = sl.Get("apple");
    CHECK(e.has_value() && Str(e->value) == "green-apple");
    CHECK(sl.Size() == static_cast<int64_t>(6 + 6 + 5 + 11 + 6 + 8));

    // Tombstone overwrite.
    sl.Put(Entry{"banana", {}, true});
    e = sl.Get("banana");
    CHECK(e.has_value() && e->deleted && e->value.empty());

    auto entries = sl.Entries();
    CHECK(entries.size() == 3);
    CHECK(entries[0].key == "apple");
    CHECK(entries[1].key == "banana" && entries[1].deleted);
    CHECK(entries[2].key == "cherry");

    // Insert 1,000 keys and verify sorted order.
    SkipList big(12);
    for (int i = 999; i >= 0; --i) {
        char k[16];
        std::snprintf(k, sizeof(k), "k%04d", i);
        big.Put(Entry{k, Bytes(std::to_string(i)), false});
    }
    auto all = big.Entries();
    CHECK(all.size() == 1000);
    for (int i = 0; i < 1000; ++i) {
        char k[16];
        std::snprintf(k, sizeof(k), "k%04d", i);
        CHECK(all[static_cast<size_t>(i)].key == k);
        auto got = big.Get(k);
        CHECK(got.has_value() && Str(got->value) == std::to_string(i));
    }
}

void TestWAL() {
    TempDir tmp("wal");
    const auto wal_path = tmp.path / "wal.log";

    // Missing WAL replays cleanly as empty.
    int count = 0;
    WAL::Replay(wal_path, [&](Entry) { ++count; });
    CHECK(count == 0);

    {
        auto wal = WAL::Open(wal_path);
        wal->Write(Entry{"k1", Bytes("v1"), false});
        wal->Write(Entry{"k2", Bytes(""), false});
        wal->Write(Entry{"k3", {}, true});
        wal->Close();
    }

    std::vector<Entry> replayed;
    WAL::Replay(wal_path, [&](Entry e) { replayed.push_back(std::move(e)); });
    CHECK(replayed.size() == 3);
    CHECK(replayed[0].key == "k1" && Str(replayed[0].value) == "v1" && !replayed[0].deleted);
    CHECK(replayed[1].key == "k2" && replayed[1].value.empty() && !replayed[1].deleted);
    CHECK(replayed[2].key == "k3" && replayed[2].deleted);

    // Append truncated tail bytes: Replay stops cleanly at EOF without error.
    {
        std::ofstream out(wal_path, std::ios::binary | std::ios::app);
        const char partial[5] = {1, 2, 3, 4, 5};
        out.write(partial, sizeof(partial));
    }
    replayed.clear();
    WAL::Replay(wal_path, [&](Entry e) { replayed.push_back(std::move(e)); });
    CHECK(replayed.size() == 3);

    // Flip a byte in the first record: Replay must detect corruption.
    {
        std::fstream f(wal_path, std::ios::binary | std::ios::in | std::ios::out);
        f.seekg(12);
        char b = 0;
        f.read(&b, 1);
        b ^= 0xFF;
        f.seekp(12);
        f.write(&b, 1);
    }
    bool threw = false;
    try {
        WAL::Replay(wal_path, [&](Entry) {});
    } catch (const std::exception& e) {
        threw = std::string(e.what()).find("corruption detected at record 0") != std::string::npos;
    }
    CHECK(threw);
}

void TestSSTable() {
    TempDir tmp("sstable");
    const auto sst_path = tmp.path / "00001.sst";

    // Build a multi-block SSTable (small block size limit = 64 bytes).
    {
        auto builder = SSTableBuilder::Open(sst_path, 64);
        for (int i = 0; i < 100; ++i) {
            char k[16];
            std::snprintf(k, sizeof(k), "key-%03d", i);
            bool deleted = (i % 10 == 0);
            builder->AppendEntry(Entry{
                k,
                deleted ? std::vector<uint8_t>{} : Bytes("value-" + std::to_string(i)),
                deleted});
        }
        builder->Finish();
    }

    auto reader = SSTableReader::Open(sst_path);
    CHECK(reader->Path() == sst_path);
    CHECK(!reader->Get("key-").has_value());
    CHECK(!reader->Get("key-999").has_value());
    CHECK(!reader->Get("key-050x").has_value());

    auto all = reader->Entries();
    CHECK(all.size() == 100);

    // Concurrent reads across multiple threads verify thread-safe reads.
    std::atomic<bool> failed{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t]() {
            for (int i = 0; i < 100; ++i) {
                int idx = (i + t * 23) % 100;
                char k[16];
                std::snprintf(k, sizeof(k), "key-%03d", idx);
                auto got = reader->Get(k);
                if (!got.has_value()) {
                    failed.store(true);
                    return;
                }
                if (idx % 10 == 0) {
                    if (!got->deleted) {
                        failed.store(true);
                        return;
                    }
                } else {
                    if (got->deleted || Str(got->value) != "value-" + std::to_string(idx)) {
                        failed.store(true);
                        return;
                    }
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    CHECK(!failed.load());
    reader->Close();
}

void TestDBPersistenceFlushAndCompaction() {
    TempDir tmp("db");
    const auto wal_path = tmp.path / "wal.log";

    // Create a leftover .sst.tmp file to verify Open cleans it up.
    {
        std::ofstream leftover(tmp.path / "99999.sst.tmp", std::ios::binary);
        leftover << "garbage";
    }

    // Small memtable limit (256 bytes) triggers multiple flushes and compaction.
    {
        auto db = DB::Open(wal_path, 10, 256);
        CHECK(!std::filesystem::exists(tmp.path / "99999.sst.tmp"));

        for (int round = 0; round < 3; ++round) {
            for (int i = 0; i < 40; ++i) {
                std::string k = "item-" + std::to_string(i);
                std::string v = "round-" + std::to_string(round) + "-val-" + std::to_string(i);
                db->Put(k, Bytes(v));
                if (i % 10 == 9) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                }
            }
        }
        db->Close();
    }

    // Verify at least one .sst file was created and fewer than 4 remain after compaction.
    size_t sst_count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(tmp.path)) {
        if (entry.path().extension() == ".sst") {
            ++sst_count;
        }
    }
    CHECK(sst_count >= 1);
    CHECK(sst_count < DB::kCompactionThreshold);

    // Reopen from disk and verify every key has the latest round's value.
    {
        auto db = DB::Open(wal_path, 10, 256);
        for (int i = 0; i < 40; ++i) {
            std::string k = "item-" + std::to_string(i);
            std::string expected = "round-2-val-" + std::to_string(i);
            auto got = db->Get(k);
            CHECK(got.has_value());
            CHECK(Str(*got) == expected);
            auto got_str = db->GetString(k);
            CHECK(got_str.has_value() && *got_str == expected);
        }
        CHECK(!db->Get("does-not-exist").has_value());
        db->Close();
    }
}

void TestDBConcurrentGroupCommitAndCompaction() {
    TempDir tmp("db_concurrent");
    const auto wal_path = tmp.path / "wal.log";

    constexpr int kWriters = 4;
    constexpr int kPerWriter = 60;

    {
        auto db = DB::Open(wal_path, 10, 512);
        std::atomic<bool> stop_readers{false};
        std::atomic<bool> read_error{false};

        std::vector<std::thread> readers;
        for (int r = 0; r < 4; ++r) {
            readers.emplace_back([&, r]() {
                int i = 0;
                while (!stop_readers.load(std::memory_order_relaxed)) {
                    std::string k = "w" + std::to_string((i + r) % kWriters) + "-k" +
                                    std::to_string(i % kPerWriter);
                    auto v = db->GetString(k);
                    if (v.has_value() && v->rfind("val-", 0) != 0) {
                        read_error.store(true);
                        return;
                    }
                    ++i;
                }
            });
        }

        std::vector<std::thread> writers;
        for (int w = 0; w < kWriters; ++w) {
            writers.emplace_back([&, w]() {
                for (int i = 0; i < kPerWriter; ++i) {
                    std::string k = "w" + std::to_string(w) + "-k" + std::to_string(i);
                    std::string v = "val-" + std::to_string(w) + "-" + std::to_string(i);
                    db->Put(std::string_view(k), std::string_view(v));
                }
            });
        }

        for (auto& th : writers) {
            th.join();
        }
        stop_readers.store(true, std::memory_order_relaxed);
        for (auto& th : readers) {
            th.join();
        }
        CHECK(!read_error.load());
        db->Close();
    }

    // Reopen and verify all concurrent group-committed writes survived.
    {
        auto db = DB::Open(wal_path, 10, 512);
        for (int w = 0; w < kWriters; ++w) {
            for (int i = 0; i < kPerWriter; ++i) {
                std::string k = "w" + std::to_string(w) + "-k" + std::to_string(i);
                std::string expected = "val-" + std::to_string(w) + "-" + std::to_string(i);
                auto got = db->GetString(k);
                CHECK(got.has_value());
                CHECK(*got == expected);
            }
        }
        db->Close();
    }
}

void TestJsonAndHttpServer() {
    // JSON parser unit checks.
    {
        auto req = ParsePutRequest(R"({"key":"hello","value":"world","extra":[1,2,{"a":true}]})");
        CHECK(req.key == "hello" && req.value == "world");

        auto esc = ParsePutRequest(R"({"key":"k\n1","value":"\"\\\/\u0041\uD83D\uDE00"})");
        CHECK(esc.key == "k\n1");
        CHECK(esc.value == "\"\\/A\xF0\x9F\x98\x80");

        auto null_val = ParsePutRequest(R"({"key":"k","value":null})");
        CHECK(null_val.key == "k" && null_val.value.empty());

        bool threw = false;
        try {
            (void)ParsePutRequest(R"({"key":123,"value":"x"})");
        } catch (const std::exception&) {
            threw = true;
        }
        CHECK(threw);
    }

    // URL decode unit checks.
    CHECK(UrlDecode("hello+world%21%2F%3F") == "hello world!/?");

    // End-to-end HTTP server + DB test.
    TempDir tmp("http");
    auto store = DB::Open(tmp.path / "wal.log", 10);
    HttpServer server;

    server.Handle("POST", "/put", [&store](const HttpRequest& req) -> HttpResponse {
        PutRequest put_req;
        try {
            put_req = ParsePutRequest(req.body);
        } catch (const std::exception& e) {
            return HttpResponse{400, "text/plain; charset=utf-8", std::string(e.what()) + "\n"};
        }
        if (put_req.key.empty()) {
            return HttpResponse{400, "text/plain; charset=utf-8", "key cannot be empty\n"};
        }
        store->Put(std::string_view(put_req.key), std::string_view(put_req.value));
        return HttpResponse{200, "text/plain; charset=utf-8", "OK\n"};
    });

    server.Handle("GET", "/get", [&store](const HttpRequest& req) -> HttpResponse {
        auto key = req.QueryParam("key");
        if (!key.has_value() || key->empty()) {
            return HttpResponse{400, "text/plain; charset=utf-8", "missing key parameter\n"};
        }
        auto val = store->GetString(*key);
        if (!val.has_value()) {
            return HttpResponse{404, "text/plain; charset=utf-8", "key not found\n"};
        }
        return HttpResponse{200, "text/plain", std::move(*val)};
    });

    const uint16_t port = server.Bind("127.0.0.1", 0);
    std::thread server_thread([&server]() { server.Serve(); });

    try {
        // POST /put
        const std::string body = R"({"key":"hello world","value":"from c++"})";
        std::string put_resp = SendRawHttp(
            port,
            "POST /put HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
                std::to_string(body.size()) + "\r\n\r\n" + body);
        CHECK(put_resp.find("HTTP/1.1 200 OK") == 0);
        CHECK(put_resp.find("\r\n\r\nOK\n") != std::string::npos);

        // GET /get?key=hello+world
        std::string get_resp = SendRawHttp(
            port,
            "GET /get?key=hello+world HTTP/1.1\r\nHost: localhost\r\n\r\n");
        CHECK(get_resp.find("HTTP/1.1 200 OK") == 0);
        CHECK(get_resp.find("Content-Type: text/plain\r\n") != std::string::npos);
        CHECK(get_resp.find("\r\n\r\nfrom c++") != std::string::npos);

        // HTTP/1.1 Keep-Alive: two pipelined requests on a single TCP connection.
        {
            const std::string ka_req1 =
                "GET /get?key=hello+world HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n";
            const std::string ka_req2 =
                "GET /get?key=hello+world HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
            std::string ka_resp = SendRawHttp(port, ka_req1 + ka_req2);
            const size_t first = ka_resp.find("HTTP/1.1 200 OK");
            const size_t second = ka_resp.find("HTTP/1.1 200 OK", first + 1);
            CHECK(first == 0);
            CHECK(second != std::string::npos);
            CHECK(ka_resp.find("Connection: keep-alive") != std::string::npos);
        }

        // GET missing key -> 404
        std::string missing_resp = SendRawHttp(
            port,
            "GET /get?key=nope HTTP/1.1\r\nHost: localhost\r\n\r\n");
        CHECK(missing_resp.find("HTTP/1.1 404 Not Found") == 0);

        // GET without key param -> 400
        std::string bad_get = SendRawHttp(
            port,
            "GET /get HTTP/1.1\r\nHost: localhost\r\n\r\n");
        CHECK(bad_get.find("HTTP/1.1 400 Bad Request") == 0);

        // POST empty key -> 400
        const std::string empty_key = R"({"key":"","value":"v"})";
        std::string bad_put = SendRawHttp(
            port,
            "POST /put HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
                std::to_string(empty_key.size()) + "\r\n\r\n" + empty_key);
        CHECK(bad_put.find("HTTP/1.1 400 Bad Request") == 0);

        // Wrong method -> 405
        std::string bad_method = SendRawHttp(
            port,
            "GET /put HTTP/1.1\r\nHost: localhost\r\n\r\n");
        CHECK(bad_method.find("HTTP/1.1 405 Method Not Allowed") == 0);
    } catch (...) {
        server.Stop();
        server_thread.join();
        store->Close();
        throw;
    }

    server.Stop();
    server_thread.join();
    store->Close();
}

void TestPreadSSTableAndHttpFsm() {
    // 1. Positional pread SSTable reader + std::lower_bound index lookup.
    {
        TempDir tmp("sstable_pread");
        const auto sst_path = tmp.path / "00001.sst";
        {
            auto builder = SSTableBuilder::Open(sst_path, 64);
            for (int i = 0; i < 40; ++i) {
                char k[16];
                std::snprintf(k, sizeof(k), "p-%03d", i);
                builder->AppendEntry(Entry{k, Bytes("pv-" + std::to_string(i)), false});
            }
            builder->Finish();
        }
        auto reader = SSTableReader::Open(sst_path, SSTableReader::ReadMode::kPread);
        for (int i = 0; i < 40; ++i) {
            char k[16];
            std::snprintf(k, sizeof(k), "p-%03d", i);
            auto got = reader->Get(k);
            CHECK(got.has_value() && !got->deleted && Str(got->value) == "pv-" + std::to_string(i));
        }
        CHECK(!reader->Get("p-999").has_value());
        CHECK(reader->Entries().size() == 40);
        reader->Close();
    }

    // 2. HTTP/1.1 chunked FSM with trailers + keep-alive + atomic ServerState lifecycle.
    HttpServer server;
    CHECK(server.State() == HttpServer::ServerState::kIdle);
    server.Handle("POST", "/echo", [](const HttpRequest& req) -> HttpResponse {
        return HttpResponse{200, "text/plain", req.body};
    });

    const uint16_t port = server.Bind("127.0.0.1", 0);
    CHECK(server.State() == HttpServer::ServerState::kBound);
    std::thread server_thread([&server]() { server.Serve(); });

    try {
        // Chunked request with trailer followed by a second request on the same keep-alive socket.
        const std::string req1 =
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n"
            "Connection: keep-alive\r\n\r\n"
            "5\r\nhello\r\n6\r\n world\r\n0\r\nX-Trailer: ok\r\n\r\n";
        const std::string req2 =
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n"
            "Connection: close\r\n\r\ndone";
        std::string resp = SendRawHttp(port, req1 + req2);
        CHECK(resp.find("hello world") != std::string::npos);
        CHECK(resp.find("done") != std::string::npos);

        // Conflicting duplicate Content-Length headers -> 400 Bad Request.
        std::string bad_cl = SendRawHttp(
            port,
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n"
            "Content-Length: 8\r\n\r\ntest");
        CHECK(bad_cl.find("HTTP/1.1 400 Bad Request") == 0);
    } catch (...) {
        server.Stop();
        server_thread.join();
        throw;
    }

    server.Stop();
    server_thread.join();
    CHECK(server.State() == HttpServer::ServerState::kStopped);
}

}  // namespace

int main() {
    try {
        TestEncodingAndCrc32();
        TestSkipList();
        TestWAL();
        TestSSTable();
        TestDBPersistenceFlushAndCompaction();
        TestDBConcurrentGroupCommitAndCompaction();
        TestJsonAndHttpServer();
        TestPreadSSTableAndHttpFsm();
    } catch (const std::exception& e) {
        std::cerr << "TEST FAILED: " << e.what() << '\n';
        return 1;
    }
    std::cout << "All LRdb C++ tests passed!\n";
    return 0;
}
