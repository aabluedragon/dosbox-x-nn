/* GPL-2.0-or-later. The transport engine never owns a network socket. */
#include "dosbox.h"
#include "browsernet.h"
#if ((defined(C_SDL2_NET) && C_SDL2_NET) || (defined(C_SDL_NET) && C_SDL_NET)) && !defined(EMSCRIPTEN)
#include "SDL.h"
#include "logging.h"
#include <map>
#include <mutex>
#include <vector>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <iomanip>
#if defined(WIN32)
#include <windows.h>
#elif defined(MACOSX)
#include <mach-o/dyld.h>
#endif
#include <deque>

namespace {
// The library is beside the executable. SDL's base path is that folder too,
// except in a macOS bundle, where it is Contents/Resources.
std::string executable_folder() {
#if defined(MACOSX)
    char path[4096];uint32_t size=sizeof(path);
    if(_NSGetExecutablePath(path,&size)==0){const std::string file=path;return file.substr(0,file.find_last_of('/')+1);}
#elif defined(C_SDL2) && C_SDL2
    if(char *base=SDL_GetBasePath()){const std::string folder=base;SDL_free(base);return folder;}
#endif
    return std::string();
}
void *load_library(const std::string &path) {
#if defined(WIN32)
    // Windows before 10 lacks functions the library needs. It would show its
    // own error box and stop the game; native networking works without it.
    const UINT mode=SetErrorMode(SEM_FAILCRITICALERRORS);
    SetErrorMode(mode|SEM_FAILCRITICALERRORS);
    void *library=SDL_LoadObject(path.c_str());
    SetErrorMode(mode);
    return library;
#else
    return SDL_LoadObject(path.c_str());
#endif
}
struct Api {
    void *library = nullptr;
    uint32_t (*api_version)() = nullptr;
    const char *(*last_error)() = nullptr;
    void *(*create)(uint16_t,uint32_t,const char *) = nullptr;
    void *(*create_client)(uint16_t,uint32_t) = nullptr;
    int (*rtc_offer)(const void *,uint32_t,uint16_t,const uint8_t *,size_t,uint8_t *,size_t) = nullptr;
    int (*signal_start)(const void *,const uint8_t *,size_t) = nullptr;
    void (*destroy)(void *) = nullptr;
    void (*certificate_hash)(const void *,uint8_t *) = nullptr;
    int (*feed)(const void *,uint32_t,uint16_t,const uint8_t *,size_t) = nullptr;
    int (*network_receive)(const void *,uint32_t *,uint16_t *,uint8_t *,size_t) = nullptr;
    int (*receive)(const void *,uint32_t *,uint8_t *,size_t) = nullptr;
    int (*send)(const void *,uint32_t,const uint8_t *,size_t) = nullptr;
    uint32_t (*accept)(const void *) = nullptr;
    int (*alive)(const void *,uint32_t) = nullptr;
    int (*peer_address)(const void *,uint32_t,uint32_t *,uint16_t *) = nullptr;
    void (*disconnect)(const void *,uint32_t) = nullptr;
    Api() {
#ifdef WIN32
        const char *name = "dosbox_nn_browsernet.dll";
#elif defined(MACOSX)
        const char *name = "libdosbox_nn_browsernet.dylib";
#else
        const char *name = "libdosbox_nn_browsernet.so";
#endif
        const char *override_path = std::getenv("NN_BROWSER_LIBRARY");
        if (override_path && *override_path) library = load_library(override_path);
        else {
            const std::string folder = executable_folder();
            if (!folder.empty()) library = load_library(folder + name);
            if (!library) library = load_library(name);
            if (!library) library = load_library(std::string("./src/") + name);
        }
        if (!library) return;
#define LOAD(member) member = reinterpret_cast<decltype(member)>(SDL_LoadFunction(library,"nnweb_" #member)); if (!member) { SDL_UnloadObject(library); library = nullptr; return; }
        LOAD(api_version) LOAD(last_error) LOAD(create) LOAD(destroy)
        LOAD(certificate_hash) LOAD(feed) LOAD(network_receive) LOAD(receive)
        LOAD(send) LOAD(accept) LOAD(alive) LOAD(disconnect) LOAD(peer_address)
#undef LOAD
        create_client=reinterpret_cast<decltype(create_client)>(SDL_LoadFunction(library,"nnweb_create_client"));
        rtc_offer=reinterpret_cast<decltype(rtc_offer)>(SDL_LoadFunction(library,"nnweb_rtc_offer"));
        signal_start=reinterpret_cast<decltype(signal_start)>(SDL_LoadFunction(library,"nnweb_signal_start"));
        if (api_version() != 1) { SDL_UnloadObject(library); library = nullptr; }
    }
};
Api &api() { static Api value; return value; }
std::mutex sockets_mutex;
std::map<UDPsocket,std::shared_ptr<BrowserNet>> sockets;
std::vector<std::weak_ptr<BrowserNet>> listeners;
struct NativeClientLink {
    bool client=true;
    uint32_t peer=0;
    IPaddress alias={};
    std::deque<std::vector<uint8_t>> pending;
    size_t bytes=0;
};
struct NativeSignalLink {
    bool signal_started=false;
    std::string offer,answer;
    uint32_t last_offer_poll=0;
};
std::map<UDPsocket,std::shared_ptr<NativeClientLink>> client_links;
std::shared_ptr<NativeClientLink> client_link(UDPsocket socket) {
    std::lock_guard<std::mutex> guard(sockets_mutex);
    auto found=client_links.find(socket);return found==client_links.end()?nullptr:found->second;
}
bool client_requested(BrowserNetMode mode) {
    const char *selected=std::getenv("NN_BROWSER_CLIENT");if(!selected)return false;
    const std::string name=selected;
    return (mode==BrowserNetMode::Ipx&&name=="ipx") ||
      (mode==BrowserNetMode::Streamnet&&(name=="streamnet"||name=="inputnet")) ||
      (mode==BrowserNetMode::Rollback&&name=="rollback") || (mode==BrowserNetMode::Serial&&name=="serial");
}
// SDL opens UTF-8 paths on Windows as well as Unix. Setup files often live
// in a user's temporary directory, whose name need not be ASCII.
bool read_setup_file(const char *path,std::string &value) {
    SDL_RWops *file=SDL_RWFromFile(path,"rb");if(!file)return false;
    value.resize(65537);const size_t size=SDL_RWread(file,&value[0],1,value.size());
    const int closed=SDL_RWclose(file);value.resize(size);return closed==0 && size>0 && size<=65536;
}
bool write_setup_file(const char *path,const std::string &value) {
    SDL_RWops *file=SDL_RWFromFile(path,"wb");if(!file)return false;
    const size_t size=SDL_RWwrite(file,value.data(),1,value.size());
    const int closed=SDL_RWclose(file);return closed==0 && size==value.size();
}
bool replace_setup_file(const std::string &from,const std::string &to) {
#if defined(WIN32)
    auto wide=[](const std::string &path){
        const int length=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,path.c_str(),-1,nullptr,0);
        if(length<=0)return std::wstring();std::wstring result(size_t(length),L'\0');
        if(!MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,path.c_str(),-1,&result[0],length))return std::wstring();return result;
    };
    const auto source=wide(from),destination=wide(to);if(source.empty()||destination.empty())return false;
    return MoveFileExW(source.c_str(),destination.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)!=0;
