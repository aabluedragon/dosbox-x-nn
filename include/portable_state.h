/* Portable network save-state fields. GPL-2.0-or-later.
 * Disk save files and in-process rollback frames keep their existing format. */
#ifndef DOSBOX_PORTABLE_STATE_H
#define DOSBOX_PORTABLE_STATE_H
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <sstream>
#include <set>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>
extern bool savestate_portable;
namespace NNState {
constexpr uint64_t MaxBytes = 256ull * 1024ull * 1024ull;
enum Kind : uint8_t { U8=1, I8, U16, I16, U64, I64, F64, Boolean, Enumeration, Pointer, Union, Record };
struct Frame { Kind kind; uint64_t count, bytes, schema; };
class Archive;
template<uint64_t> struct Layout;
struct RecordInfo {
    uint64_t schema;
    std::string name;
    void (*visit)(Archive &,void *);
};
void Register(const void *key,const RecordInfo &record);
const RecordInfo &Find(const void *key,const char *label);
uint64_t Hash(const char *text);
void Header(std::ostream &,Kind,uint64_t count,uint64_t bytes,uint64_t schema=0);
Frame Header(std::istream &);
void Put(std::ostream &,uint64_t value,unsigned bytes);
uint64_t Get(std::istream &,unsigned bytes);
void Validate(const std::string &bytes,const std::set<uint64_t>* schemas=nullptr);
bool SchemaOnly();
void BeginSchema();
std::set<uint64_t> EndSchema();
void MarkSchema(uint64_t);
void SetReadCount(size_t);
std::streamsize ReadCount(std::istream&);
template<class T> const void *Key() { static const char key=0; return &key; }
template<class T> struct Flat { using type=typename std::remove_cv<typename std::remove_all_extents<T>::type>::type; };
template<class T> struct SpecialFloat : std::false_type {};
template<class T> constexpr Kind ScalarKind() {
    // Member-function pointers (for example DBOPL's volume/synth handlers)
    // are host addresses too. Device loaders restore them from logical IDs.
    return (std::is_pointer<T>::value || std::is_member_pointer<T>::value) ? Pointer : std::is_union<T>::value ? Union : std::is_enum<T>::value ? Enumeration :
        std::is_same<T,char>::value ? U8 : std::is_same<T,bool>::value ? Boolean : (std::is_floating_point<T>::value || SpecialFloat<T>::value) ? F64 :
        std::is_integral<T>::value ? (sizeof(T)==1 ? (std::is_signed<T>::value ? I8:U8) : sizeof(T)==2 ? (std::is_signed<T>::value ? I16:U16) : (std::is_signed<T>::value ? I64:U64)) : Record;
}
inline unsigned Width(Kind kind) { return kind==Pointer ? 0u : (kind==U8||kind==I8||kind==Boolean) ? 1u : (kind==U16||kind==I16) ? 2u : 8u; }
class Archive {
    std::ostream *out;
    std::istream *in;
    std::string *shape;
public:
    explicit Archive(std::ostream& s):out(&s),in(nullptr),shape(nullptr){}
    explicit Archive(std::istream& s):out(nullptr),in(&s),shape(nullptr){}
    explicit Archive(std::string *s):out(nullptr),in(nullptr),shape(s){}
    bool Reading() const {return in!=nullptr;}
    template<class T> void Field(T& value);
};
template<class T> struct RegisterRecord {
    RegisterRecord(const char *name,const char *fields,void(*visit)(Archive &,void *),const void *sample) {
        std::string identity=std::string(name)+"|"+fields;
        std::string shape;Archive ar(&shape);visit(ar,const_cast<void *>(sample));
        identity+='|';identity+=shape;
        Register(Key<T>(),RecordInfo{Hash(identity.c_str()),name,visit});
    }
};
template<class T,Kind K=ScalarKind<T>()> struct Codec {
    static void Write(std::ostream &stream,const T *values,size_t count,const char *) {
        const unsigned width=Width(K); Header(stream,K,count,count*width);
        for (size_t i=0;i<count;i++) {
            uint64_t bits=static_cast<uint64_t>(values[i]);
            if(K==U64 && bits==static_cast<uint64_t>((std::numeric_limits<T>::max)())) bits=UINT64_MAX;
            Put(stream,bits,width);
        }
    }
    static void Read(std::istream &stream,T *values,size_t count,const char *) {
        Frame h=Header(stream); if (h.kind!=K||h.count!=count||h.bytes!=count*Width(K)) throw std::runtime_error("portable scalar shape differs");
        for (size_t i=0;i<count;i++) {
            uint64_t bits=Get(stream,Width(K));
            // Bitu(-1) is the same guest sentinel on 32- and 64-bit hosts.
            if (K==U64 && bits==UINT64_MAX) bits=static_cast<uint64_t>((std::numeric_limits<T>::max)());
            if (K==U64 && bits>static_cast<uint64_t>((std::numeric_limits<T>::max)())) throw std::runtime_error("portable unsigned value out of range");
            values[i]=static_cast<T>(bits);
        }
    }
};
template<class T> struct Codec<T,F64> {
    static void Write(std::ostream &s,const T *p,size_t n,const char *) { Header(s,F64,n,n*8); for(size_t i=0;i<n;i++){double d=static_cast<double>(p[i]);uint64_t b;std::memcpy(&b,&d,8);Put(s,b,8);} }
    static void Read(std::istream &s,T *p,size_t n,const char *) { auto h=Header(s);if(h.kind!=F64||h.count!=n||h.bytes!=n*8)throw std::runtime_error("portable floating shape differs");for(size_t i=0;i<n;i++){auto b=Get(s,8);double d;std::memcpy(&d,&b,8);p[i]=static_cast<T>(d);} }
};
template<class T> struct Codec<T,Pointer> {
    static void Write(std::ostream &s,const T *,size_t n,const char *) { Header(s,Pointer,n,0); }
    static void Read(std::istream &s,T *,size_t n,const char *) { auto h=Header(s);if(h.kind!=Pointer||h.count!=n||h.bytes)throw std::runtime_error("portable pointer shape differs"); }
};
template<class T> struct Codec<T,Record> {
    static void Write(std::ostream &s,const T *p,size_t n,const char *label) {
        const auto &r=Find(Key<T>(),label);std::ostringstream payload(std::ios::out|std::ios::binary);
        for(size_t i=0;i<n;i++){Archive ar(payload);r.visit(ar,const_cast<T *>(p+i));}
        const auto bytes=payload.str();Header(s,Record,n,bytes.size(),r.schema);s.write(bytes.data(),bytes.size());
    }
    static void Read(std::istream &s,T *p,size_t n,const char *label) {
        const auto &r=Find(Key<T>(),label);const auto h=Header(s);if(h.kind!=Record||h.count!=n||h.schema!=r.schema)throw std::runtime_error(std::string("portable record differs: ")+r.name);
        std::string bytes(static_cast<size_t>(h.bytes),'\0');s.read(&bytes[0],h.bytes);if(!s)throw std::runtime_error("truncated portable record");
        std::istringstream payload(bytes,std::ios::in|std::ios::binary);for(size_t i=0;i<n;i++){Archive ar(payload);r.visit(ar,p+i);}
        if(payload.peek()!=std::char_traits<char>::eof())throw std::runtime_error(std::string("portable record has trailing fields: ")+r.name);
    }
};
template<class T> struct Codec<T,Union> : Codec<T,Record> {};
// Byte arrays carry RAM and file contents without inflating each byte to a word.
template<> struct Codec<unsigned char,U8> {
    static void Write(std::ostream &s,const unsigned char *p,size_t n,const char *) { Header(s,U8,n,n);s.write(reinterpret_cast<const char *>(p),n); }
    static void Read(std::istream &s,unsigned char *p,size_t n,const char *) { auto h=Header(s);if(h.kind!=U8||h.count!=n||h.bytes!=n)throw std::runtime_error("portable byte count differs");s.read(reinterpret_cast<char *>(p),n);if(!s)throw std::runtime_error("truncated portable bytes"); }
};
template<class T,Kind K=ScalarKind<T>()> struct Prime { static void Field(const char*){} };
template<class T> struct Prime<T,Record> {static void Field(const char *label){MarkSchema(Find(Key<T>(),label).schema);}};
template<class T> struct Prime<T,Union> : Prime<T,Record> {};
template<class T> void Write(std::ostream &s,const T *p,size_t bytes,const char *label) {
    if(!savestate_portable){s.write(reinterpret_cast<const char *>(p),bytes);return;}
    using E=typename Flat<T>::type;
    if(bytes%sizeof(E)||bytes>MaxBytes)throw std::runtime_error(std::string("invalid portable field size: ")+label);
    if(SchemaOnly()){Prime<E>::Field(label);return;}
    Codec<E>::Write(s,reinterpret_cast<const E *>(p),bytes/sizeof(E),label);
}
template<class T> void Read(std::istream &s,T *p,size_t bytes,const char *label) {
    if(!savestate_portable){s.read(reinterpret_cast<char *>(p),bytes);return;}
    using E=typename Flat<T>::type;
    if(bytes%sizeof(E)||bytes>MaxBytes)throw std::runtime_error(std::string("invalid portable field size: ")+label);
    Codec<E>::Read(s,reinterpret_cast<E *>(p),bytes/sizeof(E),label);
    SetReadCount(bytes);
}
template<class T> void Archive::Field(T& value) {
    if(shape) {
        using E=typename Flat<T>::type;
        *shape+=std::to_string(unsigned(ScalarKind<E>()));*shape+=':';
        *shape+=std::to_string(sizeof(value)/sizeof(E));*shape+=';';
    }
    else if(in) Read(*in,&value,sizeof(value),"record member");
    else Write(*out,&value,sizeof(value),"record member");
}
}
#define NN_STATE_JOIN_(a,b) a##b
#define NN_STATE_JOIN(a,b) NN_STATE_JOIN_(a,b)
#define NN_STATE_REGISTER(pointer,layout) \
    using NNPortableType=typename NNState::Flat<typename std::remove_pointer<typename std::decay<decltype(pointer)>::type>::type>::type; \
    static const NNState::RegisterRecord<NNPortableType> nn_portable_record( \
        NN_STATE_JOIN(layout,_NAME),NN_STATE_JOIN(layout,_SCHEMA), \
        [](NNState::Archive& ar,void *raw){auto& state=*static_cast<NNPortableType *>(raw); NNState::Layout<NN_STATE_JOIN(layout,_ID)>::Visit(ar,state);},(pointer)); \
    (void)nn_portable_record;
#define WRITE_POD_RECORD(pointer,value,layout) do { NN_STATE_REGISTER(pointer,layout) NNState::Write(stream,(pointer),sizeof(value),#pointer); } while(false)
#define READ_POD_RECORD(pointer,value,layout) do { NN_STATE_REGISTER(pointer,layout) NNState::Read(stream,(pointer),sizeof(value),#pointer); } while(false)
#define WRITE_POD_RECORD_SIZE(pointer,bytes,layout) do { NN_STATE_REGISTER(pointer,layout) NNState::Write(stream,(pointer),(bytes),#pointer); } while(false)
#define READ_POD_RECORD_SIZE(pointer,bytes,layout) do { NN_STATE_REGISTER(pointer,layout) NNState::Read(stream,(pointer),(bytes),#pointer); } while(false)
#define REGISTER_POD_RECORD(value,layout) do { NN_STATE_REGISTER((&(value)),layout) registerPOD(value); } while(false)
#include "portable_layouts.h"
#endif
