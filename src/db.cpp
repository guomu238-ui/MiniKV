#include "minikv/db.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <limits>
#include <map>
#include <mutex>
#include <queue>
#include <shared_mutex>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <variant>

#include "minikv/compaction.hpp"
#include "minikv/skiplist.hpp"
#include "minikv/wal.hpp"

namespace minikv {
namespace {

namespace fs = std::filesystem;

struct Table {
    SSTableFileMeta meta;
    std::shared_ptr<const SSTableReader> reader;
};

struct Version {
    std::vector<Table> l0;
    std::vector<Table> l1;

    ManifestData ToManifest(std::uint64_t next_id, std::uint64_t wal_floor) const {
        ManifestData data{next_id, wal_floor, {}, {}};
        for (const auto& table : l0) { data.l0_files.push_back(table.meta); }
        for (const auto& table : l1) { data.l1_files.push_back(table.meta); }
        return data;
    }
};

struct RetiredTable {
    fs::path path;
    std::weak_ptr<const SSTableReader> reader;
};

struct WalGeneration {
    fs::path path;
    std::uint64_t size = 0;
};

bool HasPrefix(const fs::path::string_type& name, std::string_view prefix) {
    return name.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), name.begin());
}

std::uint64_t FileId(const fs::path& path, std::string_view prefix) {
    const auto number = path.stem().native();
    if (!HasPrefix(number, prefix) || number.size() == prefix.size()) { return 0; }
    std::uint64_t id = 0;
    for (std::size_t i = prefix.size(); i < number.size(); ++i) {
        const auto digit = number[i];
        if (digit < '0' || digit > '9') { return 0; }
        const auto value = static_cast<unsigned>(digit - '0');
        if (id > (std::numeric_limits<std::uint64_t>::max() - value) / 10) { return 0; }
        id = id * 10 + value;
    }
    return id;
}

Status RemoveFile(const fs::path& path) {
    std::error_code error;
    fs::remove(path, error);
    return error ? Status::IOError("Cannot remove obsolete database file") : Status::OK();
}

struct PendingTable {
    fs::path path;
    bool keep = false;
    ~PendingTable() {
        if (!keep) {
            std::error_code error;
            fs::remove(path, error);
        }
    }
};

// Registered under the state lock and released after the reader's snapshots.
class ReadPin {
public:
    ReadPin() = default;
    ReadPin(const ReadPin&) = delete;
    ReadPin& operator=(const ReadPin&) = delete;
    ~ReadPin() {
        if (count_ && count_->fetch_sub(1) == 1) { count_->notify_all(); }
    }
    void Acquire(std::atomic<std::size_t>& count) {
        count_ = &count;
        count_->fetch_add(1);
    }

private:
    std::atomic<std::size_t>* count_ = nullptr;
};

Status OpenTables(const fs::path& dir, const std::vector<SSTableFileMeta>& files,
                  std::vector<Table>& tables, std::unordered_set<fs::path>& active) {
    for (const auto& meta : files) {
        const auto path = SSTableFilePath(dir, meta.file_id);
        std::unique_ptr<SSTableReader> reader;
        const auto status = SSTableReader::Open(path, &reader);
        if (status.is_not_found()) { return Status::Corruption("SSTable referenced by manifest is missing"); }
        if (!status.ok()) { return status; }
        if (reader->empty() || reader->file_size() != meta.file_size
            || reader->min_key() != meta.min_key || reader->max_key() != meta.max_key) {
            return Status::Corruption("SSTable does not match manifest metadata");
        }
        active.insert(path);
        tables.push_back({meta, std::move(reader)});
    }
    return Status::OK();
}

bool Overlaps(const Table& table, std::string_view start, std::string_view end) {
    return table.meta.min_key <= end && start <= table.meta.max_key;
}

struct ScanRow {
    std::string key;
    MemValue value;
};

struct MemoryCursor {
    std::vector<ScanRow> rows;
    std::size_t pos = 0;
    bool Valid() const { return pos < rows.size(); }
    const std::string& key() const { return rows[pos].key; }
    const MemValue& value() const { return rows[pos].value; }
    void Next() { ++pos; }
};

