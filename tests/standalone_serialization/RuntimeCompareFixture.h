#pragma once
#include <dds/serialization/SlotSerializationPlan.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iostream>
#include <stdexcept>

namespace runtime_compare {
namespace ser = dds::serialization;
inline constexpr char type_name[] = "Compare::Sample";
inline constexpr char idl[] = R"idl(module Compare {
    @final struct Sample { unsigned long id; unsigned long long counter; string<64> label; };
};)idl";
inline const std::array<std::string,3> names{"id","counter","label"};
struct Values { uint32_t id; uint64_t counter; std::string label; };
// Both cases are nondefault, alternate on every iteration and retain exact
// uint64 precision beyond 2^53. Three-byte strings keep the wire end aligned.
inline const std::array<Values,2> inputs{{{123u,0x20000000000001ull,"A01"},{456u,0xf123456789abcdefull,"B02"}}};
inline void require(bool b,const char* message) { if(!b) throw std::runtime_error(message); }
inline bool equal(const Values& a,const Values& b) { return a.id==b.id && a.counter==b.counter && a.label==b.label; }
inline std::array<ser::ReadField,3> read(const Values& v) {return {&v.id,&v.counter,&v.label};}
inline std::array<ser::WriteField,3> write(Values& v) {return {&v.id,&v.counter,&v.label};}
inline const ser::SlotSerializationPlan& plan() {
    static const ser::SlotSerializationPlan p{ser::SerializationSchema({{0,ser::Kind::U32,0},{1,ser::Kind::U64,0},{2,ser::Kind::String,64}}),{{0,ser::Kind::U32},{1,ser::Kind::U64},{2,ser::Kind::String}}};
    return p;
}
inline ser::Octets reference(const Values& v) {
    ser::Octets wire;auto slots=read(v);
    require(plan().serialize(slots.data(),slots.size(),ser::Options{},wire),"reference encode");
    require(wire.size()==28 && wire[0]==0 && wire[1]==1 && wire[2]==0 && wire[3]==0,"unexpected framing");
    return wire;
}
// Report per-invocation timings (including clock overhead), not derived sample
// percentiles from batch means. Verify outside the timing region.
template<class F,class Verify>
void measure(const char* backend,const char* op,int run,size_t count,F f,Verify verify) {
    using Clock=std::chrono::steady_clock;
    require(count>0,"empty run");
    for(size_t i=0;i<std::min<size_t>(100,count);++i)f(inputs[i%2]);
    std::vector<double> times;times.reserve(count);double sum=0;
    for(size_t i=0;i<count;++i){const auto start=Clock::now();f(inputs[i%2]);const auto stop=Clock::now();
        const auto ns=std::chrono::duration<double,std::nano>(stop-start).count();times.push_back(ns);sum+=ns;}
    verify(inputs[(count-1)%2]);
    std::sort(times.begin(),times.end());
    const auto q=[&](double p){return times[static_cast<size_t>(std::ceil(p*count))-1];};
    std::cout<<backend<<','<<op<<','<<run<<','<<count<<','<<sum/count<<','<<q(.5)<<','<<q(.99)<<','<<times.back()<<'\n';
}
}
