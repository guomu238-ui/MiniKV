#include "minikv/sstable.hpp"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <io.h>
#else
#include <sys/types.h>
#include <unistd.h>
#endif

#include "minikv/bloom_filter.hpp"
#include "minikv/crc32.hpp"
#include "minikv/wal.hpp"

namespace minikv {
namespace {

using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;

std::FILE* OpenFile(const std::filesystem::path& path, bool write) {
#ifdef _WIN32
    return _wfopen(path.c_str(), write ? L"wb" : L"rb");
#else
    return std::fopen(path.c_str(), write ? "wb" : "rb");
#endif
}

void Put32(std::string& data, std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
        data.push_back(static_cast<char>((value >> shift) & 0xFFu));
    }
}
void Put64(std::string& data, std::uint64_t value) {
    for (unsigned shift = 0; shift < 64; shift += 8) {
        data.push_back(static_cast<char>((value >> shift) & 0xFFu));
    }
}
std::uint32_t Get32(const char* data) {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(static_cast<unsigned char>(data[i])) << (i * 8);
    }
    return value;
}
std::uint64_t Get64(const char* data) {
    std::uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(data[i])) << (i * 8);
    }
    return value;
}

Status SyncFile(std::FILE* file) {
    if (std::fflush(file) != 0) { return Status::IOError("SSTable flush failed"); }
#ifdef _WIN32
    if (_commit(_fileno(file)) != 0) { return Status::IOError("SSTable sync failed"); }
#else
    if (::fsync(::fileno(file)) != 0) { return Status::IOError("SSTable sync failed"); }
#endif
    return Status::OK();
}

struct IndexEntry {
    std::string first_key;
    std::uint64_t offset = 0;
    std::uint32_t size = 0;
};

struct Entry {
    RecordType type;
    std::string key;
    std::string value;
};

bool Fits(std::uint64_t offset, std::uint64_t length, std::uint64_t limit) {
    return offset <= limit && length <= limit - offset;
}

Status ParseBlock(std::string_view data, const std::vector<IndexEntry>& index,
                  std::size_t block, std::vector<Entry>* entries) {
    entries->clear();
    if (data.size() < 13) { return Status::Corruption("SSTable data block is too short"); }
    const auto body = data.substr(0, data.size() - 4);
    if (Crc32(body) != Get32(data.data() + body.size())) {
        return Status::Corruption("SSTable data block checksum mismatch");
    }
    std::size_t pos = 0;
    while (pos < body.size()) {
        if (body.size() - pos < 9) { return Status::Corruption("Truncated SSTable entry header"); }
        const auto type = static_cast<unsigned char>(body[pos]);
        const auto key_length = Get32(body.data() + pos + 1);
        const auto value_length = Get32(body.data() + pos + 5);
        pos += 9;
        const auto length = static_cast<std::uint64_t>(key_length) + value_length;
        if ((type != 1 && type != 2) || (type == 2 && value_length != 0)
            || length > body.size() - pos) {
            return Status::Corruption("Invalid SSTable entry");
        }
        Entry entry{static_cast<RecordType>(type), std::string(body.substr(pos, key_length)),
                    std::string(body.substr(pos + key_length, value_length))};
        if (!entries->empty() && entry.key <= entries->back().key) {
            return Status::Corruption("Unsorted SSTable data block");
        }
        entries->push_back(std::move(entry));
        pos += static_cast<std::size_t>(length);
    }
    if (entries->empty() || entries->front().key != index[block].first_key
        || (block + 1 < index.size() && entries->back().key >= index[block + 1].first_key)) {
        return Status::Corruption("SSTable data does not match sparse index");
    }
    return Status::OK();
}

}  // namespace

struct SSTableBuilder::Impl {
    std::filesystem::path path;
    Options options;
    File file{nullptr, &std::fclose};
    std::string block;
    std::string first_key;
    std::string last_key;
    std::vector<IndexEntry> index;
    std::vector<std::string> bloom_keys;
    SSTableMetadata metadata;
    std::uint64_t offset = 0;
    bool finished = false;
    bool abandoned = false;
    Status failure;

