#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace minikv {

std::uint32_t Crc32(const void* data, std::size_t len);
std::uint32_t Crc32(std::string_view data);
std::uint32_t Crc32Extend(std::uint32_t current_crc, const void* data, std::size_t len);

}  // namespace minikv
