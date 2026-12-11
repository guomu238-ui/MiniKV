#include "minikv/compaction.hpp"
#include "minikv/db.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "minikv/wal.hpp"

namespace minikv {
namespace {

namespace fs = std::filesystem;
using Rows = std::vector<std::pair<std::string, std::string>>;

class EngineTest : public ::testing::Test {
protected:
    fs::path root;

    void SetUp() override {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto name = "minikv-db-" + std::to_string(stamp) + "-" + std::to_string(std::random_device{}());
        const auto dir = fs::temp_directory_path() / name;
        ASSERT_TRUE(fs::create_directory(dir));
        root = dir;
    }

    void TearDown() override {
        if (root.empty()) { return; }
        std::error_code error;
        fs::remove_all(root, error);
        EXPECT_FALSE(error) << error.message();
        EXPECT_FALSE(fs::exists(root));
    }
};

void WriteFile(const fs::path& path, std::string_view bytes) {
#ifdef _WIN32
    auto* file = _wfopen(path.c_str(), L"wb");
#else
    auto* file = std::fopen(path.c_str(), "wb");
#endif
    ASSERT_NE(file, nullptr);
    const auto written = std::fwrite(bytes.data(), 1, bytes.size(), file);
    const auto closed = std::fclose(file);
    EXPECT_EQ(written, bytes.size());
    EXPECT_EQ(closed, 0);
}

std::vector<fs::path> SSTFiles(const fs::path& dir) {
    std::vector<fs::path> paths;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() == ".sst") { paths.push_back(entry.path()); }
    }
    return paths;
}

std::uint64_t SSTBytes(const std::vector<fs::path>& paths) {
    std::uint64_t bytes = 0;
    for (const auto& path : paths) { bytes += fs::file_size(path); }
    return bytes;
}

std::string Key(unsigned id) {
    auto digits = std::to_string(id);
    digits.insert(0, 6 - digits.size(), '0');
    return "key-" + digits;
}

void ExpectValue(const DB& db, std::string_view key, std::string_view expected) {
    std::string value;
    const auto status = db.Get(key, &value);
    ASSERT_TRUE(status.ok()) << key << " " << status.ToString();
    EXPECT_EQ(value, expected) << key;
}

TEST_F(EngineTest, UnicodeLifecycleOverwritesTombstonesScanAndReopen) {
    const auto path = root / fs::path(u8"\u4e2d\u6587\u6570\u636e\u5e93");
    Options options;
    options.create_if_missing = false;
    options.enable_background_compaction = false;
    std::unique_ptr<DB> db;
    EXPECT_TRUE(DB::Open(path, options, &db).is_not_found());
    EXPECT_TRUE(DB::Open(path, options, nullptr).is_invalid_argument());
    options.create_if_missing = true;
    ASSERT_TRUE(DB::Open(path, options, &db).ok());
    ASSERT_TRUE(db->Put("a", "old-a").ok());
    ASSERT_TRUE(db->Put("b", "old-b").ok());
    ASSERT_TRUE(db->Put("c", "old-c").ok());
    ASSERT_TRUE(db->Put("e", "old-e").ok());
    ASSERT_TRUE(db->Flush().ok());
    ASSERT_TRUE(db->Compact().ok());
    ASSERT_TRUE(db->Put("b", "new-b").ok());
    ASSERT_TRUE(db->Put("d", "old-d").ok());
    ASSERT_TRUE(db->Delete("e").ok());
    ASSERT_TRUE(db->Flush().ok());
    ASSERT_TRUE(db->Put("a", "new-a").ok());
    ASSERT_TRUE(db->Delete("c").ok());
    ASSERT_TRUE(db->Put("d", "new-d").ok());
    ASSERT_TRUE(db->Put("f", "").ok());
    const std::string binary_key("g\0k", 3);
    const std::string binary_value("v\0\xA9", 3);
    ASSERT_TRUE(db->Put(binary_key, binary_value).ok());
    SSTableLookupStats stats;
    std::string output;
    ASSERT_TRUE(db->Get("b", &output, &stats, false).ok());
    EXPECT_EQ(output, "new-b");
    EXPECT_EQ(stats.disk_block_reads, 1u);
    EXPECT_EQ(db->Stats().disk_block_reads, 1u);
    EXPECT_TRUE(db->Get("e", nullptr).is_not_found());
    EXPECT_TRUE(db->Get("c", nullptr).is_not_found());
    EXPECT_TRUE(db->Get("missing", nullptr).is_not_found());
    Rows rows;
    const Rows all{{"a", "new-a"}, {"b", "new-b"}, {"d", "new-d"}, {"f", ""}, {binary_key, binary_value}};
    ASSERT_TRUE(db->Scan("a", "z", &rows).ok());
    EXPECT_EQ(rows, all);
    ASSERT_TRUE(db->Scan("b", "f", &rows, 2).ok());
    EXPECT_EQ(rows, (Rows{{"b", "new-b"}, {"d", "new-d"}}));
    ASSERT_TRUE(db->Scan("c", "c", &rows).ok());
    EXPECT_TRUE(rows.empty());
    ASSERT_TRUE(db->Scan("z", "a", &rows).ok());
    EXPECT_TRUE(rows.empty());
    EXPECT_TRUE(db->Scan("a", "z", nullptr).is_invalid_argument());
    ASSERT_TRUE(db->Close().ok());
    EXPECT_TRUE(db->Close().ok());
    EXPECT_TRUE(db->Put("x", "closed").is_io_error());
    EXPECT_TRUE(db->Get("x", nullptr).is_io_error());
    EXPECT_TRUE(db->Flush().is_io_error());
    EXPECT_TRUE(db->Compact().is_io_error());
    db.reset();

    options.create_if_missing = false;
    ASSERT_TRUE(DB::Open(path, options, &db).ok());
    EXPECT_EQ(db->Stats().recovered_wal_records, 5u);
    ASSERT_TRUE(db->Scan("a", "z", &rows).ok());
    EXPECT_EQ(rows, all);
    ExpectValue(*db, binary_key, binary_value);
    ASSERT_TRUE(db->Flush().ok());
    ASSERT_TRUE(db->Compact().ok());
    ASSERT_TRUE(db->Close().ok());
}

