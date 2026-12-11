#include "minikv/wal.hpp"
#include "minikv/sstable.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "minikv/crc32.hpp"
#include "minikv/options.hpp"
#include "minikv/skiplist.hpp"
#include "minikv/status.hpp"

namespace minikv {
namespace {

namespace fs = std::filesystem;

std::FILE* OpenTestFile(const fs::path& path, bool write) {
#ifdef _WIN32
    return _wfopen(path.c_str(), write ? L"wb" : L"rb");
#else
    return std::fopen(path.c_str(), write ? "wb" : "rb");
#endif
}

std::string ReadBytes(const fs::path& path) {
    std::unique_ptr<std::FILE, decltype(&std::fclose)> file(OpenTestFile(path, false), &std::fclose);
    if (!file) { throw std::runtime_error("Cannot read test file"); }
    std::string bytes(static_cast<std::size_t>(fs::file_size(path)), '\0');
    if (std::fread(bytes.data(), 1, bytes.size(), file.get()) != bytes.size()) {
        throw std::runtime_error("Cannot read complete test file");
    }
    return bytes;
}

void WriteBytes(const fs::path& path, std::string_view bytes) {
    std::unique_ptr<std::FILE, decltype(&std::fclose)> file(OpenTestFile(path, true), &std::fclose);
    if (!file || std::fwrite(bytes.data(), 1, bytes.size(), file.get()) != bytes.size()) {
        throw std::runtime_error("Cannot write test file");
    }
    if (std::fclose(file.release()) != 0) { throw std::runtime_error("Cannot close test file"); }
}

std::uint64_t ReadLE(const std::string& bytes, std::size_t offset, unsigned width) {
    std::uint64_t number = 0;
    for (unsigned i = 0; i < width; ++i) {
        number |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes.at(offset + i))) << (8 * i);
    }
    return number;
}

void SetLE(std::string& bytes, std::size_t offset, std::uint64_t number, unsigned width) {
    for (unsigned i = 0; i < width; ++i) {
        bytes.at(offset + i) = static_cast<char>((number >> (i * 8)) & 0xFFu);
    }
}

