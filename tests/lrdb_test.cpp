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

enum class ThreadCheckStatus : uint8_t {
    Passed,
    Failed,
};

enum class ReaderLoopControl : uint8_t {
    Running,
    Stop,
};

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            std::ostringstream oss;                                                    \
            oss << "CHECK failed at " << __FILE__ << ":" << __LINE__ << ": " << #cond; \
            throw std::runtime_error(oss.str());                                       \
        }                                                                              \
    } while (false)

std::vector<uint8_t> ToBytes(std::string_view text) {
    return std::vector<uint8_t>(text.begin(), text.end());
}

std::string ToString(const std::vector<uint8_t>& bytes) {
    return std::string(bytes.begin(), bytes.end());
}

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(const std::string& name) {
        const auto timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("lrdb_test_" + name + "_" + std::to_string(timestamp));
        std::filesystem::create_directories(path);
    }

    ~TempDir() {
        std::error_code error_code;
        std::filesystem::remove_all(path, error_code);
    }
};

std::string SendRawHttp(uint16_t port, const std::string& request) {
#ifdef _WIN32
    const SOCKET socket_fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(socket_fd != INVALID_SOCKET);
#else
    const int socket_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    CHECK(socket_fd >= 0);
#endif
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    CHECK(::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) == 1);
    CHECK(::connect(socket_fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);

    size_t bytes_sent = 0;
    while (bytes_sent < request.size()) {
        const auto sent = ::send(
            socket_fd,
            request.data() + bytes_sent,
            static_cast<int>(request.size() - bytes_sent),
            0);
        CHECK(sent > 0);
        bytes_sent += static_cast<size_t>(sent);
    }

    std::string response;
    char buffer[4096];
    while (true) {
        const auto received = ::recv(socket_fd, buffer, sizeof(buffer), 0);
        if (received <= 0) {
            break;
        }
        response.append(buffer, static_cast<size_t>(received));
    }

#ifdef _WIN32
    ::closesocket(socket_fd);
#else
    ::close(socket_fd);
#endif
    return response;
}

void RegisterStoreRoutes(HttpServer& server, DB& store) {
    server.Handle("POST", "/put", [&store](const HttpRequest& request) -> HttpResponse {
        PutRequest put_request;
        try {
            put_request = ParsePutRequest(request.body);
        } catch (const std::exception& error) {
            return HttpResponse{400, "text/plain; charset=utf-8", std::string(error.what()) + "\n"};
        }
        if (put_request.key.empty()) {
            return HttpResponse{400, "text/plain; charset=utf-8", "key cannot be empty\n"};
        }
        store.Put(std::string_view(put_request.key), std::string_view(put_request.value));
        return HttpResponse{200, "text/plain; charset=utf-8", "OK\n"};
    });

    server.Handle("GET", "/get", [&store](const HttpRequest& request) -> HttpResponse {
        const auto key = request.QueryParam("key");
        if (!key.has_value() || key->empty()) {
            return HttpResponse{400, "text/plain; charset=utf-8", "missing key parameter\n"};
        }
        auto value = store.GetString(*key);
        if (!value.has_value()) {
            return HttpResponse{404, "text/plain; charset=utf-8", "key not found\n"};
        }
        return HttpResponse{200, "text/plain", std::move(*value)};
    });
}