TEST_F(EngineTest, ManifestReplacementRecoveryReplaysWalsInOrderAndPurgesOrphans) {
    const auto path = root / "replay";
    Options options;
    options.enable_background_compaction = false;
    std::unique_ptr<DB> db;
    ManifestData manifest;
    ASSERT_TRUE(fs::create_directory(path));
    EXPECT_TRUE(ManifestStore::Load(path, &manifest).is_not_found());
    ASSERT_TRUE(DB::Open(path, options, &db).ok());
    ASSERT_TRUE(db->Put("disk", "value").ok());
    ASSERT_TRUE(db->Flush().ok());
    ASSERT_TRUE(db->Close().ok());
    db.reset();
    ASSERT_TRUE(ManifestStore::Load(path, &manifest).ok());
    ASSERT_GT(manifest.min_valid_wal_id, 1u);
    ASSERT_EQ(manifest.l0_files.size(), 1u);
    EXPECT_EQ(manifest.l0_files.front().min_key, "disk");
    EXPECT_EQ(manifest.l0_files.front().max_key, "disk");
    const auto retired_wal = WalFilePath(path, manifest.min_valid_wal_id - 1);
    const auto older = WalFilePath(path, manifest.min_valid_wal_id);
    const auto newer = WalFilePath(path, manifest.next_file_id + 5);
    const auto orphan = SSTableFilePath(path, manifest.next_file_id + 6);
    WriteFile(retired_wal, "irrelevant old WAL");
    WriteFile(orphan, "unfinished table");
    WriteFile(path / "MANIFEST.tmp", "interrupted manifest write");
    WriteFile(path / "partial.tmp", "unfinished file");
    WriteFile(path / "other.txt", "unrelated file");
    std::unique_ptr<WalWriter> wal;
    ASSERT_TRUE(WalWriter::Open(older, true, &wal).ok());
    ASSERT_TRUE(wal->AppendPut("key", "older").ok());
    ASSERT_TRUE(wal->AppendPut("delete-me", "older").ok());
    ASSERT_TRUE(wal->Close().ok());
    ASSERT_TRUE(WalWriter::Open(newer, true, &wal).ok());
    ASSERT_TRUE(wal->AppendPut("key", "newer").ok());
    ASSERT_TRUE(wal->AppendDelete("delete-me").ok());
    ASSERT_TRUE(wal->Close().ok());

    ASSERT_TRUE(DB::Open(path, options, &db).ok());
    EXPECT_EQ(db->Stats().recovered_wal_records, 4u);
    ExpectValue(*db, "key", "newer");
    ExpectValue(*db, "disk", "value");
    EXPECT_TRUE(db->Get("delete-me", nullptr).is_not_found());
    EXPECT_FALSE(fs::exists(retired_wal));
    EXPECT_FALSE(fs::exists(orphan));
    EXPECT_FALSE(fs::exists(path / "MANIFEST.tmp"));
    EXPECT_FALSE(fs::exists(path / "partial.tmp"));
    EXPECT_TRUE(fs::exists(path / "other.txt"));
    ASSERT_TRUE(db->Flush().ok());
    EXPECT_FALSE(fs::exists(older));
    EXPECT_FALSE(fs::exists(newer));
    ASSERT_TRUE(db->Close().ok());
    db.reset();

    WriteFile(path / "MANIFEST", std::string(36, 'x'));
    EXPECT_TRUE(ManifestStore::Load(path, &manifest).is_corruption());
    EXPECT_TRUE(DB::Open(path, options, &db).is_corruption());
    EXPECT_EQ(db, nullptr);
}

