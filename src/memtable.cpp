#include "memtable.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <utility>

namespace lrdb {

uint8_t* SkipList::Arena::Alloc(size_t bytes, size_t align) {
    if (bytes == 0) {
        return nullptr;
    }
    if (align == 0 || (align & (align - 1)) != 0) {
        throw std::invalid_argument("arena alignment must be a power of two");
    }

    const uintptr_t addr = reinterpret_cast<uintptr_t>(cur_);
    const size_t misalign = addr & (align - 1);
    const size_t pad = misalign == 0 ? 0 : (align - misalign);
    if (pad <= remaining_ && bytes <= remaining_ - pad) {
        uint8_t* result = cur_ + pad;
        cur_ += bytes + pad;
        remaining_ -= bytes + pad;
        return result;
    }

    if (bytes > kChunkSize / 2 || align > kChunkSize / 2) {
        if (bytes > std::numeric_limits<size_t>::max() - align) {
            throw std::bad_alloc();
        }
        auto chunk = std::make_unique<uint8_t[]>(bytes + align);
        uint8_t* raw = chunk.get();
        const uintptr_t raw_addr = reinterpret_cast<uintptr_t>(raw);
        const size_t raw_pad = (align - (raw_addr & (align - 1))) & (align - 1);
        chunks_.push_back(std::move(chunk));
        return raw + raw_pad;
    }

    auto chunk = std::make_unique<uint8_t[]>(kChunkSize);
    cur_ = chunk.get();
    remaining_ = kChunkSize;
    chunks_.push_back(std::move(chunk));

    const uintptr_t new_addr = reinterpret_cast<uintptr_t>(cur_);
    const size_t new_pad = (align - (new_addr & (align - 1))) & (align - 1);
    uint8_t* result = cur_ + new_pad;
    cur_ += bytes + new_pad;
    remaining_ -= bytes + new_pad;
    return result;
}

SkipList::SkipList(int max_level)
    : max_level_(std::clamp(max_level, 1, kMaxAllowedLevel)),
      level_(1),
      size_(0),
      rng_(0x9e3779b97f4a7c15ULL) {
    const size_t head_bytes = sizeof(Node) + static_cast<size_t>(max_level_) * sizeof(Node*);
    uint8_t* mem = arena_.Alloc(head_bytes, alignof(Node));
    head_ = new (mem) Node{};
    head_->height = static_cast<uint8_t>(max_level_);
    std::fill_n(head_->Forward(), max_level_, nullptr);

    constexpr size_t kInitialHashCap = 256;
    hash_table_.resize(kInitialHashCap);
    hash_mask_ = kInitialHashCap - 1;
}

int SkipList::RandomLevel() noexcept {
    rng_ ^= rng_ << 13;
    rng_ ^= rng_ >> 7;
    rng_ ^= rng_ << 17;
    const int tz = std::countr_zero(rng_);
    const int lvl = 1 + (tz >> 1);
    return lvl < max_level_ ? lvl : max_level_;
}

SkipList::Node* SkipList::FindExact(
    std::string_view key,
    uint64_t hash,
    uint64_t prefix) const noexcept {
    const uint32_t tag = static_cast<uint32_t>(hash >> 32) | 1U;
    size_t idx = static_cast<size_t>(hash) & hash_mask_;
    while (true) {
        const HashSlot& slot = hash_table_[idx];
        if (slot.node == nullptr) {
            return nullptr;
        }
        if (slot.tag == tag && NodeKeyEquals(slot.node, key, prefix)) {
            return slot.node;
        }
        idx = (idx + 1) & hash_mask_;
    }
}

void SkipList::Rehash(size_t new_cap) {
    std::vector<HashSlot> next(new_cap);
    const size_t new_mask = new_cap - 1;
    for (const HashSlot& slot : hash_table_) {
        if (slot.node == nullptr) {
            continue;
        }
        size_t idx = static_cast<size_t>(slot.node->key_hash) & new_mask;
        while (next[idx].node != nullptr) {
            idx = (idx + 1) & new_mask;
        }
        next[idx] = slot;
    }
    hash_table_ = std::move(next);
    hash_mask_ = new_mask;
}

void SkipList::Put(Entry entry) {
    Put(entry.key, entry.value.data(), entry.value.size(), entry.deleted);
}

void SkipList::Put(
    std::string_view key,
    const uint8_t* value,
    size_t value_len,
    bool deleted) {
    if (key.size() > std::numeric_limits<uint32_t>::max()) {
        throw std::runtime_error("memtable key size exceeds limit");
    }
    if (value_len > std::numeric_limits<uint32_t>::max()) {
        throw std::runtime_error("memtable value size exceeds limit");
    }

    if ((count_ + 1) * 10 >= hash_table_.size() * 7) {
        Rehash(hash_table_.size() * 2);
    }

    const uint64_t hash = HashKey64(key);
    const uint64_t prefix = KeyPrefix(key);
    const uint32_t tag = static_cast<uint32_t>(hash >> 32) | 1U;

    size_t slot_idx = static_cast<size_t>(hash) & hash_mask_;
    while (true) {
        HashSlot& slot = hash_table_[slot_idx];
        if (slot.node == nullptr) {
            break;
        }
        if (slot.tag == tag && NodeKeyEquals(slot.node, key, prefix)) {
            Node* existing = slot.node;
            if (value_len > 0) {
                if (value_len <= existing->val_cap && existing->val_ptr != nullptr) {
                    std::memcpy(existing->val_ptr, value, value_len);
                } else {
                    uint8_t* new_val = arena_.Alloc(value_len, 1);
                    std::memcpy(new_val, value, value_len);
                    existing->val_ptr = new_val;
                    existing->val_cap = static_cast<uint32_t>(value_len);
                }
            }
            size_ += static_cast<int64_t>(value_len) - static_cast<int64_t>(existing->val_len);
            existing->val_len = static_cast<uint32_t>(value_len);
            existing->deleted = deleted;
            return;
        }
        slot_idx = (slot_idx + 1) & hash_mask_;
    }

    Node* update[kMaxAllowedLevel];
    Node* curr = head_;
    for (int i = level_ - 1; i >= 0; --i) {
        Node* next = curr->Forward()[i];
        while (next != nullptr && NodeKeyLess(next, key, prefix)) {
            curr = next;
            next = curr->Forward()[i];
        }
        update[i] = curr;
    }

    const int new_level = RandomLevel();
    if (new_level > level_) {
        for (int i = level_; i < new_level; ++i) {
            update[i] = head_;
        }
        level_ = new_level;
    }

    const size_t forward_bytes = static_cast<size_t>(new_level) * sizeof(Node*);
    const size_t header_bytes = sizeof(Node) + forward_bytes;
    if (key.size() > std::numeric_limits<size_t>::max() - header_bytes ||
        value_len > std::numeric_limits<size_t>::max() - header_bytes - key.size()) {
        throw std::bad_alloc();
    }
    const size_t total_bytes = header_bytes + key.size() + value_len;
    uint8_t* mem = arena_.Alloc(total_bytes, alignof(Node));
    auto* new_node = new (mem) Node{};
    new_node->key_prefix = prefix;
    new_node->key_hash = hash;
    new_node->key_len = static_cast<uint32_t>(key.size());
    new_node->val_len = static_cast<uint32_t>(value_len);
    new_node->val_cap = static_cast<uint32_t>(value_len);
    new_node->deleted = deleted;
    new_node->height = static_cast<uint8_t>(new_level);

    char* key_dst = reinterpret_cast<char*>(mem + header_bytes);
    if (!key.empty()) {
        std::memcpy(key_dst, key.data(), key.size());
    }
    new_node->key_ptr = key_dst;

    if (value_len > 0) {
        uint8_t* val_dst = reinterpret_cast<uint8_t*>(key_dst + key.size());
        std::memcpy(val_dst, value, value_len);
        new_node->val_ptr = val_dst;
    } else {
        new_node->val_ptr = nullptr;
    }

    Node** new_fwd = new_node->Forward();
    for (int i = 0; i < new_level; ++i) {
        Node** upd_fwd = update[i]->Forward();
        new_fwd[i] = upd_fwd[i];
        upd_fwd[i] = new_node;
    }

    hash_table_[slot_idx] = HashSlot{tag, new_node};
    ++count_;
    size_ += static_cast<int64_t>(key.size()) + static_cast<int64_t>(value_len);
}

std::optional<Entry> SkipList::Get(std::string_view key) const {
    const uint64_t hash = HashKey64(key);
    const uint64_t prefix = KeyPrefix(key);
    const Node* node = FindExact(key, hash, prefix);
    if (node == nullptr) {
        return std::nullopt;
    }
    Entry e;
    e.key.assign(node->key_ptr, node->key_len);
    if (node->val_len > 0) {
        e.value.assign(node->val_ptr, node->val_ptr + node->val_len);
    }
    e.deleted = node->deleted;
    return e;
}

bool SkipList::GetValue(
    std::string_view key,
    std::vector<uint8_t>& out,
    bool& deleted) const {
    return GetValueWithHash(key, HashKey64(key), KeyPrefix(key), out, deleted);
}

bool SkipList::GetValueWithHash(
    std::string_view key,
    uint64_t hash,
    uint64_t prefix,
    std::vector<uint8_t>& out,
    bool& deleted) const {
    const Node* node = FindExact(key, hash, prefix);
    if (node == nullptr) {
        return false;
    }
    deleted = node->deleted;
    if (!deleted && node->val_len > 0) {
        out.assign(node->val_ptr, node->val_ptr + node->val_len);
    } else {
        out.clear();
    }
    return true;
}

bool SkipList::GetString(
    std::string_view key,
    std::string& out,
    bool& deleted) const {
    return GetStringWithHash(key, HashKey64(key), KeyPrefix(key), out, deleted);
}

bool SkipList::GetStringWithHash(
    std::string_view key,
    uint64_t hash,
    uint64_t prefix,
    std::string& out,
    bool& deleted) const {
    const Node* node = FindExact(key, hash, prefix);
    if (node == nullptr) {
        return false;
    }
    deleted = node->deleted;
    if (!deleted && node->val_len > 0) {
        out.assign(reinterpret_cast<const char*>(node->val_ptr), node->val_len);
    } else {
        out.clear();
    }
    return true;
}

std::vector<Entry> SkipList::Entries() const {
    std::vector<Entry> entries;
    entries.reserve(count_);
    for (const Node* n = head_->Forward()[0]; n != nullptr; n = n->Forward()[0]) {
        Entry e;
        e.key.assign(n->key_ptr, n->key_len);
        if (n->val_len > 0) {
            e.value.assign(n->val_ptr, n->val_ptr + n->val_len);
        }
        e.deleted = n->deleted;
        entries.push_back(std::move(e));
    }
    return entries;
}

}  // namespace lrdb
