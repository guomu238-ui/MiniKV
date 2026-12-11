#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "minikv/status.hpp"

namespace minikv {

class BloomFilter {
public:
    explicit BloomFilter(std::size_t bits_per_key = 10);
    void Build(const std::vector<std::string>& keys);
    bool MayContain(std::string_view key) const;
    std::size_t BitCount() const;
    std::uint8_t HashCount() const;
    // Includes the five-byte serialization header.
    std::size_t ByteSize() const;
    bool Empty() const;
    std::string Serialize() const;
    static Status Deserialize(std::string_view data, BloomFilter* out);

private:
    std::size_t bits_per_key_;
    std::uint32_t num_bits_ = 0;
    std::uint8_t num_hashes_ = 0;
    std::vector<std::uint8_t> bits_;
};

}  // namespace minikv
