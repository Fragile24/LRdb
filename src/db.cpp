#include "db.hpp"

#include <algorithm>
#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <unordered_set>

namespace lrdb {

namespace {

template <typename Fn>
class ScopeGuard {
public:
    explicit ScopeGuard(Fn fn) noexcept : fn_(std::move(fn)) {}
    ~ScopeGuard() noexcept { if (armed_) fn_(); }
    void Disarm() noexcept { armed_ = false; }
    ScopeGuard(const ScopeGuard&) = delete;
    ScopeGuard& operator=(const ScopeGuard&) = delete;

private:
    Fn fn_;
    bool armed_ = true;
};

auto MakeTempFileGuard(const std::filesystem::path& path) {
    return ScopeGuard([path]() noexcept {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    });
}

std::string FormatSSTableName(uint64_t id) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%05llu.sst", static_cast<unsigned long long>(id));
    return buf;
}

std::filesystem::path WithSuffix(const std::filesystem::path& p, const char* s) {
    std::filesystem::path out = p;
    out += s;
    return out;
}

std::shared_ptr<SSTableReader> CommitStagedSSTable(
    const std::filesystem::path& tmp_path,
    const std::filesystem::path& sst_path) {
    std::filesystem::rename(tmp_path, sst_path);
    auto sst_guard = MakeTempFileGuard(sst_path);
    auto reader = SSTableReader::Open(sst_path);
    sst_guard.Disarm();
    return reader;
}

}  // namespace

DB::DB(
    std::shared_ptr<SkipList> memtable, std::unique_ptr<WAL> wal,
    std::filesystem::path wal_path, std::filesystem::path dir,
    uint64_t next_id, SSTableList sstables, int max_level, int64_t limit)
    : memtable_(std::move(memtable)), wal_(std::move(wal)), wal_path_(std::move(wal_path)),
      wal_old_path_(WithSuffix(wal_path_, ".old")), dir_(std::move(dir)), next_id_(next_id),
      sstables_(std::move(sstables)), max_level_(max_level), memtable_size_limit_(limit) {
    bg_worker_ = std::thread([this]() { BackgroundLoop(); });
}

DB::~DB() noexcept { try { Close(); } catch (...) {} }

std::unique_ptr<DB> DB::Open(
    const std::filesystem::path& wal_path, int max_level, int64_t memtable_size_limit) {
    auto mem = std::make_shared<SkipList>(max_level);
    const auto old_wal = WithSuffix(wal_path, ".old");
    std::error_code ec;
    const bool old_exists = std::filesystem::exists(old_wal, ec);
    if (ec) throw std::runtime_error("stat WAL " + old_wal.string() + ": " + ec.message());

    auto replay = [&mem](std::string_view k, const uint8_t* v, size_t n, bool del) {
        mem->Put(k, v, n, del);
    };
    WAL::ReplayRaw(old_wal, replay);
    WAL::ReplayRaw(wal_path, replay);

    std::filesystem::path dir = wal_path.parent_path();
    if (dir.empty()) dir = ".";
    auto [sstables, next_id] = LoadSSTables(dir);

    std::unique_ptr<WAL> wal;
    if (old_exists) {
        if (mem->Count() > 0) {
            sstables.push_back(WriteMemtableAtomically(dir / FormatSSTableName(next_id++), *mem));
            mem = std::make_shared<SkipList>(max_level);
        }
        std::filesystem::remove(old_wal, ec);
        if (ec) throw std::runtime_error("remove old WAL: " + ec.message());
        wal = WAL::OpenTruncate(wal_path);
    } else {
        wal = WAL::Open(wal_path);
    }

    return std::unique_ptr<DB>(new DB(
        std::move(mem), std::move(wal), wal_path, std::move(dir),
        next_id, std::move(sstables), max_level, memtable_size_limit));
}

std::pair<DB::SSTableList, uint64_t> DB::LoadSSTables(const std::filesystem::path& dir) {
    struct SSTFile { std::filesystem::path path; std::string name; uint64_t id = 0; bool has_id = false; };
    std::vector<SSTFile> files;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        const auto& p = entry.path();
        const std::string name = p.filename().string();
        if (name.ends_with(".sst.tmp")) {
            std::error_code rm;
            std::filesystem::remove(p, rm);
        } else if (name.ends_with(".sst")) {
            unsigned long long id = 0;
            int n = 0;
            const bool has_id = std::sscanf(name.c_str(), "%llu.sst%n", &id, &n) == 1 &&
                                static_cast<size_t>(n) == name.size();
            files.push_back(SSTFile{p, name, static_cast<uint64_t>(id), has_id});
        }
    }
    std::sort(files.begin(), files.end(), [](const SSTFile& a, const SSTFile& b) {
        if (a.has_id != b.has_id) return a.has_id > b.has_id;
        return (a.has_id && a.id != b.id) ? (a.id < b.id) : (a.name < b.name);
    });

    SSTableList readers;
    readers.reserve(files.size());
    uint64_t next_id = 0;
    for (const auto& f : files) {
        if (f.has_id && f.id >= next_id) next_id = f.id + 1;
        readers.push_back(SSTableReader::Open(f.path));
    }
    return {std::move(readers), next_id};
}

