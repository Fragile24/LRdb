#include "memtable.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <stdexcept>

namespace lrdb {

namespace {

constexpr int kXorshiftLeftFirst = 13;
constexpr int kXorshiftRight = 7;
constexpr int kXorshiftLeftSecond = 17;

void AssignBytes(std::vector<uint8_t> &destination, const uint8_t *value,
                 size_t value_length) {
  if (value_length > 0) {
    destination.assign(value, value + value_length);
  } else {
    destination.clear();
  }
}

} // namespace

SkipList::SkipList(int max_level)
    : max_level_(std::clamp(max_level, 1, kMaxAllowedLevel)) {
  auto head = std::make_unique<Node>();
  head->forward.assign(static_cast<size_t>(max_level_), nullptr);
  head_ = head.get();
  nodes_.push_back(std::move(head));
}

int SkipList::RandomLevel() noexcept {
  rng_state_ ^= rng_state_ << kXorshiftLeftFirst;
  rng_state_ ^= rng_state_ >> kXorshiftRight;
  rng_state_ ^= rng_state_ << kXorshiftLeftSecond;
  const int trailing_zero_pairs = std::countr_zero(rng_state_) >> 1;
  return std::min(1 + trailing_zero_pairs, max_level_);
}

SkipList::Node *
SkipList::FindPredecessors(std::string_view key,
                           PredecessorList &predecessors) const noexcept {
  Node *current = head_;
  for (int level_index = current_level_ - 1; level_index >= 0; --level_index) {
    const size_t forward_slot = static_cast<size_t>(level_index);
    while (current->forward[forward_slot] != nullptr &&
           current->forward[forward_slot]->key < key) {
      current = current->forward[forward_slot];
    }
    predecessors[forward_slot] = current;
  }
  return current->forward[0];
}

const SkipList::Node *
SkipList::FindCandidate(std::string_view key) const noexcept {
  const Node *current = head_;
  for (int level_index = current_level_ - 1; level_index >= 0; --level_index) {
    const size_t forward_slot = static_cast<size_t>(level_index);
    while (current->forward[forward_slot] != nullptr &&
           current->forward[forward_slot]->key < key) {
      current = current->forward[forward_slot];
    }
  }
  return current->forward[0];
}

SkipList::LookupOutcome
SkipList::ClassifyCandidate(const Node *candidate,
                            std::string_view key) noexcept {
  if (candidate != nullptr && candidate->key == key) {
    return LookupOutcome::FoundExisting;
  }
  return LookupOutcome::NotFound;
}

void SkipList::UpdateExistingNode(Node &node, const uint8_t *value,
                                  size_t value_length, bool is_deleted) {
  const int64_t previous_value_size = static_cast<int64_t>(node.value.size());
  AssignBytes(node.value, value, value_length);
  node.deleted = is_deleted;
  size_bytes_ += static_cast<int64_t>(value_length) - previous_value_size;
}

void SkipList::InsertNewNode(std::string_view key, const uint8_t *value,
                             size_t value_length, bool is_deleted,
                             PredecessorList &predecessors) {
  const int new_node_level = RandomLevel();
  if (new_node_level > current_level_) {
    for (int level_index = current_level_; level_index < new_node_level;
         ++level_index) {
      predecessors[static_cast<size_t>(level_index)] = head_;
    }
    current_level_ = new_node_level;
  }

  auto new_node = std::make_unique<Node>();
  new_node->key.assign(key.data(), key.size());
  AssignBytes(new_node->value, value, value_length);
  new_node->deleted = is_deleted;
  new_node->forward.assign(static_cast<size_t>(new_node_level), nullptr);

  Node *raw_node = new_node.get();
  for (int level_index = 0; level_index < new_node_level; ++level_index) {
    const size_t forward_slot = static_cast<size_t>(level_index);
    raw_node->forward[forward_slot] =
        predecessors[forward_slot]->forward[forward_slot];
    predecessors[forward_slot]->forward[forward_slot] = raw_node;
  }
  nodes_.push_back(std::move(new_node));
  ++entry_count_;
  size_bytes_ +=
      static_cast<int64_t>(key.size()) + static_cast<int64_t>(value_length);
}

void SkipList::Put(Entry entry) {
  Put(entry.key, entry.value.data(), entry.value.size(), entry.deleted);
}

void SkipList::Put(std::string_view key, const uint8_t *value,
                   size_t value_length, bool is_deleted) {
  if (key.size() > std::numeric_limits<uint32_t>::max() ||
      value_length > std::numeric_limits<uint32_t>::max()) {
    throw std::runtime_error("memtable entry size exceeds limit");
  }

  PredecessorList predecessors{};
  Node *candidate = FindPredecessors(key, predecessors);
  switch (ClassifyCandidate(candidate, key)) {
  case LookupOutcome::FoundExisting:
    UpdateExistingNode(*candidate, value, value_length, is_deleted);
    return;
  case LookupOutcome::NotFound:
    InsertNewNode(key, value, value_length, is_deleted, predecessors);
    return;
  }
}

std::optional<Entry> SkipList::Get(std::string_view key) const {
  const Node *candidate = FindCandidate(key);
  if (ClassifyCandidate(candidate, key) == LookupOutcome::NotFound) {
    return std::nullopt;
  }
  return Entry{candidate->key, candidate->value, candidate->deleted};
}

std::vector<Entry> SkipList::Entries() const {
  std::vector<Entry> entries;
  entries.reserve(entry_count_);
  for (const Node *node = head_->forward[0]; node != nullptr;
       node = node->forward[0]) {
    entries.push_back(Entry{node->key, node->value, node->deleted});
  }
  return entries;
}

} // namespace lrdb
