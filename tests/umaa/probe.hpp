#ifndef DSS_TESTS_UMAA_PROBE_HPP
#define DSS_TESTS_UMAA_PROBE_HPP

#include "CShmRobustMutex.h"
#include "sample.hpp"
#include <iostream>
#include <sstream>
#include <stdexcept>

using Store = DSS::DssDomainShmStore;
using Instance = DSS::CDynamicInstance;
using Category = DSS::TypeDescriptor::Category;

inline void require(bool ok, const char* step) {
    if (!ok) { throw std::runtime_error(step); }
}

template<class T> struct Populate;
template<class T> void fill(T& x, unsigned seed);
template<class T> void fill(std::optional<T>& x, unsigned seed);
template<class T> void fill(std::vector<T>& x, unsigned seed);
template<class T, std::size_t N> void fill(std::array<T, N>& x, unsigned seed);

template<class T> void fill(T& x, unsigned seed) {
    if constexpr (std::is_same_v<T, std::string>) {
        x = (seed == 1U) ? "a" : "b";
    } else if constexpr (std::is_same_v<T, bool>) {
        x = (seed % 2U) != 0U;
    } else if constexpr (std::is_arithmetic_v<T>) {
        x = static_cast<T>(seed);
    } else {
        Populate<T>::set(x, seed, seed);
    }
}
template<class T> void fill(std::optional<T>& x, unsigned seed) {
    if (seed == 1U) { x.reset(); }
    else { fill(x.emplace(), seed); }
}
template<class T> void fill(std::vector<T>& x, unsigned seed) {
    x.clear();
    if (seed != 1U) {
        T element{};
        fill(element, seed);
        x.push_back(std::move(element));
    }
}
template<class T, std::size_t N> void fill(std::array<T, N>& x, unsigned seed) {
    for (auto& element : x) { fill(element, seed); }
}

struct Suite {
    const DSS::CTypeRegistry& types;
    Store& db;
};

inline void descriptor(const Suite& suite, const std::string& name, Category category,
                       const std::string& fields, unsigned labels, std::size_t keys) {
    const auto* t = suite.types.get_type(name);
    require(t && t->category == category, "descriptor");
    require(t->key_member_indices.size() == keys && t->cond_member_indices.empty(), "indexes");
    if (category == Category::ENUM) {
        require(t->enumerators.size() == labels, "enumerators");
    }
    std::istringstream expected(fields);
    std::string field;
    for (const auto& m : t->resolved_members) {
        require(m.kind != DSS::FieldKind::UNKNOWN && (expected >> field) &&
                field.substr(1U) == m.name && (field.front() == 'k') == m.is_key &&
                (field.front() == 'o') == m.is_optional, "member metadata");
    }
    require(!(expected >> field), "missing field");
}

template<class T>
auto roundtrip(const DSS::CTypeRegistry& types, const T& input, unsigned id, unsigned seed) {
    const auto bytes = input.to_cdr_buffer();
    require(!bytes.empty() && input.calculate_cdr_size() == bytes.size(), "static size");
    auto dynamic = uma_test::sample(types, T::dss_type_name(), id, seed);
    require(dynamic->to_cdr_buffer(profile) == bytes, "independent dynamic sample");
    auto decoded_dynamic = Instance::create(types, T::dss_type_name());
    require(decoded_dynamic && decoded_dynamic->from_cdr_buffer(bytes, profile), "dynamic decode");
    const auto encoded = decoded_dynamic->to_cdr_buffer(profile);
    require(encoded == bytes && dynamic->calculate_cdr_size(profile) == encoded.size(), "dynamic encode");
    const auto key = input.extract_composite_key_bytes();
    require(key.empty() == (T::KEY_COUNT == 0U) && dynamic->extract_composite_key_bytes() == key, "key");
    T decoded{};
    require(decoded.from_cdr_buffer(encoded) && decoded.to_cdr_buffer() == bytes, "static decode");
    return dynamic;
}

