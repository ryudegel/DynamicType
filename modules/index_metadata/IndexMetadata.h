#pragma once
#include "CTypeRegistry.h"
#include <stdexcept>
#include <unordered_set>

namespace DSS::index_metadata {
// DSS-local query/index metadata. No dependency on CDR, XTypes or storage.
// A snapshot is valid for the descriptor layout from which it was compiled.
struct IndexField {
    size_t slot;
    std::string name;
};
class IndexMetadata {
public:
    static IndexMetadata compile(const TypeDescriptor& type) {
        if (type.category != TypeDescriptor::Category::STRUCT || type.fq_name.empty())
            throw std::invalid_argument("invalid index schema");
        IndexMetadata out;
        out.type_name_ = type.fq_name;
        std::unordered_set<std::string> names;
        std::vector<size_t> keys, conditions;
        for (size_t i = 0; i < type.members.size(); ++i) {
            const auto& m = type.members[i];
            if (m.name.empty() || !names.insert(m.name).second)
                throw std::invalid_argument("invalid member name");
            if (m.is_key) { keys.push_back(i); out.keys_.push_back({i, m.name}); }
            if (m.is_cond) { conditions.push_back(i); out.conditions_.push_back({i, m.name}); }
        }
        // Reject stale caches rather than silently dropping or reordering fields.
        if (keys != type.key_member_indices || conditions != type.cond_member_indices)
            throw std::invalid_argument("inconsistent index metadata");
        return out;
    }
    const std::string& type_name() const noexcept { return type_name_; }
    const std::vector<IndexField>& keys() const noexcept { return keys_; }
    const std::vector<IndexField>& conditions() const noexcept { return conditions_; }
private:
    std::string type_name_;
    std::vector<IndexField> keys_, conditions_;
};
}