void TestEncodingAndCrc32() {
    uint8_t buffer4[4]{};
    EncodeBE32(buffer4, 0x12345678U);
    CHECK(buffer4[0] == 0x12 && buffer4[1] == 0x34 && buffer4[2] == 0x56 && buffer4[3] == 0x78);
    CHECK(DecodeBE32(buffer4) == 0x12345678U);

    uint8_t buffer8[8]{};
    EncodeBE64(buffer8, 0x0102030405060708ULL);
    CHECK(DecodeBE64(buffer8) == 0x0102030405060708ULL);

    const std::string sample = "123456789";
    const uint32_t crc = Crc32IEEE(
        reinterpret_cast<const uint8_t*>(sample.data()),
        sample.size());
    CHECK(crc == 0xCBF43926U);

    uint32_t incremental = Crc32Update(0, reinterpret_cast<const uint8_t*>(sample.data()), 4);
    incremental = Crc32Update(incremental, reinterpret_cast<const uint8_t*>(sample.data() + 4), 5);
    CHECK(incremental == 0xCBF43926U);

    std::string long_sample(100, '\0');
    for (size_t index = 0; index < long_sample.size(); ++index) {
        long_sample[index] = static_cast<char>('A' + (index % 26));
    }
    const uint32_t whole = Crc32IEEE(
        reinterpret_cast<const uint8_t*>(long_sample.data()),
        long_sample.size());
    uint32_t byte_by_byte = 0;
    for (size_t index = 0; index < long_sample.size(); ++index) {
        byte_by_byte = Crc32Update(
            byte_by_byte,
            reinterpret_cast<const uint8_t*>(long_sample.data() + index),
            1);
    }
    CHECK(whole == byte_by_byte);
}

void TestSkipList() {
    SkipList list(10);
    CHECK(list.Size() == 0);
    CHECK(!list.Get("missing").has_value());

    list.Put(Entry{"banana", ToBytes("yellow"), false});
    list.Put(Entry{"apple", ToBytes("red"), false});
    list.Put(Entry{"cherry", ToBytes("dark-red"), false});
    CHECK(list.Size() == static_cast<int64_t>(6 + 6 + 5 + 3 + 6 + 8));

    auto entry = list.Get("apple");
    CHECK(entry.has_value() && ToString(entry->value) == "red" && !entry->deleted);

    list.Put(Entry{"apple", ToBytes("green-apple"), false});
    entry = list.Get("apple");
    CHECK(entry.has_value() && ToString(entry->value) == "green-apple");
    CHECK(list.Size() == static_cast<int64_t>(6 + 6 + 5 + 11 + 6 + 8));

    list.Put(Entry{"banana", {}, true});
    entry = list.Get("banana");
    CHECK(entry.has_value() && entry->deleted && entry->value.empty());

    const auto entries = list.Entries();
    CHECK(entries.size() == 3);
    CHECK(entries[0].key == "apple");
    CHECK(entries[1].key == "banana" && entries[1].deleted);
    CHECK(entries[2].key == "cherry");

    SkipList large_list(12);
    for (int index = 999; index >= 0; --index) {
        char key[16];
        std::snprintf(key, sizeof(key), "k%04d", index);
        large_list.Put(Entry{key, ToBytes(std::to_string(index)), false});
    }
    const auto all_entries = large_list.Entries();
    CHECK(all_entries.size() == 1000);
    for (int index = 0; index < 1000; ++index) {
        char key[16];
        std::snprintf(key, sizeof(key), "k%04d", index);
        CHECK(all_entries[static_cast<size_t>(index)].key == key);
        const auto got = large_list.Get(key);
        CHECK(got.has_value() && ToString(got->value) == std::to_string(index));
    }
}

void TestFileStateTransitions() {
    TempDir temp_dir("file_state");
    const auto file_path = temp_dir.path / "sample.bin";

    File default_file;
    CHECK(default_file.State() == FileState::Closed);
    CHECK(!default_file.IsOpen());

    File writable = File::OpenTruncateWrite(file_path);
    CHECK(writable.State() == FileState::Open);
    const uint8_t payload[4] = {'l', 'r', 'd', 'b'};
    writable.WriteAll(payload, sizeof(payload));
    writable.Sync();
    writable.Close();
    CHECK(writable.State() == FileState::Closed);

    File moved_from = File::OpenReadOnly(file_path);
    CHECK(moved_from.State() == FileState::Open);
    File moved_into = std::move(moved_from);
    CHECK(moved_from.State() == FileState::Closed);
    CHECK(moved_into.State() == FileState::Open);
    CHECK(moved_into.Size() == sizeof(payload));
    moved_into.Close();
    CHECK(moved_into.State() == FileState::Closed);

    bool threw_when_closed = false;
    try {
        (void)moved_into.Size();
    } catch (const std::exception&) {
        threw_when_closed = true;
    }
    CHECK(threw_when_closed);
}

