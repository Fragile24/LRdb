#include "db.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <unordered_set>

namespace lrdb {

namespace {

std::string FormatSSTableName(uint64_t id) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%05llu.sst", static_cast<unsigned long long>(id));
    return std::string(buf);
}

bool ParseSSTableID(const std::string& filename, uint64_t& id) {
    unsigned long long parsed = 0;
    int consumed = 0;
    if (std::sscanf(filename.c_str(), "%llu.sst%n", &parsed, &consumed) == 1 &&
        static_cast<size_t>(consumed) == filename.size()) {
        id = static_cast<uint64_t>(parsed);
        return true;
    }
    return false;
}

bool EndsWith(std::string_view value, std::string_view suffix) {
    return value.size() >= suffix.size() &&
           value.substr(value.size() - suffix.size()) == suffix;
}

std::filesystem::path MakeOldWalPath(const std::filesystem::path& wal_path) {
    std::filesystem::path p = wal_path;
    p += ".old";
    return p;
}

}  // namespace

DB::DB(
    std::shared_ptr<SkipList> memtable,
    std::unique_ptr<WAL> wal,
    std::filesystem::path wal_path,
    std::filesystem::path dir,
    uint64_t next_id,
    SSTableList sstables,
    int max_level,
    int64_t memtable_size_limit)
    : memtable_(std::move(memtable)),
      wal_(std::move(wal)),
      wal_path_(std::move(wal_path)),
      wal_old_path_(MakeOldWalPath(wal_path_)),
      dir_(std::move(dir)),
      next_id_(next_id),
      sstables_(std::move(sstables)),
      max_level_(max_level),
      memtable_size_limit_(memtable_size_limit) {
    wal_batch_buf_.reserve(64 * 1024);
    bg_worker_ = std::thread([this]() { BackgroundLoop(); });
}

DB::~DB() noexcept {
    try {
        Close();
    } catch (...) {
    }
}

std::unique_ptr<DB> DB::Open(
    const std::filesystem::path& wal_path,
    int max_level,
    int64_t memtable_size_limit) {
    auto mem = std::make_shared<SkipList>(max_level);

    const auto old_wal_path = MakeOldWalPath(wal_path);
    auto replay_fn = [&mem](std::string_view key, const uint8_t* val, size_t val_len, bool deleted) {
        mem->Put(key, val, val_len, deleted);
    };
    WAL::ReplayRaw(old_wal_path, replay_fn);
    WAL::ReplayRaw(wal_path, replay_fn);

    std::filesystem::path dir = wal_path.parent_path();
    if (dir.empty()) {
        dir = ".";
    }

    auto [sstables, next_id] = LoadSSTables(dir);
    auto wal = WAL::Open(wal_path);

    return std::unique_ptr<DB>(new DB(
        std::move(mem),
        std::move(wal),
        wal_path,
        std::move(dir),
        next_id,
        std::move(sstables),
        max_level,
        memtable_size_limit));
}

std::pair<DB::SSTableList, uint64_t> DB::LoadSSTables(
    const std::filesystem::path& dir) {
    std::vector<std::filesystem::path> sst_paths;
    std::error_code ec;

    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) {
            break;
        }
        const auto path = entry.path();
        const std::string name = path.filename().string();
        if (EndsWith(name, ".sst.tmp")) {
            std::error_code rm_ec;
            std::filesystem::remove(path, rm_ec);
            continue;
        }
        if (EndsWith(name, ".sst")) {
            sst_paths.push_back(path);
        }
    }

    std::sort(sst_paths.begin(), sst_paths.end(), [](const auto& a, const auto& b) {
        return a.string() < b.string();
    });

    SSTableList readers;
    readers.reserve(sst_paths.size());
    uint64_t next_id = 0;
    for (const auto& path : sst_paths) {
        uint64_t id = 0;
        if (ParseSSTableID(path.filename().string(), id) && id >= next_id) {
            next_id = id + 1;
        }
        readers.push_back(SSTableReader::Open(path));
    }
    return {std::move(readers), next_id};
}

void DB::Put(std::string key, std::vector<uint8_t> value) {
    PutInternal(key, value.data(), value.size(), false);
}

void DB::Put(std::string_view key, std::string_view value) {
    PutInternal(key, reinterpret_cast<const uint8_t*>(value.data()), value.size(), false);
}