    Status Write(std::string_view data) {
        if (!Fits(offset, data.size(), std::numeric_limits<std::uint64_t>::max())) {
            return failure = Status::IOError("SSTable file size overflow");
        }
        if (std::fwrite(data.data(), 1, data.size(), file.get()) != data.size()) {
            return failure = Status::IOError("SSTable write failed");
        }
        offset += data.size();
        return Status::OK();
    }

    Status FlushBlock() {
        if (block.empty()) { return Status::OK(); }
        if (index.size() >= std::numeric_limits<std::uint32_t>::max()) {
            return failure = Status::InvalidArgument("Too many SSTable data blocks");
        }
        Put32(block, Crc32(block));
        const IndexEntry entry{first_key, offset, static_cast<std::uint32_t>(block.size())};
        const auto status = Write(block);
        if (!status.ok()) { return status; }
        index.push_back(entry);
        block.clear();
        return Status::OK();
    }

    Status Add(RecordType type, std::string_view key, std::string_view value) {
        if (finished || abandoned || !file) { return Status::IOError("SSTable builder is closed"); }
        if (!failure.ok()) { return failure; }
        if (metadata.entry_count != 0 && key <= last_key) {
            return Status::InvalidArgument("SSTable keys must be strictly increasing");
        }
        constexpr auto max_length = std::numeric_limits<std::uint32_t>::max();
        if (key.size() > max_length || value.size() > max_length) {
            return Status::InvalidArgument("SSTable key or value exceeds 32-bit length");
        }
        const auto record_size = std::uint64_t{9} + key.size() + value.size();
        if (record_size > max_length - 4 || record_size > std::numeric_limits<std::size_t>::max() - 4) {
            return Status::InvalidArgument("SSTable record exceeds 32-bit block size");
        }
        if (!block.empty() && (record_size > options.data_block_size_bytes
            || block.size() > options.data_block_size_bytes - static_cast<std::size_t>(record_size)
            || block.size() > max_length - 4 - record_size)) {
            const auto status = FlushBlock();
            if (!status.ok()) { return status; }
        }
        if (block.empty()) { first_key = key; }
        block.push_back(static_cast<char>(type));
        Put32(block, static_cast<std::uint32_t>(key.size()));
        Put32(block, static_cast<std::uint32_t>(value.size()));
        block.append(key);
        block.append(value);
        if (metadata.entry_count == 0) { metadata.min_key = key; }
        last_key = key;
        metadata.max_key = key;
        ++metadata.entry_count;
        if (options.enable_bloom_filter) { bloom_keys.emplace_back(key); }
        return Status::OK();
    }
};