#else
    return std::rename(from.c_str(),to.c_str())==0;
#endif
}
void poll_offer(BrowserNet &bridge,NativeSignalLink &link) {
    const uint32_t now=SDL_GetTicks();if(now-link.last_offer_poll<100)return;
    link.last_offer_poll=now;
    if(!link.signal_started){
        const char *path=std::getenv("NN_BROWSER_SIGNAL_FILE");
        if(path){std::string value;if(read_setup_file(path,value))link.signal_started=bridge.StartSignaling(value);}
    }
    const char *input=std::getenv("NN_BROWSER_OFFER_FILE"),*output=std::getenv("NN_BROWSER_ANSWER_FILE");
    if(!input||!output||!api().rtc_offer)return;
    if(link.answer.empty()) {
        std::string value;if(!read_setup_file(input,value)||value==link.offer)return;
        link.offer=value;
        IPaddress local={};
        const char *advertised=std::getenv("NN_BROWSER_ADDRESS");
        if(advertised&&*advertised) {
            if(SDLNet_ResolveHost(&local,advertised,bridge.Port())!=0)return;
        } else {
            // A loopback candidate cannot pair with an Internet peer. Use a
            // real interface when no public address was supplied by the UI.
            IPaddress addresses[32]={};
            const int count=SDLNet_GetLocalAddresses(addresses,32);
            for(int i=0;i<count;++i) {
                const uint32_t host=SDL_SwapBE32(addresses[i].host);
                if(host&&((host>>24)!=127)){local=addresses[i];break;}
            }
            local.port=SDL_SwapBE16(bridge.Port());
        }
        std::vector<uint8_t> answer(131072);
        // BrowserNet's engine is owned by the shared socket; the exported
        // helper below supplies the opaque handle without opening a socket.
        int size=bridge.AnswerOffer(SDL_SwapBE32(local.host),SDL_SwapBE16(local.port),value,answer.data(),answer.size());
        if(size<=0){LOG_MSG("WEBNET: invalid WebRTC offer: %s",api().last_error());return;}
        link.answer.assign(reinterpret_cast<const char *>(answer.data()),size);
    }
    const std::string temporary=std::string(output)+".tmp";
    if(!write_setup_file(temporary.c_str(),link.answer))return;
    if(replace_setup_file(temporary,output)){LOG_MSG("WEBNET: WebRTC answer written; waiting for the browser host");link.answer.clear();}
}

