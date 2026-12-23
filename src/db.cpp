#include "db.hpp"

#include <algorithm>
#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <unordered_set>

namespace lrdb {

namespace {

enum class GuardState : uint8_t {
  Armed,
  Disarmed,
};

template <typename Fn> class ScopeGuard {
public:
  explicit ScopeGuard(Fn fn) noexcept : fn_(std::move(fn)) {}
  ~ScopeGuard() noexcept {
    if (state_ == GuardState::Armed) {
      fn_();
    }
  }

  void Disarm() noexcept { state_ = GuardState::Disarmed; }

  ScopeGuard(const ScopeGuard &) = delete;
  ScopeGuard &operator=(const ScopeGuard &) = delete;

private:
  Fn fn_;
  GuardState state_ = GuardState::Armed;
};

auto MakeTempFileGuard(const std::filesystem::path &path) {
  return ScopeGuard([path]() noexcept {
    std::error_code error_code;
    std::filesystem::remove(path, error_code);
  });
}

enum class DirectoryEntryKind : uint8_t {
  TempSSTable,
  NumberedSSTable,
  NamedSSTable,
  Other,
};

struct DiscoveredSSTable {
  DirectoryEntryKind kind = DirectoryEntryKind::NamedSSTable;
  std::filesystem::path path;
  std::string filename;
  uint64_t id = 0;
};

DiscoveredSSTable ClassifySSTableEntry(const std::filesystem::path &path) {
  const std::string filename = path.filename().string();
  if (filename.ends_with(".sst.tmp")) {
    return DiscoveredSSTable{DirectoryEntryKind::TempSSTable, path, filename,
                             0};
  }
  if (!filename.ends_with(".sst")) {
    return DiscoveredSSTable{DirectoryEntryKind::Other, path, filename, 0};
  }

  unsigned long long parsed_id = 0;
  int chars_consumed = 0;
  const bool matches_numeric_name =
      std::sscanf(filename.c_str(), "%llu.sst%n", &parsed_id,
                  &chars_consumed) == 1 &&
      static_cast<size_t>(chars_consumed) == filename.size();
  if (matches_numeric_name) {
    return DiscoveredSSTable{
        DirectoryEntryKind::NumberedSSTable,
        path,
        filename,
        static_cast<uint64_t>(parsed_id),
    };
  }
  return DiscoveredSSTable{DirectoryEntryKind::NamedSSTable, path, filename, 0};
}

std::string FormatSSTableName(uint64_t id) {
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "%05llu.sst",
                static_cast<unsigned long long>(id));
  return buffer;
}

std::filesystem::path WithSuffix(const std::filesystem::path &path,
                                 const char *suffix) {
  std::filesystem::path result = path;
  result += suffix;
  return result;
}

std::optional<std::vector<uint8_t>> UnwrapEntry(std::optional<Entry> entry) {
  if (!entry.has_value() || entry->deleted) {
    return std::nullopt;
  }
  return std::move(entry->value);
}

std::shared_ptr<SSTableReader>
CommitStagedSSTable(const std::filesystem::path &temp_path,
                    const std::filesystem::path &final_path) {
  std::filesystem::rename(temp_path, final_path);
  auto final_file_guard = MakeTempFileGuard(final_path);
  auto reader = SSTableReader::Open(final_path);
  final_file_guard.Disarm();
  return reader;
}

std::optional<size_t> SelectNewestSmallestCursor(
    const std::vector<SSTableReader::Cursor> &cursors) noexcept {
  std::optional<size_t> selected_index;
  std::string_view smallest_key;
  for (size_t index = 0; index < cursors.size(); ++index) {
    if (!cursors[index].Valid()) {
      continue;
    }
    if (!selected_index.has_value() ||
        cursors[index].Key().compare(smallest_key) <= 0) {
      selected_index = index;
      smallest_key = cursors[index].Key();
    }
  }
  return selected_index;
}

void AdvanceDuplicateCursors(std::vector<SSTableReader::Cursor> &cursors,
                             size_t selected_index,
                             std::string_view target_key) {
  for (size_t index = 0; index < cursors.size(); ++index) {
    if (index != selected_index && cursors[index].Valid() &&
        cursors[index].Key() == target_key) {
      cursors[index].Next();
    }
  }
  cursors[selected_index].Next();
}

void CloseAndRemoveReaders(
    const std::vector<std::shared_ptr<SSTableReader>> &readers) {
  std::string first_error;
  for (const auto &reader : readers) {
    try {
      reader->Close();
    } catch (const std::exception &error) {
      if (first_error.empty()) {
        first_error = error.what();
      }
    }
    std::error_code error_code;
    std::filesystem::remove(reader->Path(), error_code);
    if (error_code && first_error.empty()) {
      first_error = error_code.message();
    }
  }
  if (!first_error.empty()) {
    throw std::runtime_error(first_error);
  }
}

void RecordFirstError(std::string &first_error, const std::string &message) {
  if (first_error.empty()) {
    first_error = message;
  }
}

} // namespace

