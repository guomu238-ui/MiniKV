#include "minikv/compaction.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <queue>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_set>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "minikv/crc32.hpp"

namespace minikv {
namespace {

using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;

template <typename UInt>
void Encode(std::string& bytes, UInt number) {
    static_assert(std::is_unsigned_v<UInt>);
    for (unsigned i = 0; i < sizeof(UInt); ++i) {
        bytes.push_back(static_cast<char>((number >> (8 * i)) & 0xFFu));
    }
}

class Decoder {
public:
    explicit Decoder(std::string_view bytes) : bytes_(bytes) {}

    template <typename UInt>
    bool Read(UInt& number) {
        static_assert(std::is_unsigned_v<UInt>);
        if (bytes_.size() < sizeof(UInt)) { return false; }
        number = 0;
        for (unsigned i = 0; i < sizeof(UInt); ++i) {
            number |= static_cast<UInt>(static_cast<unsigned char>(bytes_[i])) << (8 * i);
        }
        bytes_.remove_prefix(sizeof(UInt));
        return true;
    }

    bool ReadString(std::string& value) {
        std::uint32_t length = 0;
        if (!Read(length) || length > bytes_.size()) { return false; }
        value = bytes_.substr(0, length);
        bytes_.remove_prefix(length);
        return true;
    }

    std::size_t Remaining() const { return bytes_.size(); }

private:
    std::string_view bytes_;
};

bool ValidManifest(const ManifestData& data) {
    constexpr auto max32 = std::numeric_limits<std::uint32_t>::max();
    if (data.min_valid_wal_id == 0 || data.min_valid_wal_id > data.next_file_id
        || data.l0_files.size() > max32 || data.l1_files.size() > max32) {
        return false;
    }
    std::unordered_set<std::uint64_t> ids;
    for (const auto* level : {&data.l0_files, &data.l1_files}) {
        const SSTableFileMeta* previous = nullptr;
        for (const auto& file : *level) {
            const bool l0 = level == &data.l0_files;
            if (file.file_id == 0 || file.file_id >= data.next_file_id || !ids.insert(file.file_id).second
                || file.level != (l0 ? 0u : 1u) || file.file_size < kSSTableFooterSize + 8
                || file.max_key < file.min_key || file.min_key.size() > max32 || file.max_key.size() > max32) {
                return false;
            }
            if (previous != nullptr && (l0 ? file.file_id >= previous->file_id
                                           : file.min_key <= previous->max_key)) {
                return false;
            }
            previous = &file;
        }
    }
    return true;
}

void WriteLevel(std::string& bytes, const std::vector<SSTableFileMeta>& files) {
    Encode(bytes, static_cast<std::uint32_t>(files.size()));
    for (const auto& file : files) {
        Encode(bytes, file.file_id);
        Encode(bytes, file.level);
        Encode(bytes, file.file_size);
        Encode(bytes, static_cast<std::uint32_t>(file.min_key.size()));
        bytes += file.min_key;
        Encode(bytes, static_cast<std::uint32_t>(file.max_key.size()));
        bytes += file.max_key;
    }
}

bool ReadLevel(Decoder& decoder, std::vector<SSTableFileMeta>& files) {
    std::uint32_t count = 0;
    if (!decoder.Read(count) || count > decoder.Remaining() / 28) { return false; }
    for (std::uint32_t i = 0; i < count; ++i) {
        SSTableFileMeta file;
        if (!decoder.Read(file.file_id) || !decoder.Read(file.level) || !decoder.Read(file.file_size)
            || !decoder.ReadString(file.min_key) || !decoder.ReadString(file.max_key)) {
            return false;
        }
        files.push_back(std::move(file));
    }
    return true;
}

std::string FileNumber(std::uint64_t id) {
    auto number = std::to_string(id);
    if (number.size() < 6) { number.insert(0, 6 - number.size(), '0'); }
    return number;
}

struct CompactionFiles {
    std::vector<std::filesystem::path> paths;
    bool keep = false;
    ~CompactionFiles() {
        if (!keep) {
            for (const auto& path : paths) {
                std::error_code error;
                std::filesystem::remove(path, error);
            }
        }
    }
};

// Tracks the serialized size including block CRCs, index, Bloom filter and footer.
struct TableSize {
    std::uint64_t bytes = 48;
    std::uint64_t block_bytes = 0;
    std::uint64_t count = 0;

    void Add(std::size_t key_size, std::size_t value_size, std::size_t block_target) {
        const auto record = std::uint64_t{9} + key_size + value_size;
        constexpr auto max_block = std::numeric_limits<std::uint32_t>::max() - 4;
        if (block_bytes == 0 || block_bytes + record > block_target
            || block_bytes + record > max_block) {
            bytes += 20 + key_size; // Block CRC and one index entry.
            block_bytes = 0;
        }
        block_bytes += record;
        bytes += record;
        ++count;
    }

