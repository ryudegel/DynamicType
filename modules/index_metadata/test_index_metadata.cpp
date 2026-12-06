#include "IndexMetadata.h"
#include <iostream>
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)
using namespace DSS;
using namespace DSS::index_metadata;
template<class F> void rejects(F f) { bool caught=false; try { f(); } catch(const std::invalid_argument&) { caught=true; } CHECK(caught); }
int main() {
    TypeDescriptor t;
    t.fq_name="Demo::Report";
    for(size_t i=0;i<6;++i) {
        MemberDescriptor m; m.name="f"+std::to_string(i); m.kind=FieldKind::UINT32;
        m.is_key=i==0; m.is_cond=i>0;
        t.members.push_back(m);
        if(m.is_key) t.key_member_indices.push_back(i);
        if(m.is_cond) t.cond_member_indices.push_back(i);
    }
    const auto md=IndexMetadata::compile(t);
    CHECK(md.type_name()==t.fq_name && md.keys().size()==1 && md.keys()[0].slot==0);
    CHECK(md.conditions().size()==5 && md.conditions()[4].slot==5 && md.conditions()[4].name=="f5");
    auto bad=t; bad.cond_member_indices.pop_back(); rejects([&]{IndexMetadata::compile(bad);});
    bad=t; bad.cond_member_indices[0]=99; rejects([&]{IndexMetadata::compile(bad);});
    bad=t; bad.key_member_indices.clear(); rejects([&]{IndexMetadata::compile(bad);});
    bad=t; bad.members[1].name=bad.members[0].name; rejects([&]{IndexMetadata::compile(bad);});
    t.members[0].is_cond=true; t.cond_member_indices.insert(t.cond_member_indices.begin(),0);
    const auto both=IndexMetadata::compile(t); CHECK(both.keys().size()==1 && both.conditions().size()==6);
    CHECK(md.conditions().size()==5); // snapshot owns its metadata
    std::cout<<"PASS: index metadata independent of CDR, all cond fields preserved, stale caches rejected\n";
}
