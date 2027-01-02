#ifndef DSS_TESTS_UMAA_SAMPLE_HPP
#define DSS_TESTS_UMAA_SAMPLE_HPP

#include "CDynamicInstance.h"
#include <stdexcept>

namespace uma_test {
using Instance = DSS::CDynamicInstance;
using Kind = DSS::FieldKind;
using Registry = DSS::CTypeRegistry;

inline std::shared_ptr<Instance> sample(const Registry& types, const std::string& name,
                                        unsigned key, unsigned value);

// Construct an independent dynamic value through setters, without decoding
// the generated static object's CDR. Only kinds used by this pinned corpus.
inline bool assign(const Registry& types, Instance& x, const DSS::MemberDescriptor& m, unsigned seed) {
    const auto& field = m.name;
    if ((m.is_optional || m.is_sequence()) && seed == 1U) { return true; }
    if (m.is_array() || (m.is_sequence() && m.kind == Kind::BYTE)) {
        const auto count = m.is_array() ? m.total_array_elements() : 1U;
        return m.kind == Kind::BYTE && x.set_uint8_vector(field,
            std::vector<std::uint8_t>(count, static_cast<std::uint8_t>(seed)));
    }
    if (m.kind == Kind::STRUCT || m.kind == Kind::UNION) {
        auto child = sample(types, m.non_basic_type_name, seed, seed);
        return m.is_sequence() ? x.set_instance_sequence(field, {child}) : x.set_nested_instance(field, child);
    }
    if (m.kind == Kind::FLOAT64) {
        const double number{static_cast<double>(seed)};
        return m.is_sequence() ? x.set_double_array(field, &number, 1U) : x.set_double(field, number);
    }
    if (m.kind == Kind::ENUM) {
        const auto* t = types.get_type(m.non_basic_type_name);
        if (!t || t->enumerators.empty()) { return false; }
        return x.set_int64(field, t->enumerators.at((seed - 1U) % t->enumerators.size()).value);
    }
    if (m.kind == Kind::STRING) { return x.set(field, std::string{seed == 1U ? "a" : "b"}); }
    if (m.kind == Kind::BOOLEAN) { return x.set_bool(field, seed % 2U != 0U); }
    if (m.kind == Kind::UINT64) { return x.set_uint64(field, seed); }
    return x.set_int64(field, seed);
}

inline std::shared_ptr<Instance> sample(const Registry& types, const std::string& name,
                                        unsigned key, unsigned value) {
    auto row = Instance::create(types, name);
    if (!row || !row->schema) { throw std::runtime_error("cannot create " + name); }
    const auto& fields = row->schema->resolved_members;
    if (row->schema->category == DSS::TypeDescriptor::Category::UNION) {
        if (fields.empty()) { throw std::runtime_error("empty union " + name); }
        const auto& arm = fields.at((value - 1U) % fields.size());
        if (!row->set("_d", arm.case_discriminators.at(0)) || !assign(types, *row, arm, value)) {
            throw std::runtime_error("cannot select " + name + "." + arm.name);
        }
    } else {
        for (const auto& m : fields) {
            if (!assign(types, *row, m, m.is_key ? key : value)) {
                throw std::runtime_error("cannot set " + name + "." + m.name);
            }
        }
    }
    return row;
}
}
#endif