std::shared_ptr<BrowserNet> lookup(UDPsocket socket) {
    std::lock_guard<std::mutex> guard(sockets_mutex);
    auto found = sockets.find(socket);
    return found == sockets.end() ? nullptr : found->second;
}
void flush(UDPsocket socket, BrowserNet &bridge) {
    uint8_t data[65535];
    UDPpacket packet = {};
    packet.data = data; packet.maxlen = sizeof(data); packet.channel = -1;
    for (unsigned i = 0; i < 256; ++i) {
        int size = bridge.NetworkReceive(packet.address,data,sizeof(data));
        if (size <= 0) break;
        packet.len = size;
        SDLNet_UDP_Send(socket,-1,&packet);
    }
}
const char *mode_name(BrowserNetMode mode) {
    switch (mode) { case BrowserNetMode::Ipx: return "ipx";
        case BrowserNetMode::Streamnet: return "streamnet";
        case BrowserNetMode::Rollback: return "rollback";
        default: return "serial"; }
}
}
std::shared_ptr<BrowserNet> BrowserNet::Create(uint16_t port, BrowserNetMode mode) {
    Api &a = api();
    if (!a.library) { LOG_MSG("WEBNET: browser transport library unavailable; native networking remains available"); return nullptr; }
    const char *origins = std::getenv("NN_BROWSER_ORIGINS");
    void *engine = a.create(port,static_cast<uint32_t>(mode),origins);
    if (!engine) { LOG_MSG("WEBNET: %s",a.last_error()); return nullptr; }
    auto bridge = std::shared_ptr<BrowserNet>(new BrowserNet(engine,port,mode));
    LOG_MSG("WEBNET: %s WebTransport/WebRTC on existing UDP port %u; SHA-256 %s",mode_name(mode),unsigned(port),bridge->Fingerprint().c_str());
    { std::lock_guard<std::mutex> guard(sockets_mutex); listeners.emplace_back(bridge); }
    return bridge;
}
BrowserNet::~BrowserNet() { api().destroy(engine); }
void BrowserNet::PollSignaling() {
    if(!std::getenv("NN_BROWSER_OFFER_FILE")&&!std::getenv("NN_BROWSER_SIGNAL_FILE"))return;
    // Paired games also open local game sockets. Only the public session may
    // consume the shared signaling mailbox.
    if(const char *selected=std::getenv("NN_BROWSER_PORT")) {
        char *end=nullptr;const long configured=std::strtol(selected,&end,10);
        if(end&&!*end&&configured>0&&configured<=65535&&configured!=port)return;
    }
    if(!signaling_state)signaling_state=std::make_shared<NativeSignalLink>();
    poll_offer(*this,*std::static_pointer_cast<NativeSignalLink>(signaling_state));
}
int BrowserNet::AnswerOffer(uint32_t host,uint16_t port,const std::string &offer,uint8_t *out,size_t capacity) {
    return api().rtc_offer?api().rtc_offer(engine,host,port,reinterpret_cast<const uint8_t *>(offer.data()),offer.size(),out,capacity):-1;
}

bool BrowserNet::Feed(const IPaddress &source,const void *data,size_t size) {
    const char *local = std::getenv("NN_RP_LOCAL_ONLY");
    if (!public_forward && local && *local && *local != '0' && SDL_SwapBE32(source.host) != 0x7f000001u) return false;
    return api().feed(engine,SDL_SwapBE32(source.host),SDL_SwapBE16(source.port),static_cast<const uint8_t *>(data),size) != 0;
}
int BrowserNet::NetworkReceive(IPaddress &destination,void *data,size_t capacity) {
    uint32_t host = 0; uint16_t port = 0;
    int size = api().network_receive(engine,&host,&port,static_cast<uint8_t *>(data),capacity);
    destination.host = SDL_SwapBE32(host); destination.port = SDL_SwapBE16(port);
    return size;
}
int BrowserNet::Receive(uint32_t &peer,void *data,size_t capacity) { return api().receive(engine,&peer,static_cast<uint8_t *>(data),capacity); }
bool BrowserNet::Send(uint32_t peer,const void *data,size_t size) { return api().send(engine,peer,static_cast<const uint8_t *>(data),size) != 0; }
uint32_t BrowserNet::Accept() { return api().accept(engine); }
bool BrowserNet::Alive(uint32_t peer) { return api().alive(engine,peer) != 0; }
bool BrowserNet::PeerAddress(uint32_t peer,IPaddress &address) {
    uint32_t host = 0; uint16_t port = 0;
    if (!api().peer_address(engine,peer,&host,&port)) return false;
    address.host = SDL_SwapBE32(host); address.port = SDL_SwapBE16(port); return true;
}
void BrowserNet::Disconnect(uint32_t peer) { api().disconnect(engine,peer); }
bool BrowserNet::StartSignaling(const std::string &config){return api().signal_start&&api().signal_start(engine,reinterpret_cast<const uint8_t *>(config.data()),config.size())==0;}

