#include "minikv/crc32.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace minikv {
namespace {

constexpr auto MakeTable() {
    std::array<std::uint32_t, 256> table{};
    for (std::size_t i = 0; i < table.size(); ++i) {
        auto crc = static_cast<std::uint32_t>(i);
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1u) != 0 ? 0xEDB88320u : 0u);
        }
        table[i] = crc;
    }
    return table;
}

constexpr auto kTable = MakeTable();

}  // namespace

std::uint32_t Crc32Extend(std::uint32_t current_crc, const void* data, std::size_t len) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    auto crc = current_crc ^ 0xFFFFFFFFu;
    for (std::size_t i = 0; i < len; ++i) {
        crc = kTable[(crc ^ bytes[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

std::uint32_t Crc32(const void* data, std::size_t len) { return Crc32Extend(0, data, len); }
std::uint32_t Crc32(std::string_view data) { return Crc32(data.data(), data.size()); }

}  // namespace minikv