void DB::PutInternal(
    std::string_view key,
    const uint8_t* value,
    size_t value_len,
    bool deleted) {
    WriteRequest req{key, value, value_len, deleted, false, nullptr};
    std::vector<WriteRequest*> batch;

    {
        std::unique_lock<std::mutex> lock(gc_mu_);
        if (gc_closed_) {
            throw std::runtime_error("database is closed");
        }
        gc_queue_.push_back(&req);
        if (gc_leader_coalescing_ && gc_queue_.size() >= gc_last_batch_size_) {
            gc_cv_.notify_all();
        }
        gc_cv_.wait(lock, [&]() {
            return req.done || (!gc_leader_active_ && !gc_queue_.empty() && gc_queue_.front() == &req);
        });
        if (req.done) {
            if (req.error) {
                std::rethrow_exception(req.error);
            }
            return;
        }

        gc_leader_active_ = true;

        // Avoid 1-vs-(N-1) group-commit ping-pong under concurrent writers:
        // briefly wait up to 150us for recently active concurrent peers to enqueue.
        if (gc_last_batch_size_ > 1 && gc_queue_.size() < gc_last_batch_size_) {
            gc_leader_coalescing_ = true;
            gc_cv_.wait_for(lock, std::chrono::microseconds(150), [&]() {
                return gc_queue_.size() >= gc_last_batch_size_ || gc_closed_;
            });
            gc_leader_coalescing_ = false;
        }

        constexpr size_t kMaxBatchSize = 1024;
        const size_t n = std::min(gc_queue_.size(), kMaxBatchSize);
        gc_last_batch_size_ = n;
        batch.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            batch.push_back(gc_queue_.front());
            gc_queue_.pop_front();
        }
    }

    bool trigger_flush = false;
    std::exception_ptr batch_error;

    try {
        // 1. Serialize entire batch and perform a SINGLE durable WAL write + fsync
        //    WITHOUT holding rw_lock_ (readers continue at full multi-core speed!).
        wal_batch_buf_.clear();
        for (const WriteRequest* w : batch) {
            WAL::EncodeRecord(wal_batch_buf_, w->key, w->value, w->value_len, w->deleted);
        }
        wal_->WriteRaw(wal_batch_buf_.data(), wal_batch_buf_.size(), true);

        // 2. Apply batch to in-memory SkipList under brief WriteGuard.
        {
            StripedRWLock::WriteGuard lock(rw_lock_);
            for (const WriteRequest* w : batch) {
                memtable_->Put(w->key, w->value, w->value_len, w->deleted);
            }
            if (memtable_->Size() >= memtable_size_limit_ && immutable_ == nullptr) {
                immutable_ = std::move(memtable_);
                memtable_ = std::make_shared<SkipList>(max_level_);
                trigger_flush = true;
            }
        }

        // 3. Rotate WAL outside rw_lock_ (only active gc_leader touches wal_).
        if (trigger_flush) {
            std::error_code ec;
            if (!std::filesystem::exists(wal_old_path_, ec) && !ec) {
                wal_->Close();
                std::filesystem::rename(wal_path_, wal_old_path_, ec);
                wal_ = WAL::Open(wal_path_);
                if (!ec) {
                    std::lock_guard<std::mutex> bg_lock(bg_mu_);
                    has_rotated_wal_ = true;
                }
            }
        }
    } catch (...) {
        batch_error = std::current_exception();
    }

    // 4. Complete all requests in the batch and wake next group-commit leader.
    {
        std::lock_guard<std::mutex> lock(gc_mu_);
        for (WriteRequest* w : batch) {
            w->error = batch_error;
            w->done = true;
        }
        gc_leader_active_ = false;
    }
    gc_cv_.notify_all();

    if (trigger_flush) {
        {
            std::lock_guard<std::mutex> bg_lock(bg_mu_);
            flush_requested_ = true;
        }
        bg_cv_.notify_one();
    }

    if (batch_error) {
        std::rethrow_exception(batch_error);
    }
}

std::optional<std::vector<uint8_t>> DB::Get(std::string_view key) const {
    const uint64_t hash = HashKey64(key);
    const uint64_t prefix = SkipList::KeyPrefix(key);
    std::vector<uint8_t> out;
    bool deleted = false;

    StripedRWLock::ReadGuard lock(rw_lock_);
    if (closed_) {
        return std::nullopt;
    }

    if (memtable_->Count() > 0 &&
        memtable_->GetValueWithHash(key, hash, prefix, out, deleted)) {
        if (deleted) {
            return std::nullopt;
        }
        return out;
    }
    if (immutable_ != nullptr && immutable_->Count() > 0 &&
        immutable_->GetValueWithHash(key, hash, prefix, out, deleted)) {
        if (deleted) {
            return std::nullopt;
        }
        return out;
    }

    // Safe to call GetValueLocked: StripedRWLock::ReadGuard prevents CompactSSTables/Close
    // from closing any reader in sstables_ while we hold the guard.
    for (size_t i = sstables_.size(); i > 0; --i) {
        try {
            if (sstables_[i - 1]->GetValueLocked(key, hash, prefix, out, deleted)) {
                if (deleted) {
                    return std::nullopt;
                }
                return out;
            }
        } catch (...) {
            continue;
        }
    }
    return std::nullopt;
}