std::string BrowserNet::Fingerprint() const {
    uint8_t hash[32] = {}; api().certificate_hash(engine,hash);
    std::ostringstream result; result << std::hex << std::setfill('0');
    for (uint8_t byte : hash) result << std::setw(2) << unsigned(byte);
    return result.str();
}
bool BrowserNet_IsVirtual(const IPaddress &address) { return (SDL_SwapBE32(address.host) & 0xf0000000u) == 0xf0000000u && address.host != 0xffffffffu; }
bool BrowserNet_PeerAlive(UDPsocket socket,const IPaddress &address) {
    auto bridge = lookup(socket);
    if(auto client=client_link(socket)){if(client->client)return !client->peer || (bridge&&bridge->Alive(client->peer));}
    return !BrowserNet_IsVirtual(address) || (bridge && bridge->Alive(SDL_SwapBE32(address.host) & 0x0fffffffu));
}
bool BrowserNet_Attach(UDPsocket socket,uint16_t port,BrowserNetMode mode) {
    if (!socket) return false;
    if(port==0) {
        if(!client_requested(mode))return false;
        auto *local=SDLNet_UDP_GetPeerAddress(socket,-1);
        if(!local||!api().create_client||!api().rtc_offer){
            LOG_MSG("WEBNET: browser client transport library is missing or outdated");
            if(const char *status=std::getenv("NN_BROWSER_STATUS_FILE"))
                write_setup_file(status,"{\"state\":\"error\",\"error\":\"Browser client transport library is missing or outdated.\"}\n");
            return false;
        }
        const uint16_t bound=SDL_SwapBE16(local->port);
        void *engine=api().create_client(bound,static_cast<uint32_t>(mode));if(!engine)return false;
        auto bridge=BrowserNet::Adopt(engine,bound,mode);
        auto link=std::make_shared<NativeClientLink>();
        std::lock_guard<std::mutex> guard(sockets_mutex);
        sockets[socket]=bridge;client_links[socket]=link;
        LOG_MSG("WEBNET: native WebRTC client uses its existing UDP port %u",unsigned(bound));
        const char *status=std::getenv("NN_BROWSER_STATUS_FILE");
        if(status)write_setup_file(status,"{\"port\":"+std::to_string(bound)+",\"state\":\"waiting-offer\"}\n");
        return true;
    }

    auto bridge = BrowserNet::Create(port,mode);
    if (!bridge) return false;
    std::lock_guard<std::mutex> guard(sockets_mutex);
    sockets[socket] = bridge;
    if(std::getenv("NN_BROWSER_HOST")){
        auto link=std::make_shared<NativeClientLink>();link->client=false;client_links[socket]=link;
        if(const char *status=std::getenv("NN_BROWSER_STATUS_FILE"))write_setup_file(status,"{\"port\":"+std::to_string(port)+",\"state\":\"hosting\"}\n");
    }
    return true;
}
uint16_t BrowserNet_ClientPort(uint16_t port) {
    if(port||!std::getenv("NN_BROWSER_CLIENT"))return port;
    const char *value=std::getenv("NN_BROWSER_PORT");
    if(!value||!*value)return port;
    char *end=nullptr;const long parsed=std::strtol(value,&end,10);
    return end&&!*end&&parsed>0&&parsed<=65535?uint16_t(parsed):port;
}

