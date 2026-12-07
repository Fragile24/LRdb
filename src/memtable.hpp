#pragma once

#include "io.hpp"
#include "record.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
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

    SkipList(const SkipList&) = delete;
    SkipList& operator=(const SkipList&) = delete;

    void Put(Entry entry);
    void Put(std::string_view key, const uint8_t* value, size_t value_len, bool deleted);

    std::optional<Entry> Get(std::string_view key) const;
    bool GetValue(std::string_view key, std::vector<uint8_t>& out, bool& deleted) const;
    bool GetValueWithHash(
        std::string_view key,
        uint64_t hash,
        uint64_t prefix,
        std::vector<uint8_t>& out,
        bool& deleted) const;
    bool GetString(std::string_view key, std::string& out, bool& deleted) const;
    bool GetStringWithHash(
        std::string_view key,
        uint64_t hash,
        uint64_t prefix,
        std::string& out,
        bool& deleted) const;

    std::vector<Entry> Entries() const;
    int64_t Size() const noexcept { return size_; }
    size_t Count() const noexcept { return count_; }

    static inline uint64_t KeyPrefix(std::string_view key) noexcept {
        if (key.size() >= 8) {
            return DecodeBE64(reinterpret_cast<const uint8_t*>(key.data()));
        }
        uint64_t prefix = 0;
        for (size_t i = 0; i < key.size(); ++i) {
            prefix |= static_cast<uint64_t>(static_cast<uint8_t>(key[i])) << (56 - i * 8);
        }
        return prefix;
    }

    template <typename Fn>
    void ForEach(Fn&& fn) const {
        for (const Node* n = head_->Forward()[0]; n != nullptr; n = n->Forward()[0]) {
            fn(std::string_view(n->key_ptr, n->key_len), n->val_ptr, n->val_len, n->deleted);
        }
    }

private:
    static constexpr int kMaxAllowedLevel = 32;

    struct Node {
        uint64_t key_prefix = 0;
        uint64_t key_hash = 0;
        const char* key_ptr = nullptr;
        uint8_t* val_ptr = nullptr;
        uint32_t key_len = 0;
        uint32_t val_len = 0;
        uint32_t val_cap = 0;
        bool deleted = false;
        uint8_t height = 0;

        Node** Forward() noexcept {
            return reinterpret_cast<Node**>(this + 1);
        }
        Node* const* Forward() const noexcept {
            return reinterpret_cast<Node* const*>(this + 1);
        }
    };
    static_assert(sizeof(Node) % alignof(Node*) == 0);

    struct HashSlot {
        uint32_t tag = 0;
        Node* node = nullptr;
    };

    class Arena {
    public:
        static constexpr size_t kChunkSize = 64 * 1024;
        uint8_t* Alloc(size_t bytes, size_t align = 8);

    private:
        std::vector<std::unique_ptr<uint8_t[]>> chunks_;
        uint8_t* cur_ = nullptr;
        size_t remaining_ = 0;
    };

    static inline bool NodeKeyLess(const Node* node, std::string_view key, uint64_t prefix) noexcept {
        if (node->key_prefix != prefix) {
            return node->key_prefix < prefix;
        }
        const size_t min_len = node->key_len < key.size() ? node->key_len : key.size();
        if (min_len > 8) {
            const int cmp = std::memcmp(node->key_ptr + 8, key.data() + 8, min_len - 8);
            if (cmp != 0) {
                return cmp < 0;
            }
        }
        return node->key_len < key.size();
    }

    static inline bool NodeKeyEquals(const Node* node, std::string_view key, uint64_t prefix) noexcept {
        if (node->key_len != key.size() || node->key_prefix != prefix) {
            return false;
        }
        if (key.size() <= 8) {
            return true;
        }
        return std::memcmp(node->key_ptr + 8, key.data() + 8, key.size() - 8) == 0;
    }

    int RandomLevel() noexcept;
    Node* FindExact(std::string_view key, uint64_t hash, uint64_t prefix) const noexcept;
    void Rehash(size_t new_cap);

    Arena arena_;
    Node* head_ = nullptr;
    std::vector<HashSlot> hash_table_;
    size_t hash_mask_ = 0;
    size_t count_ = 0;
    int max_level_ = 1;
    int level_ = 1;
    int64_t size_ = 0;
    uint64_t rng_ = 0x9e3779b97f4a7c15ULL;
};

}  // namespace lrdb
