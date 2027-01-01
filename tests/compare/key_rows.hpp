#pragma once

#include "../typed_benchmark.hpp"
#include <array>

namespace key_rows {
using namespace typed_bench;
constexpr std::size_t baseSize = 52U; // encapsulation, eleven longs and sequence length
using Fields = std::array<std::int32_t, 8U>;

template<class Row>
Row makeRow(std::size_t i, std::size_t bytes) {
    static_assert(Row::KEY_COUNT > 0U && Row::KEY_COUNT <= 8U, "invalid key count");
    require(bytes >= baseSize && i < 131072U, "invalid key sample dimensions");
    // Multiplication by an odd number permutes the 17-bit row IDs. Distribute
    // the bits across components so even the 32-row sample varies every key.
    const auto value = (static_cast<std::uint32_t>(i) * 40503U) % 131072U;
    Fields fields{};
    for (std::size_t bit = 0U; bit < 17U; ++bit) {
        auto& field = fields.at(bit % Row::KEY_COUNT);
        field = field * 2 + static_cast<std::int32_t>((value >> bit) & 1U);
    }
    return Row{fields[0], fields[1], fields[2], fields[3], fields[4], fields[5], fields[6], fields[7],
               static_cast<std::int32_t>(i / groupSize), static_cast<std::int32_t>(i % groupSize),
               static_cast<std::int32_t>(i), Bytes(bytes - baseSize, static_cast<std::uint8_t>(i % 251U))};
}

} // namespace key_rows