void DB::Put(std::string key, std::vector<uint8_t> value) {
    PutInternal(key, value.data(), value.size(), false);
}

void DB::Put(std::string_view key, std::string_view value) {
    PutInternal(key, reinterpret_cast<const uint8_t*>(value.data()), value.size(), false);
}

void DB::PutInternal(std::string_view key, const uint8_t* value, size_t value_len, bool deleted) {
    WAL::ValidateRecordSize(key.size(), value_len);
    bool trigger_flush = false;
    {
        std::lock_guard<std::mutex> wlock(write_mu_);
        if (write_closed_) throw std::runtime_error("database is closed");
        if (!wal_ || !wal_->IsOpen()) wal_ = WAL::Open(wal_path_);

        wal_buf_.clear();
        WAL::EncodeRecord(wal_buf_, key, value, value_len, deleted);
        wal_->WriteRaw(wal_buf_.data(), wal_buf_.size(), true);

        {
            std::unique_lock<std::shared_mutex> lock(rw_lock_);
            memtable_->Put(key, value, value_len, deleted);
            if (memtable_->Size() >= memtable_size_limit_ && !immutable_) {
                immutable_ = std::move(memtable_);
                memtable_ = std::make_shared<SkipList>(max_level_);
                trigger_flush = true;
            }
        }

        if (trigger_flush) {
            try {
                std::error_code ec;
                if (!std::filesystem::exists(wal_old_path_, ec) && !ec) {
                    wal_->Close();
                    std::filesystem::rename(wal_path_, wal_old_path_, ec);
                    wal_ = WAL::Open(wal_path_);
                    if (!ec) { std::lock_guard<std::mutex> lk(bg_mu_); has_rotated_wal_ = true; }
                }
            } catch (const std::exception& e) {
                std::cerr << "WAL rotation failed: " << e.what() << '\n';
            }
        }
    }
    if (trigger_flush) {
        { std::lock_guard<std::mutex> lk(bg_mu_); flush_requested_ = true; }
        bg_cv_.notify_one();
    }
}

std::optional<std::vector<uint8_t>> DB::Get(std::string_view key) const {
    std::shared_lock<std::shared_mutex> lock(rw_lock_);
    if (closed_) return std::nullopt;
    auto unwrap = [](std::optional<Entry> e) -> std::optional<std::vector<uint8_t>> {
        return e->deleted ? std::nullopt : std::optional<std::vector<uint8_t>>(std::move(e->value));
    };
    if (auto e = memtable_->Get(key)) return unwrap(std::move(e));
    if (immutable_) if (auto e = immutable_->Get(key)) return unwrap(std::move(e));
    for (size_t i = sstables_.size(); i > 0; --i) {
        if (auto e = sstables_[i - 1]->Get(key)) return unwrap(std::move(e));
    }
    return std::nullopt;
}

std::optional<std::string> DB::GetString(std::string_view key) const {
    auto v = Get(key);
    return v ? std::optional<std::string>(std::string(reinterpret_cast<const char*>(v->data()), v->size()))
             : std::nullopt;
}