std::optional<std::string> DB::GetString(std::string_view key) const {
    const uint64_t hash = HashKey64(key);
    const uint64_t prefix = SkipList::KeyPrefix(key);
    std::string out;
    bool deleted = false;

    StripedRWLock::ReadGuard lock(rw_lock_);
    if (closed_) {
        return std::nullopt;
    }

    if (memtable_->Count() > 0 &&
        memtable_->GetStringWithHash(key, hash, prefix, out, deleted)) {
        if (deleted) {
            return std::nullopt;
        }
        return out;
    }
    if (immutable_ != nullptr && immutable_->Count() > 0 &&
        immutable_->GetStringWithHash(key, hash, prefix, out, deleted)) {
        if (deleted) {
            return std::nullopt;
        }
        return out;
    }

    for (size_t i = sstables_.size(); i > 0; --i) {
        try {
            if (sstables_[i - 1]->GetStringLocked(key, hash, prefix, out, deleted)) {
                if (deleted) {
                    return std::nullopt;
                }
                return out;
            }
        } catch (...) {
            continue;
        }
    }
    return std::nullopt;
}

void DB::BackgroundLoop() {
    while (true) {
        {
            std::unique_lock<std::mutex> lock(bg_mu_);
            bg_cv_.wait(lock, [this]() { return flush_requested_ || stop_bg_; });
            if (!flush_requested_ && stop_bg_) {
                return;
            }
            flush_requested_ = false;
        }

        try {
            Flush();
        } catch (const std::exception& e) {
            // A failed flush is recoverable: the WAL still has the data.
            std::cerr << "background flush failed: " << e.what() << '\n';
        }
    }
}

void DB::Flush() {
    std::shared_ptr<SkipList> mem;
    std::filesystem::path sst_path;
    bool remove_old_wal = false;
    {
        StripedRWLock::WriteGuard lock(rw_lock_);
        if (immutable_ == nullptr) {
            return;
        }
        mem = immutable_;
        sst_path = dir_ / FormatSSTableName(next_id_++);
    }
    {
        std::lock_guard<std::mutex> bg_lock(bg_mu_);
        remove_old_wal = has_rotated_wal_;
    }

    auto reader = WriteMemtableAtomically(sst_path, *mem);

    {
        StripedRWLock::WriteGuard lock(rw_lock_);
        sstables_.push_back(std::move(reader));
        if (immutable_ == mem) {
            immutable_.reset();
        }
    }

    if (remove_old_wal) {
        std::error_code ec;
        std::filesystem::remove(wal_old_path_, ec);
        std::lock_guard<std::mutex> bg_lock(bg_mu_);
        has_rotated_wal_ = false;
    }

    MaybeCompact();
}

void DB::MaybeCompact() {
    SSTableList readers;
    std::filesystem::path sst_path;
    {
        StripedRWLock::WriteGuard lock(rw_lock_);
        if (sstables_.size() < kCompactionThreshold || compacting_) {
            return;
        }
        readers = sstables_;
        sst_path = dir_ / FormatSSTableName(next_id_++);
        compacting_ = true;
    }

    struct CompactionGuard {
        DB* db;
        ~CompactionGuard() {
            StripedRWLock::WriteGuard lock(db->rw_lock_);
            db->compacting_ = false;
        }
    } guard{this};

    CompactSSTables(readers, sst_path);
}

