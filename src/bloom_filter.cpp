#include "minikv/bloom_filter.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace minikv {
namespace {

std::uint64_t Mix(std::uint64_t hash) {
    hash ^= hash >> 30;
    hash *= 0xbf58476d1ce4e5b9ULL;
    hash ^= hash >> 27;
    hash *= 0x94d049bb133111ebULL;
    return hash ^ (hash >> 31);
}

std::pair<std::uint64_t, std::uint64_t> Hash(std::string_view key) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const char byte : key) {
        hash ^= static_cast<unsigned char>(byte);
        hash *= 1099511628211ULL;
    }
    return {Mix(hash), Mix(hash ^ 0x9e3779b97f4a7c15ULL) | 1ULL};
}

}  // namespace

BloomFilter::BloomFilter(std::size_t bits_per_key)
    : bits_per_key_(std::max<std::size_t>(1, bits_per_key)) {}

void BloomFilter::Build(const std::vector<std::string>& keys) {
    if (keys.empty()) {
        bits_.clear();
        num_bits_ = 0;
        num_hashes_ = 0;
        return;
    }
    constexpr std::uint32_t kMaxBits = std::numeric_limits<std::uint32_t>::max() & ~7u;
    if (bits_per_key_ > kMaxBits / keys.size()) {
        throw std::length_error("Bloom filter exceeds the 32-bit bit count");
    }
    const std::size_t count = (std::max<std::size_t>(64, keys.size() * bits_per_key_) + 7) & ~std::size_t{7};
    std::vector<std::uint8_t> bits(count / 8, 0);
    const auto hashes = static_cast<std::uint8_t>(std::clamp(
        std::round(static_cast<double>(bits_per_key_) * 0.69314718056), 1.0, 30.0));
    for (const auto& key : keys) {
        const auto [h1, h2] = Hash(key);
        for (std::uint8_t i = 0; i < hashes; ++i) {
            const std::size_t pos = (h1 + static_cast<std::uint64_t>(i) * h2) % count;
            bits[pos / 8] |= static_cast<std::uint8_t>(1u << (pos % 8));
        }
    }
    bits_ = std::move(bits);
    num_bits_ = static_cast<std::uint32_t>(count);
    num_hashes_ = hashes;
}

bool BloomFilter::MayContain(std::string_view key) const {
    if (Empty()) { return false; }
    const auto [h1, h2] = Hash(key);
    for (std::uint8_t i = 0; i < num_hashes_; ++i) {
        const std::size_t pos = (h1 + static_cast<std::uint64_t>(i) * h2) % num_bits_;
        if ((bits_[pos / 8] & (1u << (pos % 8))) == 0) { return false; }
    }
    return true;
}

std::size_t BloomFilter::BitCount() const { return num_bits_; }
std::uint8_t BloomFilter::HashCount() const { return num_hashes_; }
std::size_t BloomFilter::ByteSize() const { return 5 + bits_.size(); }
bool BloomFilter::Empty() const { return num_bits_ == 0; }

std::string BloomFilter::Serialize() const {
    std::string result;
    result.reserve(ByteSize());
    for (unsigned shift = 0; shift < 32; shift += 8) {
        result.push_back(static_cast<char>((num_bits_ >> shift) & 0xFFu));
    }
    result.push_back(static_cast<char>(num_hashes_));
    for (const auto byte : bits_) { result.push_back(static_cast<char>(byte)); }
    return result;
}

Status BloomFilter::Deserialize(std::string_view data, BloomFilter* out) {
    if (out == nullptr) { return Status::InvalidArgument("Null Bloom filter output"); }
    if (data.size() < 5) { return Status::Corruption("Truncated Bloom filter header"); }
    std::uint32_t count = 0;
    for (unsigned i = 0; i < 4; ++i) {
        count |= static_cast<std::uint32_t>(static_cast<unsigned char>(data[i])) << (i * 8);
    }
    const auto hashes = static_cast<std::uint8_t>(static_cast<unsigned char>(data[4]));
    const std::size_t payload_size = count / 8 + (count % 8 != 0 ? 1u : 0u);
    if (data.size() - 5 != payload_size) {
        return Status::Corruption("Bloom filter payload length mismatch");
    }
    if ((count == 0 && hashes != 0) || (count != 0 && (hashes == 0 || hashes > 30))) {
        return Status::Corruption("Invalid Bloom filter hash count");
    }
    BloomFilter decoded(out->bits_per_key_);
    decoded.num_bits_ = count;
    decoded.num_hashes_ = hashes;
    decoded.bits_.reserve(payload_size);
    for (std::size_t i = 5; i < data.size(); ++i) {
        decoded.bits_.push_back(static_cast<std::uint8_t>(static_cast<unsigned char>(data[i])));
    }
    *out = std::move(decoded);
    return Status::OK();
}

}  // namespace minikv
