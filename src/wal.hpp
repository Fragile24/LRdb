#pragma once

#include "io.hpp"
#include "record.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>

namespace lrdb {

class WAL {
public:
    static constexpr uint64_t kMaxRecordSize = 64ULL * 1024ULL * 1024ULL;

    static std::unique_ptr<WAL> Open(const std::filesystem::path& path);

    void Write(const Entry& entry);
    void Close();

    // Replay calls apply for every valid record in path. A missing WAL is empty.
    static void Replay(
        const std::filesystem::path& path,
        const std::function<void(Entry)>& apply);

private:
    explicit WAL(File file) noexcept : file_(std::move(file)) {}

    File file_;
};

}  // namespace lrdb
