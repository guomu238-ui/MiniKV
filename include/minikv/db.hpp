#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "minikv/options.hpp"
#include "minikv/sstable.hpp"
#include "minikv/status.hpp"

namespace minikv {

struct DBStats {
    std::size_t memtable_bytes = 0;
    std::size_t memtable_entries = 0;
    std::size_t l0_file_count = 0;
    std::size_t l1_file_count = 0;
    std::uint64_t l0_total_bytes = 0;
    std::uint64_t l1_total_bytes = 0;
    std::uint64_t total_sst_bytes = 0;
    std::uint64_t wal_bytes = 0;
    std::uint64_t flush_count = 0;
    std::uint64_t compaction_count = 0;
    std::uint64_t disk_block_reads = 0;
    std::uint64_t bloom_rejects = 0;
    std::uint64_t bloom_false_positives = 0;
    std::size_t recovered_wal_records = 0;
    bool corrupted_tail_handled = false;
};

// One DB owns the directory. Operations on that instance may run concurrently.
class DB {
public:
    static Status Open(const std::filesystem::path& dir, const Options& options,
                       std::unique_ptr<DB>* out);
    ~DB();
    DB(const DB&) = delete;
    DB& operator=(const DB&) = delete;

    Status Put(std::string_view key, std::string_view value);
    Status Delete(std::string_view key);
    Status Get(std::string_view key, std::string* value_out) const;
    Status Get(std::string_view key, std::string* value_out,
               SSTableLookupStats* stats, bool use_bloom = true) const;
    // Inclusive bounds. A limit of zero returns all visible entries.
    Status Scan(std::string_view start_key, std::string_view end_key,
                std::vector<std::pair<std::string, std::string>>* out,
                std::size_t limit = 0) const;

    Status Flush();
    Status Compact();
    DBStats Stats() const;
    Status Close();

private:
    struct Impl;
    explicit DB(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace minikv
