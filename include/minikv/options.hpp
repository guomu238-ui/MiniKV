#pragma once

#include <cstddef>

namespace minikv {

struct Options {
    std::size_t memtable_size_bytes = 4 * 1024 * 1024;
    std::size_t data_block_size_bytes = 4 * 1024;
    bool enable_bloom_filter = true;
    std::size_t bloom_bits_per_key = 10;
    bool sync_wal = true;
    std::size_t l0_compaction_trigger = 4;
    bool enable_background_compaction = true;
    bool create_if_missing = true;
};

}  // namespace minikv
