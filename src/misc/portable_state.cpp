#include "dosbox.h"
#include "portable_state.h"
#include <map>
#include <set>
bool savestate_portable=false;
namespace NNState {
namespace {
std::map<const void *,RecordInfo> &Records(){static std::map<const void *,RecordInfo> records;return records;}
size_t read_count=0;
bool schema_only=false;
std::set<uint64_t> current_schemas;
std::set<uint64_t> &Schemas(){static std::set<uint64_t> schemas;return schemas;}
}
uint64_t Hash(const char *s){uint64_t h=1469598103934665603ull;for(;*s;s++){h^=static_cast<uint8_t>(*s);h*=1099511628211ull;}return h;}
void Register(const void *key,const RecordInfo &r){auto &m=Records();auto i=m.find(key);if(i!=m.end()&&i->second.schema!=r.schema)throw std::runtime_error("duplicate portable record schema");m.emplace(key,r);Schemas().insert(r.schema);}
const RecordInfo &Find(const void *key,const char *label){auto i=Records().find(key);if(i==Records().end())throw std::runtime_error(std::string("unregistered portable record: ")+label);return i->second;}
void Put(std::ostream &s,uint64_t v,unsigned n){for(unsigned i=0;i<n;i++)s.put(static_cast<char>(v>>(i*8)));if(!s)throw std::runtime_error("portable state write failed");}
uint64_t Get(std::istream &s,unsigned n){uint64_t v=0;for(unsigned i=0;i<n;i++){int b=s.get();if(b==std::char_traits<char>::eof())throw std::runtime_error("truncated portable state");v|=static_cast<uint64_t>(static_cast<uint8_t>(b))<<(i*8);}return v;}
void Header(std::ostream &s,Kind kind,uint64_t count,uint64_t bytes,uint64_t schema){if(bytes>MaxBytes||count>MaxBytes)throw std::runtime_error("portable state field is too large");s.write("NPOD",4);Put(s,kind,1);Put(s,0,3);Put(s,count,8);Put(s,bytes,8);Put(s,schema,8);}
Frame Header(std::istream &s){char magic[4];s.read(magic,4);if(!s||std::memcmp(magic,"NPOD",4))throw std::runtime_error("unframed or incompatible portable state field");auto kind=Get(s,1);if(Get(s,3)||kind<U8||kind>Record)throw std::runtime_error("invalid portable state field");Frame h{static_cast<Kind>(kind),Get(s,8),Get(s,8),Get(s,8)};if(h.bytes>MaxBytes||h.count>MaxBytes)throw std::runtime_error("portable state field is too large");return h;}
namespace {
void ValidateStream(std::istream &s,size_t size,unsigned depth,const std::set<uint64_t>* schemas){if(depth>32)throw std::runtime_error("portable state nesting is too deep");size_t consumed=0;while(consumed<size){if(size-consumed<32)throw std::runtime_error("truncated portable field header");auto h=Header(s);consumed+=32;if(h.bytes>size-consumed)throw std::runtime_error("portable field exceeds its component");if(h.kind==Record){if(schemas&&!schemas->count(h.schema))throw std::runtime_error("different portable device layout");ValidateStream(s,static_cast<size_t>(h.bytes),depth+1,schemas);}else{if(h.kind==Union){if(!h.schema||h.schema>64||h.count>MaxBytes/h.schema||h.bytes!=h.count*h.schema)throw std::runtime_error("invalid portable union");}else if(h.bytes!=h.count*Width(h.kind))throw std::runtime_error("invalid portable scalar length");s.ignore(h.bytes);if(!s)throw std::runtime_error("truncated portable payload");}consumed+=static_cast<size_t>(h.bytes);}}
}
void SetReadCount(size_t bytes){read_count=bytes;}
std::streamsize ReadCount(std::istream& s){return savestate_portable?static_cast<std::streamsize>(read_count):s.gcount();}
bool SchemaOnly(){return schema_only;}
void BeginSchema(){schema_only=true;current_schemas.clear();}
std::set<uint64_t> EndSchema(){schema_only=false;return current_schemas;}
void MarkSchema(uint64_t schema){current_schemas.insert(schema);}
void Validate(const std::string &bytes,const std::set<uint64_t>* schemas){std::istringstream s(bytes,std::ios::in|std::ios::binary);ValidateStream(s,bytes.size(),0,schemas);}
}
