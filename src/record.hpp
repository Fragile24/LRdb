#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lrdb {

constexpr uint32_t kTombstoneMask = uint32_t{1} << 31;

struct Entry {
    std::string key;
    std::vector<uint8_t> value;
    bool deleted = false;
};

}  // namespace lrdb