DB::DB(std::shared_ptr<SkipList> memtable, std::unique_ptr<WAL> wal,
       std::filesystem::path wal_path, std::filesystem::path directory,
       uint64_t next_sstable_id, SSTableList sstables, int max_level,
       int64_t memtable_size_limit)
    : memtable_(std::move(memtable)), wal_(std::move(wal)),
      wal_path_(std::move(wal_path)),
      wal_old_path_(WithSuffix(wal_path_, ".old")),
      directory_(std::move(directory)), next_sstable_id_(next_sstable_id),
      sstables_(std::move(sstables)), max_level_(max_level),
      memtable_size_limit_(memtable_size_limit) {
  background_worker_ = std::thread([this]() { BackgroundLoop(); });
}

DB::~DB() noexcept {
  try {
    Close();
  } catch (...) {
  }
}

DB::RecoveryMode
DB::DetermineRecoveryMode(const std::filesystem::path &old_wal_path) {
  std::error_code error_code;
  const bool old_wal_exists = std::filesystem::exists(old_wal_path, error_code);
  if (error_code) {
    throw std::runtime_error("stat WAL " + old_wal_path.string() + ": " +
                             error_code.message());
  }
  return old_wal_exists ? RecoveryMode::FinishRotatedWal : RecoveryMode::Normal;
}

std::unique_ptr<DB> DB::Open(const std::filesystem::path &wal_path,
                             int max_level, int64_t memtable_size_limit) {
  auto memtable = std::make_shared<SkipList>(max_level);
  const std::filesystem::path old_wal_path = WithSuffix(wal_path, ".old");
  const RecoveryMode recovery_mode = DetermineRecoveryMode(old_wal_path);

  auto replay_entry = [&memtable](std::string_view key, const uint8_t *value,
                                  size_t value_length, bool is_deleted) {
    memtable->Put(key, value, value_length, is_deleted);
  };
  WAL::ReplayRaw(old_wal_path, replay_entry);
  WAL::ReplayRaw(wal_path, replay_entry);

  std::filesystem::path directory = wal_path.parent_path();
  if (directory.empty()) {
    directory = ".";
  }
  auto [sstables, next_sstable_id] = LoadSSTables(directory);

  std::unique_ptr<WAL> wal;
  switch (recovery_mode) {
  case RecoveryMode::FinishRotatedWal: {
    if (memtable->Count() > 0) {
      const std::filesystem::path sstable_path =
          directory / FormatSSTableName(next_sstable_id++);
      sstables.push_back(WriteMemtableAtomically(sstable_path, *memtable));
      memtable = std::make_shared<SkipList>(max_level);
    }
    std::error_code error_code;
    std::filesystem::remove(old_wal_path, error_code);
    if (error_code) {
      throw std::runtime_error("remove old WAL: " + error_code.message());
    }
    wal = WAL::OpenTruncate(wal_path);
    break;
  }
  case RecoveryMode::Normal:
    wal = WAL::Open(wal_path);
    break;
  }

  return std::unique_ptr<DB>(new DB(
      std::move(memtable), std::move(wal), wal_path, std::move(directory),
      next_sstable_id, std::move(sstables), max_level, memtable_size_limit));
}

std::pair<DB::SSTableList, uint64_t>
DB::LoadSSTables(const std::filesystem::path &directory) {
  std::vector<DiscoveredSSTable> discovered_tables;
  std::error_code iteration_error;
  for (const auto &directory_entry :
       std::filesystem::directory_iterator(directory, iteration_error)) {
    if (iteration_error) {
      break;
    }
    DiscoveredSSTable classified = ClassifySSTableEntry(directory_entry.path());
    switch (classified.kind) {
    case DirectoryEntryKind::TempSSTable: {
      std::error_code remove_error;
      std::filesystem::remove(classified.path, remove_error);
      break;
    }
    case DirectoryEntryKind::NumberedSSTable:
    case DirectoryEntryKind::NamedSSTable:
      discovered_tables.push_back(std::move(classified));
      break;
    case DirectoryEntryKind::Other:
      break;
    }
  }

  std::sort(discovered_tables.begin(), discovered_tables.end(),
            [](const DiscoveredSSTable &left, const DiscoveredSSTable &right) {
              if (left.kind != right.kind) {
                return left.kind == DirectoryEntryKind::NumberedSSTable;
              }
              if (left.kind == DirectoryEntryKind::NumberedSSTable &&
                  left.id != right.id) {
                return left.id < right.id;
              }
              return left.filename < right.filename;
            });

  SSTableList readers;
  readers.reserve(discovered_tables.size());
  uint64_t next_sstable_id = 0;
  for (const DiscoveredSSTable &table : discovered_tables) {
    if (table.kind == DirectoryEntryKind::NumberedSSTable &&
        table.id >= next_sstable_id) {
      next_sstable_id = table.id + 1;
    }
    readers.push_back(SSTableReader::Open(table.path));
  }
  return {std::move(readers), next_sstable_id};
}