TEST_F(EngineTest, AutoFlushAndCompactionReclaimPhysicalSpace) {
    const auto path = root / "space";
    Options options;
    options.memtable_size_bytes = 32 * 1024;
    options.l0_compaction_trigger = 4;
    options.sync_wal = false;
    options.enable_background_compaction = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(path, options, &db).ok());
    const auto value = [](unsigned round) { return std::string(128, static_cast<char>('a' + round)); };
    for (unsigned round = 0; round < 5; ++round) {
        for (unsigned key = 0; key < 2000; ++key) { ASSERT_TRUE(db->Put(Key(key), value(round)).ok()); }
    }
    EXPECT_GT(db->Stats().flush_count, 4u);
    for (unsigned key = 0; key < 1000; ++key) { ASSERT_TRUE(db->Delete(Key(key)).ok()); }
    ASSERT_TRUE(db->Flush().ok());
    const auto before = db->Stats();
    const auto old_files = SSTFiles(path);
    ASSERT_GT(before.total_sst_bytes, 0u);
    ASSERT_EQ(old_files.size(), before.l0_file_count + before.l1_file_count);
    ASSERT_EQ(SSTBytes(old_files), before.total_sst_bytes);

    ASSERT_TRUE(db->Compact().ok());
    const auto after = db->Stats();
    const auto new_files = SSTFiles(path);
    EXPECT_EQ(after.l0_file_count, 0u);
    EXPECT_GT(after.l1_file_count, 0u);
    EXPECT_EQ(after.compaction_count, 1u);
    EXPECT_LT(new_files.size(), old_files.size());
    EXPECT_EQ(new_files.size(), after.l1_file_count);
    const auto physical_bytes = SSTBytes(new_files);
    EXPECT_EQ(physical_bytes, after.total_sst_bytes);
    EXPECT_LT(static_cast<double>(physical_bytes), static_cast<double>(before.total_sst_bytes) * 0.6);
    for (const auto& old_path : old_files) { EXPECT_FALSE(fs::exists(old_path)); }
    const auto reclaimed = 100.0 * (1.0 - static_cast<double>(physical_bytes)
                                          / static_cast<double>(before.total_sst_bytes));
    std::cout << "Compaction space: before_bytes=" << before.total_sst_bytes
              << ", after_bytes=" << physical_bytes << ", before_sst_files=" << old_files.size()
              << ", after_sst_files=" << new_files.size() << ", space_reclaimed_pct=" << reclaimed << '\n';

    for (unsigned key = 0; key < 1000; ++key) { EXPECT_TRUE(db->Get(Key(key), nullptr).is_not_found()); }
    Rows rows;
    ASSERT_TRUE(db->Scan(Key(0), Key(1999), &rows).ok());
    ASSERT_EQ(rows.size(), 1000u);
    for (unsigned key = 1000; key < 2000; ++key) {
        ExpectValue(*db, Key(key), value(4));
        EXPECT_EQ(rows[key - 1000], std::make_pair(Key(key), value(4)));
    }
}

