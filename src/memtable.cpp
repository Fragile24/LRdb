#include "memtable.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <stdexcept>

namespace lrdb {

SkipList::SkipList(int max_level) : max_level_(std::clamp(max_level, 1, kMaxAllowedLevel)) {
    auto head = std::make_unique<Node>();
    head->forward.assign(static_cast<size_t>(max_level_), nullptr);
    head_ = head.get();
    nodes_.push_back(std::move(head));
}

int SkipList::RandomLevel() noexcept {
    rng_ ^= rng_ << 13;
    rng_ ^= rng_ >> 7;
    rng_ ^= rng_ << 17;
    return std::min(1 + (std::countr_zero(rng_) >> 1), max_level_);
}

void SkipList::Put(Entry entry) {
    Put(entry.key, entry.value.data(), entry.value.size(), entry.deleted);
}

void SkipList::Put(std::string_view key, const uint8_t* value, size_t value_len, bool deleted) {
    if (key.size() > std::numeric_limits<uint32_t>::max() ||
        value_len > std::numeric_limits<uint32_t>::max()) {
        throw std::runtime_error("memtable entry size exceeds limit");
    }

    Node* update[kMaxAllowedLevel];
    Node* curr = head_;
    for (int i = level_ - 1; i >= 0; --i) {
        while (curr->forward[static_cast<size_t>(i)] != nullptr &&
               curr->forward[static_cast<size_t>(i)]->key < key) {
            curr = curr->forward[static_cast<size_t>(i)];
        }
        update[i] = curr;
    }

    if (Node* next = curr->forward[0]; next != nullptr && next->key == key) {
        const int64_t old_len = static_cast<int64_t>(next->value.size());
        if (value_len > 0) {
            next->value.assign(value, value + value_len);
        } else {
            next->value.clear();
        }
        next->deleted = deleted;
        size_ += static_cast<int64_t>(value_len) - old_len;
        return;
    }

    const int new_level = RandomLevel();
    if (new_level > level_) {
        for (int i = level_; i < new_level; ++i) {
            update[i] = head_;
        }
        level_ = new_level;
    }

    auto node = std::make_unique<Node>();
    node->key.assign(key.data(), key.size());
    if (value_len > 0) {
        node->value.assign(value, value + value_len);
    }
    node->deleted = deleted;
    node->forward.assign(static_cast<size_t>(new_level), nullptr);

    Node* raw = node.get();
    for (int i = 0; i < new_level; ++i) {
        raw->forward[static_cast<size_t>(i)] = update[i]->forward[static_cast<size_t>(i)];
        update[i]->forward[static_cast<size_t>(i)] = raw;
    }
    nodes_.push_back(std::move(node));
    ++count_;
    size_ += static_cast<int64_t>(key.size()) + static_cast<int64_t>(value_len);
}

std::optional<Entry> SkipList::Get(std::string_view key) const {
    const Node* curr = head_;
    for (int i = level_ - 1; i >= 0; --i) {
        while (curr->forward[static_cast<size_t>(i)] != nullptr &&
               curr->forward[static_cast<size_t>(i)]->key < key) {
            curr = curr->forward[static_cast<size_t>(i)];
        }
    }
    const Node* next = curr->forward[0];
    if (next == nullptr || next->key != key) {
        return std::nullopt;
    }
    return Entry{next->key, next->value, next->deleted};
}

std::vector<Entry> SkipList::Entries() const {
    std::vector<Entry> entries;
    entries.reserve(count_);
    for (const Node* n = head_->forward[0]; n != nullptr; n = n->forward[0]) {
        entries.push_back(Entry{n->key, n->value, n->deleted});
    }
    return entries;
}

}  // namespace lrdb