void TestWAL() {
    TempDir temp_dir("wal");
    const auto wal_path = temp_dir.path / "wal.log";

    int missing_count = 0;
    WAL::Replay(wal_path, [&](Entry) { ++missing_count; });
    CHECK(missing_count == 0);

    {
        auto wal = WAL::Open(wal_path);
        wal->Write(Entry{"k1", ToBytes("v1"), false});
        wal->Write(Entry{"k2", ToBytes(""), false});
        wal->Write(Entry{"k3", {}, true});
        wal->Close();
    }

    std::vector<Entry> replayed;
    WAL::Replay(wal_path, [&](Entry entry) { replayed.push_back(std::move(entry)); });
    CHECK(replayed.size() == 3);
    CHECK(replayed[0].key == "k1" && ToString(replayed[0].value) == "v1" && !replayed[0].deleted);
    CHECK(replayed[1].key == "k2" && replayed[1].value.empty() && !replayed[1].deleted);
    CHECK(replayed[2].key == "k3" && replayed[2].deleted);

    {
        std::ofstream stream(wal_path, std::ios::binary | std::ios::app);
        const char truncated_tail[5] = {1, 2, 3, 4, 5};
        stream.write(truncated_tail, sizeof(truncated_tail));
    }
    replayed.clear();
    WAL::Replay(wal_path, [&](Entry entry) { replayed.push_back(std::move(entry)); });
    CHECK(replayed.size() == 3);

    {
        std::fstream stream(wal_path, std::ios::binary | std::ios::in | std::ios::out);
        stream.seekg(12);
        char byte = 0;
        stream.read(&byte, 1);
        byte ^= 0xFF;
        stream.seekp(12);
        stream.write(&byte, 1);
    }
    bool detected_corruption = false;
    try {
        WAL::Replay(wal_path, [&](Entry) {});
    } catch (const std::exception& error) {
        detected_corruption =
            std::string(error.what()).find("corruption detected at record 0") != std::string::npos;
    }
    CHECK(detected_corruption);
}

