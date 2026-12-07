#include "db.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <unordered_set>

namespace lrdb {

namespace {

// RAII cleanup guard for staged .tmp files: removes the staging file on scope exit
// unless explicitly disarmed via Commit() after atomic rename.
class TempFileGuard {
public:
    explicit TempFileGuard(std::filesystem::path path) noexcept : path_(std::move(path)) {}
    ~TempFileGuard() noexcept {
        if (armed_) {
            std::error_code ec;
            std::filesystem::remove(path_, ec);
        }
    }

    void Commit() noexcept { armed_ = false; }

    TempFileGuard(const TempFileGuard&) = delete;
    TempFileGuard& operator=(const TempFileGuard&) = delete;

private:
    std::filesystem::path path_;
    bool armed_ = true;
};

// RAII cleanup guard ensuring an SSTableBuilder's file handle is closed before
// any TempFileGuard removes the staged .tmp file on Windows.
class BuilderCloseGuard {
public:
    explicit BuilderCloseGuard(std::unique_ptr<SSTableBuilder>& builder) noexcept
        : builder_(builder) {}
    ~BuilderCloseGuard() noexcept {
        if (armed_ && builder_ != nullptr) {
            try {
                builder_->Close();
            } catch (...) {
            }
        }
    }

    void Disarm() noexcept { armed_ = false; }

    BuilderCloseGuard(const BuilderCloseGuard&) = delete;
    BuilderCloseGuard& operator=(const BuilderCloseGuard&) = delete;

private:
    std::unique_ptr<SSTableBuilder>& builder_;
    bool armed_ = true;
};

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
    std::error_code ec;
    const bool old_wal_exists = std::filesystem::exists(old_wal_path, ec);
    if (ec) {
        throw std::runtime_error("stat WAL " + old_wal_path.string() + ": " + ec.message());
    }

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

