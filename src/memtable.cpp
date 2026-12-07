#include "memtable.hpp"

#include <algorithm>
#include <utility>

namespace lrdb {

SkipList::SkipList(int max_level)
    : max_level_(std::max(1, max_level)),
      level_(1),
      size_(0),
      rng_(0x9e3779b97f4a7c15ULL) {
    head_ = new Node{};
    head_->forward.assign(static_cast<size_t>(max_level_), nullptr);
}

SkipList::~SkipList() noexcept {
    Node* curr = head_;
    while (curr != nullptr) {
        Node* next = curr->forward.empty() ? nullptr : curr->forward[0];
        delete curr;
        curr = next;
    }
}

int SkipList::RandomLevel() noexcept {
    int lvl = 1;
    while (lvl < max_level_) {
        rng_ ^= rng_ << 13;
        rng_ ^= rng_ >> 7;
        rng_ ^= rng_ << 17;
        if ((rng_ & 1ULL) == 0) {
            break;
        }
        ++lvl;
    }
    return lvl;
}

SkipList::Node* SkipList::FindLessThan(
    std::string_view key,
    std::vector<Node*>* update) const noexcept {
    Node* curr = head_;
    for (int i = level_ - 1; i >= 0; --i) {
        const auto idx = static_cast<size_t>(i);
        while (curr->forward[idx] != nullptr && curr->forward[idx]->key < key) {
            curr = curr->forward[idx];
        }
        if (update != nullptr) {
            (*update)[idx] = curr;
        }
    }
    return curr;
}

void SkipList::Put(Entry entry) {
    std::vector<Node*> update(static_cast<size_t>(max_level_), nullptr);
    Node* curr = FindLessThan(entry.key, &update)->forward[0];

    if (curr != nullptr && curr->key == entry.key) {
        size_ += static_cast<int64_t>(entry.value.size()) -
                 static_cast<int64_t>(curr->value.size());
        curr->value = std::move(entry.value);
        curr->deleted = entry.deleted;
        return;
    }

    int new_level = RandomLevel();
    if (new_level > level_) {
        for (int i = level_; i < new_level; ++i) {
            update[static_cast<size_t>(i)] = head_;
        }
        level_ = new_level;
    }

    const int64_t added_size =
        static_cast<int64_t>(entry.key.size() + entry.value.size());
    auto* new_node = new Node{
        std::move(entry.key),
        std::move(entry.value),
        entry.deleted,
        std::vector<Node*>(static_cast<size_t>(new_level), nullptr),
    };
    for (int i = 0; i < new_level; ++i) {
        const auto idx = static_cast<size_t>(i);
        new_node->forward[idx] = update[idx]->forward[idx];
        update[idx]->forward[idx] = new_node;
    }
    size_ += added_size;
}

std::optional<Entry> SkipList::Get(std::string_view key) const {
    const Node* curr = FindLessThan(key, nullptr)->forward[0];
    if (curr != nullptr && curr->key == key) {
        return Entry{curr->key, curr->value, curr->deleted};
    }
    return std::nullopt;
}

std::vector<Entry> SkipList::Entries() const {
    std::vector<Entry> entries;
    for (const Node* n = head_->forward[0]; n != nullptr; n = n->forward[0]) {
        entries.push_back(Entry{n->key, n->value, n->deleted});
    }
    return entries;
}

int64_t SkipList::Size() const noexcept {
    return size_;
}

}  // namespace lrdb