void DB::Put(std::string key, std::vector<uint8_t> value) {
  PutInternal(key, value.data(), value.size(), false);
}

void DB::Put(std::string_view key, std::string_view value) {
  PutInternal(key, reinterpret_cast<const uint8_t *>(value.data()),
              value.size(), false);
}

void DB::RequestBackgroundFlushLocked() noexcept {
  switch (background_state_) {
  case BackgroundWorkerState::Idle:
    background_state_ = BackgroundWorkerState::FlushPending;
    break;
  case BackgroundWorkerState::StopRequested:
    background_state_ = BackgroundWorkerState::FlushPendingThenStop;
    break;
  case BackgroundWorkerState::FlushPending:
  case BackgroundWorkerState::FlushPendingThenStop:
    break;
  }
}

void DB::RequestBackgroundStopLocked() noexcept {
  switch (background_state_) {
  case BackgroundWorkerState::Idle:
    background_state_ = BackgroundWorkerState::StopRequested;
    break;
  case BackgroundWorkerState::FlushPending:
    background_state_ = BackgroundWorkerState::FlushPendingThenStop;
    break;
  case BackgroundWorkerState::FlushPendingThenStop:
  case BackgroundWorkerState::StopRequested:
    break;
  }
}

DB::BackgroundCommand DB::WaitForNextBackgroundCommand() {
  std::unique_lock<std::mutex> lock(background_mutex_);
  background_cv_.wait(lock, [this]() {
    return background_state_ != BackgroundWorkerState::Idle;
  });
  switch (background_state_) {
  case BackgroundWorkerState::Idle:
  case BackgroundWorkerState::StopRequested:
    return BackgroundCommand::Stop;
  case BackgroundWorkerState::FlushPending:
    background_state_ = BackgroundWorkerState::Idle;
    return BackgroundCommand::Flush;
  case BackgroundWorkerState::FlushPendingThenStop:
    background_state_ = BackgroundWorkerState::StopRequested;
    return BackgroundCommand::Flush;
  }
  return BackgroundCommand::Stop;
}

void DB::TryRotateWalAfterFreeze() {
  try {
    std::error_code error_code;
    if (std::filesystem::exists(wal_old_path_, error_code) || error_code) {
      return;
    }
    wal_->Close();
    std::filesystem::rename(wal_path_, wal_old_path_, error_code);
    wal_ = WAL::Open(wal_path_);
    if (!error_code) {
      std::lock_guard<std::mutex> lock(background_mutex_);
      wal_rotation_state_ = WalRotationState::RotatedPendingCleanup;
    }
  } catch (const std::exception &error) {
    std::cerr << "WAL rotation failed: " << error.what() << '\n';
  }
}

void DB::CleanupRotatedWalIfPending() {
  bool should_remove_old_wal = false;
  {
    std::lock_guard<std::mutex> lock(background_mutex_);
    should_remove_old_wal =
        (wal_rotation_state_ == WalRotationState::RotatedPendingCleanup);
  }
  if (!should_remove_old_wal) {
    return;
  }

  std::error_code error_code;
  std::filesystem::remove(wal_old_path_, error_code);
  if (!error_code) {
    std::lock_guard<std::mutex> lock(background_mutex_);
    wal_rotation_state_ = WalRotationState::SingleActive;
  }
}

