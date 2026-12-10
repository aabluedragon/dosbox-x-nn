#include "dosbox.h"
#include "pic.h"
#include <cassert>
#include <iomanip>
#include <iostream>
struct Fixture {
    int callback() const { return 42; }
    int alternate() const { return 7; }
    uintptr_t word=0, sentinel=0;
    int32_t negative=0;
    uint64_t wide=0;
    uint16_t small=0;
    uint8_t bytes[5]={};
    void *host=nullptr;
    int (Fixture::*method)() const = &Fixture::callback;
    uint16_t Fixture::*member = &Fixture::small;
    pic_storage_t time;
};
namespace NNState {
template<> struct Layout<0x1234> {
    template<class T> static void Visit(Archive& ar,T& state) {
        ar.Field(state.word);ar.Field(state.sentinel);ar.Field(state.negative);
        ar.Field(state.wide);ar.Field(state.small);ar.Field(state.bytes);
        ar.Field(state.host);ar.Field(state.method);ar.Field(state.member);ar.Field(state.time);
    }
};
}
#define NN_TEST_LAYOUT_ID 0x1234
#define NN_TEST_LAYOUT_NAME "cross-architecture fixture"
#define NN_TEST_LAYOUT_SCHEMA "word,sentinel,negative,wide,small,bytes,host,method,member,time"
int main(int argc,char **argv) {
    if (argc>1 && std::string(argv[1])=="selftest") {
        // Ordinary save files retain the exact bytes, including host layout.
        Fixture original; original.word=42; original.host=&original;
        std::ostringstream legacy(std::ios::out|std::ios::binary);
        savestate_portable=false;
        NNState::Write(legacy,&original,sizeof(original),"legacy fixture");
        assert(legacy.str()==std::string(reinterpret_cast<const char *>(&original),sizeof(original)));
        Fixture restored;
        std::istringstream input(legacy.str(),std::ios::in|std::ios::binary);
        NNState::Read(input,&restored,sizeof(restored),"legacy fixture");
        assert(std::memcmp(&restored,&original,sizeof(original))==0);
        savestate_portable=true;
        std::ostringstream stream;
        WRITE_POD_RECORD(&original,original,NN_TEST_LAYOUT);
        const auto valid=stream.str(); NNState::Validate(valid);
        for (size_t length=1;length<valid.size();++length) {
            bool rejected=false;
            try { NNState::Validate(valid.substr(0,length)); }
            catch (const std::exception&) { rejected=true; }
            assert(rejected);
        }
        auto oversized=valid;
        for (unsigned i=0;i<8;i++) oversized[16+i]=char(0xff);
        bool rejected=false;
        try {NNState::Validate(oversized);} catch(const std::exception&) {rejected=true;}
        assert(rejected);
        std::set<uint64_t> incompatible;
        rejected=false;
        try {NNState::Validate(valid,&incompatible);} catch(const std::exception&) {rejected=true;}
        assert(rejected);
        std::cout<<"legacy bytes preserved; truncated, oversized and incompatible states rejected\n";
        return 0;
    }
    savestate_portable=true;
    Fixture value;value.host=reinterpret_cast<void *>(uintptr_t(0x1234));
    if(argc>1 && std::string(argv[1])=="write") {
        value.word=0x12345678;value.sentinel=UINTPTR_MAX;value.negative=-1234;
        value.wide=0x123456789abcdef0ull;value.small=65535;
        const uint8_t bytes[5]={0,1,128,255,42};std::memcpy(value.bytes,bytes,5);value.time=12345.125;
        std::ostringstream stream(std::ios::out|std::ios::binary);
        WRITE_POD_RECORD(&value,value,NN_TEST_LAYOUT);
        const std::string result=stream.str();NNState::Validate(result);
        for(unsigned char b:result)std::cout<<std::hex<<std::setfill('0')<<std::setw(2)<<unsigned(b);
        std::cout<<'\n';return 0;
    }
    std::string hex;std::cin>>hex;std::string bytes;
    for(size_t i=0;i<hex.size();i+=2)bytes.push_back(char(std::stoul(hex.substr(i,2),nullptr,16)));
    NNState::Validate(bytes);
    value.method=&Fixture::alternate;
    std::istringstream stream(bytes,std::ios::in|std::ios::binary);
    READ_POD_RECORD(&value,value,NN_TEST_LAYOUT);
    assert(value.word==0x12345678&&value.sentinel==UINTPTR_MAX&&value.negative==-1234);
    assert(value.wide==0x123456789abcdef0ull&&value.small==65535);
    assert(value.bytes[0]==0&&value.bytes[2]==128&&value.bytes[3]==255&&value.bytes[4]==42);
    assert(value.host==reinterpret_cast<void *>(uintptr_t(0x1234))&&double(value.time)==12345.125);
    assert(value.method==&Fixture::alternate && (value.*value.method)()==7);
    assert(value.member==&Fixture::small && value.*value.member==65535);
    std::cout<<"portable state decoded; pointer preserved; host width="<<sizeof(uintptr_t)<<'\n';
}