    std::unique_ptr<WAL> wal;
    if (old_wal_exists) {
        if (mem->Count() > 0) {
            const auto sst_path = dir / FormatSSTableName(next_id++);
            sstables.push_back(WriteMemtableAtomically(sst_path, *mem));
            mem = std::make_shared<SkipList>(max_level);
        }
        std::filesystem::remove(old_wal_path, ec);
        if (ec) {
            throw std::runtime_error("remove old WAL " + old_wal_path.string() + ": " + ec.message());
        }
        wal = WAL::OpenTruncate(wal_path);
    } else {
        wal = WAL::Open(wal_path);
    }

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
    struct SSTableFile {
        std::filesystem::path path;
        std::string filename;
        uint64_t id = 0;
        bool has_id = false;
    };
    std::vector<SSTableFile> sst_files;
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
            SSTableFile sf;
            sf.path = path;
            sf.filename = name;
            sf.has_id = ParseSSTableID(name, sf.id);
            sst_files.push_back(std::move(sf));
        }
    }

    std::sort(sst_files.begin(), sst_files.end(), [](const SSTableFile& a, const SSTableFile& b) {
        if (a.has_id != b.has_id) {
            return a.has_id > b.has_id;
        }
        if (a.has_id && a.id != b.id) {
            return a.id < b.id;
        }
        return a.filename < b.filename;
    });

    SSTableList readers;
    readers.reserve(sst_files.size());
    uint64_t next_id = 0;
    for (const auto& sf : sst_files) {
        if (sf.has_id && sf.id >= next_id) {
            next_id = sf.id + 1;
        }
        readers.push_back(SSTableReader::Open(sf.path));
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
    WAL::ValidateRecordSize(key.size(), value_len);

    WriteRequest req{key, value, value_len, deleted, false, nullptr};
    constexpr size_t kMaxBatchSize = 1024;
    WriteRequest* batch[kMaxBatchSize];
    size_t batch_size = 0;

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

        if (gc_last_batch_size_ > 1 && gc_queue_.size() < gc_last_batch_size_) {
            gc_leader_coalescing_ = true;
            gc_cv_.wait_for(lock, std::chrono::microseconds(150), [&]() {
                return gc_queue_.size() >= gc_last_batch_size_ || gc_closed_;
            });
            gc_leader_coalescing_ = false;
        }

        batch_size = std::min(gc_queue_.size(), kMaxBatchSize);
        gc_last_batch_size_ = batch_size;
        for (size_t i = 0; i < batch_size; ++i) {
            batch[i] = gc_queue_.front();
            gc_queue_.pop_front();
        }
    }

    bool trigger_flush = false;
    std::exception_ptr batch_error;

    try {
        if (wal_ == nullptr || !wal_->IsOpen()) {
            wal_ = WAL::Open(wal_path_);
        }

        // 1. Serialize entire batch and perform a SINGLE durable WAL write + fsync
        //    WITHOUT holding rw_lock_ (readers continue concurrently under shared_lock).
        wal_batch_buf_.clear();
        for (size_t i = 0; i < batch_size; ++i) {
            const WriteRequest* w = batch[i];
            WAL::EncodeRecord(wal_batch_buf_, w->key, w->value, w->value_len, w->deleted);
        }
        wal_->WriteRaw(wal_batch_buf_.data(), wal_batch_buf_.size(), true);

        // 2. Apply batch to in-memory SkipList under brief unique_lock<shared_mutex>.
        {
            std::unique_lock<std::shared_mutex> lock(rw_lock_);
            for (size_t i = 0; i < batch_size; ++i) {
                const WriteRequest* w = batch[i];
                memtable_->Put(w->key, w->value, w->value_len, w->deleted);
            }
            if (memtable_->Size() >= memtable_size_limit_ && immutable_ == nullptr) {
                immutable_ = std::move(memtable_);
                memtable_ = std::make_shared<SkipList>(max_level_);
                trigger_flush = true;
            }
        }
    } catch (...) {
        batch_error = std::current_exception();
    }

    // 3. Best-effort WAL rotation outside rw_lock_ (only active gc_leader touches wal_).
    if (trigger_flush && !batch_error) {
        try {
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
        } catch (const std::exception& e) {
            std::cerr << "WAL rotation failed: " << e.what() << '\n';
        }
    }

    // 4. Complete all requests in the batch and wake next group-commit leader.
    {
        std::lock_guard<std::mutex> lock(gc_mu_);
        for (size_t i = 0; i < batch_size; ++i) {
            batch[i]->error = batch_error;
            batch[i]->done = true;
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

    std::shared_lock<std::shared_mutex> lock(rw_lock_);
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

    for (size_t i = sstables_.size(); i > 0; --i) {
        if (sstables_[i - 1]->GetValueLocked(key, hash, prefix, out, deleted)) {
            if (deleted) {
                return std::nullopt;
            }
            return out;
        }
    }
    return std::nullopt;
}

std::optional<std::string> DB::GetString(std::string_view key) const {
    const uint64_t hash = HashKey64(key);
    const uint64_t prefix = SkipList::KeyPrefix(key);
    std::string out;
    bool deleted = false;

    std::shared_lock<std::shared_mutex> lock(rw_lock_);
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
        if (sstables_[i - 1]->GetStringLocked(key, hash, prefix, out, deleted)) {
            if (deleted) {
                return std::nullopt;
            }
            return out;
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
        std::unique_lock<std::shared_mutex> lock(rw_lock_);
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
        std::unique_lock<std::shared_mutex> lock(rw_lock_);
        sstables_.push_back(std::move(reader));
    }

    if (remove_old_wal) {
        std::error_code ec;
        std::filesystem::remove(wal_old_path_, ec);
        if (!ec) {
            std::lock_guard<std::mutex> bg_lock(bg_mu_);
            has_rotated_wal_ = false;
        }
    }

    {
        std::unique_lock<std::shared_mutex> lock(rw_lock_);
        if (immutable_ == mem) {
            immutable_.reset();
        }
    }

    MaybeCompact();
}

void DB::MaybeCompact() {
    SSTableList readers;
    std::filesystem::path sst_path;
    {
        std::unique_lock<std::shared_mutex> lock(rw_lock_);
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
            std::unique_lock<std::shared_mutex> lock(db->rw_lock_);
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

    {
        std::error_code rm_ec;
        std::filesystem::remove(tmp_path, rm_ec);
    }

    std::shared_ptr<SSTableReader> new_reader;
    size_t written_entries = 0;

    {
        TempFileGuard tmp_guard(tmp_path);

        {
            std::vector<SSTableReader::Cursor> cursors;
            cursors.reserve(readers.size());
            for (const auto& reader : readers) {
                cursors.push_back(reader->NewCursor());
            }

            std::unique_ptr<SSTableBuilder> builder;
            BuilderCloseGuard builder_guard(builder);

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
                builder_guard.Disarm();
            }
        }

        if (written_entries > 0) {
            std::filesystem::rename(tmp_path, sst_path);
            tmp_guard.Commit();

            TempFileGuard sst_guard(sst_path);
            new_reader = SSTableReader::Open(sst_path);
            sst_guard.Commit();
        } else {
            tmp_guard.Commit();
        }
    }

    std::unordered_set<const SSTableReader*> compacted;
    compacted.reserve(readers.size());
    for (const auto& reader : readers) {
        compacted.insert(reader.get());
    }

    {
        std::unique_lock<std::shared_mutex> lock(rw_lock_);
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
    }

    for (const auto& reader : readers) {
        std::error_code ec;
        std::filesystem::remove(reader->Path(), ec);
        if (ec) {
            if (first_error.empty()) {
                first_error = ec.message();
            }
            break;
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

    {
        std::error_code ec;
        std::filesystem::remove(tmp_path, ec);
    }

    TempFileGuard tmp_guard(tmp_path);
    {
        auto builder = SSTableBuilder::Open(tmp_path, kDefaultSSTableBlockSize);
        BuilderCloseGuard builder_guard(builder);
        mem.ForEach([&builder](std::string_view key, const uint8_t* val, size_t val_len, bool deleted) {
            builder->AppendEntry(key, val, val_len, deleted);
        });
        builder->Finish();
        builder_guard.Disarm();
    }

    std::filesystem::rename(tmp_path, sst_path);
    tmp_guard.Commit();

    TempFileGuard sst_guard(sst_path);
    auto reader = SSTableReader::Open(sst_path);
    sst_guard.Commit();
    return reader;
}

void DB::Close() {
    std::lock_guard<std::mutex> close_lock(close_mu_);

    {
        std::unique_lock<std::mutex> lock(gc_mu_);
        gc_closed_ = true;
        gc_cv_.notify_all();
        gc_cv_.wait(lock, [this]() { return !gc_leader_active_ && gc_queue_.empty(); });
    }

    {
        std::lock_guard<std::mutex> bg_lock(bg_mu_);
        stop_bg_ = true;
    }
    bg_cv_.notify_one();

    if (bg_worker_.joinable()) {
        bg_worker_.join();
    }

    std::unique_lock<std::shared_mutex> lock(rw_lock_);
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
