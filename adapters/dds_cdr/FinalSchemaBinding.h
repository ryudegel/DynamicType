#pragma once
#include "CTypeRegistry.h"
#include <dds/serialization/SlotFinalPlan.h>
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace DSS::cdr_binding {
// Projection of an externally validated standard FINAL type, in wire order.
// Not a parser, type model, or assertion that the legacy descriptor is FINAL.
struct NamedFinalMember {
    std::string name;
    dds::serialization::Member wire;
    bool is_key;
};
class FinalSchemaBinding {
public:
    // The caller must establish FINAL extensibility, standard member IDs,
    // bounds, allowed representations and type identity independently.
    // Legacy metadata alone cannot establish these. Snapshot owns the plan;
    // it does not retain registry pointers or instance data.
    static FinalSchemaBinding compile(const TypeDescriptor& legacy,
                                      const std::string& standard_name,
                                      const std::vector<NamedFinalMember>& standard,
                                      dds::serialization::Representations allowed) {
        using namespace dds::serialization;
        if (legacy.category != TypeDescriptor::Category::STRUCT || !legacy.base_type.empty() ||
            standard_name.empty() || legacy.fq_name != standard_name || legacy.members.size() != standard.size() ||
            (!legacy.resolved_members.empty() && legacy.resolved_members.size() != legacy.members.size()))
            throw std::invalid_argument("unsupported or mismatched DSS schema");
        std::unordered_map<std::string, size_t> by_name;
        for (size_t i=0; i<legacy.members.size(); ++i) {
            const auto& m=legacy.members[i];
            if (m.name.empty() || !by_name.emplace(m.name,i).second)
                throw std::invalid_argument("invalid DSS member name");
        }
        std::vector<Member> wire;
        std::vector<SlotDescriptor> layout(standard.size());
        std::unordered_set<size_t> used;
        for (const auto& s:standard) {
            const auto it=by_name.find(s.name);
            if (it==by_name.end() || !used.insert(it->second).second)
                throw std::invalid_argument("missing or duplicate standard member");
            const size_t i=it->second;
            if (!matches(legacy.members[i],s) ||
                (!legacy.resolved_members.empty() && !matches(legacy.resolved_members[i],s)))
                throw std::invalid_argument("unsupported or mismatched member");
            wire.push_back(s.wire);
            layout[i]={s.wire.id,s.wire.kind};
        }
        return FinalSchemaBinding(standard_name, SlotFinalPlan(FinalSchema(std::move(wire),allowed),std::move(layout)));
    }
    const std::string& type_name() const noexcept { return type_name_; }
    // Views passed to this plan must be bound to the same legacy member order.
    const dds::serialization::SlotFinalPlan& plan() const noexcept { return plan_; }
private:
    static bool matches(const MemberDescriptor& m,const NamedFinalMember& s) noexcept {
        using dds::serialization::Kind;
        if(m.name!=s.name || m.is_key!=s.is_key || m.is_optional || m.is_array() ||
           !m.non_basic_type_name.empty() || m.string_max_length < -1 || m.sequence_max_length < -1)
            return false;
        // @cond intentionally has no role in the standard serialization binding.
        const auto bound=[](int32_t n) { return n>0 ? static_cast<size_t>(n) : std::numeric_limits<size_t>::max(); };
        if(s.wire.kind==Kind::Octets)
            return m.kind==FieldKind::BYTE && m.is_sequence() && m.string_max_length==0 &&
                   bound(m.sequence_max_length)==s.wire.bound;
        if(m.is_sequence()) return false;
        if(s.wire.kind==Kind::String)
            return m.kind==FieldKind::STRING && bound(m.string_max_length)==s.wire.bound;
        return m.string_max_length==0 && s.wire.bound==0 &&
               ((s.wire.kind==Kind::U32 && m.kind==FieldKind::UINT32) ||
                (s.wire.kind==Kind::U64 && m.kind==FieldKind::UINT64));
    }
    FinalSchemaBinding(std::string name,dds::serialization::SlotFinalPlan plan)
        : type_name_(std::move(name)),plan_(std::move(plan)) {}
    std::string type_name_;
    dds::serialization::SlotFinalPlan plan_;
};
}