void DB::PutInternal(std::string_view key, const uint8_t *value,
                     size_t value_length, bool is_deleted) {
  WAL::ValidateRecordSize(key.size(), value_length);
  bool should_notify_flusher = false;
  {
    std::lock_guard<std::mutex> write_lock(write_mutex_);
    if (lifecycle_state_.load(std::memory_order_acquire) !=
        LifecycleState::Open) {
      throw std::runtime_error("database is closed");
    }
    if (!wal_ || !wal_->IsOpen()) {
      wal_ = WAL::Open(wal_path_);
    }

    wal_buffer_.clear();
    WAL::EncodeRecord(wal_buffer_, key, value, value_length, is_deleted);
    wal_->WriteRaw(wal_buffer_.data(), wal_buffer_.size(), true);

    {
      std::unique_lock<std::shared_mutex> data_lock(rw_lock_);
      memtable_->Put(key, value, value_length, is_deleted);
      if (memtable_->Size() >= memtable_size_limit_ &&
          flush_state_ == FlushState::Idle) {
        immutable_memtable_ = std::move(memtable_);
        memtable_ = std::make_shared<SkipList>(max_level_);
        flush_state_ = FlushState::Pending;
        should_notify_flusher = true;
      }
    }

    if (should_notify_flusher) {
      TryRotateWalAfterFreeze();
      std::lock_guard<std::mutex> background_lock(background_mutex_);
      RequestBackgroundFlushLocked();
    }
  }

  if (should_notify_flusher) {
    background_cv_.notify_one();
  }
}

std::optional<std::vector<uint8_t>> DB::Get(std::string_view key) const {
  std::shared_lock<std::shared_mutex> lock(rw_lock_);
  if (lifecycle_state_.load(std::memory_order_acquire) ==
      LifecycleState::Closed) {
    return std::nullopt;
  }

  if (auto entry = memtable_->Get(key)) {
    return UnwrapEntry(std::move(entry));
  }
  if (immutable_memtable_) {
    if (auto entry = immutable_memtable_->Get(key)) {
      return UnwrapEntry(std::move(entry));
    }
  }
  for (size_t index = sstables_.size(); index > 0; --index) {
    if (auto entry = sstables_[index - 1]->Get(key)) {
      return UnwrapEntry(std::move(entry));
    }
  }
  return std::nullopt;
}

std::optional<std::string> DB::GetString(std::string_view key) const {
  const std::optional<std::vector<uint8_t>> value = Get(key);
  if (!value.has_value()) {
    return std::nullopt;
  }
  return std::string(reinterpret_cast<const char *>(value->data()),
                     value->size());
}

void DB::BackgroundLoop() {
  while (WaitForNextBackgroundCommand() == BackgroundCommand::Flush) {
    try {
      Flush();
    } catch (const std::exception &error) {
      std::cerr << "background flush failed: " << error.what() << '\n';
    }
  }
}

void DB::Flush() {
  std::shared_ptr<SkipList> memtable_to_flush;
  std::filesystem::path sstable_path;
  {
    std::unique_lock<std::shared_mutex> lock(rw_lock_);
    if (flush_state_ != FlushState::Pending || !immutable_memtable_) {
      return;
    }
    memtable_to_flush = immutable_memtable_;
    sstable_path = directory_ / FormatSSTableName(next_sstable_id_++);
    flush_state_ = FlushState::Flushing;
  }

  ScopeGuard flush_reset_guard([this, &memtable_to_flush]() noexcept {
    std::unique_lock<std::shared_mutex> lock(rw_lock_);
    if (flush_state_ == FlushState::Flushing &&
        immutable_memtable_ == memtable_to_flush) {
      flush_state_ = FlushState::Pending;
    }
  });

  auto reader = WriteMemtableAtomically(sstable_path, *memtable_to_flush);
  {
    std::unique_lock<std::shared_mutex> lock(rw_lock_);
    sstables_.push_back(std::move(reader));
  }

  CleanupRotatedWalIfPending();

  {
    std::unique_lock<std::shared_mutex> lock(rw_lock_);
    if (immutable_memtable_ == memtable_to_flush) {
      immutable_memtable_.reset();
      flush_state_ = FlushState::Idle;
    }
  }
  flush_reset_guard.Disarm();

  MaybeCompact();
}

void DB::MaybeCompact() {
  SSTableList readers_to_compact;
  std::filesystem::path output_sstable_path;
  {
    std::unique_lock<std::shared_mutex> lock(rw_lock_);
    if (sstables_.size() < kCompactionThreshold ||
        compaction_state_ != CompactionState::Idle) {
      return;
    }
    readers_to_compact = sstables_;
    output_sstable_path = directory_ / FormatSSTableName(next_sstable_id_++);
    compaction_state_ = CompactionState::Running;
  }

  ScopeGuard compaction_guard([this]() noexcept {
    std::unique_lock<std::shared_mutex> lock(rw_lock_);
    compaction_state_ = CompactionState::Idle;
  });
  CompactSSTables(readers_to_compact, output_sstable_path);
}

