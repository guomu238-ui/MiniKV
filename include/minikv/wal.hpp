#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "minikv/status.hpp"

namespace minikv {

enum class RecordType : std::uint8_t { kPut = 1, kDelete = 2 };

struct WalRecord {
    RecordType type = RecordType::kPut;
    std::string key;
    std::string value;
};

struct WalReplayResult {
    std::size_t valid_records = 0;
    std::uint64_t valid_bytes = 0;
    bool corrupted_tail_handled = false;
};

// Writers require external synchronization. Close the writer before replaying.
class WalWriter {
public:
    static Status Open(const std::filesystem::path& path, bool sync_on_write,
                       std::unique_ptr<WalWriter>* out);
    ~WalWriter();
    WalWriter(const WalWriter&) = delete;
    WalWriter& operator=(const WalWriter&) = delete;

    Status AppendPut(std::string_view key, std::string_view value);
    Status AppendDelete(std::string_view key);
    Status Sync();
    Status Close();
    std::uint64_t FileSize() const;

private:
    WalWriter(std::FILE* file, bool sync_on_write, std::uint64_t size);
    Status Append(RecordType type, std::string_view key, std::string_view value);
    std::FILE* file_;
    bool sync_on_write_;
    bool failed_ = false;
    std::uint64_t size_;
};

class WalReader {
public:
    static Status Replay(const std::filesystem::path& path,
                         const std::function<void(const WalRecord&)>& visitor,
                         WalReplayResult* result = nullptr,
                         bool truncate_corrupted_tail = true);
};

}  // namespace minikv
