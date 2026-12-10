/* Browser transports on an existing multiplayer UDP socket. GPL-2.0-or-later. */
#ifndef DOSBOX_BROWSERNET_H
#define DOSBOX_BROWSERNET_H
#include <cstddef>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#if defined(C_SDL2_NET) && C_SDL2_NET
#include <SDL2/SDL_net.h>
#elif defined(C_SDL_NET) && C_SDL_NET
#include <SDL_net.h>
#endif
#if (defined(C_SDL2_NET) && C_SDL2_NET) || (defined(C_SDL_NET) && C_SDL_NET)
enum class BrowserNetMode { Ipx, Streamnet, Rollback, Serial };
class BrowserNet {
public:
    static std::shared_ptr<BrowserNet> Create(uint16_t port, BrowserNetMode mode);
    ~BrowserNet();
    static std::shared_ptr<BrowserNet> Adopt(void *engine,uint16_t port,BrowserNetMode mode) {
        return std::shared_ptr<BrowserNet>(new BrowserNet(engine,port,mode));
    }
    bool StartSignaling(const std::string &config);
    void PollSignaling();
    void AllowPublicForwarding() { public_forward=true; }
    int AnswerOffer(uint32_t host,uint16_t port,const std::string &offer,uint8_t *out,size_t capacity);
    bool Feed(const IPaddress &source, const void *data, size_t size);
    int NetworkReceive(IPaddress &destination, void *data, size_t capacity);
    int Receive(uint32_t &peer, void *data, size_t capacity);
    bool Send(uint32_t peer, const void *data, size_t size);
    uint32_t Accept();
    bool Alive(uint32_t peer);
    bool PeerAddress(uint32_t peer, IPaddress &address);
    void Disconnect(uint32_t peer);
    std::string Fingerprint() const;
    uint16_t Port() const { return port; }
    BrowserNetMode Mode() const { return mode; }
    bool BrowserTurn() { return (receive_turn.fetch_add(1,std::memory_order_relaxed) & 1u) != 0; }
private:
    BrowserNet(void *engine, uint16_t p, BrowserNetMode m) : engine(engine), port(p), mode(m) {}
    void *engine;
    uint16_t port;
    BrowserNetMode mode;
    std::atomic<unsigned> receive_turn{0};
    std::shared_ptr<void> signaling_state;
    bool public_forward=false;
};
bool BrowserNet_Attach(UDPsocket socket, uint16_t port, BrowserNetMode mode);
// Reuse the configured game port when a native client joins a browser host.
uint16_t BrowserNet_ClientPort(uint16_t port);
void BrowserNet_PumpForwarder();
int BrowserNet_UDPSend(UDPsocket socket, int channel, UDPpacket *packet);
int BrowserNet_UDPRecv(UDPsocket socket, UDPpacket *packet);
void BrowserNet_UDPClose(UDPsocket socket);
std::string BrowserNet_Status(const std::string &hostname);
bool BrowserNet_IsVirtual(const IPaddress &address);
bool BrowserNet_PeerAlive(UDPsocket socket, const IPaddress &address);
#ifdef EMSCRIPTEN
int BrowserNet_ResolveHost(IPaddress *address,const char *host,uint16_t port);
UDPsocket BrowserNet_UDPOpen(uint16_t port);
int BrowserNet_UDPBind(UDPsocket socket, int channel, const IPaddress *address);
IPaddress *BrowserNet_UDPPeer(UDPsocket socket, int channel);
SDLNet_SocketSet BrowserNet_AllocSet(int count);
void BrowserNet_FreeSet(SDLNet_SocketSet set);
int BrowserNet_AddSocket(SDLNet_SocketSet set, UDPsocket socket);
int BrowserNet_CheckSockets(SDLNet_SocketSet set, uint32_t timeout);
bool BrowserNet_SocketOpen(UDPsocket socket);
#define SDLNet_ResolveHost BrowserNet_ResolveHost
#define SDLNet_UDP_Open BrowserNet_UDPOpen
#define SDLNet_UDP_Bind BrowserNet_UDPBind
#define SDLNet_UDP_GetPeerAddress BrowserNet_UDPPeer
#define SDLNet_AllocSocketSet BrowserNet_AllocSet
#define SDLNet_FreeSocketSet BrowserNet_FreeSet
#define SDLNet_UDP_AddSocket BrowserNet_AddSocket
#define SDLNet_CheckSockets BrowserNet_CheckSockets
#endif

#endif
#endif