    std::uint64_t WithBloom(const Options& options) const {
        if (!options.enable_bloom_filter || count == 0) { return bytes; }
        const auto per_key = std::max<std::uint64_t>(1, options.bloom_bits_per_key);
        constexpr auto max_bits = std::numeric_limits<std::uint32_t>::max() & ~7u;
        if (count > max_bits / per_key) { return std::numeric_limits<std::uint64_t>::max(); }
        const auto bits = std::max<std::uint64_t>(64, count * per_key);
        return bytes + 5 + (bits + 7) / 8;
    }
};

}  // namespace

namespace detail {

Status SyncDatabaseDirectory(const std::filesystem::path& dir) {
#ifdef _WIN32
    // The manifest is published with a write-through rename on Windows.
    (void)dir;
    return Status::OK();
#else
    const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    if (fd < 0) { return Status::IOError("Cannot open database directory for sync"); }
    int result;
    do {
        result = ::fsync(fd);
    } while (result != 0 && errno == EINTR);
    const int closed = ::close(fd);
    if (result != 0 || closed != 0) { return Status::IOError("Cannot sync database directory"); }
    return Status::OK();
#endif
}

}  // namespace detail

std::filesystem::path WalFilePath(const std::filesystem::path& db_dir, std::uint64_t file_id) {
    return db_dir / ("wal_" + FileNumber(file_id) + ".wal");
}

std::filesystem::path SSTableFilePath(const std::filesystem::path& db_dir, std::uint64_t file_id) {
    return db_dir / ("sst_" + FileNumber(file_id) + ".sst");
}

Status ManifestStore::SaveAtomic(const std::filesystem::path& db_dir, const ManifestData& data) {
    if (!ValidManifest(data)) { return Status::InvalidArgument("Invalid manifest metadata"); }
    std::string bytes;
    Encode(bytes, kManifestMagic);
    Encode(bytes, data.next_file_id);
    Encode(bytes, data.min_valid_wal_id);
    WriteLevel(bytes, data.l0_files);
    WriteLevel(bytes, data.l1_files);
    Encode(bytes, Crc32(bytes));

    const auto tmp = db_dir / "MANIFEST.tmp";
    const auto target = db_dir / "MANIFEST";
#ifdef _WIN32
    File file(_wfopen(tmp.c_str(), L"wb"), &std::fclose);
#else
    File file(std::fopen(tmp.c_str(), "wb"), &std::fclose);
#endif
    if (!file) { return Status::IOError("Cannot create temporary manifest"); }
    if (std::fwrite(bytes.data(), 1, bytes.size(), file.get()) != bytes.size()
        || std::fflush(file.get()) != 0) {
        return Status::IOError("Cannot write temporary manifest");
    }
#ifdef _WIN32
    if (_commit(_fileno(file.get())) != 0) { return Status::IOError("Cannot sync temporary manifest"); }
#else
    int result;
    do {
        result = ::fsync(::fileno(file.get()));
    } while (result != 0 && errno == EINTR);
    if (result != 0) { return Status::IOError("Cannot sync temporary manifest"); }
#endif
    if (std::fclose(file.release()) != 0) { return Status::IOError("Cannot close temporary manifest"); }
#ifdef _WIN32
    if (!MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return Status::IOError("Cannot replace manifest");
    }
    return Status::OK();
#else
    auto status = detail::SyncDatabaseDirectory(db_dir);
    if (!status.ok()) { return status; }
    if (std::rename(tmp.c_str(), target.c_str()) != 0) {
        return Status::IOError("Cannot replace manifest");
    }
    return detail::SyncDatabaseDirectory(db_dir);
#endif
}

Status ManifestStore::Load(const std::filesystem::path& db_dir, ManifestData* out) {
    if (out == nullptr) { return Status::InvalidArgument("Null manifest output"); }
    const auto path = db_dir / "MANIFEST";
#ifdef _WIN32
    File file(_wfopen(path.c_str(), L"rb"), &std::fclose);
#else
    File file(std::fopen(path.c_str(), "rb"), &std::fclose);
#endif
    if (!file) {
        return errno == ENOENT ? Status::NotFound("Manifest does not exist")
                               : Status::IOError("Cannot open manifest");
    }
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error) { return Status::IOError("Cannot determine manifest size"); }
    std::string bytes;
    if (size < 36 || size > bytes.max_size()) { return Status::Corruption("Invalid manifest length"); }
    bytes.resize(static_cast<std::size_t>(size));
    if (std::fread(bytes.data(), 1, bytes.size(), file.get()) != bytes.size()) {
        return std::ferror(file.get()) != 0 ? Status::IOError("Cannot read manifest")
                                            : Status::Corruption("Truncated manifest");
    }
    const std::string_view all(bytes);
    const auto body = all.substr(0, all.size() - 4);
    Decoder tail(all.substr(body.size()));
    std::uint32_t checksum = 0;
    if (!tail.Read(checksum) || Crc32(body) != checksum) {
        return Status::Corruption("Manifest checksum mismatch");
    }
    Decoder decoder(body);
    std::uint64_t magic = 0;
    ManifestData data;
    if (!decoder.Read(magic) || magic != kManifestMagic || !decoder.Read(data.next_file_id)
        || !decoder.Read(data.min_valid_wal_id) || !ReadLevel(decoder, data.l0_files)
        || !ReadLevel(decoder, data.l1_files) || decoder.Remaining() != 0 || !ValidManifest(data)) {
        return Status::Corruption("Invalid manifest format or metadata");
    }
    *out = std::move(data);
    return Status::OK();
}

