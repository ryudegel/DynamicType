#include "FinalSchemaBinding.h"
#include <array>
#include <iostream>
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)
using namespace DSS;
using namespace DSS::cdr_binding;
using namespace dds::serialization;
using namespace dds::cdr;
template<class F> void rejects(F f) {bool caught=false;try{f();}catch(const std::invalid_argument&){caught=true;}CHECK(caught);}
struct Sample {uint32_t id=0;uint64_t time=0;std::string text;Octets payload;};
int main(){
    TypeDescriptor t;t.fq_name="Demo::Report";
    auto add=[&](std::string name,FieldKind kind,bool key,bool cond,int32_t sb,int32_t seq){
        MemberDescriptor m;m.name=std::move(name);m.kind=kind;m.is_key=key;m.is_cond=cond;
        m.string_max_length=sb;m.sequence_max_length=seq;t.members.push_back(m);
    };
    add("payload",FieldKind::BYTE,false,false,0,16*1024*1024);
    add("text",FieldKind::STRING,false,true,64,0);
    add("time",FieldKind::UINT64,false,false,0,0);
    add("id",FieldKind::UINT32,true,false,0,0);
    t.resolved_members=t.members;t.key_member_indices={3};t.cond_member_indices={1};
    const std::vector<NamedFinalMember> standard{{"id",{7,Kind::U32,0},true},{"time",{42,Kind::U64,0},false},
        {"text",{101,Kind::String,64},false},{"payload",{200,Kind::Octets,16u*1024u*1024u},false}};
    const auto p=FinalSchemaBinding::compile(t,t.fq_name,standard,{});
    auto no_cond=t;no_cond.members[1].is_cond=false;no_cond.resolved_members[1].is_cond=false;no_cond.cond_member_indices.clear();
    const auto q=FinalSchemaBinding::compile(no_cond,t.fq_name,standard,{});
    const SlotFinalPlan direct{FinalSchema({standard[0].wire,standard[1].wire,standard[2].wire,standard[3].wire}),
        {{7,Kind::U32},{42,Kind::U64},{101,Kind::String},{200,Kind::Octets}}};
    for(auto v:{CdrVersion::XCDR1,CdrVersion::XCDR2}) for(auto e:{Endianness::LITTLE,Endianness::BIG}){
        Options o;o.version=v;o.endian=e;
        for(size_t n:{size_t(0),size_t(65536),size_t(10485760)}){
            const Sample s{42,0x0102030405060708ull,u8"한글 English",Octets(n,0x5a)};
            const std::array<ReadField,4> slots{&s.payload,&s.text,&s.time,&s.id}, ordered{&s.id,&s.time,&s.text,&s.payload};
            Octets a,b,c;size_t size=0;
            CHECK(p.plan().serialize(slots.data(),slots.size(),o,a));CHECK(q.plan().serialize(slots.data(),slots.size(),o,b));
            CHECK(direct.serialize(ordered.data(),ordered.size(),o,c));CHECK(a==b&&b==c);
            CHECK(p.plan().serialized_size(slots.data(),slots.size(),o,size)&&size==a.size());
            Sample out;
            const auto bind=[](Sample& x){return std::array<WriteField,4>{&x.payload,&x.text,&x.time,&x.id};};
            CHECK(p.plan().deserialize(out,o,Trust::Untrusted,a.data(),a.size(),[]{return Sample{};},bind));
            CHECK(out.id==s.id&&out.time==s.time&&out.text==s.text&&out.payload==s.payload);
            CHECK(!p.plan().deserialize(out,o,Trust::Untrusted,a.data(),a.size()-1,[]{return Sample{};},bind));
            CHECK(out.id==s.id&&out.time==s.time&&out.text==s.text&&out.payload==s.payload);
            std::cout<<"PASS cond-invariant version="<<int(v)<<" endian="<<int(e)<<" payload="<<n<<'\n';
        }
    }
    auto bad=t;bad.members[1].is_optional=true;rejects([&]{FinalSchemaBinding::compile(bad,t.fq_name,standard,{});});
    bad=t;bad.resolved_members[1].kind=FieldKind::UINT32;rejects([&]{FinalSchemaBinding::compile(bad,t.fq_name,standard,{});});
    bad=t;bad.members[0].array_dimensions={65536,65536};rejects([&]{FinalSchemaBinding::compile(bad,t.fq_name,standard,{});});
    bad=t;bad.members[3].is_key=false;rejects([&]{FinalSchemaBinding::compile(bad,t.fq_name,standard,{});});
    auto x=standard;x[0].name="missing";rejects([&]{FinalSchemaBinding::compile(t,t.fq_name,x,{});});
    x=standard;x[1].wire.id=x[0].wire.id;rejects([&]{FinalSchemaBinding::compile(t,t.fq_name,x,{});});
    x=standard;x[2].wire.bound=63;rejects([&]{FinalSchemaBinding::compile(t,t.fq_name,x,{});});
    rejects([&]{FinalSchemaBinding::compile(t,"Other",standard,{});});
    rejects([&]{FinalSchemaBinding::compile(t,t.fq_name,standard,{false,false});});
    x=standard;x[1].name=x[0].name;rejects([&]{FinalSchemaBinding::compile(t,t.fq_name,x,{});});
    bad=t;bad.base_type="Base";rejects([&]{FinalSchemaBinding::compile(bad,t.fq_name,standard,{});});
    bad=t;bad.members[0].sequence_max_length=-1;bad.resolved_members[0].sequence_max_length=-1;
    x=standard;x[3].wire.bound=std::numeric_limits<size_t>::max();
    const auto unbounded=FinalSchemaBinding::compile(bad,t.fq_name,x,{true,false});
    const Sample s{42,1,"ok",Octets(4,0x5a)};
    const std::array<ReadField,4> slots{&s.payload,&s.text,&s.time,&s.id};
    Options o;Octets bytes;CHECK(unbounded.plan().serialize(slots.data(),slots.size(),o,bytes));
    o.version=CdrVersion::XCDR2;const auto keep=bytes;
    CHECK(!unbounded.plan().serialize(slots.data(),slots.size(),o,bytes)&&bytes==keep);
    std::cout<<"PASS schema mismatch rejection and explicit unbounded/representation binding\n";
}
