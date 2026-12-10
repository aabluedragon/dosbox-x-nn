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

namespace {
struct Api {
    void *library = nullptr;
    uint32_t (*api_version)() = nullptr;
    const char *(*last_error)() = nullptr;
    void *(*create)(uint16_t,uint32_t,const char *) = nullptr;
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
        if (override_path && *override_path) library = SDL_LoadObject(override_path);
        else {
#if defined(C_SDL2) && C_SDL2
            char *base = SDL_GetBasePath();
            if (base) { library = SDL_LoadObject((std::string(base) + name).c_str()); SDL_free(base); }
#endif
            if (!library) library = SDL_LoadObject(name);
            if (!library) library = SDL_LoadObject((std::string("./src/") + name).c_str());
        }
        if (!library) return;
#define LOAD(member) member = reinterpret_cast<decltype(member)>(SDL_LoadFunction(library,"nnweb_" #member)); if (!member) { SDL_UnloadObject(library); library = nullptr; return; }
        LOAD(api_version) LOAD(last_error) LOAD(create) LOAD(destroy)
        LOAD(certificate_hash) LOAD(feed) LOAD(network_receive) LOAD(receive)
        LOAD(send) LOAD(accept) LOAD(alive) LOAD(disconnect) LOAD(peer_address)
#undef LOAD
        if (api_version() != 1) { SDL_UnloadObject(library); library = nullptr; }
    }
};
Api &api() { static Api value; return value; }
std::mutex sockets_mutex;
std::map<UDPsocket,std::shared_ptr<BrowserNet>> sockets;
std::vector<std::weak_ptr<BrowserNet>> listeners;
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
bool BrowserNet::Feed(const IPaddress &source,const void *data,size_t size) {
    const char *local = std::getenv("NN_RP_LOCAL_ONLY");
    if (local && *local && *local != '0' && SDL_SwapBE32(source.host) != 0x7f000001u) return false;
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
std::string BrowserNet::Fingerprint() const {
    uint8_t hash[32] = {}; api().certificate_hash(engine,hash);
    std::ostringstream result; result << std::hex << std::setfill('0');
    for (uint8_t byte : hash) result << std::setw(2) << unsigned(byte);
    return result.str();
}
bool BrowserNet_IsVirtual(const IPaddress &address) { return (SDL_SwapBE32(address.host) & 0xf0000000u) == 0xf0000000u && address.host != 0xffffffffu; }
bool BrowserNet_PeerAlive(UDPsocket socket,const IPaddress &address) {
    auto bridge = lookup(socket);
    return !BrowserNet_IsVirtual(address) || (bridge && bridge->Alive(SDL_SwapBE32(address.host) & 0x0fffffffu));
}
bool BrowserNet_Attach(UDPsocket socket,uint16_t port,BrowserNetMode mode) {
    if (!socket) return false;
    auto bridge = BrowserNet::Create(port,mode);
    if (!bridge) return false;
    std::lock_guard<std::mutex> guard(sockets_mutex);
    sockets[socket] = bridge;
    return true;
}
int BrowserNet_UDPSend(UDPsocket socket,int channel,UDPpacket *packet) {
    auto bridge = lookup(socket);
    if (!bridge) return SDLNet_UDP_Send(socket,channel,packet);
    flush(socket,*bridge);
    if (!BrowserNet_IsVirtual(packet->address)) return SDLNet_UDP_Send(socket,channel,packet);
    uint32_t peer = SDL_SwapBE32(packet->address.host) & 0x0fffffffu;
    packet->status = bridge->Send(peer,packet->data,packet->len) ? packet->len : 0;
    return packet->status ? 1 : 0;
}
int BrowserNet_UDPRecv(UDPsocket socket,UDPpacket *packet) {
    auto bridge = lookup(socket);
    if (!bridge) return SDLNet_UDP_Recv(socket,packet);
    flush(socket,*bridge);
    auto receive_browser = [&]() {
        uint32_t peer = 0;
        int size = bridge->Receive(peer,packet->data,packet->maxlen);
        if (size <= 0) return 0;
        packet->len = size; packet->channel = -1; packet->status = size;
        packet->address.host = SDL_SwapBE32(0xf0000000u | peer);
        packet->address.port = SDL_SwapBE16(bridge->Port());
        return 1;
    };
    // Alternate priority so sustained traffic from either transport cannot
    // prevent the other transport's packets from reaching the game.
    if (bridge->BrowserTurn() && receive_browser()) return 1;
    // Bound a busy peer's work per call. Native packets keep their exact wire format.
    for (unsigned i = 0; i < 128; ++i) {
        int result = SDLNet_UDP_Recv(socket,packet);
        if (result <= 0) { if (result < 0) return result; break; }
        if (!bridge->Feed(packet->address,packet->data,packet->len)) return result;
    }
    flush(socket,*bridge);
    return receive_browser();
}
void BrowserNet_UDPClose(UDPsocket socket) {
    { std::lock_guard<std::mutex> guard(sockets_mutex); sockets.erase(socket); }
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
#include "SDL.h"
namespace {
struct WebSocket { int ready = 0; bool open = true; unsigned id = 0; IPaddress peer = {}; IPaddress local = {}; std::deque<std::vector<uint8_t>> packets; size_t bytes = 0; };
struct WebSet { std::vector<unsigned> ids; };
std::map<unsigned,WebSocket *> web_sockets;
unsigned next_socket = 1;
uint8_t ingress[65535];
EM_JS(void, web_open, (unsigned id), { if (typeof postMessage === 'function') postMessage({type:'network-open',id:id}); });
EM_JS(void, web_send, (unsigned id,const uint8_t *data,int size), {
    var packet = HEAPU8.slice(data,data+size);
    postMessage({type:'network-send',id:id,data:packet.buffer},[packet.buffer]);
});
EM_JS(void, web_close, (unsigned id), { postMessage({type:'network-close',id:id}); });
}
extern "C" {
EMSCRIPTEN_KEEPALIVE void BROWSER_NET_PushKey(int scancode,int down) {
    SDL_Event event = {}; event.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    event.key.keysym.scancode = static_cast<SDL_Scancode>(scancode);
    event.key.state = down ? SDL_PRESSED : SDL_RELEASED;
    SDL_PushEvent(&event);
}
EMSCRIPTEN_KEEPALIVE uint8_t *BROWSER_NET_Buffer() { return ingress; }
EMSCRIPTEN_KEEPALIVE void BROWSER_NET_SetClosed(unsigned id) {
    auto found = web_sockets.find(id); if (found != web_sockets.end()) found->second->open = false;
}
EMSCRIPTEN_KEEPALIVE int BROWSER_NET_Inject(unsigned id,int size) {
    auto found = web_sockets.find(id);
    if (found == web_sockets.end() || size < 0 || size > 65535) return 0;
    auto &socket = *found->second;
    if (socket.packets.size() >= 2048 || socket.bytes + size > 4u*1024u*1024u) return 0;
    socket.packets.emplace_back(ingress,ingress+size); socket.bytes += size; socket.ready = 1;
    return 1;
}
}
bool BrowserNet_SocketOpen(UDPsocket socket) { return reinterpret_cast<WebSocket *>(socket)->open; }
UDPsocket BrowserNet_UDPOpen(uint16_t port) {
    auto *socket = new WebSocket; socket->id = next_socket++;
    socket->local.host = SDL_SwapBE32(0x7f000001); socket->local.port = SDL_SwapBE16(port ? port : uint16_t(20000 + socket->id));
    web_sockets[socket->id] = socket;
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
    auto *web = reinterpret_cast<WebSocket *>(socket);
    if (!web->open) { packet->status = 0; return 0; }
    if (channel < 0) web->peer = packet->address;
    web_open(web->id); web_send(web->id,packet->data,packet->len);
    packet->status = packet->len; return 1;
}
int BrowserNet_UDPRecv(UDPsocket socket,UDPpacket *packet) {
    auto *web = reinterpret_cast<WebSocket *>(socket);
    if (web->packets.empty()) { web->ready = 0; return 0; }
    auto data = std::move(web->packets.front()); web->packets.pop_front(); web->bytes -= data.size();
    web->ready = !web->packets.empty();
    if (data.size() > size_t(packet->maxlen)) return 0;
    std::memcpy(packet->data,data.data(),data.size()); packet->len = int(data.size());
    packet->address = web->peer; packet->channel = 0; packet->status = packet->len; return 1;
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
bool BrowserNet_PeerAlive(UDPsocket,const IPaddress &) { return true; }
bool BrowserNet_Attach(UDPsocket,uint16_t,BrowserNetMode) { return false; }
bool BrowserNet_IsVirtual(const IPaddress &) { return false; }
std::string BrowserNet_Status(const std::string &) { return "Browser client: connection is configured on the web page.\n"; }
#endif