using ScanCursor = std::variant<MemoryCursor, MemTable::Iterator, SSTableReader::Iterator>;

const std::string& ScanKey(const ScanCursor& cursor) {
    return std::visit([](const auto& it) -> const std::string& { return it.key(); }, cursor);
}

bool ScanValid(const ScanCursor& cursor) {
    return std::visit([](const auto& it) { return it.Valid(); }, cursor);
}

Status ScanNext(ScanCursor& cursor) {
    return std::visit([](auto& it) {
        it.Next();
        if constexpr (requires { it.status(); }) { return it.status(); }
        return Status::OK();
    }, cursor);
}

}  // namespace

struct DB::Impl {
    fs::path dir;
    Options options;

    mutable std::shared_mutex state_mutex;
    // Serializes maintenance independently of the mutex protecting the readable state.
    std::mutex flush_mutex;
    std::mutex compact_mutex;
    std::mutex publish_mutex;
    std::mutex close_mutex;
    mutable std::atomic<std::size_t> active_reads{0};

    std::shared_ptr<MemTable> mem = std::make_shared<MemTable>();
    std::shared_ptr<const MemTable> imm;
    std::shared_ptr<const Version> version = std::make_shared<Version>();
    std::unique_ptr<WalWriter> wal;
    std::map<std::uint64_t, WalGeneration> generations;
    std::uint64_t active_wal_id = 0;
    std::uint64_t min_valid_wal_id = 1;
    std::uint64_t next_file_id = 1;

    std::vector<RetiredTable> retired;
    std::condition_variable_any bg_cv;
    std::thread worker;
    bool bg_requested = false;
    bool closing = false;
    Status write_error;
    Status close_status;
    std::uint64_t flush_count = 0;
    std::uint64_t compaction_count = 0;
    std::size_t recovered_records = 0;
    bool corrupted_tail_handled = false;
    mutable std::atomic<std::uint64_t> disk_block_reads{0};
    mutable std::atomic<std::uint64_t> bloom_rejects{0};
    mutable std::atomic<std::uint64_t> bloom_false_positives{0};

    std::uint64_t AllocateId() {
        if (next_file_id == std::numeric_limits<std::uint64_t>::max()) { return 0; }
        return next_file_id++;
    }

    Status Initialize() {
        std::error_code error;
        const bool exists = fs::exists(dir, error);
        if (error) { return Status::IOError("Cannot inspect database directory"); }
        if (!exists) {
            if (!options.create_if_missing) { return Status::NotFound("Database directory does not exist"); }
            fs::create_directories(dir, error);
            if (error) { return Status::IOError("Cannot create database directory"); }
        }
        if (!fs::is_directory(dir, error) || error) {
            return Status::IOError("Database path is not a directory");
        }

        ManifestData data;
        auto status = ManifestStore::Load(dir, &data);
        if (status.is_not_found()) {
            status = ManifestStore::SaveAtomic(dir, data);
        }
        if (!status.ok()) { return status; }
        next_file_id = data.next_file_id;
        min_valid_wal_id = data.min_valid_wal_id;

        auto initial = std::make_shared<Version>();
        std::unordered_set<fs::path> active;
        status = OpenTables(dir, data.l0_files, initial->l0, active);
        if (!status.ok()) { return status; }
        status = OpenTables(dir, data.l1_files, initial->l1, active);
        if (!status.ok()) { return status; }

        std::vector<fs::path> orphans;
        for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
            const auto& path = it->path();
            const auto type = it->symlink_status(error).type();
            if (error) { break; }
            if (type != fs::file_type::regular && type != fs::file_type::symlink) { continue; }
            const auto ext = path.extension();
            const auto name = path.filename().native();
            if (ext == ".tmp") {
                orphans.push_back(path);
            } else if (ext == ".sst" && HasPrefix(name, "sst_")) {
                if (!active.contains(path)) { orphans.push_back(path); }
            } else if (ext == ".wal") {
                const auto id = FileId(path, "wal_");
                if (id == 0) { continue; }
                if (id < min_valid_wal_id) {
                    orphans.push_back(path);
                } else if (!generations.emplace(id, WalGeneration{path, 0}).second) {
                    return Status::Corruption("Duplicate WAL generation");
                }
            }
        }
        if (error) { return Status::IOError("Cannot enumerate database directory"); }
        for (const auto& path : orphans) {
            status = RemoveFile(path);
            if (!status.ok()) { return status; }
        }

