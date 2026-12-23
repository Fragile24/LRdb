#pragma once

#include "record.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lrdb {

class SkipList {
public:
  explicit SkipList(int max_level);
  ~SkipList() noexcept = default;
  SkipList(const SkipList &) = delete;
  SkipList &operator=(const SkipList &) = delete;

  void Put(Entry entry);
  void Put(std::string_view key, const uint8_t *value, size_t value_length,
           bool is_deleted);
  std::optional<Entry> Get(std::string_view key) const;
  std::vector<Entry> Entries() const;

  int64_t Size() const noexcept { return size_bytes_; }
  size_t Count() const noexcept { return entry_count_; }

  template <typename Visitor> void ForEach(Visitor &&visitor) const {
    for (const Node *node = head_->forward[0]; node != nullptr;
         node = node->forward[0]) {
      visitor(std::string_view(node->key), node->value.data(),
              node->value.size(), node->deleted);
    }
  }

private:
  static constexpr int kMaxAllowedLevel = 32;
  static constexpr uint64_t kInitialRngSeed = 0x9e3779b97f4a7c15ULL;

  struct Node {
    std::string key;
    std::vector<uint8_t> value;
    bool deleted = false;
    std::vector<Node *> forward;
  };

  enum class LookupOutcome : uint8_t {
    FoundExisting,
    NotFound,
  };

  using PredecessorList = std::array<Node *, kMaxAllowedLevel>;

  Node *FindPredecessors(std::string_view key,
                         PredecessorList &predecessors) const noexcept;
  const Node *FindCandidate(std::string_view key) const noexcept;
  static LookupOutcome ClassifyCandidate(const Node *candidate,
                                         std::string_view key) noexcept;
  void UpdateExistingNode(Node &node, const uint8_t *value, size_t value_length,
                          bool is_deleted);
  void InsertNewNode(std::string_view key, const uint8_t *value,
                     size_t value_length, bool is_deleted,
                     PredecessorList &predecessors);
  int RandomLevel() noexcept;

  std::vector<std::unique_ptr<Node>> nodes_;
  Node *head_ = nullptr;
  size_t entry_count_ = 0;
  int max_level_ = 1;
  int current_level_ = 1;
  int64_t size_bytes_ = 0;
  uint64_t rng_state_ = kInitialRngSeed;
};

} // namespace lrdb