void DB::CompactSSTables(
    const SSTableList& readers,
    const std::filesystem::path& sst_path) {
    std::filesystem::path tmp_path = sst_path;
    tmp_path += ".tmp";

    std::error_code rm_ec;
    std::filesystem::remove(tmp_path, rm_ec);

    std::shared_ptr<SSTableReader> new_reader;
    size_t written_entries = 0;

    {
        std::vector<SSTableReader::Cursor> cursors;
        cursors.reserve(readers.size());
        for (const auto& reader : readers) {
            cursors.push_back(reader->NewCursor());
        }

        std::unique_ptr<SSTableBuilder> builder;
        bool finished = false;
        try {
            while (true) {
                size_t best_idx = cursors.size();
                std::string_view min_key;
                for (size_t i = 0; i < cursors.size(); ++i) {
                    if (!cursors[i].Valid()) {
                        continue;
                    }
                    const std::string_view k = cursors[i].Key();
                    if (best_idx == cursors.size()) {
                        best_idx = i;
                        min_key = k;
                    } else {
                        const int cmp = k.compare(min_key);
                        if (cmp <= 0) {
                            best_idx = i;
                            min_key = k;
                        }
                    }
                }
                if (best_idx == cursors.size()) {
                    break;
                }

                if (!cursors[best_idx].Deleted()) {
                    if (!builder) {
                        builder = SSTableBuilder::Open(tmp_path, kDefaultSSTableBlockSize);
                    }
                    builder->AppendEntry(
                        min_key,
                        cursors[best_idx].ValuePtr(),
                        cursors[best_idx].ValueLen(),
                        false);
                    ++written_entries;
                }

                for (size_t i = 0; i < cursors.size(); ++i) {
                    if (i != best_idx && cursors[i].Valid() && cursors[i].Key() == min_key) {
                        cursors[i].Next();
                    }
                }
                cursors[best_idx].Next();
            }

            if (builder) {
                builder->Finish();
                finished = true;
            }
        } catch (...) {
            if (builder && !finished) {
                try {
                    builder->Close();
                } catch (...) {
                }
            }
            std::filesystem::remove(tmp_path, rm_ec);
            throw;
        }
    }

    if (written_entries > 0) {
        try {
            std::filesystem::rename(tmp_path, sst_path);
            new_reader = SSTableReader::Open(sst_path);
        } catch (...) {
            std::filesystem::remove(tmp_path, rm_ec);
            std::filesystem::remove(sst_path, rm_ec);
            throw;
        }
    }

    std::unordered_set<const SSTableReader*> compacted;
    compacted.reserve(readers.size());
    for (const auto& reader : readers) {
        compacted.insert(reader.get());
    }

    {
        StripedRWLock::WriteGuard lock(rw_lock_);
        SSTableList next_tables;
        next_tables.reserve(sstables_.size());
        if (new_reader != nullptr) {
            next_tables.push_back(std::move(new_reader));
        }
        for (auto& reader : sstables_) {
            if (compacted.find(reader.get()) == compacted.end()) {
                next_tables.push_back(std::move(reader));
            }
        }
        sstables_ = std::move(next_tables);
    }

    std::string first_error;
    for (const auto& reader : readers) {
        try {
            reader->Close();
        } catch (const std::exception& e) {
            if (first_error.empty()) {
                first_error = e.what();
            }
        }
        std::error_code ec;
        std::filesystem::remove(reader->Path(), ec);
        if (ec && first_error.empty()) {
            first_error = ec.message();
        }
    }
    if (!first_error.empty()) {
        throw std::runtime_error(first_error);
    }
}

std::shared_ptr<SSTableReader> DB::WriteMemtableAtomically(
    const std::filesystem::path& sst_path,
    const SkipList& mem) {
    std::filesystem::path tmp_path = sst_path;
    tmp_path += ".tmp";

    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);

    auto builder = SSTableBuilder::Open(tmp_path, kDefaultSSTableBlockSize);
    bool finished = false;
    try {
        mem.ForEach([&builder](std::string_view key, const uint8_t* val, size_t val_len, bool deleted) {
            builder->AppendEntry(key, val, val_len, deleted);
        });
        builder->Finish();
        finished = true;
    } catch (...) {
        if (!finished) {
            try {
                builder->Close();
            } catch (...) {
            }
        }
        std::filesystem::remove(tmp_path, ec);
        throw;
    }

    try {
        std::filesystem::rename(tmp_path, sst_path);
    } catch (...) {
        std::filesystem::remove(tmp_path, ec);
        throw;
    }
    return SSTableReader::Open(sst_path);
}

void DB::Close() {
    {
        std::lock_guard<std::mutex> bg_lock(bg_mu_);
        stop_bg_ = true;
    }
    bg_cv_.notify_one();

    if (bg_worker_.joinable()) {
        bg_worker_.join();
    }

    {
        std::unique_lock<std::mutex> lock(gc_mu_);
        gc_closed_ = true;
        gc_cv_.notify_all();
        gc_cv_.wait(lock, [this]() { return !gc_leader_active_ && gc_queue_.empty(); });
    }

    StripedRWLock::WriteGuard lock(rw_lock_);
    if (closed_) {
        return;
    }
    closed_ = true;

    std::string first_error;
    if (wal_ != nullptr) {
        try {
            wal_->Close();
        } catch (const std::exception& e) {
            first_error = e.what();
        }
    }
    for (const auto& reader : sstables_) {
        try {
            reader->Close();
        } catch (const std::exception& e) {
            if (first_error.empty()) {
                first_error = e.what();
            }
        }
    }
    if (!first_error.empty()) {
        throw std::runtime_error(first_error);
    }
}

}  // namespace lrdb