TEST_F(EngineTest, FailedManifestPublicationKeepsCommittedWalForRecovery) {
    Options options;
    options.enable_background_compaction = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(root, options, &db).ok());
    ASSERT_TRUE(db->Put("confirmed", "before failed publication").ok());
    const auto blocker = root / "MANIFEST.tmp";
    ASSERT_TRUE(fs::create_directory(blocker));
    EXPECT_TRUE(db->Flush().is_io_error());
    EXPECT_EQ(db->Stats().l0_file_count, 0u);
    ExpectValue(*db, "confirmed", "before failed publication");
    EXPECT_TRUE(db->Put("later", "blocked").is_io_error());
    ASSERT_TRUE(db->Close().ok());
    db.reset();
    ASSERT_TRUE(fs::remove(blocker));

    ASSERT_TRUE(DB::Open(root, options, &db).ok());
    EXPECT_TRUE(SSTFiles(root).empty());
    EXPECT_EQ(db->Stats().recovered_wal_records, 1u);
    ExpectValue(*db, "confirmed", "before failed publication");
    EXPECT_TRUE(db->Get("later", nullptr).is_not_found());
    ASSERT_TRUE(db->Flush().ok());
    ASSERT_TRUE(db->Compact().ok());
}

TEST_F(EngineTest, AllDeletedCompactionLeavesNoTablesAfterReopen) {
    Options options;
    options.enable_background_compaction = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(root, options, &db).ok());
    for (unsigned i = 0; i < 32; ++i) { ASSERT_TRUE(db->Put(Key(i), "value").ok()); }
    ASSERT_TRUE(db->Flush().ok());
    ASSERT_TRUE(db->Compact().ok());
    for (unsigned i = 0; i < 32; ++i) { ASSERT_TRUE(db->Delete(Key(i)).ok()); }
    ASSERT_TRUE(db->Flush().ok());
    ASSERT_TRUE(db->Compact().ok());
    EXPECT_TRUE(SSTFiles(root).empty());
    EXPECT_EQ(db->Stats().l0_file_count + db->Stats().l1_file_count, 0u);
    EXPECT_EQ(db->Stats().total_sst_bytes, 0u);
    ASSERT_TRUE(db->Close().ok());
    db.reset();
    ASSERT_TRUE(DB::Open(root, options, &db).ok());
    for (unsigned i = 0; i < 32; ++i) { EXPECT_TRUE(db->Get(Key(i), nullptr).is_not_found()); }
    Rows rows;
    ASSERT_TRUE(db->Scan(Key(0), Key(31), &rows).ok());
    EXPECT_TRUE(rows.empty());
}

TEST_F(EngineTest, DirectCompactorSplitsAndDropsVersionsOrPreservesTombstones) {
    Options options;
    options.enable_bloom_filter = true;
    options.data_block_size_bytes = 40;
    CompactionInput input;
    input.target_file_bytes = 120;
    for (unsigned version = 0; version < 2; ++version) {
        const auto path = SSTableFilePath(root, version + 1);
        std::unique_ptr<SSTableBuilder> builder;
        ASSERT_TRUE(SSTableBuilder::Open(path, options, &builder).ok());
        for (unsigned i = 0; i < 8; ++i) {
            const auto status = version == 0 && i % 2 == 0 ? builder->AddDelete(Key(i))
                                 : builder->AddPut(Key(i), version == 0 ? "new" : "old");
            ASSERT_TRUE(status.ok());
        }
        ASSERT_TRUE(builder->Finish().ok());
        std::unique_ptr<SSTableReader> reader;
        ASSERT_TRUE(SSTableReader::Open(path, &reader).ok());
        input.tables.emplace_back(std::move(reader));
    }

    // Force an allocation collision after one file is completed.
    unsigned attempt = 0;
    CompactionOutput output;
    const auto failed = Compactor::Run(root, options, input, [&] { return attempt++ == 0 ? 99u : 1u; }, &output);
    EXPECT_TRUE(failed.is_invalid_argument());
    EXPECT_FALSE(fs::exists(SSTableFilePath(root, 99)));
    EXPECT_EQ(SSTFiles(root).size(), 2u);

    std::uint64_t next = 3;
    for (const bool drop : {false, true}) {
        input.drop_tombstones = drop;
        ASSERT_TRUE(Compactor::Run(root, options, input, [&] { return next++; }, &output).ok());
        EXPECT_EQ(output.input_entries, 16u);
        EXPECT_EQ(output.dropped_versions, 8u);
        EXPECT_EQ(output.output_entries, drop ? 4u : 8u);
        EXPECT_EQ(output.dropped_tombstones, drop ? 4u : 0u);
        ASSERT_GT(output.new_files.size(), 1u);
        ASSERT_EQ(output.new_files.size(), output.new_readers.size());
        unsigned i = drop ? 1u : 0u;
        for (std::size_t file = 0; file < output.new_files.size(); ++file) {
            EXPECT_EQ(output.new_files[file].level, 1u);
            EXPECT_LE(output.new_files[file].file_size, input.target_file_bytes);
            if (file > 0) { EXPECT_LT(output.new_files[file - 1].max_key, output.new_files[file].min_key); }
            auto it = output.new_readers[file]->NewIterator();
            for (it.SeekToFirst(); it.Valid(); it.Next()) {
                EXPECT_EQ(it.key(), Key(i));
                EXPECT_EQ(it.is_tombstone(), i % 2 == 0);
                EXPECT_EQ(it.value(), i % 2 == 0 ? "" : "new");
                i += drop ? 2u : 1u;
            }
            EXPECT_TRUE(it.status().ok());
        }
        EXPECT_EQ(i, drop ? 9u : 8u);
    }
}

