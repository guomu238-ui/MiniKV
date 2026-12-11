#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "minikv/options.hpp"
#include "minikv/sstable.hpp"
#include "minikv/status.hpp"

namespace minikv {

inline constexpr std::uint64_t kManifestMagic = 0x4D4B564D414E3031ULL;

struct SSTableFileMeta {
    std::uint64_t file_id = 0;
    std::uint32_t level = 0;
    std::uint64_t file_size = 0;
    std::string min_key;
    std::string max_key;
};

struct ManifestData {
    std::uint64_t next_file_id = 1;
    std::uint64_t min_valid_wal_id = 1;
    std::vector<SSTableFileMeta> l0_files;
    std::vector<SSTableFileMeta> l1_files;
};

class ManifestStore {
public:
    static Status SaveAtomic(const std::filesystem::path& db_dir, const ManifestData& data);
    static Status Load(const std::filesystem::path& db_dir, ManifestData* out);
};

std::filesystem::path WalFilePath(const std::filesystem::path& db_dir, std::uint64_t file_id);
std::filesystem::path SSTableFilePath(const std::filesystem::path& db_dir, std::uint64_t file_id);

struct CompactionInput {
    // Newest source first. Drop tombstones only when all older sources are included.
    std::vector<std::shared_ptr<const SSTableReader>> tables;
    bool drop_tombstones = true;
    std::uint64_t target_file_bytes = 4 * 1024 * 1024;
};

struct CompactionOutput {
    std::vector<SSTableFileMeta> new_files;
    std::vector<std::shared_ptr<const SSTableReader>> new_readers;
    std::uint64_t input_entries = 0;
    std::uint64_t output_entries = 0;
    std::uint64_t dropped_versions = 0;
    std::uint64_t dropped_tombstones = 0;
};

class Compactor {
public:
    static Status Run(const std::filesystem::path& db_dir, const Options& options,
                      const CompactionInput& input,
                      const std::function<std::uint64_t()>& alloc_file_id,
                      CompactionOutput* out);
};

namespace detail {
Status SyncDatabaseDirectory(const std::filesystem::path& dir);
}

}  // namespace minikv