// Paired StreamNet games keep their existing local copy router. Their first
// DOSBox instance owns the single public UDP endpoint for both native and
// browser viewers, forwarding only remote-play datagrams to that local router.
void BrowserNet_PumpForwarder() {
    struct Route { UDPsocket socket=nullptr;IPaddress viewer={};uint32_t seen=0; };
    struct Forwarder { bool checked=false;UDPsocket socket=nullptr;IPaddress target={};uint32_t last=0;std::map<uint64_t,Route> routes; };
    static Forwarder forward;
    if(!forward.checked){
        forward.checked=true;
        const char *to=std::getenv("NN_BROWSER_FORWARD_PORT"),*bind=std::getenv("NN_BROWSER_PORT");
        if(!to||!bind)return;
        const auto port=[](const char *v)->uint16_t{char *end=nullptr;const long n=std::strtol(v,&end,10);return end&&!*end&&n>0&&n<=65535?uint16_t(n):0;};
        const uint16_t destination=port(to),public_port=port(bind);
        if(!destination||!public_port||destination==public_port)return;
        if(!SDLNetInited){if(SDLNet_Init()!=0)return;SDLNetInited=true;}
        if(SDLNet_ResolveHost(&forward.target,"127.0.0.1",destination)!=0)return;
        forward.socket=SDLNet_UDP_Open(public_port);
        if(!forward.socket)E_Exit("Paired StreamNet cannot open game UDP port %u: %s",unsigned(public_port),SDLNet_GetError());
        if(!BrowserNet_Attach(forward.socket,public_port,BrowserNetMode::Streamnet))
            LOG_MSG("WEBNET: paired StreamNet browser transport unavailable; native viewers remain available");
        if(auto bridge=lookup(forward.socket))bridge->AllowPublicForwarding();
        LOG_MSG("WEBNET: paired StreamNet viewers share game UDP port %u",unsigned(public_port));
    }
    if(!forward.socket)return;
    const uint32_t now=SDL_GetTicks();if(now-forward.last<2)return;forward.last=now;
    uint8_t bytes[65535];UDPpacket packet={};packet.data=bytes;packet.maxlen=sizeof(bytes);
    for(unsigned n=0;n<128&&BrowserNet_UDPRecv(forward.socket,&packet)>0;++n){
        if(packet.len<6||std::memcmp(bytes,"NNRP",4)!=0||bytes[4]!=1)continue;
        const IPaddress viewer=packet.address;
        const uint64_t key=(uint64_t(viewer.host)<<16)|viewer.port;
        auto found=forward.routes.find(key);
        if(found==forward.routes.end()){
            if(bytes[5]!=1||forward.routes.size()>=64)continue;
            Route route;route.socket=SDLNet_UDP_Open(0);if(!route.socket)continue;
            route.viewer=viewer;found=forward.routes.emplace(key,route).first;
        }
        found->second.seen=now;packet.address=forward.target;
        SDLNet_UDP_Send(found->second.socket,-1,&packet);
    }
    for(auto i=forward.routes.begin();i!=forward.routes.end();){
        auto &route=i->second;
        for(unsigned n=0;n<128&&SDLNet_UDP_Recv(route.socket,&packet)>0;++n){
            if(packet.address.host!=forward.target.host||packet.address.port!=forward.target.port)continue;
            packet.address=route.viewer;BrowserNet_UDPSend(forward.socket,-1,&packet);
        }
        if(now-route.seen>180000){SDLNet_UDP_Close(route.socket);i=forward.routes.erase(i);}else ++i;
    }
}
int BrowserNet_UDPSend(UDPsocket socket,int channel,UDPpacket *packet) {
    auto bridge = lookup(socket);
    if (!bridge) return SDLNet_UDP_Send(socket,channel,packet);
    if(auto link=client_link(socket)) {
      if(link->client){
        bridge->PollSignaling();
        if(channel>=0){auto *peer=SDLNet_UDP_GetPeerAddress(socket,channel);if(peer)link->alias=*peer;}
        else link->alias=packet->address;
        if(!link->peer)link->peer=bridge->Accept();
        if(!link->peer){
            if(packet->len<0||packet->len>65507||link->pending.size()>=128||link->bytes+size_t(packet->len)>4u*1024u*1024u)return 0;
            link->pending.emplace_back(packet->data,packet->data+packet->len);link->bytes+=packet->len;
            packet->status=packet->len;flush(socket,*bridge);return 1;
        }
        while(!link->pending.empty()){
            auto &bytes=link->pending.front();if(!bridge->Send(link->peer,bytes.data(),bytes.size()))return 0;
            link->bytes-=bytes.size();link->pending.pop_front();
        }
        const bool sent=bridge->Send(link->peer,packet->data,packet->len);flush(socket,*bridge);
        packet->status=sent?packet->len:0;return sent?1:0;
      }
    }
    flush(socket,*bridge);
    if (!BrowserNet_IsVirtual(packet->address)) return SDLNet_UDP_Send(socket,channel,packet);
    uint32_t peer = SDL_SwapBE32(packet->address.host) & 0x0fffffffu;
    packet->status = bridge->Send(peer,packet->data,packet->len) ? packet->len : 0;
    return packet->status ? 1 : 0;
}
int BrowserNet_UDPRecv(UDPsocket socket,UDPpacket *packet) {
    auto bridge = lookup(socket);
    if (!bridge) return SDLNet_UDP_Recv(socket,packet);
    auto client=client_link(socket);
    bridge->PollSignaling();
    if(client&&client->client){
        if(!client->peer)client->peer=bridge->Accept();
        if(client->peer)while(!client->pending.empty()){
            auto& data=client->pending.front();if(!bridge->Send(client->peer,data.data(),data.size()))break;
            client->bytes-=data.size();client->pending.pop_front();
        }
    }
    flush(socket,*bridge);
    auto receive_browser = [&]() {
        uint32_t peer = 0;
        int size = bridge->Receive(peer,packet->data,packet->maxlen);
        if (size <= 0) return 0;
        packet->len = size; packet->channel = -1; packet->status = size;
        packet->address.host = SDL_SwapBE32(0xf0000000u | peer);
        packet->address.port = SDL_SwapBE16(bridge->Port());
        if(client&&client->client){
            if(!client->peer)client->peer=bridge->Accept();
            if(peer!=client->peer)return 0;
            packet->address=client->alias;
        }
        return 1;
    };
    // Alternate priority so sustained traffic from either transport cannot
    // prevent the other transport's packets from reaching the game.
    if (bridge->BrowserTurn() && receive_browser()) return 1;
    // The guest may be waiting for a 30-byte IPX registration reply. STUN,
    // DTLS and QUIC must be received whole before demultiplexing, regardless
    // of the size of that guest buffer.
    uint8_t wire_data[65535];
    UDPpacket wire={};wire.data=wire_data;wire.maxlen=sizeof(wire_data);
    // Bound a busy peer's work per call. Native packets keep their exact wire format.
    for (unsigned i = 0; i < 128; ++i) {
        int result = SDLNet_UDP_Recv(socket,&wire);
        if (result <= 0) { if (result < 0) return result; break; }
        if (!bridge->Feed(wire.address,wire.data,wire.len)) {
            packet->len=(std::min)(wire.len,packet->maxlen);
            std::memcpy(packet->data,wire.data,packet->len);
            packet->address=wire.address;packet->channel=wire.channel;packet->status=packet->len;
            return result;
        }
    }
    flush(socket,*bridge);
    return receive_browser();
}
void BrowserNet_UDPClose(UDPsocket socket) {
    { std::lock_guard<std::mutex> guard(sockets_mutex); sockets.erase(socket); client_links.erase(socket); }
    SDLNet_UDP_Close(socket);
}
std::string BrowserNet_Status(const std::string &hostname) {
    std::lock_guard<std::mutex> guard(sockets_mutex);
    std::ostringstream result;
    for (auto entry = listeners.begin(); entry != listeners.end();) {
        auto bridge = entry->lock();
        if (!bridge) { entry = listeners.erase(entry); continue; }
        ++entry;
        result << mode_name(bridge->Mode()) << " https://" << hostname << ':' << bridge->Port() << '/' << mode_name(bridge->Mode())
               << "\nSHA-256 " << bridge->Fingerprint() << "\n";
    }
    return result.str();
}
#endif

