#include "DssShmDataStore.h"
#include "CShmRobustMutex.h"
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
        if(argc!=7 && argc!=8) return 2;
        const int domain=std::stoi(argv[1]);
        const size_t segment=std::stoull(argv[2]), topics=std::stoull(argv[3]);
        const std::string mode=argv[4], gate=argv[6];
        const size_t id=std::stoull(argv[5]);
        const std::string op=argc==8?argv[7]:"mixed";
        const size_t nc=op=="mixed"?0:1;
        if(mode=="cleanup") { DSS::DssDomainShmStore::remove_segment(domain); return 0; }
        DSS::DssDomainShmStore store(domain,segment);
        std::array<Bytes,DSS::MAX_COND_FIELDS> cond{};
        Bytes payload(256,42), out;
        if(mode=="init") {
            for(size_t t=0;t<topics;++t)
                for(size_t i=0;i<10000;++i) {
                    cond[0]=key(i);
                    if(!store.upsert_raw("topic_"+std::to_string(t),key(i),cond,nc,payload)) return 3;
                }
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
        if(op!="mixed") {
            const size_t n=2000;
            std::vector<double> samples;
            samples.reserve(n);
            uint64_t total_wait=0,total_hold=0,total_count=0;
            double active=0;
            DSS::CShmRobustMutex::enable_topic_timing(true);
            for(size_t i=0;i<n;++i) {
                const auto probe=key((i*7919+id*101)%10000);
                cond[0]=k;
                // Prepare outside the timed interval; each worker owns its key.
                if(op=="insert" && !store.erase_raw_by_key(topic,k)) return 11;
                DSS::CShmRobustMutex::reset_topic_timing();
                const auto before=Clock::now();
                bool ok=false;
                if(op=="insert" || op=="update") ok=store.upsert_raw(topic,k,cond,nc,payload);
                else if(op=="key") ok=store.get_raw_cdr_by_key(topic,probe,out)&&out==payload;
                else if(op=="cond") ok=store.find_first_raw_cdr_by_cond_slot(topic,0,probe,out)&&out==payload;
                else if(op=="delete") ok=store.erase_raw_by_key(topic,k);
                if(!ok) return 12;
                const double us=std::chrono::duration<double,std::micro>(Clock::now()-before).count();
                samples.push_back(us); active+=us;
                uint64_t count=0,wait=0,hold=0;
                DSS::CShmRobustMutex::topic_timing(count,wait,hold);
                if(count!=1) return 13;
                total_count+=count; total_wait+=wait; total_hold+=hold;
                if(op=="delete" && !store.upsert_raw(topic,k,cond,nc,payload)) return 14;
            }
            std::sort(samples.begin(),samples.end());
            std::cout<<id<<','<<active/1e6<<','<<active/n<<','<<samples[1979]<<','<<samples[1997]<<','<<samples.back()
                     <<','<<samples[999]<<','<<double(total_wait)/total_count/1000
                     <<','<<double(total_hold)/total_count/1000<<'\n';
            return 0;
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