        const auto apply = [&](const WalRecord& record) {
            if (record.type == RecordType::kPut) { mem->Put(record.key, record.value); }
            else { mem->Delete(record.key); }
        };
        for (auto& [id, generation] : generations) {
            if (id == std::numeric_limits<std::uint64_t>::max()) {
                return Status::Corruption("WAL file ID space exhausted");
            }
            next_file_id = std::max(next_file_id, id + 1);
            WalReplayResult replay;
            status = WalReader::Replay(generation.path, apply, &replay, true);
            if (!status.ok()) { return status; }
            generation.size = replay.valid_bytes;
            recovered_records += replay.valid_records;
            corrupted_tail_handled |= replay.corrupted_tail_handled;
        }
        if (generations.empty()) {
            active_wal_id = AllocateId();
            if (active_wal_id == 0) { return Status::IOError("Database file ID space exhausted"); }
            generations.emplace(active_wal_id, WalGeneration{WalFilePath(dir, active_wal_id), 0});
        } else {
            active_wal_id = generations.rbegin()->first;
        }
        status = OpenWal(generations.at(active_wal_id).path, &wal);
        if (!status.ok()) { return status; }
        version = std::move(initial);
        return Status::OK();
    }

    Status OpenWal(const fs::path& path, std::unique_ptr<WalWriter>* writer) const {
        auto status = WalWriter::Open(path, options.sync_wal, writer);
        if (!status.ok() || !options.sync_wal) { return status; }
        status = (*writer)->Sync();
        if (!status.ok()) { return status; }
        return detail::SyncDatabaseDirectory(dir);
    }

    void RequestCompaction() {
        if (options.enable_background_compaction && version->l0.size() >= options.l0_compaction_trigger) {
            bg_requested = true;
            bg_cv.notify_one();
        }
    }

    void Background() {
        for (;;) {
            {
                std::unique_lock lock(state_mutex);
                bg_cv.wait(lock, [&] { return closing || bg_requested; });
                if (closing) { return; }
                bg_requested = false;
            }
            Compact(true);
        }
    }

    Status Write(RecordType type, std::string_view key, std::string_view value) {
        bool flush = false;
        {
            std::unique_lock lock(state_mutex);
            if (closing) { return Status::IOError("Database is closed"); }
            if (!write_error.ok()) { return write_error; }
            const bool put = type == RecordType::kPut;
            const auto status = put ? wal->AppendPut(key, value) : wal->AppendDelete(key);
            if (!status.ok()) {
                if (status.is_io_error()) { write_error = status; }
                return status;
            }
            if (put) { mem->Put(key, value); }
            else { mem->Delete(key); }
            flush = imm || mem->ApproximateMemoryUsage() >= options.memtable_size_bytes;
        }
        return flush ? Flush(false) : Status::OK();
    }

    Status RotateWal() {
        auto next_mem = std::make_shared<MemTable>();
        const auto id = AllocateId();
        if (id == 0) { return Status::IOError("Database file ID space exhausted"); }
        const auto path = WalFilePath(dir, id);
        std::unique_ptr<WalWriter> next_wal;
        auto status = OpenWal(path, &next_wal);
        if (!status.ok()) { return status; }
        generations.at(active_wal_id).size = wal->FileSize();
        status = wal->Close();
        if (!status.ok()) { return write_error = status; }
        generations.emplace(id, WalGeneration{path, 0});
        active_wal_id = id;
        wal = std::move(next_wal);
        imm = std::move(mem);
        mem = std::move(next_mem);
        return Status::OK();
    }

    Status Flush(bool force) {
        std::lock_guard serial(flush_mutex);
        // A previous failed flush may have left a frozen memtable to retry first.
        for (unsigned pass = 0; pass < 2; ++pass) {
            std::shared_ptr<const MemTable> frozen;
            std::uint64_t wal_floor = 0;
            std::uint64_t table_id = 0;
            bool retry = false;
            {
                std::unique_lock lock(state_mutex);
                if (closing) { return Status::IOError("Database is closed"); }
                if (!write_error.ok()) { return write_error; }
                retry = static_cast<bool>(imm);
                if (!retry) {
                    if (mem->Empty() || (!force && mem->ApproximateMemoryUsage() < options.memtable_size_bytes)) {
                        return Status::OK();
                    }
                    const auto status = RotateWal();
                    if (!status.ok()) { return status; }
                }
                frozen = imm;
                wal_floor = active_wal_id;
                table_id = AllocateId();
                if (table_id == 0) { return Status::IOError("Database file ID space exhausted"); }
            }
            auto status = PublishFlush(frozen, wal_floor, table_id);
            if (!status.ok() || !retry) { return status; }
        }
        return Status::OK();
    }

    Status PublishFlush(const std::shared_ptr<const MemTable>& frozen, std::uint64_t wal_floor,
                        std::uint64_t table_id) {
        PendingTable pending{SSTableFilePath(dir, table_id)};
        std::unique_ptr<SSTableBuilder> builder;
        auto status = SSTableBuilder::Open(pending.path, options, &builder);
        if (!status.ok()) { return status; }
        auto it = frozen->NewIterator();
        for (it.SeekToFirst(); it.Valid(); it.Next()) {
            status = it.value().is_tombstone ? builder->AddDelete(it.key())
                                             : builder->AddPut(it.key(), it.value().value);
            if (!status.ok()) { return status; }
        }
        SSTableMetadata meta;
        status = builder->Finish(&meta);
        if (!status.ok()) { return status; }
        std::unique_ptr<SSTableReader> reader;
        status = SSTableReader::Open(pending.path, &reader);
        if (!status.ok()) { return status; }

        std::vector<fs::path> obsolete_wals;
        {
            std::lock_guard publish(publish_mutex);
            std::shared_ptr<Version> candidate;
            ManifestData manifest;
            {
                std::shared_lock lock(state_mutex);
                if (!write_error.ok()) { return write_error; }
                candidate = std::make_shared<Version>(*version);
                candidate->l0.insert(candidate->l0.begin(),
                    {{table_id, 0, meta.file_size, std::move(meta.min_key), std::move(meta.max_key)},
                     std::move(reader)});
                manifest = candidate->ToManifest(next_file_id, wal_floor);
                for (auto it = generations.begin(); it != generations.lower_bound(wal_floor); ++it) {
                    obsolete_wals.push_back(it->second.path);
                }
            }
            // A failed directory sync after rename can leave either manifest durable.
            // Keep both generations and stop further writes until reopened.
            pending.keep = true;
            status = ManifestStore::SaveAtomic(dir, manifest);
            std::unique_lock lock(state_mutex);
            if (!status.ok()) { return write_error = status; }
            version = std::move(candidate);
            min_valid_wal_id = wal_floor;
            generations.erase(generations.begin(), generations.lower_bound(wal_floor));
            imm.reset();
            ++flush_count;
            RequestCompaction();
        }
        for (const auto& path : obsolete_wals) {
            status = RemoveFile(path);
            if (!status.ok()) { return status; }
        }
        return Status::OK();
    }

    // Called only by serialized compactions or by Close after maintenance has stopped.
    Status TryPurgeObsoleteFiles() {
        Status result;
        std::erase_if(retired, [&](const RetiredTable& file) {
            if (!file.reader.expired()) { return false; }
            const auto status = RemoveFile(file.path);
            if (!status.ok()) { result = status; }
            return status.ok();
        });
        return result;
    }

    Status Compact(bool background) {
        std::lock_guard serial(compact_mutex);
        auto status = MergeAndPublish(background);
        const auto purged = TryPurgeObsoleteFiles();
        return status.ok() ? purged : status;
    }

    Status MergeAndPublish(bool background) {
        std::shared_ptr<const Version> snapshot;
        {
            std::shared_lock lock(state_mutex);
            if (closing) { return Status::IOError("Database is closed"); }
            if (!write_error.ok()) { return write_error; }
            snapshot = version;
            if (background && (snapshot->l0.empty() || snapshot->l0.size() < options.l0_compaction_trigger)) {
                return Status::OK();
            }
            if (snapshot->l0.empty() && snapshot->l1.empty()) { return Status::OK(); }
        }
        CompactionInput input;
        for (const auto& table : snapshot->l0) { input.tables.push_back(table.reader); }
        for (const auto& table : snapshot->l1) { input.tables.push_back(table.reader); }
        CompactionOutput output;
        auto status = Compactor::Run(dir, options, input, [&] {
            std::unique_lock lock(state_mutex);
            return AllocateId();
        }, &output);
        if (!status.ok()) { return status; }

        std::vector<RetiredTable> retiring;
        for (const auto& reader : input.tables) { retiring.push_back({reader->path(), reader}); }
        retired.reserve(retired.size() + retiring.size());
        std::lock_guard publish(publish_mutex);
        auto candidate = std::make_shared<Version>();
        ManifestData manifest;
        {
            std::shared_lock lock(state_mutex);
            if (!write_error.ok()) {
                for (const auto& reader : output.new_readers) { retired.push_back({reader->path(), reader}); }
                return write_error;
            }
            // Compactions are serialized, so any extra L0 tables are the newly flushed prefix.
            const auto incoming = version->l0.size() - snapshot->l0.size();
            candidate->l0.assign(version->l0.begin(), version->l0.begin() +
                static_cast<std::vector<Table>::difference_type>(incoming));
            for (std::size_t i = 0; i < output.new_files.size(); ++i) {
                candidate->l1.push_back({std::move(output.new_files[i]), std::move(output.new_readers[i])});
            }
            manifest = candidate->ToManifest(next_file_id, min_valid_wal_id);
        }
        status = ManifestStore::SaveAtomic(dir, manifest);
        std::unique_lock lock(state_mutex);
        if (!status.ok()) { return write_error = status; }
        version = std::move(candidate);
        for (auto& file : retiring) { retired.push_back(std::move(file)); }
        ++compaction_count;
        return Status::OK();
    }

    Status Close() {
        std::lock_guard serial(close_mutex);
        {
            std::unique_lock lock(state_mutex);
            if (closing) { return close_status; }
            closing = true;
        }
        bg_cv.notify_one();
        if (worker.joinable()) { worker.join(); }
        std::scoped_lock maintenance(flush_mutex, compact_mutex);
        for (auto active = active_reads.load(); active != 0; active = active_reads.load()) {
            active_reads.wait(active);
        }
        {
            std::unique_lock lock(state_mutex);
            if (wal) {
                close_status = wal->Close();
                wal.reset();
            }
            imm.reset();
            mem.reset();
            version.reset();
        }
        const auto purged = TryPurgeObsoleteFiles();
        if (close_status.ok()) { close_status = purged; }
        return close_status;
    }
};

