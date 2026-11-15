#pragma once

#include "ipc.hpp"
#include <span>

namespace ipc::test {
[[nodiscard]] std::uint64_t mix(std::uint64_t value) noexcept;
void put_le64(std::span<std::uint8_t> output,std::uint64_t value) noexcept;
[[nodiscard]] std::uint64_t get_le64(std::span<const std::uint8_t> input) noexcept;
[[nodiscard]] std::uint32_t pattern_length(std::uint64_t seed,std::uint64_t sequence,
                                         std::uint32_t maximum,bool variable) noexcept;
[[nodiscard]] std::uint32_t pattern_fill(std::span<std::uint8_t> output,std::uint64_t seed,
    std::uint64_t sequence,std::uint32_t maximum,bool variable,std::uint64_t timestamp=0) noexcept;
[[nodiscard]] std::uint64_t fnv1a(std::span<const std::uint8_t> input) noexcept;
[[nodiscard]] std::uint32_t histogram_index(std::uint64_t value) noexcept;
[[nodiscard]] std::uint64_t histogram_low(std::uint32_t index) noexcept;
[[nodiscard]] Status vectors() noexcept;
[[nodiscard]] int pattern_command(std::uint64_t seed,std::uint64_t sequence,
                                  std::uint32_t maximum,bool variable) noexcept;
[[nodiscard]] int corrupt_command(std::uint64_t seed,std::uint64_t iterations) noexcept;
} // namespace ipc::test
