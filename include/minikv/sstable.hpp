#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include "minikv/options.hpp"
#include "minikv/skiplist.hpp"
#include "minikv/status.hpp"

namespace minikv {

inline constexpr std::uint64_t kSSTableMagic = 0x4D4B565353543031ULL;
inline constexpr std::size_t kSSTableFooterSize = 40;

struct SSTableMetadata {
    std::uint64_t file_size = 0;
    std::uint64_t entry_count = 0;
    std::uint32_t block_count = 0;
    std::string min_key;
    std::string max_key;
    bool has_bloom_filter = false;
};

struct SSTableLookupStats {
    std::uint64_t disk_block_reads = 0;
    std::uint64_t bloom_rejects = 0;
    std::uint64_t bloom_false_positives = 0;
};

class SSTableBuilder {
public:
    static Status Open(const std::filesystem::path& path, const Options& options,
                       std::unique_ptr<SSTableBuilder>* out);
    ~SSTableBuilder();
    SSTableBuilder(const SSTableBuilder&) = delete;
    SSTableBuilder& operator=(const SSTableBuilder&) = delete;

    Status AddPut(std::string_view key, std::string_view value);
    Status AddDelete(std::string_view key);
    Status Finish(SSTableMetadata* meta_out = nullptr);
    Status Abandon();

private:
    struct Impl;
    explicit SSTableBuilder(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

class SSTableReader {
public:
    // Each iterator owns its position and block buffer. Its reader must outlive it.
    class Iterator {
    public:
        ~Iterator();
        Iterator(Iterator&&) noexcept;
        Iterator& operator=(Iterator&&) noexcept;
        Iterator(const Iterator&) = delete;
        Iterator& operator=(const Iterator&) = delete;
        void SeekToFirst();
        void Seek(std::string_view target);
        void Next();
        bool Valid() const;
        Status status() const;
        const std::string& key() const;
        const std::string& value() const;
        bool is_tombstone() const;

    private:
        friend class SSTableReader;
        struct Impl;
        explicit Iterator(std::unique_ptr<Impl> impl);
        std::unique_ptr<Impl> impl_;
    };

    static Status Open(const std::filesystem::path& path, std::unique_ptr<SSTableReader>* out);
    ~SSTableReader();
    SSTableReader(const SSTableReader&) = delete;
    SSTableReader& operator=(const SSTableReader&) = delete;

    // Concurrent reads are supported. Each caller must own its output and stats.
    // Stats accumulate data block reads only; Open's metadata reads are excluded.
    Status Get(std::string_view key, LookupResult* result, std::string* value_out,
               SSTableLookupStats* stats = nullptr, bool use_bloom = true) const;
    Iterator NewIterator() const;

    const std::filesystem::path& path() const;
    std::uint64_t file_size() const;
    std::uint32_t block_count() const;
    const std::string& min_key() const;
    const std::string& max_key() const;
    bool has_bloom_filter() const;
    bool empty() const;

private:
    struct Impl;
    explicit SSTableReader(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace minikv