DB::DB(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
DB::~DB() { Close(); }

Status DB::Open(const fs::path& dir, const Options& options, std::unique_ptr<DB>* out) {
    if (out == nullptr) { return Status::InvalidArgument("Null database output"); }
    if (options.memtable_size_bytes == 0 || options.data_block_size_bytes == 0
        || options.l0_compaction_trigger == 0) {
        return Status::InvalidArgument("Database thresholds must be positive");
    }
    auto impl = std::make_unique<Impl>();
    impl->dir = dir;
    impl->options = options;
    const auto status = impl->Initialize();
    if (!status.ok()) { return status; }
    auto db = std::unique_ptr<DB>(new DB(std::move(impl)));
    if (options.enable_background_compaction) {
        auto* state = db->impl_.get();
        state->RequestCompaction();
        try {
            state->worker = std::thread([state] { state->Background(); });
        } catch (const std::system_error&) {
            return Status::IOError("Cannot start background compaction");
        }
    }
    *out = std::move(db);
    return Status::OK();
}

Status DB::Put(std::string_view key, std::string_view value) {
    return impl_->Write(RecordType::kPut, key, value);
}

Status DB::Delete(std::string_view key) { return impl_->Write(RecordType::kDelete, key, ""); }

Status DB::Get(std::string_view key, std::string* value_out) const {
    return Get(key, value_out, nullptr);
}

Status DB::Get(std::string_view key, std::string* value_out, SSTableLookupStats* stats,
               bool use_bloom) const {
    const auto& db = *impl_;
    ReadPin pin;
    std::shared_ptr<const MemTable> imm;
    std::shared_ptr<const Version> version;
    {
        std::shared_lock lock(db.state_mutex);
        if (db.closing) { return Status::IOError("Database is closed"); }
        const auto result = db.mem->Get(key, value_out);
        if (result == LookupResult::kFound) { return Status::OK(); }
        if (result == LookupResult::kDeleted) { return Status::NotFound(); }
        pin.Acquire(db.active_reads);
        imm = db.imm;
        version = db.version;
    }
    if (imm) {
        const auto result = imm->Get(key, value_out);
        if (result == LookupResult::kFound) { return Status::OK(); }
        if (result == LookupResult::kDeleted) { return Status::NotFound(); }
    }

    const auto lookup = [&](const Table& table, LookupResult* result) {
        SSTableLookupStats local;
        const auto status = table.reader->Get(key, result, value_out, &local, use_bloom);
        if (stats != nullptr) {
            stats->disk_block_reads += local.disk_block_reads;
            stats->bloom_rejects += local.bloom_rejects;
            stats->bloom_false_positives += local.bloom_false_positives;
        }
        db.disk_block_reads.fetch_add(local.disk_block_reads, std::memory_order_relaxed);
        db.bloom_rejects.fetch_add(local.bloom_rejects, std::memory_order_relaxed);
        db.bloom_false_positives.fetch_add(local.bloom_false_positives, std::memory_order_relaxed);
        return status;
    };
    for (const auto& table : version->l0) {
        if (!Overlaps(table, key, key)) { continue; }
        LookupResult result;
        const auto status = lookup(table, &result);
        if (!status.ok() || result == LookupResult::kFound) { return status; }
        if (result == LookupResult::kDeleted) { return Status::NotFound(); }
    }
    const auto table = std::lower_bound(version->l1.begin(), version->l1.end(), key,
        [](const Table& candidate, std::string_view target) { return candidate.meta.max_key < target; });
    if (table != version->l1.end() && table->meta.min_key <= key) {
        LookupResult result;
        const auto status = lookup(*table, &result);
        if (!status.ok() || result == LookupResult::kFound) { return status; }
    }
    return Status::NotFound();
}

Status DB::Scan(std::string_view start_key, std::string_view end_key,
                std::vector<std::pair<std::string, std::string>>* out, std::size_t limit) const {
    if (out == nullptr) { return Status::InvalidArgument("Null scan output"); }
    const auto& db = *impl_;
    ReadPin pin;
    std::shared_ptr<const MemTable> imm;
    std::shared_ptr<const Version> version;
    MemoryCursor active;
    {
        std::shared_lock lock(db.state_mutex);
        if (db.closing) { return Status::IOError("Database is closed"); }
        if (end_key < start_key) {
            out->clear();
            return Status::OK();
        }
        auto it = db.mem->NewIterator();
        for (it.Seek(std::string(start_key)); it.Valid() && it.key() <= end_key; it.Next()) {
            active.rows.push_back({it.key(), it.value()});
        }
        pin.Acquire(db.active_reads);
        imm = db.imm;
        version = db.version;
    }

    std::vector<ScanCursor> sources;
    sources.emplace_back(std::move(active));
    if (imm) {
        auto it = imm->NewIterator();
        it.Seek(std::string(start_key));
        sources.emplace_back(std::move(it));
    }
    for (const auto* level : {&version->l0, &version->l1}) {
        for (const auto& table : *level) {
            if (!Overlaps(table, start_key, end_key)) { continue; }
            auto it = table.reader->NewIterator();
            it.Seek(start_key);
            if (!it.status().ok()) { return it.status(); }
            sources.emplace_back(std::move(it));
        }
    }
    const auto lower_priority = [&sources](std::size_t lhs, std::size_t rhs) {
        const int order = ScanKey(sources[lhs]).compare(ScanKey(sources[rhs]));
        return order == 0 ? lhs > rhs : order > 0;
    };
    std::priority_queue<std::size_t, std::vector<std::size_t>, decltype(lower_priority)> heap(lower_priority);
    const auto enqueue = [&](std::size_t id) {
        if (ScanValid(sources[id]) && ScanKey(sources[id]) <= end_key) { heap.push(id); }
    };
    for (std::size_t i = 0; i < sources.size(); ++i) { enqueue(i); }
    std::vector<std::pair<std::string, std::string>> rows;
    while (!heap.empty()) {
        auto id = heap.top();
        heap.pop();
        const auto key = ScanKey(sources[id]);
        std::visit([&](const auto& it) {
            if constexpr (requires { it.is_tombstone(); }) {
                if (!it.is_tombstone()) { rows.emplace_back(key, it.value()); }
            } else {
                if (!it.value().is_tombstone) { rows.emplace_back(key, it.value().value); }
            }
        }, sources[id]);
        if (limit != 0 && rows.size() >= limit) { break; }
        for (;;) {
            // No successor in this source can fall inside the requested interval.
            if (key != end_key) {
                const auto status = ScanNext(sources[id]);
                if (!status.ok()) { return status; }
                enqueue(id);
            }
            if (heap.empty() || ScanKey(sources[heap.top()]) != key) { break; }
            id = heap.top();
            heap.pop();
        }
    }
    *out = std::move(rows);
    return Status::OK();
}

Status DB::Flush() { return impl_->Flush(true); }
Status DB::Compact() { return impl_->Compact(false); }
Status DB::Close() { return impl_->Close(); }

DBStats DB::Stats() const {
    const auto& db = *impl_;
    std::shared_lock lock(db.state_mutex);
    DBStats stats;
    if (db.mem) {
        stats.memtable_bytes = db.mem->ApproximateMemoryUsage();
        stats.memtable_entries = db.mem->EntryCount();
    }
    if (db.imm) {
        stats.memtable_bytes += db.imm->ApproximateMemoryUsage();
        stats.memtable_entries += db.imm->EntryCount();
    }
    if (db.version) {
        stats.l0_file_count = db.version->l0.size();
        stats.l1_file_count = db.version->l1.size();
        for (const auto& table : db.version->l0) { stats.l0_total_bytes += table.meta.file_size; }
        for (const auto& table : db.version->l1) { stats.l1_total_bytes += table.meta.file_size; }
    }
    stats.total_sst_bytes = stats.l0_total_bytes + stats.l1_total_bytes;
    if (db.wal) {
        for (const auto& [id, generation] : db.generations) {
            stats.wal_bytes += id == db.active_wal_id ? db.wal->FileSize() : generation.size;
        }
    }
    stats.flush_count = db.flush_count;
    stats.compaction_count = db.compaction_count;
    stats.disk_block_reads = db.disk_block_reads.load(std::memory_order_relaxed);
    stats.bloom_rejects = db.bloom_rejects.load(std::memory_order_relaxed);
    stats.bloom_false_positives = db.bloom_false_positives.load(std::memory_order_relaxed);
    stats.recovered_wal_records = db.recovered_records;
    stats.corrupted_tail_handled = db.corrupted_tail_handled;
    return stats;
}

}  // namespace minikv
