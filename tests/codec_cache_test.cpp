#include "CDynamicInstance.h"
#include "CShmRobustMutex.h"
#include "CTypeRegistry.h"
#include "Sensor.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace {
using Registry = DSS::CTypeRegistry;
namespace fs = std::filesystem;
constexpr std::uintmax_t fingerprint{777U};

void require(bool ok, const char* what) {
    if (!ok) {
        throw std::runtime_error{what};
    }
}

struct Scratch final {
    fs::path dir{"dss_codec_" + std::to_string(DSS::CShmRobustMutex::current_pid())};
    Scratch() { require(fs::create_directory(dir), "create isolated cache directory"); }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    ~Scratch() noexcept {
        std::error_code ec;
        static_cast<void>(fs::remove_all(dir, ec));
    }
};

void test_registry(const fs::path& cache) {
    Registry source;
    require(source.load_idl_string(
        "struct Grid { @key long id; short matrix[2][3]; @cond string<16> label; };"),
        "parse grid");
    require(source.save_binary_cache(cache, 1U, fingerprint), "write cache");
    Registry loaded;
    std::size_t count{0U};
    require(loaded.load_binary_cache(cache, count, fingerprint, 1U), "read cache");
    require(count == 1U, "file count");
    const auto a = DSS::CDynamicInstance::create(loaded, "Grid");
    const auto b = DSS::CDynamicInstance::create(loaded, "Grid");
    require(a && b, "create instances");
    const std::int16_t matrix[2][3]{{-7, 4, 3}, {1, -2, 90}};
    require(a->set("matrix", matrix), "set matrix");
    require(a->set("label", std::string{"Hello"}), "set label");
    require(b->from_cdr_buffer(a->to_cdr_buffer()), "CDR round trip");
    const DSS::CDynamicInstance& view = *b;
    require(view["matrix"] == matrix, "row-major order");
    require(view["label"] == std::string{"Hello"}, "CDR string");
    const auto* const descriptor = loaded.get_type("Grid");
    count = 42U;
    require(!loaded.load_binary_cache(cache, count, fingerprint, 1U), "reject frozen reload");
    require((count == 42U) && (loaded.get_type("Grid") == descriptor), "keep borrowed type");
}

void test_truncation(const fs::path& cache, const fs::path& broken) {
    std::ifstream input{cache, std::ios::binary};
    const std::string bytes{std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
    require(!bytes.empty() && !input.bad(), "cache test input");
    Registry before;
    require(before.load_idl_string("struct Keep { long id; };"), "create original registry");
    const auto* const kept = before.get_type("Keep");
    require(kept != nullptr, "original type");
    for (std::size_t n{0U}; n < bytes.size(); ++n) {
        std::ofstream output{broken, std::ios::binary | std::ios::trunc};
        output.write(bytes.data(), static_cast<std::streamsize>(n));
        output.close();
        require(!output.fail(), "write truncated cache");
        std::size_t count{42U};
        require(!before.load_binary_cache(broken, count, fingerprint, 1U), "reject partial cache");
        require((count == 42U) && (before.get_type("Keep") == kept)
            && (before.all_types().size() == 1U), "preserve original registry and count");
    }
    std::cout << "PASS " << bytes.size() << " truncated caches\n";
}

void test_array_sizes() {
    Registry registry;
    require(registry.create_struct("Limits"), "create array schema");
    DSS::MemberDescriptor m;
    m.name = "matrix";
    m.kind = DSS::FieldKind::INT16;
    m.array_dimensions = {65536U, 65537U};
    require(!registry.add_member("Limits", m), "reject wrapped nonzero array length");
    m.array_dimensions = {0U, 2U};
    require(!registry.add_member("Limits", m), "reject zero extent");
    m.array_dimensions = {2U, 3U};
    require(registry.add_member("Limits", m), "accept valid dimensions");
    m.array_dimensions = {65536U, 65536U};
    require(!registry.update_member("Limits", "matrix", m), "reject overflow on update");
    require(registry.get_type("Limits")->members.at(0U).total_array_elements() == 6U,
        "preserve original array on invalid update");
    Registry parsed;
    require(!parsed.load_idl_string("struct Bad { short matrix[65536][65537]; };"),
        "reject oversized array in IDL");
    require(!DSS::CDynamicInstance::create(parsed, "Bad"), "refuse invalid instance");
    Registry combined;
    require(!combined.load_idl_string("typedef short Row[65536]; struct Bad { Row grid[65536]; };"),
        "reject overflow after typedef resolution");
}

void test_static_cdr() {
    std::vector<std::uint8_t> bytes;
    DSS::StaticCdr::write_string(bytes, "abc", 0U);
    bytes.back() = 1U;
    std::size_t offset{0U};
    std::string text;
    require(!DSS::StaticCdr::read_string(bytes.data(), bytes.size(), offset, text, 16U, 0U),
        "missing string terminator");
    bool rejected{false};
    try {
        static_cast<void>(DSS::StaticCdr::checked_length(std::size_t{1U} << 32U));
    } catch (const std::length_error&) {
        rejected = true;
    }
    require(rejected, "length does not fit in 32 bits");
}
} // namespace

int main() {
    const Scratch scratch;
    const auto cache = scratch.dir / "grid.bin";
    test_registry(cache);
    test_truncation(cache, scratch.dir / "broken.bin");
    test_array_sizes();
    test_static_cdr();
    return 0;
}
