#include "RuntimeCompareFixture.h"
#include "CDynamicInstance.h"
#include "FinalSchemaBinding.h"
#ifdef DSS_COMPARE_XTYPES
#include <smartdds/xtypes/IdlTypeParser.hpp>
#include <smartdds/xtypes/DynamicData.hpp>
#endif

namespace {
using namespace runtime_compare;
using DSS::CDynamicInstance;
using DSS::CTypeRegistry;
using Instance=std::shared_ptr<CDynamicInstance>;
using Binding=DSS::cdr_binding::FinalSchemaBinding;
Instance create(const CTypeRegistry& reg){auto p=CDynamicInstance::create(reg,type_name);require(bool(p),"DSS create");return p;}
void set(CDynamicInstance& d,const Values& v){require(d.set_uint64(names[0],v.id)&&d.set_uint64(names[1],v.counter)&&d.set_from_string(names[2],v.label),"DSS input");}
void set_operator(CDynamicInstance& d,const Values& v){d[names[0]]=v.id;d[names[1]]=v.counter;d[names[2]]=v.label;}
std::array<ser::ReadField,3> bind(const CDynamicInstance& d){
    const DSS::FieldValue *a=nullptr,*b=nullptr,*c=nullptr;
    require(d.try_get_raw_value(names[0],a)&&a&&d.try_get_raw_value(names[1],b)&&b&&d.try_get_raw_value(names[2],c)&&c,"DSS bind");
    auto i=std::get_if<uint32_t>(a);auto u=std::get_if<uint64_t>(b);auto s=std::get_if<std::string>(c);
    require(i&&u&&s,"DSS exact field kind");return {i,u,s};
}
void verify(const CDynamicInstance& d,const Values& v){const auto r=bind(d);require(*std::get<const uint32_t*>(r[0])==v.id&&*std::get<const uint64_t*>(r[1])==v.counter&&*std::get<const std::string*>(r[2])==v.label,"DSS input mismatch");}
Binding compile(const CDynamicInstance& d){
    require(d.schema&&d.schema->members.size()==names.size(),"DSS schema count");
    for(size_t i=0;i<names.size();++i)require(d.schema->members[i].name==names[i],"DSS fixture member order");
    return Binding::compile(*d.schema,type_name,{{names[0],{0,ser::Kind::U32,0},false},{names[1],{1,ser::Kind::U64,0},false},{names[2],{2,ser::Kind::String,64},false}},{true,false});
}
bool decode_to_dss(const Binding& b,const CTypeRegistry& reg,const ser::Octets& wire,Instance& out){
    // Experimental test-only writeback, not a direct production decode adapter.
    Values v{};auto w=write(v);if(!b.plan().decode_stage(w.data(),w.size(),ser::Options{},ser::Trust::Untrusted,wire.data(),wire.size()))return false;
    auto stage=create(reg);set(*stage,v);out.swap(stage);return true;
}
#ifdef DSS_COMPARE_XTYPES
namespace xt=smartdds::xtypes;
void ok(xt::ReturnCode_t r){require(r==xt::ReturnCode_t::RETCODE_OK,"XTypes API failure");}
struct XRuntime {
    xt::DynamicTypePtr type;std::array<xt::MemberId,3> ids;
    XRuntime(){auto parsed=xt::IdlTypeParser::parse(idl);require(parsed.ok,"XTypes IDL parse");type=parsed.find(type_name);require(bool(type),"XTypes type");require(type->descriptor().extensibility_kind==xt::ExtensibilityKind::FINAL,"XTypes not FINAL");auto d=create();ids=lookup(*d);for(size_t i=0;i<ids.size();++i)require(ids[i]==i,"XTypes fixture member ID");}
    xt::DynamicDataPtr create() const {auto d=xt::DynamicDataFactory::get_instance().create_data(type);require(bool(d),"XTypes create");return d;}
    static std::array<xt::MemberId,3> lookup(const xt::DynamicData& d){std::array<xt::MemberId,3> a{};for(size_t i=0;i<a.size();++i){a[i]=d.get_member_id_by_name(names[i]);require(a[i]!=xt::MEMBER_ID_INVALID,"XTypes name lookup");}return a;}
    static void set(xt::DynamicData& d,const std::array<xt::MemberId,3>& ids,const Values& v){ok(d.set_uint32_value(ids[0],v.id));ok(d.set_uint64_value(ids[1],v.counter));ok(d.set_string_value(ids[2],v.label));}
    void verify(const xt::DynamicData& d,const Values& v) const {Values out{};ok(d.get_uint32_value(out.id,ids[0]));ok(d.get_uint64_value(out.counter,ids[1]));ok(d.get_string_value(out.label,ids[2]));require(equal(out,v),"XTypes input mismatch");}
    std::array<ser::ReadField,3> bind(const xt::DynamicData& d) const {const auto* a=d.raw_member_value(ids[0]);const auto* b=d.raw_member_value(ids[1]);const auto* c=d.raw_member_value(ids[2]);require(a&&b&&c,"XTypes bind");auto i=std::get_if<uint32_t>(a);auto u=std::get_if<uint64_t>(b);auto s=std::get_if<std::string>(c);require(i&&u&&s,"XTypes exact kind");return {i,u,s};}
    bool decode(const ser::Octets& wire,xt::DynamicDataPtr& out) const {Values v{};auto w=write(v);if(!plan().decode_stage(w.data(),w.size(),ser::Options{},ser::Trust::Untrusted,wire.data(),wire.size()))return false;auto stage=create();set(*stage,ids,v);out.swap(stage);return true;}
};
#endif
}
int main(int argc,char** argv){try{
    using namespace runtime_compare;
    require(argc<=2,"usage: bench_runtime_compare [iterations]");size_t count=1000;
    if(argc==2){const std::string arg(argv[1]);require(!arg.empty()&&arg.find_first_not_of("0123456789")==std::string::npos,"invalid iterations");const auto n=std::stoull(arg);require(n>0&&n<=1000000,"iterations 1..1000000");count=static_cast<size_t>(n);}
    CTypeRegistry reg(".",false,DSS::CacheValidationMode::DISABLED);require(reg.load_idl_string(idl),"DSS IDL parse");auto d=create(reg),dst=create(reg);auto binding=compile(*d);
    ser::Options o;ser::SerializationWorkspace workspace(o);ser::Octets out,legacy;
#ifdef DSS_COMPARE_XTYPES
    XRuntime x;auto xd=x.create(),xdst=x.create();
#endif
    for(size_t i=0;i<inputs.size();++i){const auto& v=inputs[i];set(*d,inputs[1-i]);set(*d,v);verify(*d,v);set(*d,inputs[1-i]);set_operator(*d,v);verify(*d,v);const auto ref=reference(v);legacy=d->to_cdr_buffer();require(legacy==ref&&d->calculate_cdr_size()==ref.size(),"DSS wire mismatch (do not normalize)");auto r=bind(*d);require(binding.plan().serialize(r.data(),r.size(),o,out)&&out==legacy,"DSS common encode");require(dst->from_cdr_buffer(out),"legacy decode common wire");verify(*dst,v);require(decode_to_dss(binding,reg,legacy,dst),"common decode legacy wire");verify(*dst,v);auto bad=legacy;bad.pop_back();require(!decode_to_dss(binding,reg,bad,dst),"truncated accepted");verify(*dst,v);
#ifdef DSS_COMPARE_XTYPES
        XRuntime::set(*xd,x.ids,inputs[1-i]);XRuntime::set(*xd,x.ids,v);x.verify(*xd,v);XRuntime::set(*xd,x.ids,inputs[1-i]);XRuntime::set(*xd,XRuntime::lookup(*xd),v);x.verify(*xd,v);auto xr=x.bind(*xd);require(plan().serialize(xr.data(),xr.size(),o,out)&&out==legacy,"XTypes common encode");require(dst->from_cdr_buffer(out),"legacy decode XTypes common wire");verify(*dst,v);require(x.decode(legacy,xdst),"XTypes decode legacy wire");x.verify(*xdst,v);require(!x.decode(bad,xdst),"XTypes accepted truncation");x.verify(*xdst,v);
#endif
    }
    // Rotate backends/operations; input timing uses already-created objects.
    // Operator assignment may hide failure in legacy, so exact nondefault values
    // are checked after every run and both cases are checked before measurement.
    std::cout<<"backend,operation,run,iterations,mean_ns,median_ns,p99_ns,max_ns\n";
    for(int run=0;run<5;++run){
        auto old_verify=[&](const Values& v){verify(*d,v);};
        auto old_set=[&](const Values& v){set(*d,v);};
#ifdef DSS_COMPARE_XTYPES
        constexpr int paths=5;
#else
        constexpr int paths=2;
#endif
        for(int i=0;i<paths;++i)switch((run+i)%paths){
        case 0:measure("DSS","set_named",run,count,old_set,old_verify);break;
        case 1:measure("DSS","set_operator",run,count,[&](const Values& v){set_operator(*d,v);},old_verify);break;
#ifdef DSS_COMPARE_XTYPES
        case 2:measure("XTypes","set_member_id",run,count,[&](const Values& v){XRuntime::set(*xd,x.ids,v);},[&](const Values& v){x.verify(*xd,v);});break;
        case 3:measure("XTypes","set_named_lookup",run,count,[&](const Values& v){XRuntime::set(*xd,XRuntime::lookup(*xd),v);},[&](const Values& v){x.verify(*xd,v);});break;
        case 4:measure("XTypes","create_destroy",run,count,[&](const Values&){auto tmp=x.create();},[](const Values&){});break;
#endif
        }
        measure("DSS","create_destroy",run,count,[&](const Values&){auto tmp=create(reg);},[](const Values&){});
        set(*d,inputs[0]);const auto ref=reference(inputs[0]);auto pre=bind(*d);
        auto check_wire=[&](const Values&){require(out==ref,"timed wire mismatch");};
        for(int i=0;i<4;++i)switch((run+i)%4){
        case 0:measure("DSS","legacy_encode_reuse",run,count,[&](const Values&){require(d->to_cdr_buffer(out)==ref.size(),"legacy encode");},check_wire);break;
        case 1:measure("DSS","common_bind_each",run,count,[&](const Values&){auto r=bind(*d);require(binding.plan().serialize(r.data(),r.size(),workspace,out),"common encode");},check_wire);break;
        case 2:measure("DSS","common_prebound",run,count,[&](const Values&){require(binding.plan().serialize(pre.data(),pre.size(),workspace,out),"common prebound");},check_wire);break;
        case 3:measure("DSS","legacy_decode_reuse",run,count,[&](const Values&){require(dst->from_cdr_buffer(ref),"legacy decode");},[&](const Values&){verify(*dst,inputs[0]);});break;
        }
        measure("DSS","common_decode_writeback_fresh",run,count,[&](const Values&){require(decode_to_dss(binding,reg,ref,dst),"common decode");},[&](const Values&){verify(*dst,inputs[0]);});
#ifdef DSS_COMPARE_XTYPES
        XRuntime::set(*xd,x.ids,inputs[0]);auto xp=x.bind(*xd);
        measure("XTypes","common_bind_each",run,count,[&](const Values&){auto r=x.bind(*xd);require(plan().serialize(r.data(),r.size(),workspace,out),"XTypes encode");},check_wire);
        measure("XTypes","common_prebound",run,count,[&](const Values&){require(plan().serialize(xp.data(),xp.size(),workspace,out),"XTypes prebound");},check_wire);
        measure("XTypes","common_decode_writeback_fresh",run,count,[&](const Values&){require(x.decode(ref,xdst),"XTypes decode");},[&](const Values&){x.verify(*xdst,inputs[0]);});
#endif
    }
    return 0;
}catch(const std::exception& e){std::cerr<<"FAILED: "<<e.what()<<'\n';return 1;}}
