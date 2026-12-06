#include "CDynamicInstance.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using Clock = std::chrono::steady_clock;
using DSS::CDynamicInstance;
using DSS::CTypeRegistry;
using Bytes = std::vector<uint8_t>;
void require(bool b, const char* message) { if (!b) throw std::runtime_error(message); }
size_t number(const char* input, size_t maximum) {
    std::string text(input);
    require(!text.empty() && text.find_first_not_of("0123456789")==std::string::npos,"invalid integer");
    size_t consumed=0;
    const auto n=std::stoull(text,&consumed);
    require(consumed==text.size() && n<=maximum,"integer outside limit");
    return static_cast<size_t>(n);
}
struct Stats { double mean, median, p99, max; };
Stats stats(std::vector<double> values) {
    require(!values.empty(),"empty measurement");
    double sum=0;
    for(double x:values) sum+=x;
    std::sort(values.begin(),values.end());
    const auto quantile=[&](double q) {return values[static_cast<size_t>(std::ceil(q*values.size()))-1];};
    return {sum/values.size(),quantile(.5),quantile(.99),values.back()};
}
template<class F> void measure(const char* op,int run,size_t count,size_t bytes,F f) {
    const size_t warmup=std::min<size_t>(100,count);
    for(size_t i=0;i<warmup;++i) require(f(),"warmup failed");
    std::vector<double> times;times.reserve(count);
    for(size_t i=0;i<count;++i) {
        const auto start=Clock::now();
        const bool ok=f();
        const auto stop=Clock::now();
        require(ok,"operation failed");
        times.push_back(std::chrono::duration<double,std::nano>(stop-start).count());
    }
    const auto s=stats(std::move(times));
    std::cout<<run<<','<<op<<','<<count<<','<<bytes<<','<<s.mean<<','<<s.median<<','<<s.p99<<','<<s.max<<'\n';
}
void run(CTypeRegistry& reg,const std::string& name,size_t count,const std::string& octet_path,size_t octet_count) {
    auto src=CDynamicInstance::create(reg,name);
    auto dst=CDynamicInstance::create(reg,name);
    require(src && dst,"instance creation failed");
    if(!octet_path.empty()) {
        Bytes payload(octet_count);
        for(size_t i=0;i<payload.size();++i) payload[i]=static_cast<uint8_t>(i*17u+3u);
        require(src->set_raw_bytes(octet_path,payload),"payload setter failed; choose a compatible octet sequence");
        require(src->get_as_bytes(octet_path)==payload,"payload setter did not preserve input");
    }
    const auto expected=src->to_cdr_buffer();
    require(expected.size()>=4 && src->calculate_cdr_size()==expected.size(),"legacy size mismatch");
    require(dst->from_cdr_buffer(expected),"legacy decode failed");
    require(dst->to_cdr_buffer()==expected,"legacy roundtrip mismatch");
    Bytes reused;
    require(src->to_cdr_buffer(reused)==expected.size() && reused==expected,"legacy reused output mismatch");
    std::cout<<"run,operation,count,wire_bytes,mean_ns,median_ns,p99_ns,max_ns\n";
    for(int r=0;r<5;++r) {
        // Timed operations only; setup and full byte assertions are outside the interval.
        // Fresh creation includes destruction; fresh buffer includes allocation/free.
        for(int i=0;i<5;++i) switch((r+i)%5) {
        case 0:measure("create_destroy",r,count,expected.size(),[&]{return bool(CDynamicInstance::create(reg,name));});break;
        case 1:measure("size",r,count,expected.size(),[&]{return src->calculate_cdr_size()==expected.size();});break;
        case 2:measure("serialize_fresh",r,count,expected.size(),[&]{return src->to_cdr_buffer().size()==expected.size();});break;
        case 3:measure("serialize_reuse",r,count,expected.size(),[&]{return src->to_cdr_buffer(reused)==expected.size();});break;
        case 4:measure("deserialize_reuse",r,count,expected.size(),[&]{return dst->from_cdr_buffer(expected);});break;
        }
        require(reused==expected && dst->to_cdr_buffer()==expected,"post-measurement roundtrip mismatch");
    }
}
}
int main(int argc,char** argv) {
    try {
        CTypeRegistry registry(".",false,DSS::CacheValidationMode::DISABLED);
        if(argc==2 && std::string(argv[1])=="--smoke") {
            require(registry.load_idl_string("module Bench { struct Sample { unsigned long id; sequence<octet> payload; }; };"),"smoke IDL parse failed");
            run(registry,"Bench::Sample",10,"payload",65536);
        } else {
            if(argc!=4 && argc!=6) {
                std::cerr<<"usage: bench_legacy_serialization <idl-file-or-directory> <qualified-type> <iterations> [octet-sequence-path bytes]\n";
                return 2;
            }
            const size_t count=number(argv[3],10000000);
            require(count>0,"iterations must be positive");
            const DSS::fs::path input(argv[1]);
            require(DSS::fs::exists(input),"IDL input missing");
            if(DSS::fs::is_directory(input)) {
                require(registry.load_from_path(input)>0,"no types loaded from input directory");
            } else require(registry.load_idl_file(input),"IDL file parse failed");
            const std::string name(argv[2]);
            require(registry.get_type(name)!=nullptr,"qualified type not found");
            run(registry,name,count,argc==6?argv[4]:"",argc==6?number(argv[5],64u*1024u*1024u):0);
        }
        return 0;
    } catch(const std::exception& e) {std::cerr<<"FAILED: "<<e.what()<<'\n';return 1;}
}
