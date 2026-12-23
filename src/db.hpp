#pragma once

#include "memtable.hpp"
#include "record.hpp"
#include "sstable.hpp"
#include "wal.hpp"

#include <atomic>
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

  enum class LifecycleState : uint8_t {
    Open,
    Closing,
    Closed,
  };

  static std::unique_ptr<DB>
  Open(const std::filesystem::path &wal_path, int max_level,
       int64_t memtable_size_limit = kDefaultMemTableSizeLimit);

  ~DB() noexcept;
  DB(const DB &) = delete;
  DB &operator=(const DB &) = delete;

  void Put(std::string key, std::vector<uint8_t> value);
  void Put(std::string_view key, std::string_view value);
  std::optional<std::vector<uint8_t>> Get(std::string_view key) const;
  std::optional<std::string> GetString(std::string_view key) const;
  void Close();

private:
  using SSTableList = std::vector<std::shared_ptr<SSTableReader>>;

  enum class FlushState : uint8_t {
    Idle,
    Pending,
    Flushing,
  };

  enum class CompactionState : uint8_t {
    Idle,
    Running,
  };

  enum class WalRotationState : uint8_t {
    SingleActive,
    RotatedPendingCleanup,
  };

  enum class BackgroundWorkerState : uint8_t {
    Idle,
    FlushPending,
    FlushPendingThenStop,
    StopRequested,
  };

  enum class BackgroundCommand : uint8_t {
    Flush,
    Stop,
  };

  enum class RecoveryMode : uint8_t {
    Normal,
    FinishRotatedWal,
  };

  DB(std::shared_ptr<SkipList> memtable, std::unique_ptr<WAL> wal,
     std::filesystem::path wal_path, std::filesystem::path directory,
     uint64_t next_sstable_id, SSTableList sstables, int max_level,
     int64_t memtable_size_limit);

  void PutInternal(std::string_view key, const uint8_t *value,
                   size_t value_length, bool is_deleted);
  void TryRotateWalAfterFreeze();
  void CleanupRotatedWalIfPending();
  void RequestBackgroundFlushLocked() noexcept;
  void RequestBackgroundStopLocked() noexcept;
  BackgroundCommand WaitForNextBackgroundCommand();
  void BackgroundLoop();
  void Flush();
  void MaybeCompact();
  void CompactSSTables(const SSTableList &source_readers,
                       const std::filesystem::path &output_sstable_path);

  static RecoveryMode
  DetermineRecoveryMode(const std::filesystem::path &old_wal_path);
  static std::pair<SSTableList, uint64_t>
  LoadSSTables(const std::filesystem::path &directory);
  static std::shared_ptr<SSTableReader>
  WriteMemtableAtomically(const std::filesystem::path &sstable_path,
                          const SkipList &memtable);

  std::shared_ptr<SkipList> memtable_;
  std::shared_ptr<SkipList> immutable_memtable_;
  std::unique_ptr<WAL> wal_;
  std::filesystem::path wal_path_;
  std::filesystem::path wal_old_path_;
  std::filesystem::path directory_;
  uint64_t next_sstable_id_ = 0;
  SSTableList sstables_;
  int max_level_ = 10;
  int64_t memtable_size_limit_ = kDefaultMemTableSizeLimit;
  FlushState flush_state_ = FlushState::Idle;
  CompactionState compaction_state_ = CompactionState::Idle;
  WalRotationState wal_rotation_state_ = WalRotationState::SingleActive;
  std::atomic<LifecycleState> lifecycle_state_{LifecycleState::Open};
  std::vector<uint8_t> wal_buffer_;

  mutable std::shared_mutex rw_lock_;
  std::mutex write_mutex_;
  std::mutex close_mutex_;
  std::mutex background_mutex_;
  std::condition_variable background_cv_;
  BackgroundWorkerState background_state_ = BackgroundWorkerState::Idle;
  std::thread background_worker_;
};

} // namespace lrdb
