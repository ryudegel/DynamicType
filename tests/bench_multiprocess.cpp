#include "DssShmDataStore.h"
#include <algorithm>
#include <chrono>
#include <fstream>
#include <iostream>
#include <thread>
#include <stdexcept>
using Bytes = std::vector<uint8_t>;
using Clock = std::chrono::steady_clock;
static Bytes key(size_t v) {
    Bytes b(8);
    for (size_t i=0;i<8;++i) b[i]=static_cast<uint8_t>(static_cast<uint64_t>(v)>>(8*i));
    return b;
}
int main(int argc,char** argv) {
    try {
        if(argc!=7) return 2;
        const int domain=std::stoi(argv[1]);
        const size_t segment=std::stoull(argv[2]), topics=std::stoull(argv[3]);
        const std::string mode=argv[4], gate=argv[6];
        const size_t id=std::stoull(argv[5]);
        if(mode=="cleanup") { DSS::DssDomainShmStore::remove_segment(domain); return 0; }
        DSS::DssDomainShmStore store(domain,segment);
        std::array<Bytes,DSS::MAX_COND_FIELDS> cond{};
        Bytes payload(256,42), out;
        if(mode=="init") {
            for(size_t t=0;t<topics;++t)
                for(size_t i=0;i<10000;++i)
                    if(!store.upsert_raw("topic_"+std::to_string(t),key(i),cond,0,payload)) return 3;
            std::ofstream ready(gate+".init");
            ready<<"ready";
            ready.close();
            const auto deadline=Clock::now()+std::chrono::minutes(5);
            while(!std::ifstream(gate+".stop")) {
                if(Clock::now()>deadline) return 4;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            for(size_t t=0;t<topics;++t) if(store.count("topic_"+std::to_string(t))!=10000) return 5;
            return 0;
        }
        const auto topic="topic_"+std::to_string(id%topics);
        const auto k=key(id/topics);
        if(!store.get_raw_cdr_by_key(topic,k,out)||out!=payload) return 6;
        { std::ofstream ready(gate+"."+std::to_string(id)); ready<<"ready"; }
        const auto deadline=Clock::now()+std::chrono::minutes(3);
        while(!std::ifstream(gate)) {
            if(Clock::now()>deadline) return 7;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::vector<double> samples;
        samples.reserve(2000);
        auto start=Clock::now();
        for(size_t i=0;i<2000;++i) {
            auto before=Clock::now();
            if(i%10==0) {
                if(!store.erase_raw_by_key(topic,k)||!store.upsert_raw(topic,k,cond,0,payload)) return 8;
            } else if(i%10==1) {
                if(!store.upsert_raw(topic,k,cond,0,payload)) return 9;
            } else {
                if(!store.get_raw_cdr_by_key(topic,k,out)||out!=payload) return 10;
            }
            samples.push_back(std::chrono::duration<double,std::micro>(Clock::now()-before).count());
        }
        double elapsed=std::chrono::duration<double>(Clock::now()-start).count();
        std::sort(samples.begin(),samples.end());
        double sum=0; for(double v:samples) sum+=v;
        std::cout<<id<<','<<elapsed<<','<<sum/samples.size()<<','<<samples[1979]<<','<<samples[1997]<<','<<samples.back()<<'\n';
        return 0;
    } catch(const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
}
