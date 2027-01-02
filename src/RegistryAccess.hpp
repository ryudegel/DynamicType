#ifndef DSS_REGISTRY_ACCESS_HPP
#define DSS_REGISTRY_ACCESS_HPP

#include <cstdint>
#include <string>

namespace DSS {
class CTypeRegistry;

namespace detail {
// Internal store bridge. A mismatch must leave editable schemas editable.
struct RegistryAccess final {
    static bool match_and_freeze(const CTypeRegistry& types, const std::string& name,
                                 std::uint64_t expected);
};
} // namespace detail
} // namespace DSS

#endif // DSS_REGISTRY_ACCESS_HPP
