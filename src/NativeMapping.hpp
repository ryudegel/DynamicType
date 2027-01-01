#ifndef DSS_NATIVE_MAPPING_HPP
#define DSS_NATIVE_MAPPING_HPP

#include <cstddef>
#include <cstdint>
#include <string>

namespace DSS::native {

// Process-local owner. The store holds its named domain mutex across open(),
// header validation and initialization. No Mapping object lives in the segment.
class Mapping final {
public:
    Mapping() noexcept = default;
    ~Mapping() noexcept;
    Mapping(const Mapping&) = delete;
    Mapping(Mapping&&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    Mapping& operator=(Mapping&&) = delete;

    void open(const std::string& name, std::size_t bytes);
    [[nodiscard]] std::uint8_t* data() const noexcept { return view_; }
    [[nodiscard]] std::size_t size() const noexcept { return length_; }
    [[nodiscard]] bool created() const noexcept { return created_; }

    // Domain teardown only. No other participant may still be using the name.
    [[nodiscard]] static bool remove(const std::string& name) noexcept;

private:
    std::uint8_t* view_{nullptr};
    std::size_t length_{0U};
    bool created_{false};
#if defined(_WIN32)
    void* section_{nullptr};
#endif
};

} // namespace DSS::native

#endif
