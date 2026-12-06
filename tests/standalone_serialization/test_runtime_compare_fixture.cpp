#include "RuntimeCompareFixture.h"
int main(){
    using namespace runtime_compare;
    for(const auto& v:inputs){
        auto wire=reference(v);size_t n=0;auto r=read(v);
        require(plan().serialized_size(r.data(),r.size(),ser::Options{},n)&&n==wire.size(),"size");
        Values out{};require(plan().deserialize(out,ser::Options{},ser::Trust::Untrusted,wire.data(),wire.size(),[]{return Values{};},write)&&equal(out,v),"decode");
        require(!plan().deserialize(out,ser::Options{},ser::Trust::Untrusted,wire.data(),wire.size()-1,[]{return Values{};},write)&&equal(out,v),"rollback");
    }
    const ser::Octets golden{0,1,0,0,123,0,0,0,0,0,0,0,1,0,0,0,0,0,32,0,4,0,0,0,'A','0','1',0};
    require(reference(inputs[0])==golden,"fixture golden");
    Values out{};measure("fixture","assign",0,4,[&](const Values& v){out=v;},[&](const Values& v){require(equal(out,v),"verify");});
}
