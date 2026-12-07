#pragma once

#include "record.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lrdb {

class SkipList {
public:
    explicit SkipList(int max_level);
    ~SkipList() noexcept;

    SkipList(const SkipList&) = delete;
    SkipList& operator=(const SkipList&) = delete;

    void Put(Entry entry);
    std::optional<Entry> Get(std::string_view key) const;
    std::vector<Entry> Entries() const;
    int64_t Size() const noexcept;

private:
    struct Node {
        std::string key;
        std::vector<uint8_t> value;
        bool deleted = false;
        std::vector<Node*> forward;
    };

    int RandomLevel() noexcept;
    Node* FindLessThan(std::string_view key, std::vector<Node*>* update) const noexcept;

    Node* head_ = nullptr;
    int max_level_ = 1;
    int level_ = 1;
    int64_t size_ = 0;
    uint64_t rng_ = 0x9e3779b97f4a7c15ULL;
};

}  // namespace lrdb