void DB::CompactSSTables(const SSTableList &source_readers,
                         const std::filesystem::path &output_sstable_path) {
  const std::filesystem::path temp_path =
      WithSuffix(output_sstable_path, ".tmp");
  std::error_code remove_error;
  std::filesystem::remove(temp_path, remove_error);

  std::shared_ptr<SSTableReader> compacted_reader;
  size_t entries_written = 0;
  {
    auto temp_file_guard = MakeTempFileGuard(temp_path);
    {
      std::vector<SSTableReader::Cursor> cursors;
      cursors.reserve(source_readers.size());
      for (const auto &reader : source_readers) {
        cursors.push_back(reader->NewCursor());
      }

      std::unique_ptr<SSTableBuilder> builder;
      ScopeGuard builder_guard([&builder]() noexcept {
        if (!builder) {
          return;
        }
        try {
          builder->Close();
        } catch (...) {
        }
      });

      while (const std::optional<size_t> selected_index =
                 SelectNewestSmallestCursor(cursors)) {
        const SSTableReader::Cursor &selected = cursors[*selected_index];
        const std::string_view key = selected.Key();
        if (!selected.Deleted()) {
          if (!builder) {
            builder = SSTableBuilder::Open(temp_path, kDefaultSSTableBlockSize);
          }
          builder->AppendEntry(key, selected.ValuePtr(), selected.ValueLen(),
                               false);
          ++entries_written;
        }
        AdvanceDuplicateCursors(cursors, *selected_index, key);
      }

      if (builder) {
        builder->Finish();
        builder_guard.Disarm();
      }
    }

    if (entries_written > 0) {
      compacted_reader = CommitStagedSSTable(temp_path, output_sstable_path);
    }
    temp_file_guard.Disarm();
  }

  std::unordered_set<const SSTableReader *> compacted_set;
  compacted_set.reserve(source_readers.size());
  for (const auto &reader : source_readers) {
    compacted_set.insert(reader.get());
  }

  {
    std::unique_lock<std::shared_mutex> lock(rw_lock_);
    SSTableList updated_sstables;
    if (compacted_reader) {
      updated_sstables.push_back(std::move(compacted_reader));
    }
    for (auto &existing_reader : sstables_) {
      if (!compacted_set.contains(existing_reader.get())) {
        updated_sstables.push_back(std::move(existing_reader));
      }
    }
    sstables_ = std::move(updated_sstables);
  }

  CloseAndRemoveReaders(source_readers);
}

std::shared_ptr<SSTableReader>
DB::WriteMemtableAtomically(const std::filesystem::path &sstable_path,
                            const SkipList &memtable) {
  const std::filesystem::path temp_path = WithSuffix(sstable_path, ".tmp");
  std::error_code remove_error;
  std::filesystem::remove(temp_path, remove_error);

  auto temp_file_guard = MakeTempFileGuard(temp_path);
  {
    auto builder = SSTableBuilder::Open(temp_path, kDefaultSSTableBlockSize);
    ScopeGuard builder_guard([&builder]() noexcept {
      try {
        builder->Close();
      } catch (...) {
      }
    });
    memtable.ForEach([&builder](std::string_view key, const uint8_t *value,
                                size_t value_length, bool is_deleted) {
      builder->AppendEntry(key, value, value_length, is_deleted);
    });
    builder->Finish();
    builder_guard.Disarm();
  }

  auto reader = CommitStagedSSTable(temp_path, sstable_path);
  temp_file_guard.Disarm();
  return reader;
}

void DB::Close() {
  std::lock_guard<std::mutex> close_lock(close_mutex_);
  if (lifecycle_state_.load(std::memory_order_acquire) ==
      LifecycleState::Closed) {
    return;
  }

  {
    std::lock_guard<std::mutex> write_lock(write_mutex_);
    lifecycle_state_.store(LifecycleState::Closing, std::memory_order_release);
  }
  {
    std::lock_guard<std::mutex> background_lock(background_mutex_);
    RequestBackgroundStopLocked();
  }
  background_cv_.notify_one();
  if (background_worker_.joinable()) {
    background_worker_.join();
  }

  std::unique_lock<std::shared_mutex> data_lock(rw_lock_);
  if (lifecycle_state_.load(std::memory_order_acquire) ==
      LifecycleState::Closed) {
    return;
  }
  lifecycle_state_.store(LifecycleState::Closed, std::memory_order_release);

  std::string first_error;
  if (wal_) {
    try {
      wal_->Close();
    } catch (const std::exception &error) {
      RecordFirstError(first_error, error.what());
    }
  }
  for (const auto &reader : sstables_) {
    try {
      reader->Close();
    } catch (const std::exception &error) {
      RecordFirstError(first_error, error.what());
    }
  }
  if (!first_error.empty()) {
    throw std::runtime_error(first_error);
  }
}

} // namespace lrdb