template<class T>
void run(Suite& suite, const char* name, Category category, const char* kind,
         const char* fields, unsigned labels) {
    static_assert(T::XCDR1_OPTIONAL == (profile == DSS::CdrProfile::Xcdr1Final));
    static_assert(T::COND_COUNT == 0U);
    const std::string topic{T::dss_type_name()};
    std::size_t before{};
    std::size_t after{};
    std::string result{"PASS"};
    try {
        descriptor(suite, name, category, fields, labels, T::KEY_COUNT);
        T a{}, b{}, out{};
        Populate<T>::set(a, 1U, 1U);
        Populate<T>::set(b, 1U, 2U);
        const auto first = a.to_cdr_buffer();
        const auto update = b.to_cdr_buffer();
        before = first.size();
        after = update.size();
        require(first != update && a.extract_composite_key_bytes() == b.extract_composite_key_bytes(),
                "distinct values with same key");
        const auto x = roundtrip(suite.types, a, 1U, 1U);
        const auto y = roundtrip(suite.types, b, 1U, 2U);
        for (unsigned i{3U}; i <= labels; ++i) {
            T sample{};
            Populate<T>::set(sample, 1U, i);
            roundtrip(suite.types, sample, 1U, i);
        }

        auto& db = suite.db;
        require(db.register_topic_type(topic, T::dss_type_name()), "register");
        require(db.upsert_static(topic, a) == first && db.count(topic) == 1U, "static insert");
        const auto found = db.find_by_key(topic, *y);
        require(found && found->to_cdr_buffer(profile) == first, "dynamic lookup");
        require(db.upsert(topic, *y) == update && db.count(topic) == 1U, "dynamic update");
        require(db.find_by_key_static(topic, a, out) && out.to_cdr_buffer() == update, "static lookup");
        const auto all = db.get_all(topic, T::dss_type_name());
        require(all.size() == 1U && all.front() && all.front()->to_cdr_buffer(profile) == update, "enumerate");
        std::vector<T> rows;
        require(db.get_all_static(topic, rows) == 1U && rows.front().to_cdr_buffer() == update,
                "static enumeration");
        const std::vector<std::uint8_t> token{1U};
        require(db.find_by_cond_static(topic, 0U, token, rows) == 0U && rows.empty() &&
                db.find_by_cond_slot(topic, T::dss_type_name(), 0U, token).empty(),
                "unexpected condition slot");
        if constexpr (T::KEY_COUNT != 0U) {
            T other{};
            Populate<T>::set(other, 2U, 2U);
            const auto z = roundtrip(suite.types, other, 2U, 2U);
            require(db.upsert(topic, *z) == other.to_cdr_buffer() && db.count(topic) == 2U, "second key");
            require(db.erase_by_key_static(topic, other) && db.count(topic) == 1U &&
                    db.find_by_key_static(topic, a, out) && out.to_cdr_buffer() == update, "key isolation");
        } else {
            require(!db.upsert_raw(topic, token, {}, 0U, first) && db.count(topic) == 1U,
                    "nonempty raw key for keyless type");
        }
        require(db.erase_by_key_static(topic, a) && db.count(topic) == 0U &&
                !db.find_by_key(topic, *y), "static erase");
        require(db.upsert(topic, *x) == first && db.count(topic) == 1U &&
                db.find_by_key_static(topic, b, out) && out.to_cdr_buffer() == first, "dynamic insert");
        require(db.upsert_static(topic, b) == update && db.count(topic) == 1U &&
                db.find_by_key(topic, *x, *found) && found->to_cdr_buffer(profile) == update, "static update");
        require(db.erase_by_key(topic, *x) && db.count(topic) == 0U &&
                !db.find_by_key_static(topic, b, out), "dynamic erase");
    } catch (const std::exception& error) {
        std::cerr << name << " - " << error.what() << '\n';
        result = "FAIL";
    }
    std::cout << name << ',' << kind << ',' << (topic == name ? "direct" : "field") << ','
              << T::KEY_COUNT << ',' << labels << ',' << before << ',' << after << ',' << result << '\n';
}

void cases(Suite& suite);

struct Segment {
    const int id{610000000 + static_cast<int>(DSS::CShmRobustMutex::current_pid() % 1000000U)};
    ~Segment() noexcept { static_cast<void>(Store::remove_segment(id, profile)); }
};

int main(int argc, char** argv) try {
    if (argc != 2) { return 2; }
    DSS::CTypeRegistry types{argv[1], false};
    require(types.load() == 595U && types.all_types().size() == 1094U, "registry");
    Segment segment{};
    Store db{segment.id, 16U * 1024U * 1024U, types, profile};
    Suite suite{types, db};
    cases(suite);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
#endif