void TestSSTable() {
    TempDir temp_dir("sstable");
    const auto sstable_path = temp_dir.path / "00001.sst";

    {
        auto builder = SSTableBuilder::Open(sstable_path, 64);
        CHECK(builder->State() == SSTableBuilder::BuilderState::Writing);
        for (int index = 0; index < 100; ++index) {
            char key[16];
            std::snprintf(key, sizeof(key), "key-%03d", index);
            const bool is_deleted = (index % 10 == 0);
            builder->AppendEntry(Entry{
                key,
                is_deleted ? std::vector<uint8_t>{} : ToBytes("value-" + std::to_string(index)),
                is_deleted,
            });
        }
        builder->Finish();
        CHECK(builder->State() == SSTableBuilder::BuilderState::Finished);

        bool threw_after_finish = false;
        try {
            builder->AppendEntry(Entry{"extra", ToBytes("value"), false});
        } catch (const std::exception&) {
            threw_after_finish = true;
        }
        CHECK(threw_after_finish);
    }

    auto reader = SSTableReader::Open(sstable_path);
    CHECK(reader->Path() == sstable_path);
    CHECK(!reader->Get("key-").has_value());
    CHECK(!reader->Get("key-999").has_value());
    CHECK(!reader->Get("key-050x").has_value());

    SSTableReader::Cursor default_cursor;
    CHECK(default_cursor.State() == SSTableReader::Cursor::CursorState::Uninitialized);
    CHECK(!default_cursor.Valid());

    SSTableReader::Cursor cursor = reader->NewCursor();
    CHECK(cursor.State() == SSTableReader::Cursor::CursorState::Positioned);
    size_t iterated_count = 0;
    while (cursor.Valid()) {
        ++iterated_count;
        cursor.Next();
    }
    CHECK(iterated_count == 100);
    CHECK(cursor.State() == SSTableReader::Cursor::CursorState::Exhausted);

    CHECK(reader->Entries().size() == 100);

    std::atomic<ThreadCheckStatus> status{ThreadCheckStatus::Passed};
    std::vector<std::thread> threads;
    for (int thread_index = 0; thread_index < 4; ++thread_index) {
        threads.emplace_back([&, thread_index]() {
            for (int step = 0; step < 100; ++step) {
                const int key_index = (step + thread_index * 23) % 100;
                char key[16];
                std::snprintf(key, sizeof(key), "key-%03d", key_index);
                const auto got = reader->Get(key);
                if (!got.has_value()) {
                    status.store(ThreadCheckStatus::Failed);
                    return;
                }
                if (key_index % 10 == 0) {
                    if (!got->deleted) {
                        status.store(ThreadCheckStatus::Failed);
                        return;
                    }
                } else {
                    if (got->deleted || ToString(got->value) != "value-" + std::to_string(key_index)) {
                        status.store(ThreadCheckStatus::Failed);
                        return;
                    }
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    CHECK(status.load() == ThreadCheckStatus::Passed);
    reader->Close();
}

void TestDBPersistenceFlushAndCompaction() {
    TempDir temp_dir("db");
    const auto wal_path = temp_dir.path / "wal.log";

    {
        std::ofstream stale_temp(temp_dir.path / "99999.sst.tmp", std::ios::binary);
        stale_temp << "garbage";
    }

    {
        auto db = DB::Open(wal_path, 10, 256);
        CHECK(!std::filesystem::exists(temp_dir.path / "99999.sst.tmp"));

        for (int round = 0; round < 3; ++round) {
            for (int index = 0; index < 40; ++index) {
                const std::string key = "item-" + std::to_string(index);
                const std::string value =
                    "round-" + std::to_string(round) + "-val-" + std::to_string(index);
                db->Put(key, ToBytes(value));
                if (index % 10 == 9) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                }
            }
        }
        db->Close();
    }

    size_t sstable_count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(temp_dir.path)) {
        if (entry.path().extension() == ".sst") {
            ++sstable_count;
        }
    }
    CHECK(sstable_count >= 1);
    CHECK(sstable_count < DB::kCompactionThreshold);

    {
        auto db = DB::Open(wal_path, 10, 256);
        for (int index = 0; index < 40; ++index) {
            const std::string key = "item-" + std::to_string(index);
            const std::string expected = "round-2-val-" + std::to_string(index);
            const auto got = db->Get(key);
            CHECK(got.has_value());
            CHECK(ToString(*got) == expected);
            const auto got_string = db->GetString(key);
            CHECK(got_string.has_value() && *got_string == expected);
        }
        CHECK(!db->Get("does-not-exist").has_value());
        db->Close();
    }
}

void TestDBConcurrentGroupCommitAndCompaction() {
    TempDir temp_dir("db_concurrent");
    const auto wal_path = temp_dir.path / "wal.log";

    constexpr int kWriters = 4;
    constexpr int kKeysPerWriter = 60;

    {
        auto db = DB::Open(wal_path, 10, 512);
        std::atomic<ReaderLoopControl> reader_control{ReaderLoopControl::Running};
        std::atomic<ThreadCheckStatus> reader_status{ThreadCheckStatus::Passed};

        std::vector<std::thread> readers;
        for (int reader_id = 0; reader_id < 4; ++reader_id) {
            readers.emplace_back([&, reader_id]() {
                int step = 0;
                while (reader_control.load(std::memory_order_relaxed) == ReaderLoopControl::Running) {
                    const std::string key =
                        "w" + std::to_string((step + reader_id) % kWriters) +
                        "-k" + std::to_string(step % kKeysPerWriter);
                    const auto value = db->GetString(key);
                    if (value.has_value() && value->rfind("val-", 0) != 0) {
                        reader_status.store(ThreadCheckStatus::Failed);
                        return;
                    }
                    ++step;
                }
            });
        }

        std::vector<std::thread> writers;
        for (int writer_id = 0; writer_id < kWriters; ++writer_id) {
            writers.emplace_back([&, writer_id]() {
                for (int key_id = 0; key_id < kKeysPerWriter; ++key_id) {
                    const std::string key =
                        "w" + std::to_string(writer_id) + "-k" + std::to_string(key_id);
                    const std::string value =
                        "val-" + std::to_string(writer_id) + "-" + std::to_string(key_id);
                    db->Put(std::string_view(key), std::string_view(value));
                }
            });
        }

        for (auto& thread : writers) {
            thread.join();
        }
        reader_control.store(ReaderLoopControl::Stop, std::memory_order_relaxed);
        for (auto& thread : readers) {
            thread.join();
        }
        CHECK(reader_status.load() == ThreadCheckStatus::Passed);
        db->Close();
    }

    {
        auto db = DB::Open(wal_path, 10, 512);
        for (int writer_id = 0; writer_id < kWriters; ++writer_id) {
            for (int key_id = 0; key_id < kKeysPerWriter; ++key_id) {
                const std::string key =
                    "w" + std::to_string(writer_id) + "-k" + std::to_string(key_id);
                const std::string expected =
                    "val-" + std::to_string(writer_id) + "-" + std::to_string(key_id);
                const auto got = db->GetString(key);
                CHECK(got.has_value());
                CHECK(*got == expected);
            }
        }
        db->Close();
    }
}

void TestJsonAndHttpServer() {
    {
        const auto request =
            ParsePutRequest(R"({"key":"hello","value":"world","extra":[1,2,{"a":true}]})");
        CHECK(request.key == "hello" && request.value == "world");

        const auto escaped =
            ParsePutRequest(R"({"key":"k\n1","value":"\"\\\/\u0041\uD83D\uDE00"})");
        CHECK(escaped.key == "k\n1");
        CHECK(escaped.value == "\"\\/A\xF0\x9F\x98\x80");

        const auto null_value = ParsePutRequest(R"({"key":"k","value":null})");
        CHECK(null_value.key == "k" && null_value.value.empty());

        bool threw_for_non_string = false;
        try {
            (void)ParsePutRequest(R"({"key":123,"value":"x"})");
        } catch (const std::exception&) {
            threw_for_non_string = true;
        }
        CHECK(threw_for_non_string);
    }

    CHECK(UrlDecode("hello+world%21%2F%3F") == "hello world!/?");

    TempDir temp_dir("http");
    auto store = DB::Open(temp_dir.path / "wal.log", 10);
    HttpServer server;
    RegisterStoreRoutes(server, *store);

    const uint16_t port = server.Bind("127.0.0.1", 0);
    std::thread server_thread([&server]() { server.Serve(); });

    try {
        const std::string body = R"({"key":"hello world","value":"from c++"})";
        const std::string put_response = SendRawHttp(
            port,
            "POST /put HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
                std::to_string(body.size()) + "\r\n\r\n" + body);
        CHECK(put_response.find("HTTP/1.1 200 OK") == 0);
        CHECK(put_response.find("\r\n\r\nOK\n") != std::string::npos);

        const std::string get_response = SendRawHttp(
            port,
            "GET /get?key=hello+world HTTP/1.1\r\nHost: localhost\r\n\r\n");
        CHECK(get_response.find("HTTP/1.1 200 OK") == 0);
        CHECK(get_response.find("Content-Type: text/plain\r\n") != std::string::npos);
        CHECK(get_response.find("\r\n\r\nfrom c++") != std::string::npos);

        {
            const std::string first_request =
                "GET /get?key=hello+world HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n";
            const std::string second_request =
                "GET /get?key=hello+world HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
            const std::string keep_alive_response = SendRawHttp(port, first_request + second_request);
            const size_t first_status = keep_alive_response.find("HTTP/1.1 200 OK");
            const size_t second_status = keep_alive_response.find("HTTP/1.1 200 OK", first_status + 1);
            CHECK(first_status == 0);
            CHECK(second_status != std::string::npos);
            CHECK(keep_alive_response.find("Connection: keep-alive") != std::string::npos);
        }

        const std::string missing_response = SendRawHttp(
            port,
            "GET /get?key=nope HTTP/1.1\r\nHost: localhost\r\n\r\n");
        CHECK(missing_response.find("HTTP/1.1 404 Not Found") == 0);

        const std::string missing_param_response = SendRawHttp(
            port,
            "GET /get HTTP/1.1\r\nHost: localhost\r\n\r\n");
        CHECK(missing_param_response.find("HTTP/1.1 400 Bad Request") == 0);

        const std::string empty_key = R"({"key":"","value":"v"})";
        const std::string bad_put_response = SendRawHttp(
            port,
            "POST /put HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
                std::to_string(empty_key.size()) + "\r\n\r\n" + empty_key);
        CHECK(bad_put_response.find("HTTP/1.1 400 Bad Request") == 0);

        const std::string wrong_method_response = SendRawHttp(
            port,
            "GET /put HTTP/1.1\r\nHost: localhost\r\n\r\n");
        CHECK(wrong_method_response.find("HTTP/1.1 405 Method Not Allowed") == 0);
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
    {
        TempDir temp_dir("sstable_pread");
        const auto sstable_path = temp_dir.path / "00001.sst";
        {
            auto builder = SSTableBuilder::Open(sstable_path, 64);
            for (int index = 0; index < 40; ++index) {
                char key[16];
                std::snprintf(key, sizeof(key), "p-%03d", index);
                builder->AppendEntry(Entry{key, ToBytes("pv-" + std::to_string(index)), false});
            }
            builder->Finish();
        }
        auto reader = SSTableReader::Open(sstable_path, SSTableReader::ReadMode::kPread);
        for (int index = 0; index < 40; ++index) {
            char key[16];
            std::snprintf(key, sizeof(key), "p-%03d", index);
            const auto got = reader->Get(key);
            CHECK(got.has_value() && !got->deleted && ToString(got->value) == "pv-" + std::to_string(index));
        }
        CHECK(!reader->Get("p-999").has_value());
        CHECK(reader->Entries().size() == 40);
        reader->Close();
    }

    HttpServer server;
    CHECK(server.State() == HttpServer::ServerState::kIdle);
    server.Handle("POST", "/echo", [](const HttpRequest& request) -> HttpResponse {
        return HttpResponse{200, "text/plain", request.body};
    });

    const uint16_t port = server.Bind("127.0.0.1", 0);
    CHECK(server.State() == HttpServer::ServerState::kBound);
    std::thread server_thread([&server]() { server.Serve(); });

    try {
        const std::string chunked_request =
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n"
            "Connection: keep-alive\r\n\r\n"
            "5\r\nhello\r\n6\r\n world\r\n0\r\nX-Trailer: ok\r\n\r\n";
        const std::string fixed_request =
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n"
            "Connection: close\r\n\r\ndone";
        const std::string response = SendRawHttp(port, chunked_request + fixed_request);
        CHECK(response.find("hello world") != std::string::npos);
        CHECK(response.find("done") != std::string::npos);

        const std::string conflicting_length_response = SendRawHttp(
            port,
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n"
            "Content-Length: 8\r\n\r\ntest");
        CHECK(conflicting_length_response.find("HTTP/1.1 400 Bad Request") == 0);
    } catch (...) {
        server.Stop();
        server_thread.join();
        throw;
    }

    server.Stop();
    server_thread.join();
    CHECK(server.State() == HttpServer::ServerState::kStopped);
}

}

int main() {
    try {
        TestEncodingAndCrc32();
        TestSkipList();
        TestFileStateTransitions();
        TestWAL();
        TestSSTable();
        TestDBPersistenceFlushAndCompaction();
        TestDBConcurrentGroupCommitAndCompaction();
        TestJsonAndHttpServer();
        TestPreadSSTableAndHttpFsm();
    } catch (const std::exception& error) {
        std::cerr << "TEST FAILED: " << error.what() << '\n';
        return 1;
    }
    std::cout << "All LRdb C++ tests passed!\n";
    return 0;
}