Status Compactor::Run(const std::filesystem::path& db_dir, const Options& options,
                      const CompactionInput& input, const std::function<std::uint64_t()>& alloc_file_id,
                      CompactionOutput* out) {
    if (out == nullptr || !alloc_file_id || input.target_file_bytes == 0) {
        return Status::InvalidArgument("Invalid compaction options or output");
    }
    std::vector<SSTableReader::Iterator> sources;
    sources.reserve(input.tables.size());
    const auto lower_priority = [&sources](std::size_t lhs, std::size_t rhs) {
        const int order = sources[lhs].key().compare(sources[rhs].key());
        return order == 0 ? lhs > rhs : order > 0;
    };
    std::priority_queue<std::size_t, std::vector<std::size_t>, decltype(lower_priority)> heap(lower_priority);
    for (const auto& table : input.tables) {
        if (!table) { return Status::InvalidArgument("Null compaction input table"); }
        auto it = table->NewIterator();
        it.SeekToFirst();
        if (!it.status().ok()) { return it.status(); }
        sources.push_back(std::move(it));
        if (sources.back().Valid()) { heap.push(sources.size() - 1); }
    }

    CompactionFiles files;
    CompactionOutput output;
    std::unique_ptr<SSTableBuilder> builder;
    std::filesystem::path path;
    std::uint64_t id = 0;
    TableSize size;

    const auto finish = [&]() -> Status {
        SSTableMetadata meta;
        auto status = builder->Finish(&meta);
        if (!status.ok()) { return status; }
        builder.reset();
        std::unique_ptr<SSTableReader> reader;
        status = SSTableReader::Open(path, &reader);
        if (!status.ok()) { return status; }
        output.new_files.push_back({id, 1, meta.file_size, std::move(meta.min_key), std::move(meta.max_key)});
        output.new_readers.emplace_back(std::move(reader));
        return Status::OK();
    };

    while (!heap.empty()) {
        auto priority = heap.top();
        heap.pop();
        const auto key = sources[priority].key();
        const bool tombstone = sources[priority].is_tombstone();
        if (tombstone && input.drop_tombstones) {
            ++output.dropped_tombstones;
        } else {
            const auto& value = sources[priority].value();
            auto projected = size;
            projected.Add(key.size(), value.size(), options.data_block_size_bytes);
            if (builder && projected.WithBloom(options) > input.target_file_bytes) {
                const auto status = finish();
                if (!status.ok()) { return status; }
                projected = {};
                projected.Add(key.size(), value.size(), options.data_block_size_bytes);
            }
            if (!builder) {
                id = alloc_file_id();
                if (id == 0) { return Status::InvalidArgument("Invalid compaction output file ID"); }
                path = SSTableFilePath(db_dir, id);
                std::error_code error;
                const auto existing = std::filesystem::symlink_status(path, error);
                if (error && error != std::errc::no_such_file_or_directory) {
                    return Status::IOError("Cannot inspect compaction output path");
                }
                if (existing.type() != std::filesystem::file_type::not_found) {
                    return Status::InvalidArgument("Compaction output file already exists");
                }
                files.paths.push_back(path);
                const auto status = SSTableBuilder::Open(path, options, &builder);
                if (!status.ok()) { return status; }
            }
            const auto status = tombstone ? builder->AddDelete(key) : builder->AddPut(key, value);
            if (!status.ok()) { return status; }
            size = projected;
            ++output.output_entries;
        }

        for (;;) {
            ++output.input_entries;
            auto& it = sources[priority];
            it.Next();
            if (!it.status().ok()) { return it.status(); }
            if (it.Valid()) { heap.push(priority); }
            if (heap.empty() || sources[heap.top()].key() != key) { break; }
            priority = heap.top();
            heap.pop();
            ++output.dropped_versions;
        }
    }
    if (builder) {
        const auto status = finish();
        if (!status.ok()) { return status; }
    }
    *out = std::move(output);
    files.keep = true;
    return Status::OK();
}

}  // namespace minikv
