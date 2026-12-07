#pragma once

#include "memtable.hpp"
#include "record.hpp"
#include "sstable.hpp"
#include "wal.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace lrdb {

// Scalable cache-line-striped reader-writer lock: zero cross-core contention for readers.
class StripedRWLock {
public:
    static constexpr size_t kNumStripes = 32;

    class ReadGuard {
    public:
        explicit ReadGuard(const StripedRWLock& lock) noexcept : lock_(lock) {
            const uintptr_t sp = reinterpret_cast<uintptr_t>(this);
            stripe_ = ((sp >> 16) ^ (sp >> 22)) & (kNumStripes - 1);
            while (true) {
                while (lock_.writer_active_.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                lock_.stripes_[stripe_].readers.fetch_add(1, std::memory_order_seq_cst);
                if (!lock_.writer_active_.load(std::memory_order_seq_cst)) {
                    return;
                }
                lock_.stripes_[stripe_].readers.fetch_sub(1, std::memory_order_release);
            }
        }
        ~ReadGuard() noexcept {
            lock_.stripes_[stripe_].readers.fetch_sub(1, std::memory_order_release);
        }

        ReadGuard(const ReadGuard&) = delete;
        ReadGuard& operator=(const ReadGuard&) = delete;

    private:
        const StripedRWLock& lock_;
        size_t stripe_;
    };

    class WriteGuard {
    public:
        explicit WriteGuard(StripedRWLock& lock) : lock_(lock), wlock_(lock.writer_mu_) {
            lock_.writer_active_.store(true, std::memory_order_seq_cst);
            for (size_t i = 0; i < kNumStripes; ++i) {
                while (lock_.stripes_[i].readers.load(std::memory_order_seq_cst) > 0) {
                    std::this_thread::yield();
                }
            }
        }
        ~WriteGuard() noexcept {
            lock_.writer_active_.store(false, std::memory_order_release);
        }

        WriteGuard(const WriteGuard&) = delete;
        WriteGuard& operator=(const WriteGuard&) = delete;

    private:
        StripedRWLock& lock_;
        std::unique_lock<std::mutex> wlock_;
    };

private:
    struct alignas(64) Stripe {
        std::atomic<int64_t> readers{0};
    };

    mutable Stripe stripes_[kNumStripes];
    std::atomic<bool> writer_active_{false};
    std::mutex writer_mu_;
};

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
    void Put(std::string_view key, std::string_view value);
    std::optional<std::vector<uint8_t>> Get(std::string_view key) const;
    std::optional<std::string> GetString(std::string_view key) const;
    void Close();

private:
    using SSTableList = std::vector<std::shared_ptr<SSTableReader>>;

    struct WriteRequest {
        std::string_view key;
        const uint8_t* value = nullptr;
        size_t value_len = 0;
        bool deleted = false;
        bool done = false;
        std::exception_ptr error;
    };

    DB(std::shared_ptr<SkipList> memtable,
       std::unique_ptr<WAL> wal,
       std::filesystem::path wal_path,
       std::filesystem::path dir,
       uint64_t next_id,
       SSTableList sstables,
       int max_level,
       int64_t memtable_size_limit);

    void PutInternal(std::string_view key, const uint8_t* value, size_t value_len, bool deleted);
    void BackgroundLoop();
    void Flush();
    void MaybeCompact();
    void CompactSSTables(
        const SSTableList& readers,
        const std::filesystem::path& sst_path);

    static std::pair<SSTableList, uint64_t> LoadSSTables(
        const std::filesystem::path& dir);
    static std::shared_ptr<SSTableReader> WriteMemtableAtomically(
        const std::filesystem::path& sst_path,
        const SkipList& mem);

    std::shared_ptr<SkipList> memtable_;
    std::shared_ptr<SkipList> immutable_;
    std::unique_ptr<WAL> wal_;
    std::filesystem::path wal_path_;
    std::filesystem::path wal_old_path_;
    std::filesystem::path dir_;
    uint64_t next_id_ = 0;
    SSTableList sstables_;
    int max_level_ = 10;
    int64_t memtable_size_limit_ = kDefaultMemTableSizeLimit;
    bool compacting_ = false;
    bool closed_ = false;
    bool has_rotated_wal_ = false;

    mutable StripedRWLock rw_lock_;

    // Group-commit write queue (decouples WAL fsync from rw_lock_ so reads never block on fsync).
    std::mutex gc_mu_;
    std::condition_variable gc_cv_;
    std::deque<WriteRequest*> gc_queue_;
    bool gc_leader_active_ = false;
    bool gc_leader_coalescing_ = false;
    size_t gc_last_batch_size_ = 1;
    bool gc_closed_ = false;
    std::vector<uint8_t> wal_batch_buf_;

    std::mutex bg_mu_;
    std::condition_variable bg_cv_;
    bool flush_requested_ = false;
    bool stop_bg_ = false;
    std::thread bg_worker_;
};

}  // namespace lrdb
