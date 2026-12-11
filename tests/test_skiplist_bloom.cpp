#include "minikv/bloom_filter.hpp"
#include "minikv/crc32.hpp"
#include "minikv/options.hpp"
#include "minikv/skiplist.hpp"
#include "minikv/status.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace minikv {
namespace {

TEST(StatusTest, CodesPredicatesAndOwnedMessages) {
    std::string message = "detail";
    const std::array statuses{Status::OK(), Status::NotFound(message),
                              Status::Corruption(message), Status::IOError(message),
                              Status::InvalidArgument(message)};
    message = "changed";
    const std::array<std::string_view, 5> names{
        "OK", "NotFound", "Corruption", "IOError", "InvalidArgument"};
    for (std::size_t i = 0; i < statuses.size(); ++i) {
        const auto& status = statuses[i];
        EXPECT_EQ(status.code(), static_cast<StatusCode>(i));
        EXPECT_EQ(status.ok(), i == 0);
        EXPECT_EQ(status.is_not_found(), i == 1);
        EXPECT_EQ(status.is_corruption(), i == 2);
        EXPECT_EQ(status.is_io_error(), i == 3);
        EXPECT_EQ(status.is_invalid_argument(), i == 4);
        EXPECT_EQ(status.message(), i == 0 ? "" : "detail");
        EXPECT_EQ(status.ToString(), std::string(names[i]) + (i == 0 ? "" : ": detail"));
    }
    EXPECT_TRUE(Status{}.ok());
    EXPECT_EQ(Status::NotFound().ToString(), "NotFound");
    EXPECT_EQ(Status::Corruption().ToString(), "Corruption");
    EXPECT_EQ(Status::IOError().ToString(), "IOError");
    EXPECT_EQ(Status::InvalidArgument().ToString(), "InvalidArgument");
    EXPECT_EQ(Status::IOError(std::string_view("a\0b", 3)).message(), std::string("a\0b", 3));
}

TEST(OptionsTest, Defaults) {
    const Options options;
    EXPECT_EQ(options.memtable_size_bytes, 4u * 1024u * 1024u);
    EXPECT_EQ(options.data_block_size_bytes, 4u * 1024u);
    EXPECT_TRUE(options.enable_bloom_filter);
    EXPECT_EQ(options.bloom_bits_per_key, 10u);
    EXPECT_TRUE(options.sync_wal);
    EXPECT_EQ(options.l0_compaction_trigger, 4u);
    EXPECT_TRUE(options.enable_background_compaction);
    EXPECT_TRUE(options.create_if_missing);
}

// Independent bit-at-a-time reference verifies arbitrary binary input.
std::uint32_t ReferenceCrc(std::string_view data) {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (const char byte : data) {
        crc ^= static_cast<unsigned char>(byte);
        for (int i = 0; i < 8; ++i) {
            crc = (crc & 1u) != 0 ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

TEST(Crc32Test, StandardVectorsAndEmptyInput) {
    EXPECT_EQ(Crc32(""), 0u);
    EXPECT_EQ(Crc32(nullptr, 0), 0u);
    EXPECT_EQ(Crc32("123456789"), 0xCBF43926u);
    EXPECT_EQ(Crc32Extend(0xCBF43926u, nullptr, 0), 0xCBF43926u);
}

TEST(Crc32Test, BinaryInputAndEverySingleBitFlip) {
    std::string data;
    for (unsigned i = 0; i < 256; ++i) { data.push_back(static_cast<char>(i)); }
    const auto crc = Crc32(data);
    EXPECT_EQ(crc, ReferenceCrc(data));
    EXPECT_EQ(crc, 0x29058C73u);
    for (std::size_t i = 0; i < data.size(); ++i) {
        for (unsigned bit = 0; bit < 8; ++bit) {
            auto changed = data;
            changed[i] = static_cast<char>(static_cast<unsigned char>(changed[i]) ^ (1u << bit));
            EXPECT_NE(Crc32(changed), crc);
        }
    }
}

TEST(Crc32Test, IncrementalAtEverySplitAndByteByByte) {
    const std::string data("hello\0world\xFF\x80", 13);
    for (std::size_t split = 0; split <= data.size(); ++split) {
        const auto first = Crc32(data.data(), split);
        EXPECT_EQ(Crc32Extend(first, data.data() + split, data.size() - split), Crc32(data));
    }
    std::uint32_t crc = 0;
    for (const char byte : data) { crc = Crc32Extend(crc, &byte, 1); }
    EXPECT_EQ(crc, Crc32(data));
}

TEST(SkipListTest, EmptyAndIteratorBoundaries) {
    SkipList<int, std::string> list;
    EXPECT_TRUE(list.Empty());
    EXPECT_EQ(list.Size(), 0u);
    EXPECT_FALSE(list.Get(1).has_value());
    EXPECT_FALSE(list.Contains(1));
    EXPECT_FALSE(list.Remove(1));
    EXPECT_TRUE(list.RangeScan(0, 10).empty());
    auto it = list.NewIterator();
    EXPECT_FALSE(it.Valid());
    it.SeekToFirst();
    EXPECT_FALSE(it.Valid());
    it.Seek(0);
    EXPECT_FALSE(it.Valid());
    it.Next();
    EXPECT_FALSE(it.Valid());
    list.Clear();
    list.Clear();
}

TEST(SkipListTest, InsertOverwriteAndRemoveHeadTailMiddle) {
    SkipList<int, std::string> list(0);
    for (const int key : {30, 10, 50, 20, 40}) { list.Put(key, std::to_string(key)); }
    EXPECT_EQ(list.Size(), 5u);
    list.Put(30, "updated");
    EXPECT_EQ(list.Size(), 5u);
    EXPECT_EQ(list.Get(30), std::optional<std::string>("updated"));
    EXPECT_TRUE(list.Contains(30));
    for (const int key : {10, 50, 30, 20, 40}) {
        EXPECT_TRUE(list.Remove(key));
        EXPECT_FALSE(list.Contains(key));
        EXPECT_FALSE(list.Get(key).has_value());
        EXPECT_FALSE(list.Remove(key));
    }
    EXPECT_TRUE(list.Empty());
    list.Put(7, "reused");
    EXPECT_EQ(list.Get(7), std::optional<std::string>("reused"));
}

void ExpectMatchesMap(const SkipList<int, std::string>& list,
                      const std::map<int, std::string>& reference) {
    ASSERT_EQ(list.Size(), reference.size());
    EXPECT_EQ(list.Empty(), reference.empty());
    auto it = list.NewIterator();
    it.SeekToFirst();
    for (const auto& [key, value] : reference) {
        ASSERT_TRUE(it.Valid());
        EXPECT_EQ(it.key(), key);
        EXPECT_EQ(it.value(), value);
        EXPECT_EQ(list.Get(key), std::optional<std::string>(value));
        EXPECT_TRUE(list.Contains(key));
        it.Next();
    }
    EXPECT_FALSE(it.Valid());
}

TEST(SkipListTest, TenThousandShuffledWritesUpdatesAndDeletesMatchMap) {
    SkipList<int, std::string> list(42);
    std::map<int, std::string> reference;
    std::vector<int> keys(10000);
    std::iota(keys.begin(), keys.end(), 0);
    std::mt19937 random(12345);
    std::shuffle(keys.begin(), keys.end(), random);
    for (const int key : keys) {
        const auto value = "value-" + std::to_string(key);
        list.Put(key, value);
        reference[key] = value;
    }
    ExpectMatchesMap(list, reference);
    std::shuffle(keys.begin(), keys.end(), random);
    for (const int key : keys) {
        const auto value = "updated-" + std::to_string(key);
        list.Put(key, value);
        reference[key] = value;
    }
    ExpectMatchesMap(list, reference);
    for (std::size_t i = 0; i < keys.size(); i += 2) {
        const int key = keys[i];
        EXPECT_EQ(list.Remove(key), reference.erase(key) != 0);
        EXPECT_FALSE(list.Get(key).has_value());
        EXPECT_FALSE(list.Contains(key));
    }
    ExpectMatchesMap(list, reference);
    for (const int key : keys) { EXPECT_EQ(list.Remove(key), reference.erase(key) != 0); }
    ExpectMatchesMap(list, reference);
    // Repeatedly grow and shrink the upper levels after deleting all nodes.
    for (const int key : keys) { list.Put(key, "again"); }
    list.Clear();
    EXPECT_TRUE(list.Empty());
    list.Put(1, "one");
    EXPECT_EQ(list.Size(), 1u);
    EXPECT_EQ(list.Get(1), std::optional<std::string>("one"));
}

TEST(SkipListTest, MixedOperationsMatchMap) {
    SkipList<int, std::string> list(9876);
    std::map<int, std::string> reference;
    std::mt19937 random(7654);
    for (int step = 0; step < 20000; ++step) {
        const int key = static_cast<int>(random() % 500u);
        switch (random() % 4u) {
        case 0:
        case 1: {
            const auto value = std::to_string(step);
            list.Put(key, value);
            reference[key] = value;
            break;
        }
        case 2: EXPECT_EQ(list.Remove(key), reference.erase(key) != 0); break;
        case 3: {
            const auto found = reference.find(key);
            const auto expected = found == reference.end() ? std::nullopt
                                                          : std::optional<std::string>(found->second);
            EXPECT_EQ(list.Get(key), expected);
            break;
        }
        }
        if (step % 1000 == 0) { ExpectMatchesMap(list, reference); }
    }
    ExpectMatchesMap(list, reference);
}

TEST(SkipListTest, SeekAndClosedRangeScan) {
    SkipList<int, int> list;
    for (const int key : {10, 20, 30}) { list.Put(key, key * 2); }
    auto it = list.NewIterator();
    for (const auto [target, expected] : std::array<std::pair<int, int>, 4>{
             {{-10, 10}, {10, 10}, {15, 20}, {30, 30}}}) {
        it.Seek(target);
        ASSERT_TRUE(it.Valid());
        EXPECT_EQ(it.key(), expected);
        EXPECT_EQ(it.value(), expected * 2);
    }
    it.Next();
    EXPECT_FALSE(it.Valid());
    it.Seek(31);
    EXPECT_FALSE(it.Valid());
    it.SeekToFirst();
    ASSERT_TRUE(it.Valid());
    EXPECT_EQ(it.key(), 10);
    const std::vector<std::pair<int, int>> all{{10, 20}, {20, 40}, {30, 60}};
    EXPECT_EQ(list.RangeScan(10, 30), all);
    EXPECT_EQ(list.RangeScan(-100, 100), all);
    EXPECT_EQ(list.RangeScan(20, 20), (std::vector<std::pair<int, int>>{{20, 40}}));
    EXPECT_EQ(list.RangeScan(11, 29), (std::vector<std::pair<int, int>>{{20, 40}}));
    EXPECT_TRUE(list.RangeScan(11, 19).empty());
    EXPECT_TRUE(list.RangeScan(30, 10).empty());
    EXPECT_TRUE(list.RangeScan(31, 99).empty());
    EXPECT_TRUE(list.RangeScan(-100, 9).empty());
}

struct OrderedKey {
    explicit OrderedKey(int number) : value(number) {}
    int value;
    bool operator<(const OrderedKey& other) const { return value < other.value; }
};

TEST(SkipListTest, RequiresOnlyOrderingAndNoDefaultKeyConstructor) {
    static_assert(!std::is_copy_constructible_v<SkipList<int, int>>);
    static_assert(!std::is_move_constructible_v<SkipList<int, int>>);
    SkipList<OrderedKey, int> list;
    list.Put(OrderedKey(2), 4);
    list.Put(OrderedKey(1), 2);
    EXPECT_EQ(list.Get(OrderedKey(2)), 4);
    EXPECT_EQ(list.RangeScan(OrderedKey(1), OrderedKey(2)).size(), 2u);
    EXPECT_TRUE(list.Remove(OrderedKey(1)));
}

TEST(MemTableTest, TombstonesMissingDeletesAndResurrection) {
    MemTable table;
    EXPECT_TRUE(table.Empty());
    EXPECT_EQ(table.EntryCount(), 0u);
    EXPECT_EQ(table.ApproximateMemoryUsage(), 0u);
    std::string output = "unchanged";
    EXPECT_EQ(table.Get("absent", &output), LookupResult::kNotFound);
    EXPECT_EQ(output, "unchanged");
    table.Put("key", "value");
    EXPECT_EQ(table.Get("key", &output), LookupResult::kFound);
    EXPECT_EQ(output, "value");
    EXPECT_EQ(table.Get("key", nullptr), LookupResult::kFound);
    table.Delete("key");
    EXPECT_EQ(table.Get("key", &output), LookupResult::kDeleted);
    EXPECT_EQ(output, "value");
    EXPECT_EQ(table.EntryCount(), 1u);
    table.Delete("absent");
    EXPECT_EQ(table.Get("absent", &output), LookupResult::kDeleted);
    EXPECT_EQ(table.EntryCount(), 2u);
    table.Delete("absent");
    EXPECT_EQ(table.EntryCount(), 2u);
    table.Put("key", "new");
    EXPECT_EQ(table.Get("key", &output), LookupResult::kFound);
    EXPECT_EQ(output, "new");
    EXPECT_EQ(table.EntryCount(), 2u);
    EXPECT_FALSE(table.Empty());
}

TEST(MemTableTest, OrderedReadOnlyIteratorRetainsTombstonesAndBinaryData) {
    MemTable table;
    const std::string binary_key("b\0k", 3);
    const std::string binary_value("v\0x", 3);
    table.Put("z", "last");
    table.Put(binary_key, binary_value);
    table.Delete("a");
    table.Put("", "");
    auto it = table.NewIterator();
    static_assert(std::is_same_v<decltype(it.key()), const std::string&>);
    static_assert(std::is_same_v<decltype(it.value()), const MemValue&>);
    it.SeekToFirst();
    ASSERT_TRUE(it.Valid());
    EXPECT_EQ(it.key(), "");
    EXPECT_FALSE(it.value().is_tombstone);
    it.Next();
    ASSERT_TRUE(it.Valid());
    EXPECT_EQ(it.key(), "a");
    EXPECT_TRUE(it.value().is_tombstone);
    EXPECT_TRUE(it.value().value.empty());
    it.Next();
    ASSERT_TRUE(it.Valid());
    EXPECT_EQ(it.key(), binary_key);
    EXPECT_EQ(it.value().value, binary_value);
    it.Next();
    ASSERT_TRUE(it.Valid());
    EXPECT_EQ(it.key(), "z");
    it.Next();
    EXPECT_FALSE(it.Valid());
    it.Seek("a");
    ASSERT_TRUE(it.Valid());
    EXPECT_TRUE(it.value().is_tombstone);
    std::string output;
    EXPECT_EQ(table.Get(binary_key, &output), LookupResult::kFound);
    EXPECT_EQ(output, binary_value);
}

TEST(MemTableTest, MemoryTracksInsertOverwriteAndDelete) {
    MemTable table;
    std::size_t previous = 0;
    for (int i = 0; i < 100; ++i) {
        table.Put(std::to_string(i), std::string(50, 'x'));
        EXPECT_GT(table.ApproximateMemoryUsage(), previous);
        previous = table.ApproximateMemoryUsage();
    }
    table.Put("0", std::string(150, 'x'));
    EXPECT_EQ(table.ApproximateMemoryUsage(), previous + 100);
    table.Delete("0");
    EXPECT_EQ(table.ApproximateMemoryUsage(), previous - 50);
    previous = table.ApproximateMemoryUsage();
    table.Delete("missing");
    EXPECT_GT(table.ApproximateMemoryUsage(), previous);
    previous = table.ApproximateMemoryUsage();
    table.Delete("missing");
    EXPECT_EQ(table.ApproximateMemoryUsage(), previous);
}

std::vector<std::string> MakeKeys(std::string_view prefix, std::size_t count) {
    std::vector<std::string> keys;
    keys.reserve(count);
    for (std::size_t i = 0; i < count; ++i) { keys.push_back(std::string(prefix) + std::to_string(i)); }
    return keys;
}

TEST(BloomFilterTest, EmptyRoundTripAndRebuild) {
    BloomFilter filter;
    EXPECT_TRUE(filter.Empty());
    EXPECT_EQ(filter.BitCount(), 0u);
    EXPECT_EQ(filter.HashCount(), 0u);
    EXPECT_FALSE(filter.MayContain(""));
    EXPECT_FALSE(filter.MayContain("anything"));
    EXPECT_EQ(filter.Serialize(), std::string(5, '\0'));
    EXPECT_EQ(filter.ByteSize(), filter.Serialize().size());
    BloomFilter decoded;
    decoded.Build({"old"});
    ASSERT_TRUE(BloomFilter::Deserialize(filter.Serialize(), &decoded).ok());
    EXPECT_TRUE(decoded.Empty());
    EXPECT_FALSE(decoded.MayContain("old"));
    EXPECT_EQ(decoded.Serialize(), filter.Serialize());
    filter.Build({"one"});
    EXPECT_TRUE(filter.MayContain("one"));
    filter.Build({});
    EXPECT_TRUE(filter.Empty());
    EXPECT_EQ(filter.Serialize(), std::string(5, '\0'));
}

TEST(BloomFilterTest, TenThousandKeysNoFalseNegativesAndMeasuredFalsePositiveRate) {
    const auto keys = MakeKeys("present-", 10000);
    const auto absent = MakeKeys("absent-", 20000);
    BloomFilter filter(10);
    filter.Build(keys);
    EXPECT_EQ(filter.BitCount(), 100000u);
    EXPECT_EQ(filter.HashCount(), 7u);
    for (const auto& key : keys) { ASSERT_TRUE(filter.MayContain(key)) << key; }
    std::size_t false_positives = 0;
    for (const auto& key : absent) { if (filter.MayContain(key)) { ++false_positives; } }
    const double rate = static_cast<double>(false_positives) / static_cast<double>(absent.size());
    std::cout << "Bloom false positive rate: " << false_positives << "/" << absent.size()
              << " = " << rate * 100.0 << "%\n";
    EXPECT_LT(rate, 0.015);
    BloomFilter decoded;
    ASSERT_TRUE(BloomFilter::Deserialize(filter.Serialize(), &decoded).ok());
    EXPECT_EQ(decoded.BitCount(), filter.BitCount());
    EXPECT_EQ(decoded.HashCount(), filter.HashCount());
    EXPECT_EQ(decoded.ByteSize(), filter.ByteSize());
    EXPECT_EQ(decoded.Serialize(), filter.Serialize());
    for (const auto& key : keys) { EXPECT_EQ(decoded.MayContain(key), filter.MayContain(key)); }
    for (const auto& key : absent) { EXPECT_EQ(decoded.MayContain(key), filter.MayContain(key)); }
    // The bit count 100000 is 0x000186A0, serialized least-significant byte first.
    EXPECT_EQ(filter.Serialize().substr(0, 5), std::string("\xA0\x86\x01\x00\x07", 5));
}

TEST(BloomFilterTest, DeterminismBinaryKeysAndParameterBounds) {
    const std::vector<std::string> keys{"", std::string("a\0b", 3), std::string("\xFF\x80", 2), "x"};
    BloomFilter first;
    BloomFilter second;
    first.Build(keys);
    auto reversed = keys;
    std::reverse(reversed.begin(), reversed.end());
    reversed.push_back(keys.front());
    second.Build(reversed);
    EXPECT_EQ(first.BitCount(), 64u);
    EXPECT_EQ(first.Serialize(), second.Serialize());
    for (const auto& key : keys) { EXPECT_TRUE(first.MayContain(key)); }
    BloomFilter decoded;
    ASSERT_TRUE(BloomFilter::Deserialize(first.Serialize(), &decoded).ok());
    for (const auto& key : keys) { EXPECT_TRUE(decoded.MayContain(key)); }
    BloomFilter minimum(0);
    minimum.Build(keys);
    EXPECT_EQ(minimum.HashCount(), 1u);
    for (const auto& key : keys) { EXPECT_TRUE(minimum.MayContain(key)); }
    BloomFilter maximum(1000);
    maximum.Build({"x"});
    EXPECT_EQ(maximum.HashCount(), 30u);
    EXPECT_TRUE(maximum.MayContain("x"));
    BloomFilter overflow(std::numeric_limits<std::size_t>::max());
    EXPECT_THROW(overflow.Build({"x"}), std::length_error);
    EXPECT_TRUE(overflow.Empty());
}

TEST(BloomFilterTest, DeserializeRejectsCorruptionWithoutChangingOutput) {
    BloomFilter filter;
    filter.Build({"keep"});
    const auto before = filter.Serialize();
    const std::vector<std::string> malformed{
        "", std::string(1, '\0'), std::string(4, '\0'),
        std::string("\x08\x00\x00\x00\x01", 5), // missing payload
        std::string("\x08\x00\x00\x00\x00\xFF", 6), // zero hashes
        std::string("\x08\x00\x00\x00\x1F\xFF", 6), // too many hashes
        std::string("\x00\x00\x00\x00\x01", 5), // hashes on empty filter
        std::string(6, '\0'), // extra payload on empty filter
        std::string("\x08\x00\x00\x00\x01\x00\x00", 7), // extra payload
        std::string("\xFF\xFF\xFF\xFF\x01", 5), // huge truncated payload
    };
    for (const auto& data : malformed) {
        EXPECT_TRUE(BloomFilter::Deserialize(data, &filter).is_corruption());
        EXPECT_EQ(filter.Serialize(), before);
    }
    EXPECT_TRUE(BloomFilter::Deserialize(before, nullptr).is_invalid_argument());
    EXPECT_TRUE(BloomFilter::Deserialize("", nullptr).is_invalid_argument());
}

TEST(BloomFilterTest, DeserializeAcceptsUnalignedBitCountWithExactCeilingPayload) {
    BloomFilter filter;
    const std::string data("\x09\x00\x00\x00\x01\xFF\x01", 7);
    ASSERT_TRUE(BloomFilter::Deserialize(data, &filter).ok());
    EXPECT_EQ(filter.BitCount(), 9u);
    EXPECT_EQ(filter.HashCount(), 1u);
    EXPECT_EQ(filter.ByteSize(), data.size());
    EXPECT_EQ(filter.Serialize(), data);
    EXPECT_TRUE(filter.MayContain("any key"));
}

}  // namespace
}  // namespace minikv