class StorageTest : public ::testing::Test {
protected:
    fs::path root;
    void SetUp() override {
        static std::atomic<unsigned> sequence{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto name = "minikv-" + std::to_string(stamp) + "-"
                          + std::to_string(std::random_device{}()) + "-" + std::to_string(sequence++);
        root = fs::temp_directory_path() / name;
        ASSERT_TRUE(fs::create_directory(root));
    }
    void TearDown() override {
        std::error_code error;
        fs::remove_all(root, error);
        EXPECT_FALSE(error) << error.message();
        EXPECT_FALSE(fs::exists(root));
    }
};

void ExpectRecords(const std::vector<WalRecord>& actual, const std::vector<WalRecord>& expected) {
    ASSERT_EQ(actual.size(), expected.size());
    for (std::size_t i = 0; i < actual.size(); ++i) {
        EXPECT_EQ(actual[i].type, expected[i].type);
        EXPECT_EQ(actual[i].key, expected[i].key);
        EXPECT_EQ(actual[i].value, expected[i].value);
    }
}

TEST_F(StorageTest, WalRoundTripUnicodeBinaryAndNativeSync) {
    const auto directory = root / fs::path(u8"日志与表文件");
    ASSERT_TRUE(fs::create_directory(directory));
    const auto path = directory / fs::path(u8"预写日志.wal");
    const std::vector<WalRecord> records{
        {RecordType::kPut, "a", "one"}, {RecordType::kDelete, "a", ""},
        {RecordType::kPut, "", ""}, {RecordType::kPut, std::string("k\0x", 3), std::string("v\0\xFF", 3)},
        {RecordType::kDelete, "missing", ""},
    };
    std::unique_ptr<WalWriter> writer;
    ASSERT_TRUE(WalWriter::Open(path, true, &writer).ok());
    EXPECT_EQ(writer->FileSize(), 0u);
    std::uint64_t expected_size = 0;
    for (const auto& record : records) {
        const auto status = record.type == RecordType::kPut
            ? writer->AppendPut(record.key, record.value) : writer->AppendDelete(record.key);
        ASSERT_TRUE(status.ok()) << status.ToString();
        expected_size += 13 + record.key.size() + record.value.size();
        EXPECT_EQ(writer->FileSize(), expected_size);
        EXPECT_EQ(fs::file_size(path), expected_size);
    }
    ASSERT_TRUE(writer->Sync().ok());
    ASSERT_TRUE(writer->Close().ok());
    EXPECT_TRUE(writer->Close().ok());
    EXPECT_TRUE(writer->AppendPut("closed", "x").is_io_error());
    EXPECT_TRUE(writer->AppendDelete("closed").is_io_error());
    EXPECT_TRUE(writer->Sync().is_io_error());
    std::vector<WalRecord> actual;
    WalReplayResult result;
    ASSERT_TRUE(WalReader::Replay(path, [&](const WalRecord& record) { actual.push_back(record); }, &result).ok());
    ExpectRecords(actual, records);
    EXPECT_EQ(result.valid_records, records.size());
    EXPECT_EQ(result.valid_bytes, expected_size);
    EXPECT_FALSE(result.corrupted_tail_handled);
    const auto bytes = ReadBytes(path);
    EXPECT_EQ(bytes.substr(4, 9), std::string("\x01\x01\x00\x00\x00\x03\x00\x00\x00", 9));
    EXPECT_EQ(ReadLE(bytes, 0, 4), Crc32(bytes.data() + 4, 13));
    ASSERT_TRUE(WalWriter::Open(path, false, &writer).ok());
    EXPECT_EQ(writer->FileSize(), expected_size);
    ASSERT_TRUE(writer->AppendPut("new", "value").ok());
    writer.reset();
    actual.clear();
    ASSERT_TRUE(WalReader::Replay(path, [&](const WalRecord& record) { actual.push_back(record); }).ok());
    auto appended = records;
    appended.push_back({RecordType::kPut, "new", "value"});
    ExpectRecords(actual, appended);
}

TEST_F(StorageTest, WalCorruptTailsStopBeforeDeliveryTruncateAndAllowAppend) {
    const auto canonical = root / "canonical.wal";
    std::unique_ptr<WalWriter> writer;
    ASSERT_TRUE(WalWriter::Open(canonical, false, &writer).ok());
    ASSERT_TRUE(writer->AppendPut("first", "committed").ok());
    ASSERT_TRUE(writer->AppendDelete("second").ok());
    const auto good_bytes = writer->FileSize();
    ASSERT_TRUE(writer->AppendPut("tail", "uncommitted-payload").ok());
    ASSERT_TRUE(writer->Close().ok());
    const auto original = ReadBytes(canonical);
    const auto good_size = static_cast<std::size_t>(good_bytes);
    const std::vector<WalRecord> committed{
        {RecordType::kPut, "first", "committed"}, {RecordType::kDelete, "second", ""}};
    for (unsigned scenario = 0; scenario < 9; ++scenario) {
        SCOPED_TRACE(scenario);
        auto bytes = original;
        switch (scenario) {
        case 0: bytes.resize(good_size + 5); break;
        case 1: bytes.resize(bytes.size() - 3); break;
        case 2: bytes = bytes.substr(0, good_size) + "random-garbage-bytes"; break;
        case 3: bytes[good_size] ^= 1; break;
        case 4: bytes[good_size + 13] ^= 1; break;
        case 5: bytes[good_size + 4] = 3; break;
        case 6: bytes[good_size + 4] = 2; break; // Delete with nonzero value length.
        case 7:
            SetLE(bytes, good_size + 5, std::numeric_limits<std::uint32_t>::max(), 4);
            SetLE(bytes, good_size + 9, std::numeric_limits<std::uint32_t>::max(), 4);
            break;
        case 8: bytes.resize(good_size + 12); break;
        }
        const auto path = root / ("tail-" + std::to_string(scenario) + ".wal");
        WriteBytes(path, bytes);
        std::vector<WalRecord> actual;
        WalReplayResult result;
        ASSERT_TRUE(WalReader::Replay(path, [&](const WalRecord& record) { actual.push_back(record); },
                                      &result, false).ok());
        ExpectRecords(actual, committed);
        EXPECT_TRUE(result.corrupted_tail_handled);
        EXPECT_EQ(result.valid_records, 2u);
        EXPECT_EQ(result.valid_bytes, good_bytes);
        EXPECT_EQ(ReadBytes(path), bytes);
        actual.clear();
        ASSERT_TRUE(WalReader::Replay(path, [&](const WalRecord& record) { actual.push_back(record); }, &result).ok());
        ExpectRecords(actual, committed);
        EXPECT_TRUE(result.corrupted_tail_handled);
        EXPECT_EQ(fs::file_size(path), good_bytes);
        ASSERT_TRUE(WalWriter::Open(path, false, &writer).ok());
        EXPECT_EQ(writer->FileSize(), good_bytes);
        ASSERT_TRUE(writer->AppendPut("after-recovery", "safe").ok());
        ASSERT_TRUE(writer->Close().ok());
        actual.clear();
        ASSERT_TRUE(WalReader::Replay(path, [&](const WalRecord& record) { actual.push_back(record); }, &result).ok());
        auto expected = committed;
        expected.push_back({RecordType::kPut, "after-recovery", "safe"});
        ExpectRecords(actual, expected);
        EXPECT_EQ(result.valid_records, 3u);
        EXPECT_FALSE(result.corrupted_tail_handled);
    }
}

TEST_F(StorageTest, WalMiddleCorruptionNeverReplaysLaterRecords) {
    const auto path = root / "middle.wal";
    std::unique_ptr<WalWriter> writer;
    ASSERT_TRUE(WalWriter::Open(path, false, &writer).ok());
    ASSERT_TRUE(writer->AppendPut("one", "1").ok());
    const auto good_size = writer->FileSize();
    ASSERT_TRUE(writer->AppendPut("two", "2").ok());
    ASSERT_TRUE(writer->AppendPut("three", "3").ok());
    ASSERT_TRUE(writer->Close().ok());
    auto bytes = ReadBytes(path);
    bytes.at(static_cast<std::size_t>(good_size) + 13) ^= 1;
    WriteBytes(path, bytes);
    std::vector<WalRecord> records;
    WalReplayResult result;
    ASSERT_TRUE(WalReader::Replay(path, [&](const WalRecord& record) { records.push_back(record); }, &result).ok());
    ExpectRecords(records, {{RecordType::kPut, "one", "1"}});
    EXPECT_EQ(result.valid_bytes, good_size);
    EXPECT_EQ(fs::file_size(path), good_size);
}

TEST_F(StorageTest, WalEmptyMissingInvalidOutputsAndCorruptionAtOffsetZero) {
    const auto path = root / "empty.wal";
    const auto visitor = [](const WalRecord&) { FAIL() << "No records expected"; };
    EXPECT_TRUE(WalReader::Replay(path, visitor).is_not_found());
    EXPECT_TRUE(WalWriter::Open(path, true, nullptr).is_invalid_argument());
    EXPECT_TRUE(WalReader::Replay(path, {}).is_invalid_argument());
    std::unique_ptr<WalWriter> writer;
    EXPECT_TRUE(WalWriter::Open(root / "missing" / "x.wal", false, &writer).is_io_error());
    ASSERT_TRUE(WalWriter::Open(path, false, &writer).ok());
    writer.reset();
    WalReplayResult result{100, 100, true};
    ASSERT_TRUE(WalReader::Replay(path, visitor, &result).ok());
    EXPECT_EQ(result.valid_records, 0u);
    EXPECT_EQ(result.valid_bytes, 0u);
    EXPECT_FALSE(result.corrupted_tail_handled);
    WriteBytes(path, "short");
    ASSERT_TRUE(WalReader::Replay(path, visitor, &result).ok());
    EXPECT_TRUE(result.corrupted_tail_handled);
    EXPECT_EQ(fs::file_size(path), 0u);
}

std::string Key(unsigned number) {
    const auto digits = std::to_string(number);
    return "k" + std::string(8 - digits.size(), '0') + digits;
}

std::vector<WalRecord> TableRecords(unsigned count = 2000) {
    std::vector<WalRecord> records;
    for (unsigned i = 0; i < count; ++i) {
        const bool deleted = i % 7 == 0;
        records.push_back({deleted ? RecordType::kDelete : RecordType::kPut, Key(i * 4),
                           deleted ? "" : "value-" + std::to_string(i) + std::string(20, 'x')});
    }
    return records;
}

void BuildTable(const fs::path& path, const std::vector<WalRecord>& records,
                Options options = {}, SSTableMetadata* metadata = nullptr) {
    std::unique_ptr<SSTableBuilder> builder;
    const auto opened = SSTableBuilder::Open(path, options, &builder);
    ASSERT_TRUE(opened.ok()) << opened.ToString();
    for (const auto& entry : records) {
        const auto status = entry.type == RecordType::kDelete
            ? builder->AddDelete(entry.key) : builder->AddPut(entry.key, entry.value);
        ASSERT_TRUE(status.ok()) << status.ToString();
    }
    const auto finished = builder->Finish(metadata);
    ASSERT_TRUE(finished.ok()) << finished.ToString();
}

void ExpectLookup(const SSTableReader& reader, const WalRecord& record, bool use_bloom = true) {
    LookupResult result;
    std::string value = "unchanged";
    SSTableLookupStats stats;
    const auto status = reader.Get(record.key, &result, &value, &stats, use_bloom);
    ASSERT_TRUE(status.ok()) << status.ToString();
    EXPECT_EQ(result, record.type == RecordType::kDelete ? LookupResult::kDeleted : LookupResult::kFound);
    EXPECT_EQ(value, record.type == RecordType::kDelete ? "unchanged" : record.value);
    EXPECT_EQ(stats.disk_block_reads, 1u);
    EXPECT_EQ(stats.bloom_false_positives, 0u);
    EXPECT_EQ(stats.bloom_rejects, 0u);
}

TEST_F(StorageTest, SSTableManyBlocksPointLookupsAndMetadata) {
    const auto path = root / "many.sst";
    const auto records = TableRecords();
    Options options;
    options.data_block_size_bytes = 256;
    SSTableMetadata metadata;
    BuildTable(path, records, options, &metadata);
    ASSERT_GT(metadata.block_count, 10u);
    EXPECT_EQ(metadata.entry_count, records.size());
    EXPECT_EQ(metadata.file_size, fs::file_size(path));
    EXPECT_EQ(metadata.min_key, records.front().key);
    EXPECT_EQ(metadata.max_key, records.back().key);
    EXPECT_TRUE(metadata.has_bloom_filter);
    std::unique_ptr<SSTableReader> reader;
    ASSERT_TRUE(SSTableReader::Open(path, &reader).ok());
    EXPECT_EQ(reader->path(), path);
    EXPECT_EQ(reader->file_size(), metadata.file_size);
    EXPECT_EQ(reader->block_count(), metadata.block_count);
    EXPECT_EQ(reader->min_key(), metadata.min_key);
    EXPECT_EQ(reader->max_key(), metadata.max_key);
    EXPECT_TRUE(reader->has_bloom_filter());
    EXPECT_FALSE(reader->empty());
    for (const auto& record : records) { ExpectLookup(*reader, record); }
    LookupResult result;
    std::string output = "unchanged";
    SSTableLookupStats stats;
    ASSERT_TRUE(reader->Get(Key(3), &result, &output, &stats).ok());
    EXPECT_EQ(result, LookupResult::kNotFound);
    EXPECT_EQ(output, "unchanged");
    EXPECT_LE(stats.disk_block_reads, 1u);
    EXPECT_TRUE(reader->Get(records[1].key, &result, nullptr).ok());
    EXPECT_EQ(result, LookupResult::kFound);
    EXPECT_TRUE(reader->Get("", nullptr, nullptr).is_invalid_argument());
}

TEST_F(StorageTest, SSTableBloomComparisonForFiveThousandInRangeAbsentKeys) {
    const auto path = root / "bloom.sst";
    Options options;
    options.data_block_size_bytes = 256;
    const auto records = TableRecords();
    BuildTable(path, records, options);
    std::unique_ptr<SSTableReader> reader;
    ASSERT_TRUE(SSTableReader::Open(path, &reader).ok());
    SSTableLookupStats enabled;
    SSTableLookupStats disabled;
    unsigned lookups = 0;
    for (unsigned i = 1; lookups < 5000; ++i) {
        if (i % 4 == 0) { continue; }
        const auto key = Key(i);
        ASSERT_GT(key, reader->min_key());
        ASSERT_LT(key, reader->max_key());
        LookupResult result;
        ASSERT_TRUE(reader->Get(key, &result, nullptr, &enabled, true).ok());
        EXPECT_EQ(result, LookupResult::kNotFound);
        ASSERT_TRUE(reader->Get(key, &result, nullptr, &disabled, false).ok());
        EXPECT_EQ(result, LookupResult::kNotFound);
        ++lookups;
    }
    EXPECT_EQ(disabled.disk_block_reads, 5000u);
    EXPECT_EQ(disabled.bloom_rejects, 0u);
    EXPECT_EQ(disabled.bloom_false_positives, 0u);
    EXPECT_EQ(enabled.bloom_rejects + enabled.disk_block_reads, 5000u);
    EXPECT_EQ(enabled.bloom_false_positives, enabled.disk_block_reads);
    EXPECT_GT(enabled.bloom_rejects, 4900u);
    EXPECT_LT(enabled.disk_block_reads, 100u);
    const double reduction = 100.0 * (1.0 - static_cast<double>(enabled.disk_block_reads)
                                            / static_cast<double>(disabled.disk_block_reads));
    std::cout << "Bloom comparison: lookups=" << lookups
              << ", without_bloom.disk_block_reads=" << disabled.disk_block_reads
              << ", with_bloom.disk_block_reads=" << enabled.disk_block_reads
              << ", bloom_rejects=" << enabled.bloom_rejects
              << ", bloom_false_positives=" << enabled.bloom_false_positives
              << ", disk_read_reduction=" << reduction << "%\n";
    EXPECT_GT(reduction, 98.0);
}

TEST_F(StorageTest, SSTableBinaryKeysLargeValueAndUnicodePathWithoutBloom) {
    const auto directory = root / fs::path(u8"中文持久化目录");
    ASSERT_TRUE(fs::create_directory(directory));
    const auto path = directory / fs::path(u8"不可变表.sst");
    const std::vector<WalRecord> records{
        {RecordType::kPut, "", ""},
        {RecordType::kPut, std::string("\0key", 4), std::string("\xFF\0\x80", 3)},
        {RecordType::kPut, "a", std::string(16 * 1024, 'z')},
        {RecordType::kDelete, std::string("b\0x", 3), ""},
        {RecordType::kPut, std::string("\xFF", 1), "last"},
    };
    Options options;
    options.data_block_size_bytes = 256;
    options.enable_bloom_filter = false;
    SSTableMetadata metadata;
    BuildTable(path, records, options, &metadata);
    EXPECT_FALSE(metadata.has_bloom_filter);
    EXPECT_GE(metadata.block_count, 3u);
    std::unique_ptr<SSTableReader> reader;
    ASSERT_TRUE(SSTableReader::Open(path, &reader).ok());
    EXPECT_FALSE(reader->has_bloom_filter());
    for (const auto& record : records) { ExpectLookup(*reader, record); }
    auto it = reader->NewIterator();
    it.SeekToFirst();
    for (const auto& record : records) {
        ASSERT_TRUE(it.Valid());
        EXPECT_EQ(it.key(), record.key);
        EXPECT_EQ(it.value(), record.value);
        EXPECT_EQ(it.is_tombstone(), record.type == RecordType::kDelete);
        it.Next();
    }
    EXPECT_FALSE(it.Valid());
    EXPECT_TRUE(it.status().ok());
}

TEST_F(StorageTest, SSTableBuilderOrderingLifecycleAndEmptyTable) {
    const auto path = root / "order.sst";
    std::unique_ptr<SSTableBuilder> builder;
    EXPECT_TRUE(SSTableBuilder::Open(path, {}, nullptr).is_invalid_argument());
    Options invalid;
    invalid.data_block_size_bytes = 0;
    EXPECT_TRUE(SSTableBuilder::Open(path, invalid, &builder).is_invalid_argument());
    EXPECT_TRUE(SSTableBuilder::Open(root / "missing" / "x.sst", {}, &builder).is_io_error());
    ASSERT_TRUE(SSTableBuilder::Open(path, {}, &builder).ok());
    ASSERT_TRUE(builder->AddPut("b", "first").ok());
    EXPECT_TRUE(builder->AddPut("b", "duplicate").is_invalid_argument());
    EXPECT_TRUE(builder->AddDelete("a").is_invalid_argument());
    ASSERT_TRUE(builder->AddDelete("c").ok());
    ASSERT_TRUE(builder->Finish().ok());
    EXPECT_TRUE(builder->Finish().is_io_error());
    EXPECT_TRUE(builder->AddPut("z", "closed").is_io_error());
    EXPECT_TRUE(builder->Abandon().ok());
    builder.reset();
    EXPECT_TRUE(fs::exists(path));
    std::unique_ptr<SSTableReader> reader;
    ASSERT_TRUE(SSTableReader::Open(path, &reader).ok());
    ExpectLookup(*reader, {RecordType::kPut, "b", "first"});
    ExpectLookup(*reader, {RecordType::kDelete, "c", ""});
    const auto abandoned = root / "abandoned.sst";
    ASSERT_TRUE(SSTableBuilder::Open(abandoned, {}, &builder).ok());
    ASSERT_TRUE(builder->AddPut("x", "x").ok());
    ASSERT_TRUE(builder->Abandon().ok());
    EXPECT_TRUE(builder->Abandon().ok());
    EXPECT_FALSE(fs::exists(abandoned));
    EXPECT_TRUE(builder->Finish().is_io_error());
    ASSERT_TRUE(SSTableBuilder::Open(abandoned, {}, &builder).ok());
    ASSERT_TRUE(builder->AddPut("x", "x").ok());
    builder.reset();
    EXPECT_FALSE(fs::exists(abandoned));

    const auto empty_path = root / "empty.sst";
    SSTableMetadata metadata;
    BuildTable(empty_path, {}, {}, &metadata);
    EXPECT_EQ(metadata.entry_count, 0u);
    EXPECT_EQ(metadata.block_count, 0u);
    EXPECT_EQ(metadata.file_size, 48u);
    EXPECT_FALSE(metadata.has_bloom_filter);
    ASSERT_TRUE(SSTableReader::Open(empty_path, &reader).ok());
    EXPECT_TRUE(reader->empty());
    EXPECT_EQ(reader->min_key(), "");
    EXPECT_EQ(reader->max_key(), "");
    LookupResult result;
    SSTableLookupStats stats;
    ASSERT_TRUE(reader->Get("anything", &result, nullptr, &stats).ok());
    EXPECT_EQ(result, LookupResult::kNotFound);
    EXPECT_EQ(stats.disk_block_reads, 0u);
    auto it = reader->NewIterator();
    EXPECT_FALSE(it.Valid());
    it.SeekToFirst();
    EXPECT_FALSE(it.Valid());
    it.Seek("x");
    EXPECT_FALSE(it.Valid());
    it.Next();
    EXPECT_TRUE(it.status().ok());
}

struct DiskBlock {
    std::string first_key;
    std::size_t offset;
    std::size_t size;
    std::size_t index_position;
};
struct Layout {
    std::size_t index_offset;
    std::size_t index_size;
    std::size_t bloom_offset;
    std::size_t bloom_size;
    std::vector<DiskBlock> blocks;
};
Layout InspectLayout(const std::string& bytes) {
    const auto footer = bytes.size() - kSSTableFooterSize;
    Layout layout{static_cast<std::size_t>(ReadLE(bytes, footer, 8)),
                  static_cast<std::size_t>(ReadLE(bytes, footer + 8, 8)),
                  static_cast<std::size_t>(ReadLE(bytes, footer + 16, 8)),
                  static_cast<std::size_t>(ReadLE(bytes, footer + 24, 8)), {}};
    const auto count = ReadLE(bytes, layout.index_offset, 4);
    std::size_t pos = layout.index_offset + 4;
    for (std::uint64_t i = 0; i < count; ++i) {
        const auto index_position = pos;
        const auto key_length = static_cast<std::size_t>(ReadLE(bytes, pos, 4));
        pos += 4;
        auto first_key = bytes.substr(pos, key_length);
        pos += key_length;
        layout.blocks.push_back({std::move(first_key), static_cast<std::size_t>(ReadLE(bytes, pos, 8)),
                                 static_cast<std::size_t>(ReadLE(bytes, pos + 8, 4)), index_position});
        pos += 12;
    }
    return layout;
}
void ResealIndex(std::string& bytes, const Layout& layout) {
    SetLE(bytes, layout.index_offset + layout.index_size - 4,
          Crc32(bytes.data() + layout.index_offset, layout.index_size - 4), 4);
}

TEST_F(StorageTest, SSTableFooterIndexBloomBoundsAndChecksumsRejectCorruption) {
    const auto path = root / "corrupt.sst";
    Options options;
    options.data_block_size_bytes = 64;
    BuildTable(path, TableRecords(40), options);
    const auto original = ReadBytes(path);
    const auto layout = InspectLayout(original);
    ASSERT_GT(layout.blocks.size(), 2u);
    const auto footer = original.size() - kSSTableFooterSize;
    // Numeric magic is explicitly little-endian, independently of its mnemonic.
    EXPECT_EQ(original.substr(footer + 32), "10TSSVKM");
    EXPECT_EQ(ReadLE(original, footer + 32, 8), kSSTableMagic);
    EXPECT_EQ(layout.bloom_offset, layout.index_offset + layout.index_size);
    EXPECT_EQ(layout.bloom_offset + layout.bloom_size, footer);
    std::unique_ptr<SSTableReader> reader;
    EXPECT_TRUE(SSTableReader::Open(path, nullptr).is_invalid_argument());
    EXPECT_TRUE(SSTableReader::Open(root / "missing.sst", &reader).is_not_found());
    for (unsigned scenario = 0; scenario < 17; ++scenario) {
        SCOPED_TRACE(scenario);
        auto bytes = original;
        bool reseal = false;
        const auto first_offset_field = layout.blocks[0].index_position + 4 + layout.blocks[0].first_key.size();
        switch (scenario) {
        case 0: bytes[footer + 32] ^= 1; break;
        case 1: bytes.resize(39); break;
        case 2: bytes[layout.index_offset + 5] ^= 1; break;
        case 3: SetLE(bytes, footer, std::numeric_limits<std::uint64_t>::max(), 8); break;
        case 4: SetLE(bytes, footer + 8, std::numeric_limits<std::uint64_t>::max(), 8); break;
        case 5: SetLE(bytes, footer + 16, std::numeric_limits<std::uint64_t>::max(), 8); break;
        case 6: SetLE(bytes, footer + 24, std::numeric_limits<std::uint64_t>::max(), 8); break;
        case 7: SetLE(bytes, footer + 16, layout.index_offset, 8); break;
        case 8: SetLE(bytes, layout.index_offset, 0xFFFFFFFFu, 4); reseal = true; break;
        case 9: SetLE(bytes, first_offset_field, 1, 8); reseal = true; break;
        case 10: SetLE(bytes, first_offset_field + 8, 0xFFFFFFFFu, 4); reseal = true; break;
        case 11: SetLE(bytes, first_offset_field + 8, 0, 4); reseal = true; break;
        case 12:
            bytes.replace(layout.blocks[1].index_position + 4, layout.blocks[1].first_key.size(),
                          layout.blocks[0].first_key);
            reseal = true;
            break;
        case 13: SetLE(bytes, layout.blocks[0].index_position, 0xFFFFFFFFu, 4); reseal = true; break;
        case 14: bytes[layout.bloom_offset + 4] = 0; break;
        case 15: SetLE(bytes, layout.bloom_offset, 0, 4); break;
        case 16: bytes[layout.blocks.back().offset + 9] ^= 1; break;
        }
        if (reseal) { ResealIndex(bytes, layout); }
        WriteBytes(path, bytes);
        const auto status = SSTableReader::Open(path, &reader);
        EXPECT_TRUE(status.is_corruption()) << status.ToString();
        EXPECT_EQ(reader, nullptr);
    }
}

TEST_F(StorageTest, SSTableDataChecksumAndEntryValidationReachGetAndIterator) {
    const auto path = root / "data.sst";
    Options options;
    options.data_block_size_bytes = 256;
    BuildTable(path, TableRecords(40), options);
    const auto original = ReadBytes(path);
    const auto layout = InspectLayout(original);
    ASSERT_GT(layout.blocks.size(), 2u);
    for (unsigned scenario = 0; scenario < 4; ++scenario) {
        SCOPED_TRACE(scenario);
        auto bytes = original;
        switch (scenario) {
        case 0: bytes[9] ^= 1; break; // Raw data damage, CRC unchanged.
        case 1: bytes[0] = 3; break; // Invalid type despite a matching CRC.
        case 2: SetLE(bytes, 1, 0xFFFFFFFFu, 4); break;
        case 3: SetLE(bytes, 5, 1, 4); break; // First entry is a tombstone.
        }
        if (scenario != 0) {
            SetLE(bytes, layout.blocks[0].size - 4,
                  Crc32(bytes.data(), layout.blocks[0].size - 4), 4);
        }
        WriteBytes(path, bytes);
        std::unique_ptr<SSTableReader> reader;
        ASSERT_TRUE(SSTableReader::Open(path, &reader).ok());
        LookupResult result;
        SSTableLookupStats stats;
        EXPECT_TRUE(reader->Get(layout.blocks[0].first_key, &result, nullptr, &stats, false).is_corruption());
        EXPECT_EQ(stats.disk_block_reads, 1u);
        auto it = reader->NewIterator();
        it.SeekToFirst();
        EXPECT_FALSE(it.Valid());
        EXPECT_TRUE(it.status().is_corruption());
        it.Next();
        EXPECT_TRUE(it.status().is_corruption());
        it.Seek(layout.blocks[0].first_key);
        EXPECT_FALSE(it.Valid());
        EXPECT_TRUE(it.status().is_corruption());
    }
}

TEST_F(StorageTest, SSTableIteratorDetectsCorruptionWhenCrossingIntoNextBlock) {
    const auto path = root / "iterator-corrupt.sst";
    Options options;
    options.data_block_size_bytes = 256;
    const auto records = TableRecords(40);
    BuildTable(path, records, options);
    auto bytes = ReadBytes(path);
    const auto layout = InspectLayout(bytes);
    ASSERT_GT(layout.blocks.size(), 2u);
    bytes[layout.blocks[1].offset + 9] ^= 1;
    WriteBytes(path, bytes);
    std::unique_ptr<SSTableReader> reader;
    ASSERT_TRUE(SSTableReader::Open(path, &reader).ok());
    auto it = reader->NewIterator();
    it.SeekToFirst();
    std::size_t seen = 0;
    while (it.Valid()) { ++seen; it.Next(); }
    const auto next_first = std::lower_bound(records.begin(), records.end(), layout.blocks[1].first_key,
        [](const WalRecord& entry, const std::string& key) { return entry.key < key; });
    EXPECT_EQ(seen, static_cast<std::size_t>(next_first - records.begin()));
    EXPECT_TRUE(it.status().is_corruption());
    it.SeekToFirst();
    EXPECT_TRUE(it.Valid());
    EXPECT_TRUE(it.status().ok());
}

TEST_F(StorageTest, SSTableIteratorFullTraversalAndSeekAcrossBlockGaps) {
    const auto path = root / "seek.sst";
    std::vector<WalRecord> records;
    for (unsigned i = 1; i <= 9; ++i) {
        records.push_back({i % 2 == 0 ? RecordType::kDelete : RecordType::kPut, Key(i * 10),
                           i % 2 == 0 ? "" : "x"});
    }
    Options options;
    options.data_block_size_bytes = 57;
    BuildTable(path, records, options);
    const auto layout = InspectLayout(ReadBytes(path));
    ASSERT_GE(layout.blocks.size(), 3u);
    std::unique_ptr<SSTableReader> reader;
    ASSERT_TRUE(SSTableReader::Open(path, &reader).ok());
    auto it = reader->NewIterator();
    EXPECT_FALSE(it.Valid());
    EXPECT_TRUE(it.status().ok());
    it.SeekToFirst();
    for (const auto& record : records) {
        ASSERT_TRUE(it.Valid());
        EXPECT_EQ(it.key(), record.key);
        EXPECT_EQ(it.value(), record.value);
        EXPECT_EQ(it.is_tombstone(), record.type == RecordType::kDelete);
        it.Next();
    }
    EXPECT_FALSE(it.Valid());
    EXPECT_TRUE(it.status().ok());
    for (unsigned target = 0; target <= 100; ++target) {
        const auto key = Key(target);
        const auto expected = std::lower_bound(records.begin(), records.end(), key,
            [](const WalRecord& record, const std::string& value) { return record.key < value; });
        it.Seek(key);
        if (expected == records.end()) {
            EXPECT_FALSE(it.Valid());
        } else {
            ASSERT_TRUE(it.Valid()) << target;
            EXPECT_EQ(it.key(), expected->key) << target;
            EXPECT_EQ(it.value(), expected->value);
        }
        EXPECT_TRUE(it.status().ok());
    }
    // Every sparse-index boundary has a missing key strictly between blocks.
    for (std::size_t block = 1; block < layout.blocks.size(); ++block) {
        const auto expected = std::lower_bound(records.begin(), records.end(), layout.blocks[block].first_key,
            [](const WalRecord& record, const std::string& key) { return record.key < key; });
        ASSERT_NE(expected, records.begin());
        const auto gap = (expected - 1)->key + "~";
        ASSERT_LT(gap, expected->key);
        it.Seek(gap);
        ASSERT_TRUE(it.Valid());
        EXPECT_EQ(it.key(), expected->key);
    }
    auto moved = std::move(it);
    EXPECT_FALSE(it.Valid());
    moved.SeekToFirst();
    ASSERT_TRUE(moved.Valid());
    EXPECT_EQ(moved.key(), records.front().key);
}

TEST_F(StorageTest, SSTableEightThreadsShareReaderWithIndependentGetsAndIterators) {
    const auto path = root / "concurrent.sst";
    const auto records = TableRecords();
    Options options;
    options.data_block_size_bytes = 256;
    BuildTable(path, records, options);
    std::unique_ptr<SSTableReader> reader;
    ASSERT_TRUE(SSTableReader::Open(path, &reader).ok());
    std::atomic<unsigned> errors{0};
    std::atomic<bool> start{false};
    std::vector<std::thread> threads;
    for (unsigned worker = 0; worker < 8; ++worker) {
        threads.emplace_back([&, worker] {
            std::mt19937 random(worker + 173);
            while (!start.load(std::memory_order_acquire)) { std::this_thread::yield(); }
            for (unsigned i = 0; i < 500; ++i) {
                const auto& expected = records[random() % records.size()];
                LookupResult result;
                std::string value = "unchanged";
                SSTableLookupStats stats;
                const auto status = reader->Get(expected.key, &result, &value, &stats);
                const bool deleted = expected.type == RecordType::kDelete;
                if (!status.ok() || result != (deleted ? LookupResult::kDeleted : LookupResult::kFound)
                    || value != (deleted ? "unchanged" : expected.value) || stats.disk_block_reads != 1) {
                    ++errors;
                }
                if (i % 10 == 0) {
                    auto seek = reader->NewIterator();
                    seek.Seek(expected.key);
                    if (!seek.Valid() || seek.key() != expected.key || !seek.status().ok()) { ++errors; }
                }
            }
            auto it = reader->NewIterator();
            it.SeekToFirst();
            std::size_t pos = 0;
            while (it.Valid()) {
                if (pos >= records.size() || it.key() != records[pos].key
                    || it.value() != records[pos].value
                    || it.is_tombstone() != (records[pos].type == RecordType::kDelete)) {
                    ++errors;
                    break;
                }
                ++pos;
                it.Next();
            }
            if (pos != records.size() || !it.status().ok()) { ++errors; }
        });
    }
    start.store(true, std::memory_order_release);
    for (auto& thread : threads) { thread.join(); }
    EXPECT_EQ(errors.load(), 0u);
}

TEST_F(StorageTest, SSTableWithoutBloomAndBelowMinimumKeyReadCounts) {
    const auto path = root / "no-bloom.sst";
    Options options;
    options.enable_bloom_filter = false;
    BuildTable(path, {{RecordType::kPut, "middle", "value"}}, options);
    std::unique_ptr<SSTableReader> reader;
    ASSERT_TRUE(SSTableReader::Open(path, &reader).ok());
    LookupResult result;
    SSTableLookupStats stats;
    ASSERT_TRUE(reader->Get("a", &result, nullptr, &stats).ok());
    EXPECT_EQ(result, LookupResult::kNotFound);
    EXPECT_EQ(stats.disk_block_reads, 0u);
    ASSERT_TRUE(reader->Get("z", &result, nullptr, &stats).ok());
    EXPECT_EQ(result, LookupResult::kNotFound);
    EXPECT_EQ(stats.disk_block_reads, 1u);
    EXPECT_EQ(stats.bloom_false_positives, 0u);
    EXPECT_EQ(stats.bloom_rejects, 0u);
}

}  // namespace
}  // namespace minikv