void DB::BackgroundLoop() {
    while (true) {
        {
            std::unique_lock<std::mutex> lock(bg_mu_);
            bg_cv_.wait(lock, [this]() { return flush_requested_ || stop_bg_; });
            if (!flush_requested_ && stop_bg_) return;
            flush_requested_ = false;
        }
        try { Flush(); } catch (const std::exception& e) {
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
        if (!immutable_) return;
        mem = immutable_;
        sst_path = dir_ / FormatSSTableName(next_id_++);
    }
    { std::lock_guard<std::mutex> lk(bg_mu_); remove_old_wal = has_rotated_wal_; }

    auto reader = WriteMemtableAtomically(sst_path, *mem);
    { std::unique_lock<std::shared_mutex> lock(rw_lock_); sstables_.push_back(std::move(reader)); }

    if (remove_old_wal) {
        std::error_code ec;
        std::filesystem::remove(wal_old_path_, ec);
        if (!ec) { std::lock_guard<std::mutex> lk(bg_mu_); has_rotated_wal_ = false; }
    }
    {
        std::unique_lock<std::shared_mutex> lock(rw_lock_);
        if (immutable_ == mem) immutable_.reset();
    }
    MaybeCompact();
}

void DB::MaybeCompact() {
    SSTableList readers;
    std::filesystem::path sst_path;
    {
        std::unique_lock<std::shared_mutex> lock(rw_lock_);
        if (sstables_.size() < kCompactionThreshold || compacting_) return;
        readers = sstables_;
        sst_path = dir_ / FormatSSTableName(next_id_++);
        compacting_ = true;
    }
    ScopeGuard compact_guard([this]() noexcept {
        std::unique_lock<std::shared_mutex> lock(rw_lock_);
        compacting_ = false;
    });
    CompactSSTables(readers, sst_path);
}

void DB::CompactSSTables(const SSTableList& readers, const std::filesystem::path& sst_path) {
    const auto tmp_path = WithSuffix(sst_path, ".tmp");
    std::error_code rm_ec;
    std::filesystem::remove(tmp_path, rm_ec);

    std::shared_ptr<SSTableReader> new_reader;
    size_t written = 0;
    {
        auto tmp_guard = MakeTempFileGuard(tmp_path);
        {
            std::vector<SSTableReader::Cursor> cursors;
            cursors.reserve(readers.size());
            for (const auto& r : readers) cursors.push_back(r->NewCursor());

            std::unique_ptr<SSTableBuilder> builder;
            ScopeGuard builder_guard([&]() noexcept { if (builder) try { builder->Close(); } catch (...) {} });

            while (true) {
                size_t best = cursors.size();
                std::string_view min_key;
                for (size_t i = 0; i < cursors.size(); ++i) {
                    if (!cursors[i].Valid()) continue;
                    if (best == cursors.size() || cursors[i].Key().compare(min_key) <= 0) {
                        best = i;
                        min_key = cursors[i].Key();
                    }
                }
                if (best == cursors.size()) break;

                if (!cursors[best].Deleted()) {
                    if (!builder) builder = SSTableBuilder::Open(tmp_path, kDefaultSSTableBlockSize);
                    builder->AppendEntry(min_key, cursors[best].ValuePtr(), cursors[best].ValueLen(), false);
                    ++written;
                }
                for (size_t i = 0; i < cursors.size(); ++i) {
                    if (i != best && cursors[i].Valid() && cursors[i].Key() == min_key) cursors[i].Next();
                }
                cursors[best].Next();
            }
            if (builder) { builder->Finish(); builder_guard.Disarm(); }
        }
        if (written > 0) new_reader = CommitStagedSSTable(tmp_path, sst_path);
        tmp_guard.Disarm();
    }

    std::unordered_set<const SSTableReader*> compacted;
    for (const auto& r : readers) compacted.insert(r.get());
    {
        std::unique_lock<std::shared_mutex> lock(rw_lock_);
        SSTableList next;
        if (new_reader) next.push_back(std::move(new_reader));
        for (auto& r : sstables_) if (!compacted.contains(r.get())) next.push_back(std::move(r));
        sstables_ = std::move(next);
    }

    std::string err;
    for (const auto& r : readers) {
        try { r->Close(); } catch (const std::exception& e) { if (err.empty()) err = e.what(); }
        std::error_code ec;
        std::filesystem::remove(r->Path(), ec);
        if (ec && err.empty()) err = ec.message();
    }
    if (!err.empty()) throw std::runtime_error(err);
}

std::shared_ptr<SSTableReader> DB::WriteMemtableAtomically(
    const std::filesystem::path& sst_path, const SkipList& mem) {
    const auto tmp_path = WithSuffix(sst_path, ".tmp");
    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);

    auto tmp_guard = MakeTempFileGuard(tmp_path);
    {
        auto builder = SSTableBuilder::Open(tmp_path, kDefaultSSTableBlockSize);
        ScopeGuard builder_guard([&]() noexcept { try { builder->Close(); } catch (...) {} });
        mem.ForEach([&](std::string_view k, const uint8_t* v, size_t n, bool del) {
            builder->AppendEntry(k, v, n, del);
        });
        builder->Finish();
        builder_guard.Disarm();
    }
    auto reader = CommitStagedSSTable(tmp_path, sst_path);
    tmp_guard.Disarm();
    return reader;
}

void DB::Close() {
    std::lock_guard<std::mutex> close_lock(close_mu_);
    { std::lock_guard<std::mutex> wlock(write_mu_); write_closed_ = true; }
    { std::lock_guard<std::mutex> lk(bg_mu_); stop_bg_ = true; }
    bg_cv_.notify_one();
    if (bg_worker_.joinable()) bg_worker_.join();

    std::unique_lock<std::shared_mutex> lock(rw_lock_);
    if (closed_) return;
    closed_ = true;

    std::string err;
    if (wal_) try { wal_->Close(); } catch (const std::exception& e) { err = e.what(); }
    for (const auto& r : sstables_) {
        try { r->Close(); } catch (const std::exception& e) { if (err.empty()) err = e.what(); }
    }
    if (!err.empty()) throw std::runtime_error(err);
}

}  // namespace lrdb