#if ((defined(C_SDL2_NET) && C_SDL2_NET) || (defined(C_SDL_NET) && C_SDL_NET)) && defined(EMSCRIPTEN)
#include <emscripten.h>
#include <map>
#include <deque>
#include <vector>
#include <cstring>
#include <cstdlib>
#include "SDL.h"
uint16_t BrowserNet_ClientPort(uint16_t port) {
    if(port||!std::getenv("NN_BROWSER_CLIENT"))return port;
    const char *value=std::getenv("NN_BROWSER_PORT");if(!value||!*value)return port;
    char *end=nullptr;const long parsed=std::strtol(value,&end,10);
    return end&&!*end&&parsed>0&&parsed<=65535?uint16_t(parsed):port;
}
namespace {
struct WebPacket { std::vector<uint8_t> data; IPaddress source={}; bool explicit_source=false; };
struct WebSocket { int ready=0; bool open=true; unsigned id=0; IPaddress peer={},local={}; std::deque<WebPacket> packets; size_t bytes=0; };
std::map<uint32_t,bool> web_peers;
struct WebSet { std::vector<unsigned> ids; };
std::map<unsigned,WebSocket *> web_sockets;
unsigned next_socket = 1;
unsigned web_port_base=20000,web_port_span=40000,web_next_port=1;
uint8_t ingress[65535];
EM_JS(void, web_open, (unsigned id,unsigned port), { if(typeof postMessage==='function')postMessage({type:'network-open',id:id,port:port}); });
EM_JS(void, web_send, (unsigned id,const uint8_t *data,int size,unsigned host,unsigned port), {
    var packet = HEAPU8.slice(data,data+size);
    postMessage({type:'network-send',id:id,data:packet.buffer,host:host,port:port},[packet.buffer]);
});
EM_JS(void, web_close, (unsigned id), { postMessage({type:'network-close',id:id}); });
}
extern "C" {
EMSCRIPTEN_KEEPALIVE void BROWSER_NET_SetPortBase(unsigned base) {
    if(web_sockets.empty()&&base>=32768&&base<=65408&&base%128==0){web_port_base=base;web_port_span=128;web_next_port=1;}
}
EMSCRIPTEN_KEEPALIVE void BROWSER_NET_PushKey(int scancode,int down) {
    SDL_Event event = {}; event.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    event.key.keysym.scancode = static_cast<SDL_Scancode>(scancode);
    event.key.state = down ? SDL_PRESSED : SDL_RELEASED;
    SDL_PushEvent(&event);
}
EMSCRIPTEN_KEEPALIVE uint8_t *BROWSER_NET_Buffer() { return ingress; }
EMSCRIPTEN_KEEPALIVE int BROWSER_NET_SetEnvironment(int key_length,int value_length) {
    if(key_length<1||key_length>64||value_length<0||value_length>4096)return 0;
    std::string key(reinterpret_cast<const char *>(ingress),key_length);
    std::string value(reinterpret_cast<const char *>(ingress+key_length),value_length);
    if(key.find('\0')!=std::string::npos||value.find('\0')!=std::string::npos)return 0;
    const bool allowed=key=="USER"||key=="USERNAME"||key=="NN_RP_AUTH_TOKEN"||key=="NN_RP_AUTH_SECRET"||key=="NN_BROWSER_CLIENT"||key=="NN_BROWSER_PORT"
        ||key=="NN_DOSBOX_CONTROL_PORT"||key=="NN_DOSBOX_CONTROL_TOKEN"||key=="NN_RB_SEAT_REPORT"
        ||key=="NN_RB_TRACE"||key=="NN_RB_EVLOG"||key=="NN_RB_DUMP"||key=="NN_RB_FULLDUMP";
    return allowed && setenv(key.c_str(),value.c_str(),1)==0;
}

EMSCRIPTEN_KEEPALIVE void BROWSER_NET_SetClosed(unsigned id) {
    auto found = web_sockets.find(id); if (found != web_sockets.end()) found->second->open = false;
}
EMSCRIPTEN_KEEPALIVE int BROWSER_NET_Inject(unsigned id,int size) {
    auto found = web_sockets.find(id);
    if (found == web_sockets.end() || size < 0 || size > 65535) return 0;
    auto &socket = *found->second;
    if (socket.packets.size() >= 2048 || socket.bytes + size > 4u*1024u*1024u) return 0;
    WebPacket packet; packet.data.assign(ingress,ingress+size); socket.packets.push_back(std::move(packet)); socket.bytes += size; socket.ready = 1;
    return 1;
}
EMSCRIPTEN_KEEPALIVE int BROWSER_NET_InjectFrom(unsigned id,int size,uint32_t host,uint16_t port) {
    if(!BROWSER_NET_Inject(id,size))return 0;
    auto& packet=web_sockets.at(id)->packets.back();
    packet.explicit_source=true;packet.source.host=SDL_SwapBE32(host);packet.source.port=SDL_SwapBE16(port);
    return 1;
}
EMSCRIPTEN_KEEPALIVE void BROWSER_NET_PeerState(uint32_t peer,int alive) {web_peers[peer]=alive!=0;}
}
#undef SDLNet_ResolveHost
int BrowserNet_ResolveHost(IPaddress *address,const char *host,uint16_t port) {
    // Emscripten's synthetic DNS must not turn the local IPX driver into a
    // remote peer: localhost connects to another socket in this same VM.
    if(host && std::strcmp(host,"localhost")==0){address->host=SDL_SwapBE32(0x7f000001u);address->port=SDL_SwapBE16(port);return 0;}
    return SDLNet_ResolveHost(address,host,port);
}
bool BrowserNet_SocketOpen(UDPsocket socket) { return reinterpret_cast<WebSocket *>(socket)->open; }
UDPsocket BrowserNet_UDPOpen(uint16_t port) {
    const auto used=[](unsigned p){for(const auto &item:web_sockets)if(SDL_SwapBE16(item.second->local.port)==p)return true;return false;};
    if(!port){for(unsigned n=0;n<web_port_span;++n){const unsigned candidate=web_port_base+(web_next_port++%web_port_span);if(!used(candidate)){port=uint16_t(candidate);break;}}}
    if(!port||used(port)){SDL_SetError("Local UDP port is in use");return nullptr;}
    auto *socket = new WebSocket; socket->id = next_socket++;
    socket->local.host = SDL_SwapBE32(0x7f000001); socket->local.port = SDL_SwapBE16(port);
    web_sockets[socket->id] = socket;
    web_open(socket->id,SDL_SwapBE16(socket->local.port));
    return reinterpret_cast<UDPsocket>(socket);
}
int BrowserNet_UDPBind(UDPsocket socket,int channel,const IPaddress *address) {
    auto *web = reinterpret_cast<WebSocket *>(socket); web->peer = *address;
    return channel < 0 ? 0 : channel;
}
IPaddress *BrowserNet_UDPPeer(UDPsocket socket,int channel) {
    auto *web = reinterpret_cast<WebSocket *>(socket);
    return channel < 0 ? &web->local : &web->peer;
}
int BrowserNet_UDPSend(UDPsocket socket,int channel,UDPpacket *packet) {
    auto *web=reinterpret_cast<WebSocket *>(socket);
    if(!web->open || packet->len<0 || packet->len>65535){packet->status=0;return 0;}
    const IPaddress to=channel<0?packet->address:web->peer;
    if(channel<0)web->peer=to;
    // IPXNET's local game driver must reach its in-browser server locally.
    // Every queued datagram retains its own source; peer traffic cannot alias.
    if(SDL_SwapBE32(to.host)==0x7f000001u)for(auto& item:web_sockets){
        auto *other=item.second;
        if(other!=web && other->open && other->local.port==to.port){
            if(other->packets.size()>=2048 || other->bytes+packet->len>4u*1024u*1024u){packet->status=0;return 0;}
            WebPacket data;data.data.assign(packet->data,packet->data+packet->len);data.source=web->local;data.explicit_source=true;
            other->packets.push_back(std::move(data));other->bytes+=packet->len;other->ready=1;
            packet->status=packet->len;return 1;
        }
    }
    web_open(web->id,SDL_SwapBE16(web->local.port));
    web_send(web->id,packet->data,packet->len,SDL_SwapBE32(to.host),SDL_SwapBE16(to.port));
    packet->status=packet->len;return 1;
}
int BrowserNet_UDPRecv(UDPsocket socket,UDPpacket *packet) {
    auto *web = reinterpret_cast<WebSocket *>(socket);
    if (web->packets.empty()) { web->ready = 0; return 0; }
    auto data = std::move(web->packets.front()); web->packets.pop_front(); web->bytes -= data.data.size();
    web->ready = !web->packets.empty();
    if (data.data.size() > size_t(packet->maxlen)) return 0;
    std::memcpy(packet->data,data.data.data(),data.data.size()); packet->len = int(data.data.size());
    packet->address = data.explicit_source?data.source:web->peer; packet->channel = 0; packet->status = packet->len; return 1;
}
void BrowserNet_UDPClose(UDPsocket socket) {
    if (!socket) return;
    auto *web = reinterpret_cast<WebSocket *>(socket);
    web_close(web->id); web_sockets.erase(web->id); delete web;
}
SDLNet_SocketSet BrowserNet_AllocSet(int) { return reinterpret_cast<SDLNet_SocketSet>(new WebSet); }
void BrowserNet_FreeSet(SDLNet_SocketSet set) { delete reinterpret_cast<WebSet *>(set); }
int BrowserNet_AddSocket(SDLNet_SocketSet set,UDPsocket socket) {
    auto *web = reinterpret_cast<WebSocket *>(socket); auto *group = reinterpret_cast<WebSet *>(set);
    group->ids.push_back(web->id); return int(group->ids.size());
}
int BrowserNet_CheckSockets(SDLNet_SocketSet set,uint32_t timeout) {
    if (timeout) SDL_Delay(timeout);
    int count = 0;
    for (auto id : reinterpret_cast<WebSet *>(set)->ids) {
        auto found = web_sockets.find(id); if (found != web_sockets.end() && found->second->ready) ++count;
    }
    return count;
}
bool BrowserNet_PeerAlive(UDPsocket socket,const IPaddress &address) {
    const uint32_t host=SDL_SwapBE32(address.host);
    if((host&0xf0000000u)==0xf0000000u && host!=0xffffffffu){auto p=web_peers.find(host&0x0fffffffu);return p!=web_peers.end()&&p->second;}
    return BrowserNet_SocketOpen(socket);
}
bool BrowserNet_Attach(UDPsocket,uint16_t,BrowserNetMode) { return false; }
bool BrowserNet_IsVirtual(const IPaddress &address) {return (SDL_SwapBE32(address.host)&0xf0000000u)==0xf0000000u && address.host!=0xffffffffu;}
std::string BrowserNet_Status(const std::string &) { return "Browser client: connection is configured on the web page.\n"; }
#endif
