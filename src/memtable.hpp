#pragma once

#include "record.hpp"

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
    SkipList(const SkipList&) = delete;
    SkipList& operator=(const SkipList&) = delete;

    void Put(Entry entry);
    void Put(std::string_view key, const uint8_t* value, size_t value_len, bool deleted);
    std::optional<Entry> Get(std::string_view key) const;
    std::vector<Entry> Entries() const;

    int64_t Size() const noexcept { return size_; }
    size_t Count() const noexcept { return count_; }

    template <typename Fn>
    void ForEach(Fn&& fn) const {
        for (const Node* n = head_->forward[0]; n != nullptr; n = n->forward[0]) {
            fn(std::string_view(n->key), n->value.data(), n->value.size(), n->deleted);
        }
    }

private:
    static constexpr int kMaxAllowedLevel = 32;

    struct Node {
        std::string key;
        std::vector<uint8_t> value;
        bool deleted = false;
        std::vector<Node*> forward;
    };

    int RandomLevel() noexcept;

    std::vector<std::unique_ptr<Node>> nodes_;
    Node* head_ = nullptr;
    size_t count_ = 0;
    int max_level_ = 1;
    int level_ = 1;
    int64_t size_ = 0;
    uint64_t rng_ = 0x9e3779b97f4a7c15ULL;
};

}  // namespace lrdb