TEST_F(EngineTest, EightThreadsReadWriteScanAndCompactWithReopenVerification) {
    Options options;
    options.memtable_size_bytes = 16 * 1024;
    options.l0_compaction_trigger = 4;
    options.sync_wal = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(root, options, &db).ok());
    constexpr unsigned partition_size = 200;
    constexpr unsigned writers = 4;
    std::atomic<unsigned> errors{0};
    std::atomic<unsigned> completed{0};
    {
        std::vector<std::jthread> threads;
        for (unsigned worker = 0; worker < writers; ++worker) {
            threads.emplace_back([&, worker] {
                for (unsigned round = 0; round < 6; ++round) {
                    for (unsigned i = 0; i < partition_size; ++i) {
                        const auto key = Key(worker * partition_size + i);
                        const auto status = round == 5 && i % 3 == 0
                            ? db->Delete(key) : db->Put(key, std::to_string(round));
                        if (!status.ok()) { ++errors; }
                    }
                }
                ++completed;
            });
        }
        for (unsigned worker = 0; worker < 4; ++worker) {
            threads.emplace_back([&, worker] {
                std::mt19937 random(197 + worker);
                for (unsigned round = 0; round < 400 || completed.load() < writers; ++round) {
                    const auto id = static_cast<unsigned>(random() % (partition_size * writers));
                    std::string value;
                    const auto status = db->Get(Key(id), &value);
                    if (status.ok() ? (value.size() != 1 || value[0] < '0' || value[0] > '5')
                                    : !status.is_not_found()) {
                        ++errors;
                    }
                    Rows rows;
                    const auto min = Key(id);
                    const auto max = Key(id + 40);
                    if (!db->Scan(min, max, &rows, 8).ok() || rows.size() > 8) { ++errors; }
                    for (std::size_t i = 0; i < rows.size(); ++i) {
                        if (rows[i].first < min || rows[i].first > max
                            || (i > 0 && rows[i - 1].first >= rows[i].first)
                            || rows[i].second.size() != 1 || rows[i].second[0] < '0'
                            || rows[i].second[0] > '5') {
                            ++errors;
                        }
                    }
                    const auto stats = db->Stats();
                    if (stats.total_sst_bytes != stats.l0_total_bytes + stats.l1_total_bytes) { ++errors; }
                    if (round % 8 == 0) { std::this_thread::yield(); }
                }
            });
        }
    }
    EXPECT_EQ(completed.load(), writers);
    EXPECT_EQ(errors.load(), 0u);
    ASSERT_TRUE(db->Flush().ok());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (db->Stats().compaction_count == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_GT(db->Stats().flush_count, 4u);
    EXPECT_GT(db->Stats().compaction_count, 0u);
    const auto verify = [&] {
        Rows expected;
        for (unsigned i = 0; i < partition_size * writers; ++i) {
            if ((i % partition_size) % 3 == 0) { EXPECT_TRUE(db->Get(Key(i), nullptr).is_not_found()); }
            else {
                ExpectValue(*db, Key(i), "5");
                expected.emplace_back(Key(i), "5");
            }
        }
        Rows rows;
        ASSERT_TRUE(db->Scan(Key(0), Key(partition_size * writers - 1), &rows).ok());
        EXPECT_EQ(rows, expected);
    };
    verify();
    ASSERT_TRUE(db->Close().ok());
    db.reset();
    ASSERT_TRUE(DB::Open(root, options, &db).ok());
    verify();
}

}  // namespace
}  // namespace minikv