SSTableBuilder::SSTableBuilder(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
SSTableBuilder::~SSTableBuilder() { Abandon(); }

Status SSTableBuilder::Open(const std::filesystem::path& path, const Options& options,
                            std::unique_ptr<SSTableBuilder>* out) {
    if (out == nullptr) { return Status::InvalidArgument("Null SSTable builder output"); }
    if (options.data_block_size_bytes == 0) { return Status::InvalidArgument("Zero data block size"); }
    auto impl = std::make_unique<Impl>();
    impl->path = path;
    impl->options = options;
    impl->file.reset(OpenFile(path, true));
    if (!impl->file) { return Status::IOError("Cannot create SSTable"); }
    *out = std::unique_ptr<SSTableBuilder>(new SSTableBuilder(std::move(impl)));
    return Status::OK();
}

Status SSTableBuilder::AddPut(std::string_view key, std::string_view value) {
    return impl_->Add(RecordType::kPut, key, value);
}
Status SSTableBuilder::AddDelete(std::string_view key) {
    return impl_->Add(RecordType::kDelete, key, "");
}

Status SSTableBuilder::Finish(SSTableMetadata* meta_out) {
    auto& impl = *impl_;
    if (impl.finished || impl.abandoned || !impl.file) {
        return Status::IOError("SSTable builder is closed");
    }
    if (!impl.failure.ok()) { return impl.failure; }
    auto status = impl.FlushBlock();
    if (!status.ok()) { return status; }
    const auto index_offset = impl.offset;
    std::string index;
    Put32(index, static_cast<std::uint32_t>(impl.index.size()));
    for (const auto& entry : impl.index) {
        Put32(index, static_cast<std::uint32_t>(entry.first_key.size()));
        index += entry.first_key;
        Put64(index, entry.offset);
        Put32(index, entry.size);
    }
    Put32(index, Crc32(index));
    status = impl.Write(index);
    if (!status.ok()) { return status; }
    const auto bloom_offset = impl.offset;
    std::string bloom_bytes;
    if (impl.options.enable_bloom_filter && impl.metadata.entry_count != 0) {
        BloomFilter bloom(impl.options.bloom_bits_per_key);
        try {
            bloom.Build(impl.bloom_keys);
        } catch (const std::length_error&) {
            return impl.failure = Status::InvalidArgument("SSTable Bloom filter is too large");
        }
        bloom_bytes = bloom.Serialize();
        status = impl.Write(bloom_bytes);
        if (!status.ok()) { return status; }
    }
    std::string footer;
    Put64(footer, index_offset);
    Put64(footer, index.size());
    Put64(footer, bloom_offset);
    Put64(footer, bloom_bytes.size());
    Put64(footer, kSSTableMagic);
    status = impl.Write(footer);
    if (!status.ok()) { return status; }
    status = SyncFile(impl.file.get());
    if (!status.ok()) { return impl.failure = status; }
    if (std::fclose(impl.file.release()) != 0) {
        return impl.failure = Status::IOError("SSTable close failed");
    }
    impl.finished = true;
    impl.metadata.file_size = impl.offset;
    impl.metadata.block_count = static_cast<std::uint32_t>(impl.index.size());
    impl.metadata.has_bloom_filter = !bloom_bytes.empty();
    if (meta_out != nullptr) { *meta_out = impl.metadata; }
    return Status::OK();
}

Status SSTableBuilder::Abandon() {
    if (impl_->finished || impl_->abandoned) { return Status::OK(); }
    Status status;
    if (impl_->file && std::fclose(impl_->file.release()) != 0) {
        status = Status::IOError("SSTable close failed");
    }
    std::error_code error;
    std::filesystem::remove(impl_->path, error);
    if (error) { return Status::IOError("Cannot remove unfinished SSTable"); }
    impl_->abandoned = true;
    return status;
}

struct SSTableReader::Impl {
    std::filesystem::path path;
    File file{nullptr, &std::fclose};
    std::uint64_t file_size = 0;
    std::vector<IndexEntry> index;
    BloomFilter bloom;
    bool has_bloom = false;
    std::string min_key;
    std::string max_key;
    mutable std::mutex io_mutex;

    Status ReadAt(std::uint64_t offset, std::uint64_t size, std::string* out) const {
        if (!Fits(offset, size, file_size) || size > std::numeric_limits<std::size_t>::max()) {
            return Status::Corruption("SSTable read exceeds file bounds");
        }
        out->resize(static_cast<std::size_t>(size));
        std::lock_guard<std::mutex> lock(io_mutex);
        std::clearerr(file.get());
#ifdef _WIN32
        if (offset > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
            || _fseeki64(file.get(), static_cast<std::int64_t>(offset), SEEK_SET) != 0) {
#else
        if (offset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())
            || ::fseeko(file.get(), static_cast<off_t>(offset), SEEK_SET) != 0) {
#endif
            return Status::IOError("SSTable seek failed");
        }
        if (std::fread(out->data(), 1, out->size(), file.get()) != out->size()) {
            return std::ferror(file.get()) != 0 ? Status::IOError("SSTable read failed")
                                              : Status::Corruption("Truncated SSTable file");
        }
        return Status::OK();
    }

    Status ReadBlock(std::size_t block, std::vector<Entry>* entries) const {
        std::string data;
        auto status = ReadAt(index[block].offset, index[block].size, &data);
        if (!status.ok()) { return status; }
        return ParseBlock(data, index, block, entries);
    }

    std::size_t FindBlock(std::string_view key) const {
        const auto next = std::upper_bound(index.begin(), index.end(), key,
            [](std::string_view target, const IndexEntry& entry) { return target < entry.first_key; });
        return next == index.begin() ? 0 : static_cast<std::size_t>(next - index.begin() - 1);
    }
};

SSTableReader::SSTableReader(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
SSTableReader::~SSTableReader() = default;

Status SSTableReader::Open(const std::filesystem::path& path, std::unique_ptr<SSTableReader>* out) {
    if (out == nullptr) { return Status::InvalidArgument("Null SSTable reader output"); }
    auto impl = std::make_unique<Impl>();
    impl->path = path;
    impl->file.reset(OpenFile(path, false));
    if (!impl->file) {
        return errno == ENOENT ? Status::NotFound("SSTable does not exist")
                               : Status::IOError("Cannot open SSTable");
    }
    std::error_code error;
    impl->file_size = std::filesystem::file_size(path, error);
    if (error) { return Status::IOError("Cannot determine SSTable size"); }
    if (impl->file_size < kSSTableFooterSize) { return Status::Corruption("Truncated SSTable footer"); }
    const auto payload_end = impl->file_size - kSSTableFooterSize;
    std::string footer;
    auto status = impl->ReadAt(payload_end, kSSTableFooterSize, &footer);
    if (!status.ok()) { return status; }
    const auto index_offset = Get64(footer.data());
    const auto index_size = Get64(footer.data() + 8);
    const auto bloom_offset = Get64(footer.data() + 16);
    const auto bloom_size = Get64(footer.data() + 24);
    if (Get64(footer.data() + 32) != kSSTableMagic) {
        return Status::Corruption("Invalid SSTable magic");
    }
    if (!Fits(index_offset, index_size, payload_end) || !Fits(bloom_offset, bloom_size, payload_end)
        || index_size < 8 || index_offset + index_size != bloom_offset
        || bloom_offset + bloom_size != payload_end) {
        return Status::Corruption("Invalid SSTable section bounds");
    }
    std::string index;
    status = impl->ReadAt(index_offset, index_size, &index);
    if (!status.ok()) { return status; }
    const auto body_size = index.size() - 4;
    if (Crc32(index.data(), body_size) != Get32(index.data() + body_size)) {
        return Status::Corruption("SSTable index checksum mismatch");
    }
    const auto count = Get32(index.data());
    if (count > (body_size - 4) / 16) { return Status::Corruption("Invalid SSTable index count"); }
    std::size_t pos = 4;
    std::uint64_t next_offset = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (body_size - pos < 4) { return Status::Corruption("Truncated SSTable index entry"); }
        const auto key_length = Get32(index.data() + pos);
        pos += 4;
        if (body_size - pos < 12 || key_length > body_size - pos - 12) {
            return Status::Corruption("Invalid SSTable index key length");
        }
        IndexEntry entry;
        entry.first_key = index.substr(pos, key_length);
        pos += key_length;
        entry.offset = Get64(index.data() + pos);
        entry.size = Get32(index.data() + pos + 8);
        pos += 12;
        if (entry.size < 13 || entry.offset != next_offset
            || !Fits(entry.offset, entry.size, index_offset)
            || (!impl->index.empty() && entry.first_key <= impl->index.back().first_key)) {
            return Status::Corruption("Invalid SSTable sparse index entry");
        }
        next_offset = entry.offset + entry.size;
        impl->index.push_back(std::move(entry));
    }
    if (pos != body_size || next_offset != index_offset || (count == 0 && bloom_size != 0)) {
        return Status::Corruption("SSTable sections do not match index");
    }
    if (bloom_size != 0) {
        std::string bloom;
        status = impl->ReadAt(bloom_offset, bloom_size, &bloom);
        if (!status.ok()) { return status; }
        status = BloomFilter::Deserialize(bloom, &impl->bloom);
        if (!status.ok() || impl->bloom.Empty()) { return Status::Corruption("Invalid SSTable Bloom filter"); }
        impl->has_bloom = true;
    }
    if (!impl->index.empty()) {
        impl->min_key = impl->index.front().first_key;
        std::vector<Entry> last_block;
        status = impl->ReadBlock(impl->index.size() - 1, &last_block);
        if (!status.ok()) { return status; }
        impl->max_key = last_block.back().key;
    }
    *out = std::unique_ptr<SSTableReader>(new SSTableReader(std::move(impl)));
    return Status::OK();
}

Status SSTableReader::Get(std::string_view key, LookupResult* result, std::string* value_out,
                          SSTableLookupStats* stats, bool use_bloom) const {
    if (result == nullptr) { return Status::InvalidArgument("Null SSTable lookup result"); }
    *result = LookupResult::kNotFound;
    if (empty()) { return Status::OK(); }
    const bool check_bloom = use_bloom && impl_->has_bloom;
    if (check_bloom && !impl_->bloom.MayContain(key)) {
        if (stats != nullptr) { ++stats->bloom_rejects; }
        return Status::OK();
    }
    if (key >= impl_->index.front().first_key) {
        std::vector<Entry> entries;
        if (stats != nullptr) { ++stats->disk_block_reads; }
        const auto status = impl_->ReadBlock(impl_->FindBlock(key), &entries);
        if (!status.ok()) { return status; }
        const auto entry = std::lower_bound(entries.begin(), entries.end(), key,
            [](const Entry& candidate, std::string_view target) { return candidate.key < target; });
        if (entry != entries.end() && entry->key == key) {
            if (entry->type == RecordType::kDelete) {
                *result = LookupResult::kDeleted;
            } else {
                *result = LookupResult::kFound;
                if (value_out != nullptr) { *value_out = entry->value; }
            }
            return Status::OK();
        }
    }
    if (check_bloom && stats != nullptr) { ++stats->bloom_false_positives; }
    return Status::OK();
}

struct SSTableReader::Iterator::Impl {
    const SSTableReader::Impl* reader;
    std::vector<Entry> entries;
    std::size_t block = 0;
    std::size_t pos = 0;
    Status status;

    explicit Impl(const SSTableReader::Impl* owner) : reader(owner) {}
    void Load(std::size_t number) {
        block = number;
        pos = 0;
        entries.clear();
        status = Status::OK();
        if (block < reader->index.size()) {
            status = reader->ReadBlock(block, &entries);
            if (!status.ok()) { entries.clear(); }
        }
    }
};

SSTableReader::Iterator::Iterator(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
SSTableReader::Iterator::~Iterator() = default;
SSTableReader::Iterator::Iterator(Iterator&&) noexcept = default;
SSTableReader::Iterator& SSTableReader::Iterator::operator=(Iterator&&) noexcept = default;

void SSTableReader::Iterator::SeekToFirst() { impl_->Load(0); }
void SSTableReader::Iterator::Seek(std::string_view target) {
    impl_->Load(impl_->reader->FindBlock(target));
    while (impl_->status.ok() && !impl_->entries.empty()) {
        const auto found = std::lower_bound(impl_->entries.begin(), impl_->entries.end(), target,
            [](const Entry& entry, std::string_view key) { return entry.key < key; });
        impl_->pos = static_cast<std::size_t>(found - impl_->entries.begin());
        if (impl_->pos < impl_->entries.size()) { return; }
        impl_->Load(impl_->block + 1);
    }
}
void SSTableReader::Iterator::Next() {
    if (!Valid()) { return; }
    ++impl_->pos;
    if (impl_->pos == impl_->entries.size()) { impl_->Load(impl_->block + 1); }
}
bool SSTableReader::Iterator::Valid() const {
    return impl_ && impl_->status.ok() && impl_->pos < impl_->entries.size();
}
Status SSTableReader::Iterator::status() const {
    return impl_ ? impl_->status : Status::InvalidArgument("Moved-from SSTable iterator");
}
const std::string& SSTableReader::Iterator::key() const { assert(Valid()); return impl_->entries[impl_->pos].key; }
const std::string& SSTableReader::Iterator::value() const { assert(Valid()); return impl_->entries[impl_->pos].value; }
bool SSTableReader::Iterator::is_tombstone() const {
    assert(Valid());
    return impl_->entries[impl_->pos].type == RecordType::kDelete;
}
SSTableReader::Iterator SSTableReader::NewIterator() const {
    return Iterator(std::make_unique<Iterator::Impl>(impl_.get()));
}

const std::filesystem::path& SSTableReader::path() const { return impl_->path; }
std::uint64_t SSTableReader::file_size() const { return impl_->file_size; }
std::uint32_t SSTableReader::block_count() const { return static_cast<std::uint32_t>(impl_->index.size()); }
const std::string& SSTableReader::min_key() const { return impl_->min_key; }
const std::string& SSTableReader::max_key() const { return impl_->max_key; }
bool SSTableReader::has_bloom_filter() const { return impl_->has_bloom; }
bool SSTableReader::empty() const { return impl_->index.empty(); }

}  // namespace minikv
