#include "db.hpp"

#include <algorithm>
#include <cstdio>
#include <iostream>
#include <unordered_map>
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

}  // namespace

DB::DB(
    std::shared_ptr<SkipList> memtable,
    std::unique_ptr<WAL> wal,
    std::filesystem::path dir,
    uint64_t next_id,
    std::vector<std::shared_ptr<SSTableReader>> sstables,
    int max_level,
    int64_t memtable_size_limit)
    : memtable_(std::move(memtable)),
      wal_(std::move(wal)),
      dir_(std::move(dir)),
      next_id_(next_id),
      sstables_(std::move(sstables)),
      max_level_(max_level),
      memtable_size_limit_(memtable_size_limit) {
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
    WAL::Replay(wal_path, [&mem](Entry entry) { mem->Put(std::move(entry)); });

    std::filesystem::path dir = wal_path.parent_path();
    if (dir.empty()) {
        dir = ".";
    }

    auto [sstables, next_id] = LoadSSTables(dir);
    auto wal = WAL::Open(wal_path);

    return std::unique_ptr<DB>(new DB(
        std::move(mem),
        std::move(wal),
        std::move(dir),
        next_id,
        std::move(sstables),
        max_level,
        memtable_size_limit));
}

std::pair<std::vector<std::shared_ptr<SSTableReader>>, uint64_t> DB::LoadSSTables(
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

    std::vector<std::shared_ptr<SSTableReader>> readers;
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
    Entry entry{std::move(key), std::move(value), false};

    bool trigger_flush = false;
    {
        std::unique_lock<std::shared_mutex> lock(mu_);
        wal_->Write(entry);
        memtable_->Put(std::move(entry));

        if (memtable_->Size() >= memtable_size_limit_ && immutable_ == nullptr) {
            immutable_ = std::move(memtable_);
            memtable_ = std::make_shared<SkipList>(max_level_);
            trigger_flush = true;
        }
    }

    if (trigger_flush) {
        {
            std::lock_guard<std::mutex> bg_lock(bg_mu_);
            flush_requested_ = true;
        }
        bg_cv_.notify_one();
    }
}

std::optional<std::vector<uint8_t>> DB::Get(std::string_view key) const {
    std::shared_lock<std::shared_mutex> lock(mu_);

    if (auto entry = memtable_->Get(key); entry.has_value()) {
        if (entry->deleted) {
            return std::nullopt;
        }
        return entry->value;
    }

    if (immutable_ != nullptr) {
        if (auto entry = immutable_->Get(key); entry.has_value()) {
            if (entry->deleted) {
                return std::nullopt;
            }
            return entry->value;
        }
    }

    for (size_t i = sstables_.size(); i > 0; --i) {
        try {
            auto entry = sstables_[i - 1]->Get(key);
            if (!entry.has_value()) {
                continue;
            }
            if (entry->deleted) {
                return std::nullopt;
            }
            return entry->value;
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
    {
        std::unique_lock<std::shared_mutex> lock(mu_);
        if (immutable_ == nullptr) {
            return;
        }
        mem = immutable_;
        sst_path = dir_ / FormatSSTableName(next_id_++);
    }

    auto reader = WriteSSTableAtomically(sst_path, mem->Entries());

    {
        std::unique_lock<std::shared_mutex> lock(mu_);
        sstables_.push_back(std::move(reader));
        if (immutable_ == mem) {
            immutable_.reset();
        }
    }

    MaybeCompact();
}

void DB::MaybeCompact() {
    std::vector<std::shared_ptr<SSTableReader>> readers;
    std::filesystem::path sst_path;
    {
        std::unique_lock<std::shared_mutex> lock(mu_);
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
            std::unique_lock<std::shared_mutex> lock(db->mu_);
            db->compacting_ = false;
        }
    } guard{this};

    CompactSSTables(readers, sst_path);
}

void DB::CompactSSTables(
    const std::vector<std::shared_ptr<SSTableReader>>& readers,
    const std::filesystem::path& sst_path) {
    std::unordered_map<std::string, Entry> latest;
    for (const auto& reader : readers) {
        auto entries = reader->Entries();
        for (auto& entry : entries) {
            std::string key = entry.key;
            latest[std::move(key)] = std::move(entry);
        }
    }

    std::vector<Entry> entries;
    entries.reserve(latest.size());
    for (auto& [key, entry] : latest) {
        if (!entry.deleted) {
            entries.push_back(std::move(entry));
        }
    }
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        return a.key < b.key;
    });

    std::shared_ptr<SSTableReader> new_reader;
    if (!entries.empty()) {
        try {
            new_reader = WriteSSTableAtomically(sst_path, entries);
        } catch (...) {
            std::error_code ec;
            std::filesystem::remove(sst_path, ec);
            throw;
        }
    }

    std::unordered_set<const SSTableReader*> compacted;
    compacted.reserve(readers.size());
    for (const auto& reader : readers) {
        compacted.insert(reader.get());
    }

    {
        std::unique_lock<std::shared_mutex> lock(mu_);
        std::vector<std::shared_ptr<SSTableReader>> next_tables;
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

std::shared_ptr<SSTableReader> DB::WriteSSTableAtomically(
    const std::filesystem::path& sst_path,
    const std::vector<Entry>& entries) {
    std::filesystem::path tmp_path = sst_path;
    tmp_path += ".tmp";

    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);

    auto builder = SSTableBuilder::Open(tmp_path, kDefaultSSTableBlockSize);
    bool finished = false;
    try {
        for (const auto& entry : entries) {
            builder->AppendEntry(entry);
        }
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
        if (stop_bg_) {
            // Already stopping or stopped.
        } else {
            stop_bg_ = true;
        }
    }
    bg_cv_.notify_one();

    if (bg_worker_.joinable()) {
        bg_worker_.join();
    }

    std::unique_lock<std::shared_mutex> lock(mu_);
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
