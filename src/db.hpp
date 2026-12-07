#pragma once

#include "memtable.hpp"
#include "record.hpp"
#include "sstable.hpp"
#include "wal.hpp"

#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace lrdb {

class DB {
public:
    static constexpr int64_t kDefaultMemTableSizeLimit = 4LL * 1024LL * 1024LL;
    static constexpr uint64_t kDefaultSSTableBlockSize = 4096;
    static constexpr size_t kCompactionThreshold = 4;

    // Open opens (or creates) a database stored alongside wal_path.
    static std::unique_ptr<DB> Open(
        const std::filesystem::path& wal_path,
        int max_level,
        int64_t memtable_size_limit = kDefaultMemTableSizeLimit);

    ~DB() noexcept;

    DB(const DB&) = delete;
    DB& operator=(const DB&) = delete;

    void Put(std::string key, std::vector<uint8_t> value);
    std::optional<std::vector<uint8_t>> Get(std::string_view key) const;
    void Close();

private:
    DB(std::shared_ptr<SkipList> memtable,
       std::unique_ptr<WAL> wal,
       std::filesystem::path dir,
       uint64_t next_id,
       std::vector<std::shared_ptr<SSTableReader>> sstables,
       int max_level,
       int64_t memtable_size_limit);

    void BackgroundLoop();
    void Flush();
    void MaybeCompact();
    void CompactSSTables(
        const std::vector<std::shared_ptr<SSTableReader>>& readers,
        const std::filesystem::path& sst_path);

    static std::pair<std::vector<std::shared_ptr<SSTableReader>>, uint64_t> LoadSSTables(
        const std::filesystem::path& dir);
    static std::shared_ptr<SSTableReader> WriteSSTableAtomically(
        const std::filesystem::path& sst_path,
        const std::vector<Entry>& entries);

    std::shared_ptr<SkipList> memtable_;
    std::shared_ptr<SkipList> immutable_;
    std::unique_ptr<WAL> wal_;
    std::filesystem::path dir_;
    uint64_t next_id_ = 0;
    std::vector<std::shared_ptr<SSTableReader>> sstables_;
    int max_level_ = 10;
    int64_t memtable_size_limit_ = kDefaultMemTableSizeLimit;
    bool compacting_ = false;
    bool closed_ = false;

    mutable std::shared_mutex mu_;

    std::mutex bg_mu_;
    std::condition_variable bg_cv_;
    bool flush_requested_ = false;
    bool stop_bg_ = false;
    std::thread bg_worker_;
};

}  // namespace lrdb
