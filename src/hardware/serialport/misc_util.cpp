/*
 *  Copyright (C) 2002-2021  The DOSBox Team
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, write to the Free Software Foundation, Inc.,
 *  51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
 */

/* With major work from sduensin, GranMinigun, kcgen, and Wengier */


#include "config.h"

#if C_MODEM

/*****************************************************************************/
// C++ SDLnet wrapper

#if !defined(__MINGW32__) || defined(__MINGW64_VERSION_MAJOR)
#define WITH_ENET_IMPLEMENTATION
#endif
#if defined(OS2)
#undef WITH_ENET_IMPLEMENTATION
#endif

#if defined(WITH_ENET_IMPLEMENTATION)
 #define ENET_IMPLEMENTATION
 #include "enet.h"
#endif
#include "ipx.h"
#include "logging.h"
#include "misc_util.h"
#include "timer.h"
#include <cassert>
#include <cstring>
#include <limits.h>
#include "browsernet.h"
#include <map>
#include <deque>
#include <algorithm>

#ifdef NATIVESOCKETS
#if defined(WIN32)
#ifndef TCP_NODELAY
#define TCP_NODELAY 0x0001
#endif
#else
#include <netinet/tcp.h>
#include <sys/time.h>
#endif
#endif

#ifdef NATIVESOCKETS
 #define CAPWORD (NETWRAPPER_TCP|NETWRAPPER_TCP_NATIVESOCKET)
#else
 #define CAPWORD NETWRAPPER_TCP
#endif

uint32_t Netwrapper_GetCapabilities()
{
	uint32_t retval=0;
	retval = CAPWORD;
	return retval;
}

static inline int GetTicksDiff(const int64_t new_ticks, const int64_t old_ticks)
{
	assert(new_ticks >= old_ticks);
	assert((new_ticks - old_ticks) <= INT_MAX);
	return static_cast<int>(new_ticks - old_ticks);
}

static inline int GetTicksSince(const int64_t old_ticks)
{
	const auto now = GetTicks();
	assert((now - old_ticks) <= INT_MAX);
	return GetTicksDiff(now, old_ticks);
}

// Constants
constexpr int connection_timeout_ms = 5000;

// --- GENERIC NET INTERFACE -------------------------------------------------

NETClientSocket::NETClientSocket()
{
	// nothing
}

NETClientSocket::~NETClientSocket()
{
	// nothing
}

#ifdef EMSCRIPTEN
// The page establishes the reliable WebTransport/WebRTC serial channel first.
class WebSerialClient final : public NETClientSocket {
    UDPsocket socket = nullptr;
    std::deque<uint8_t> bytes;
    void Poll() {
        if (!socket) { isopen=false; return; }
        isopen = BrowserNet_SocketOpen(socket) && BrowserNet_PeerAlive(socket,*BrowserNet_UDPPeer(socket,0));
        uint8_t data[65535]; UDPpacket packet = {}; packet.data = data; packet.maxlen = sizeof(data);
        while (BrowserNet_UDPRecv(socket,&packet) > 0) {
            const auto *peer=BrowserNet_UDPPeer(socket,0);
            if (packet.address.host!=peer->host || packet.address.port!=peer->port) continue;
            if (bytes.size() + packet.len > 4u*1024u*1024u) { isopen = false; break; }
            bytes.insert(bytes.end(),data,data+packet.len);
        }
    }
public:
    WebSerialClient(const char *destination,uint16_t port) {
        socket = BrowserNet_UDPOpen(BrowserNet_ClientPort(0)); IPaddress address = {};
        if (!socket) return;
        if (SDLNet_ResolveHost(&address,destination,port)!=0) {BrowserNet_UDPClose(socket);socket=nullptr;return;}
        BrowserNet_UDPBind(socket,0,&address);
        isopen = true;
        // Announce the socket even if the native game sends its handshake first.
        UDPpacket packet = {}; uint8_t dummy = 0; packet.data = &dummy;
        BrowserNet_UDPSend(socket,0,&packet);
    }
    WebSerialClient(UDPsocket accepted,const IPaddress& peer,const uint8_t *first,size_t size) {
        socket=accepted;BrowserNet_UDPBind(socket,0,&peer);bytes.insert(bytes.end(),first,first+size);isopen=true;
    }
    ~WebSerialClient() override { BrowserNet_UDPClose(socket); }
    SocketState GetcharNonBlock(uint8_t &value) override {
        Poll(); if (bytes.empty()) return isopen ? SocketState::Empty : SocketState::Closed;
        value = bytes.front(); bytes.pop_front(); return SocketState::Good;
    }
    bool Putchar(uint8_t value) override { return SendArray(&value,1); }
    bool SendArray(const uint8_t *data,size_t size) override {
        if (!isopen || size > 65507) return false;
        UDPpacket packet = {}; packet.data = const_cast<uint8_t *>(data); packet.len = int(size);
        return BrowserNet_UDPSend(socket,0,&packet) == 1;
    }
    bool ReceiveArray(uint8_t *data,size_t &size) override {
        Poll(); size_t n = (std::min)(size,bytes.size());
        for (size_t i = 0; i < n; ++i) { data[i] = bytes.front(); bytes.pop_front(); }
        size = n; return isopen;
    }
    bool GetRemoteAddressString(char *buffer) override {
        const auto *peer=socket?BrowserNet_UDPPeer(socket,0):nullptr;
        std::strcpy(buffer,peer&&SDL_SwapBE32(peer->host)==0x7f000001u?"127.0.0.1":"browser-peer");
        return isopen;
    }
};
// A browser host receives a reliable WebRTC data channel. ENet is unnecessary
// on this path: the updated native peer adapts its UART to the same channel.
class WebSerialServer final : public NETServerSocket {
    UDPsocket socket=nullptr;
    bool handed_off=false;
public:
    explicit WebSerialServer(uint16_t port) {socket=BrowserNet_UDPOpen(port);isopen=socket!=nullptr;}
    ~WebSerialServer() override {if(socket&&!handed_off)BrowserNet_UDPClose(socket);}
    NETClientSocket *Accept() override {
        if(!socket||handed_off)return nullptr;
        uint8_t bytes[65535];UDPpacket packet={};packet.data=bytes;packet.maxlen=sizeof(bytes);
        while(BrowserNet_UDPRecv(socket,&packet)>0){
            if(!BrowserNet_PeerAlive(socket,packet.address))continue;
            handed_off=true;return new WebSerialClient(socket,packet.address,bytes,packet.len);
        }
        return nullptr;
    }
};
#endif

#if defined(WITH_ENET_IMPLEMENTATION) && !defined(EMSCRIPTEN)
namespace {
std::map<ENetHost *,std::weak_ptr<BrowserNet>> serial_bridges;
void serial_flush(ENetHost *host,BrowserNet &browser) {
    uint8_t data[65535]; IPaddress ip = {};
    for (unsigned i = 0; i < 256; ++i) {
        int size = browser.NetworkReceive(ip,data,sizeof(data)); if (size <= 0) break;
        ENetAddress address = {}; uint8_t *mapped = reinterpret_cast<uint8_t *>(&address.host);
        mapped[10] = mapped[11] = 0xff; std::memcpy(mapped+12,&ip.host,4); address.port = SDL_SwapBE16(ip.port);
        ENetBuffer buffer = {}; buffer.data = data; buffer.dataLength = size;
        enet_socket_send(host->socket,&address,&buffer,1);
    }
}
int ENET_CALLBACK serial_intercept(ENetHost *host,void *) {
    auto found = serial_bridges.find(host); if (found == serial_bridges.end()) return 0;
    auto browser = found->second.lock(); if (!browser) return 0;
    const uint8_t *raw = reinterpret_cast<const uint8_t *>(&host->receivedAddress.host);
    static const uint8_t mapped[12] = {0,0,0,0,0,0,0,0,0,0,255,255};
    if (std::memcmp(raw,mapped,12) != 0) return 0;
    IPaddress ip = {}; std::memcpy(&ip.host,raw+12,4); ip.port = SDL_SwapBE16(host->receivedAddress.port);
    return browser->Feed(ip,host->receivedData,host->receivedDataLength) ? 1 : 0;
}
class BrowserSerialClient final : public NETClientSocket {
    ENetHost *host;
    std::shared_ptr<BrowserNet> browser;
    uint32_t peer;
    std::deque<uint8_t> bytes;
    void Poll() {
        browser->PollSignaling();
        ENetEvent event;
        while (enet_host_service(host,&event,0) > 0) {
            if (event.type == ENET_EVENT_TYPE_RECEIVE) enet_packet_destroy(event.packet);
            else if (event.type == ENET_EVENT_TYPE_CONNECT) enet_peer_disconnect_now(event.peer,0);
        }
        uint32_t other;
        while ((other = browser->Accept()) != 0) browser->Disconnect(other);
        uint8_t data[65535]; uint32_t source;
        for (unsigned i = 0; i < 256; ++i) {
            int size = browser->Receive(source,data,sizeof(data)); if (size <= 0) break;
            if (source != peer) continue;
            if (bytes.size() + size > 4u*1024u*1024u) { browser->Disconnect(peer); break; }
            bytes.insert(bytes.end(),data,data+size);
        }
        serial_flush(host,*browser); isopen = browser->Alive(peer);
    }
public:
    BrowserSerialClient(ENetHost *host,std::shared_ptr<BrowserNet> browser,uint32_t peer) : host(host),browser(std::move(browser)),peer(peer) { isopen = true; }
    ~BrowserSerialClient() override { browser->Disconnect(peer); serial_bridges.erase(host); enet_host_destroy(host); }
    SocketState GetcharNonBlock(uint8_t &value) override {
        Poll(); if (bytes.empty()) return isopen ? SocketState::Empty : SocketState::Closed;
        value = bytes.front(); bytes.pop_front(); return SocketState::Good;
    }
    bool Putchar(uint8_t value) override { return SendArray(&value,1); }
    bool SendArray(const uint8_t *data,size_t size) override {
        Poll(); if (!isopen || !browser->Send(peer,data,size)) return false;
        serial_flush(host,*browser); return true;
    }
    bool ReceiveArray(uint8_t *data,size_t &size) override {
        Poll(); size_t n = (std::min)(size,bytes.size());
        for (size_t i = 0; i < n; ++i) { data[i] = bytes.front(); bytes.pop_front(); }
        size = n; return isopen || n;
    }
    bool GetRemoteAddressString(char *buffer) override {
        IPaddress address = {};
        if (!browser->PeerAddress(peer,address)) { buffer[0] = 0; return false; }
        const uint8_t *ip = reinterpret_cast<const uint8_t *>(&address.host);
        std::snprintf(buffer,INET_ADDRSTRLEN,"%u.%u.%u.%u",ip[0],ip[1],ip[2],ip[3]); return isopen;
    }
};
}
#endif

#ifndef EMSCRIPTEN
class NativeRtcSerialClient final : public NETClientSocket {
    UDPsocket socket=nullptr;
    IPaddress peer={};
    std::deque<uint8_t> bytes;
    void Poll(){
        if(!socket)return;
        uint8_t data[65535];UDPpacket packet={};packet.data=data;packet.maxlen=sizeof(data);
        while(BrowserNet_UDPRecv(socket,&packet)>0){
            if(bytes.size()+packet.len>4u*1024u*1024u){isopen=false;return;}
            bytes.insert(bytes.end(),data,data+packet.len);
        }
        isopen=BrowserNet_PeerAlive(socket,peer);
    }
public:
    explicit NativeRtcSerialClient(uint16_t port){
        if(SDLNet_Init()!=0)return;
        socket=SDLNet_UDP_Open(BrowserNet_ClientPort(0));
        if(!socket||!BrowserNet_Attach(socket,0,BrowserNetMode::Serial))return;
        SDLNet_ResolveHost(&peer,"127.0.0.1",port);SDLNet_UDP_Bind(socket,0,&peer);isopen=true;
    }
    ~NativeRtcSerialClient() override {if(socket)BrowserNet_UDPClose(socket);}
    SocketState GetcharNonBlock(uint8_t &value) override {Poll();if(bytes.empty())return isopen?SocketState::Empty:SocketState::Closed;value=bytes.front();bytes.pop_front();return SocketState::Good;}
    bool Putchar(uint8_t value) override {return SendArray(&value,1);}
    bool SendArray(const uint8_t *data,size_t size) override {
        Poll();if(!isopen||size>65507)return false;
        UDPpacket packet={};packet.address=peer;packet.data=const_cast<uint8_t *>(data);packet.len=int(size);
        return BrowserNet_UDPSend(socket,-1,&packet)==1;
    }
    bool ReceiveArray(uint8_t *data,size_t &size) override {Poll();size=(std::min)(size,bytes.size());for(size_t i=0;i<size;i++){data[i]=bytes.front();bytes.pop_front();}return isopen;}
    bool GetRemoteAddressString(char *buffer) override {std::strcpy(buffer,"browser-host");return isopen;}
};
#endif

NETClientSocket *NETClientSocket::NETClientFactory(SocketTypesE socketType,
                                                   const char *destination,
                                                   uint16_t port)
{
#ifdef EMSCRIPTEN
    if (socketType == SOCKET_TYPE_TCP || socketType == SOCKET_TYPE_ENET) return new WebSerialClient(destination,port);
#endif
#ifndef EMSCRIPTEN
    const char *browser_mode=std::getenv("NN_BROWSER_CLIENT");
    if(browser_mode && std::strcmp(browser_mode,"serial")==0 && (socketType==SOCKET_TYPE_TCP||socketType==SOCKET_TYPE_ENET))return new NativeRtcSerialClient(port);
#endif
	switch (socketType) {
	case SOCKET_TYPE_TCP: return new TCPClientSocket(destination, port);

#if defined(WITH_ENET_IMPLEMENTATION)
	case SOCKET_TYPE_ENET: return new ENETClientSocket(destination, port);
#endif

	case SOCKET_TYPE_NAMEDPIPE: return new NamedPipeClientSocket(destination);

	default: return nullptr;
	}
	return nullptr;
}

void NETClientSocket::FlushBuffer()
{
	if (sendbufferindex) {
		if (!SendArray(sendbuffer.data(), sendbufferindex))
			return;
		sendbufferindex = 0;
	}
}

void NETClientSocket::SetSendBufferSize(size_t n)
{
	sendbuffer.resize(n);
	assert(sendbuffer.size() == n);
	sendbufferindex = 0;
}

bool NETClientSocket::SendByteBuffered(uint8_t val)
{
	if (sendbuffer.empty())
		return false;

	// sanity check to prevent empty unsigned wrap-around
	assert(sendbuffer.size());
	if (sendbufferindex < (sendbuffer.size() - 1)) {
		sendbuffer[sendbufferindex] = val;
		sendbufferindex++;
		return true;
	}

	// sanity check to prevent index underflow
	assert(sendbufferindex < sendbuffer.size());

	// buffer is full, get rid of it
	sendbuffer[sendbufferindex] = val;
	sendbufferindex = 0;
	return SendArray(sendbuffer.data(), sendbuffer.size());
}

NETServerSocket::NETServerSocket()
{}

NETServerSocket::~NETServerSocket()
{}

NETServerSocket *NETServerSocket::NETServerFactory(SocketTypesE socketType,
                                                   uint16_t port,
                                                   const char *bindTarget)
{
#ifdef EMSCRIPTEN
    if(socketType==SOCKET_TYPE_TCP||socketType==SOCKET_TYPE_ENET)return new WebSerialServer(port);
#endif
	switch (socketType) {
	case SOCKET_TYPE_TCP: return new TCPServerSocket(port);

#if defined(WITH_ENET_IMPLEMENTATION)
	case SOCKET_TYPE_ENET: return new ENETServerSocket(port);
#endif

	case SOCKET_TYPE_NAMEDPIPE: return new NamedPipeServerSocket(bindTarget ? bindTarget : "");

	default: return nullptr;
	}
	return nullptr;
}

// --- ENet UDP NET INTERFACE ------------------------------------------------

#if defined(WITH_ENET_IMPLEMENTATION)
class enet_manager_t {
public:
	enet_manager_t()
	{
		if (already_tried_once)
			return;
		already_tried_once = true;
		LOG_MSG("ENET: The reliable UDP networking substem version: %d.%d.%d",
		         ENET_VERSION_MAJOR, ENET_VERSION_MINOR, ENET_VERSION_PATCH);
		is_initialized = enet_initialize() == 0;
		if (is_initialized)
			LOG_MSG("ENET: Initialized successfully");
		else
			LOG_MSG("ENET: failed to initialize ENet\n");
	}

	~enet_manager_t()
	{
		if (!is_initialized)
			return;

		assert(already_tried_once);
		enet_deinitialize();
		is_initialized = false;
		LOG_MSG("ENET: Shutting down the ENet subsystem");
	}

	bool IsInitialized() const { return is_initialized; }

private:
	bool already_tried_once = false;
	bool is_initialized = false;
};

bool NetWrapper_InitializeENET()
{
	static enet_manager_t enet_manager;
	return enet_manager.IsInitialized();
}

ENETServerSocket::ENETServerSocket(uint16_t port)
{
	if (!NetWrapper_InitializeENET())
		return;

	address.host = ENET_HOST_ANY;
	address.port = port;

	if (host) {
		LOG_MSG("ENET: Resetting server socket");
		enet_host_destroy(host);
		host = nullptr;
	}

	assert(!host);
	host = enet_host_create(&address, // create a host
	                        1, // only allow 1 client to connect
	                        1, // allow 1 channel to be used, 0
	                        0, // assume any amount of incoming bandwidth
	                        0  // assume any amount of outgoing bandwidth
	);
	if (host) {
		LOG_MSG("ENET: Server listening on port %d", port);
#ifndef EMSCRIPTEN
        browser = BrowserNet::Create(port,BrowserNetMode::Serial);
        if (browser) { serial_bridges[host] = browser; host->intercept = serial_intercept; }
#endif
	} else {
		LOG_MSG("ENET: Failed to create server on port %d", port);
		assert(!isopen);
		return;
	}
	isopen = true;
}

ENETServerSocket::~ENETServerSocket()
{
	// We don't destroy 'host' after passing it to a client, it needs to live.
	if (host && !nowClient) {
		assert(isopen);
#ifndef EMSCRIPTEN
        serial_bridges.erase(host);
#endif
		enet_host_destroy(host);
		host = nullptr;
		LOG_MSG("ENET: Stopping the server on port %u", address.port);
	}
	isopen = false;
}

// convert an ENet address to a string
static char *enet_address_to_string(const ENetAddress &address)
{
	static char ip_buf[INET_ADDRSTRLEN];
    #if !defined(_WIN32_WINDOWS)
	enet_address_get_host_ip_new(&address, ip_buf, sizeof(ip_buf));
    #else
    ip_buf[0] = 0;
    #endif
	return ip_buf;
}

NETClientSocket *ENETServerSocket::Accept()
{
#ifndef EMSCRIPTEN
    if(browser)browser->PollSignaling();
    if (browser) serial_flush(host,*browser);
#endif
	ENetEvent event;
	while (enet_host_service(host, &event, 0) > 0) {
		switch (event.type) {
		case ENET_EVENT_TYPE_CONNECT:
			// Log the connection's IP address and port
			LOG_MSG("ENET: Incoming connection from client %s:%u",
			         enet_address_to_string(event.peer->address),
			         event.peer->address.port);
#ifndef EMSCRIPTEN
            serial_bridges.erase(host); host->intercept = nullptr; browser.reset();
#endif
			nowClient = true;
			return new ENETClientSocket(host);
			break;

		case ENET_EVENT_TYPE_RECEIVE:
			enet_packet_destroy(event.packet);
			break;

		case ENET_EVENT_TYPE_DISCONNECT:
		case ENET_EVENT_TYPE_DISCONNECT_TIMEOUT: isopen = false; break;

		default: break;
		}
	}

#ifndef EMSCRIPTEN
    if (browser) {
        serial_flush(host,*browser);
        uint32_t peer = browser->Accept();
        if (peer) { nowClient = true; return new BrowserSerialClient(host,browser,peer); }
    }
#endif
	return nullptr;
}

ENETClientSocket::ENETClientSocket(const char *destination, uint16_t port)
{
	if (!NetWrapper_InitializeENET())
		return;

	if (client) {
		LOG_MSG("ENET: Resetting connection");
		enet_host_destroy(client);
		client = nullptr;
	}
	assert(!client);
	client = enet_host_create(nullptr, // create a client host
	                          1,       // only allow 1 outgoing connection
	                          1,       // allow 1 channel to be used, 0
	                          0,       // assume any amount of incoming bandwidth
	                          0        // assume any amount of outgoing bandwidth
	);
	if (client == nullptr) {
		LOG_MSG("ENET: Unable to create socket to %s:%u",
		            destination, port);
		return;
	}

	enet_address_set_host(&address, destination);
	address.port = port;
	peer = enet_host_connect(client, &address, 1, 0);
	if (peer) {
		LOG_MSG("ENET: Initiating connection to server %s:%u",
		         destination, port);
	} else {
		enet_host_destroy(client);
		client = nullptr;
		LOG_MSG("ENET: Unable to connect to server %s:%u",
		            destination, port);
		return;
	}

#ifndef ENET_BLOCKING_CONNECT
	// Start connection timeout clock.
	connectStart = GetTicks();
	connecting   = true;
#else
	ENetEvent event;
	// Wait up to 5 seconds for the connection attempt to succeed.
	if (enet_host_service(client, &event, connection_timeout_ms) > 0 &&
	    event.type == ENET_EVENT_TYPE_CONNECT) {
		LOG_MSG("ENET: Established connection to server %s:%u",
		         destination, port);
	} else {
		LOG_MSG("ENET: Failed connecting to server %s:%u",
		            destination, port);
		enet_peer_reset(peer);
		enet_host_destroy(client);
		client = nullptr;
		return;
	}
#endif

	isopen = true;
}

ENETClientSocket::ENETClientSocket(ENetHost *host)
{
	assert(host);
	client  = host;
	peer    = &client->peers[0];
	/* The client's address (this was the server's own address, "::", so the null modem's nonlocal:0 check refused
	 * even connections from 127.0.0.1) */
	address = peer->address;
	isopen  = true;
	LOG_MSG("ENET: Established connection to client %s:%u",
	         enet_address_to_string(peer->address), peer->address.port);
}

ENETClientSocket::~ENETClientSocket()
{
	if (isopen) {
		assert(peer);
		enet_peer_reset(peer);
		enet_host_destroy(client);
		LOG_MSG("ENET: Closed connection to client %s:%u",
		         enet_address_to_string(peer->address), peer->address.port);
		client = nullptr;
		isopen = false;
	}
}

SocketState ENETClientSocket::GetcharNonBlock(uint8_t &val)
{
	updateState();

	if (receiveBuffer.size()) {
		val = receiveBuffer.front();
		receiveBuffer.pop();
		return SocketState::Good;
	}

	return SocketState::Empty;
}

bool ENETClientSocket::Putchar(uint8_t val)
{
	updateState();

	const auto packet = enet_packet_create(&val, 1, ENET_PACKET_FLAG_RELIABLE);

	// Is the packet OK?
	if (packet == nullptr) {
		LOG_MSG("ENET: Failed creating packet");
		return false;
	}

	// Did the packet send successfully?
	assert(peer);
	if (enet_peer_send(peer, 0, packet) < 0) {
		LOG_MSG("ENET: Failed sending packet to peer %s:%u",
		            enet_address_to_string(peer->address),
		            peer->address.port);
		enet_packet_destroy(packet);
		return false;
	}

	updateState();
	return isopen;
}

bool ENETClientSocket::SendArray(const uint8_t *data, size_t n)
{
	updateState();

	// The UDP protocol sets a maximum packt size of 65535 bytes:
	// an 8-byte header and 65,527-byte payload.
	const auto packet_bytes = (uint16_t)n;

	const auto packet = enet_packet_create(data, packet_bytes, ENET_PACKET_FLAG_RELIABLE);

	// Is the packet OK?
	if (packet == nullptr) {
		LOG_MSG("ENET: Failed creating %u-byte packet", packet_bytes);
		return false;
	}

	// Did the packet send successfully?
	assert(peer);
	if (enet_peer_send(peer, 0, packet) < 0) {
		LOG_MSG("ENET: Failed sending %u-byte packet to peer %s:%u",
		            packet_bytes, enet_address_to_string(peer->address),
		            peer->address.port);
		enet_packet_destroy(packet);
		return false;
	}

	updateState();
	return isopen;
}

bool ENETClientSocket::ReceiveArray(uint8_t *data, size_t &n)
{
	size_t x = 0;

	// Prime the pump.
	updateState();

#if 0
	// This block is how the SDLNet documentation says the TCP code should behave.

	// The SDL TCP code doesn't wait if there is no pending data.
	if (receiveBuffer.empty()) {
	        n = 0;
	        return isopen;
	}

	// SDLNet_TCP_Recv says it blocks until it receives "n" bytes.
	// Based on the softmodem code, I'm not sure this is true.
	while (isopen && x < n) {
	        if (!receiveBuffer.empty()) {
	                data[x++] = receiveBuffer.front();
	                receiveBuffer.pop();
	        }
	        updateState();
	}
#else
	// This block is how softmodem.cpp seems to expect the code to behave.
	// Needless to say, not following the docs seems to work better.  :-)

	while (isopen && x < n && !receiveBuffer.empty()) {
		data[x++] = receiveBuffer.front();
		receiveBuffer.pop();
		updateState();
	}

	n = x;
#endif

	return isopen;
}

bool ENETClientSocket::GetRemoteAddressString(char *buffer)
{
	updateState();
	assert(buffer);
    #if !defined(_WIN32_WINDOWS)
	/* An IPv4 peer of the dual-stack socket comes as ::ffff:a.b.c.d (and ::1 is the loopback): written as a.b.c.d,
	 * which the INET_ADDRSTRLEN buffers callers pass can hold. */
	const uint8_t *a = (const uint8_t*)&address.host;
	static const uint8_t mapped[12] = { 0,0,0,0,0,0,0,0,0,0,0xff,0xff }, loop6[16] = { 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 };
	if (memcmp(a,loop6,16) == 0) strcpy(buffer,"127.0.0.1");
	else if (memcmp(a,mapped,12) == 0) snprintf(buffer,16,"%u.%u.%u.%u",a[12],a[13],a[14],a[15]);
	else enet_address_get_host_ip(&address, buffer, 16);
    #else
    buffer[0] = 0;
    #endif
	return true;
}

void ENETClientSocket::updateState()
{
	if (!isopen || !client)
		return;

	ENetEvent event;
	while (enet_host_service(client, &event, 0) > 0) {
		switch (event.type) {
#ifndef ENET_BLOCKING_CONNECT
		case ENET_EVENT_TYPE_CONNECT:
			connecting = false;
			assert(event.peer);
			LOG_MSG("ENET: Established connection to server %s:%u",
			         enet_address_to_string(event.peer->address),
			         event.peer->address.port);
			break;
#endif
		case ENET_EVENT_TYPE_RECEIVE:
			assert(event.packet);
			for (size_t x = 0; x < event.packet->dataLength; x++) {
				receiveBuffer.push(event.packet->data[x]);
			}
			enet_packet_destroy(event.packet);
			break;

		case ENET_EVENT_TYPE_DISCONNECT:
		case ENET_EVENT_TYPE_DISCONNECT_TIMEOUT: isopen = false; break;

		default: break;
		}
	}

#ifndef ENET_BLOCKING_CONNECT
	if (connecting) {
		// Check for timeout.
		if (GetTicksSince(connectStart) > connection_timeout_ms) {
			assert(peer);
			LOG_MSG("ENET: Timed out after %.1f seconds waiting for server %s:%u",
			            connection_timeout_ms / 1000.0,
			            enet_address_to_string(peer->address),
			            peer->address.port);
			enet_peer_reset(peer);
			enet_host_destroy(client);
			client = nullptr;
			connecting = false;
			isopen     = false;
		}
	}
#endif
}
#endif

// --- TCP NET INTERFACE -----------------------------------------------------

class sdl_net_manager_t {
public:
	sdl_net_manager_t()
	{
		if (already_tried_once)
			return;
		already_tried_once = true;

		is_initialized = SDLNet_Init() != -1;
		if (is_initialized)
			LOG_MSG("SDLNET: Initialized SDL network subsystem");
		else
			LOG_MSG("SDLNET: failed to initialize SDL network subsystem: %s\n",
			            SDLNet_GetError());
	}

	~sdl_net_manager_t()
	{
		if (!is_initialized)
			return;

		assert(already_tried_once);
		is_initialized = false;
		SDLNet_Quit();
	}

	bool IsInitialized() const { return is_initialized; }

private:
	bool already_tried_once = false;
	bool is_initialized = false;
};

bool NetWrapper_InitializeSDLNet()
{
	static sdl_net_manager_t sdl_net_manager;
	return sdl_net_manager.IsInitialized();
}

#ifdef NATIVESOCKETS
// SDL_net gives no public way to reach the underlying socket for a
// TCPsocket it opened/accepted itself, but its private layout is exactly
// _TCPsocketX (same trick the platformsocket constructor below uses in
// reverse) - so this is safe. Nagle otherwise adds tens to hundreds of ms
// of stall on a real network link when combined with a peer's delayed ACK;
// harmless to skip on loopback, but every caller here (nullmodem, softmodem,
// extlpt transport:tcp) is a small-message request/response protocol that
// never benefits from Nagle's coalescing.
static void SetTcpNoDelay(TCPsocket sock)
{
	if (!sock) return;
	int flag = 1;
	setsockopt(((_TCPsocketX *)sock)->channel, IPPROTO_TCP, TCP_NODELAY,
	           (const char *)&flag, sizeof(flag));
}

// Bound a blocking send() so a peer that has stopped reading (full receive
// window) fails the write instead of hanging the emulator core forever. Ample
// for any live small-message link; a stall this long is a dead connection.
static void SetTcpSendTimeout(TCPsocket sock)
{
	if (!sock) return;
	const SOCKET fd = ((_TCPsocketX *)sock)->channel;
#if defined(WIN32)
	DWORD ms = 15000;
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char *)&ms, sizeof(ms));
#else
	struct timeval tv;
	tv.tv_sec = 15;
	tv.tv_usec = 0;
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

TCPClientSocket::TCPClientSocket(int platformsocket)
{
	if (!NetWrapper_InitializeSDLNet())
		return;

	nativetcpstruct = new _TCPsocketX;
	mysock = (TCPsocket)nativetcpstruct;

	// fill the SDL socket manually
	nativetcpstruct->ready = 0;
	nativetcpstruct->sflag = 0;
	nativetcpstruct->channel = platformsocket;
	sockaddr_in		sa;
	socklen_t		sz;
	sz=sizeof(sa);
	if(getpeername(platformsocket, (sockaddr *)(&sa), &sz)==0) {
		nativetcpstruct->remoteAddress.host = /*ntohl(*/sa.sin_addr.s_addr;//);
		nativetcpstruct->remoteAddress.port = /*ntohs(*/sa.sin_port;//);
	}
	else {
		mysock = nullptr;
		return;
	}
	sz=sizeof(sa);
	if(getsockname(platformsocket, (sockaddr *)(&sa), &sz)==0) {
		(nativetcpstruct)->localAddress.host = /*ntohl(*/ sa.sin_addr.s_addr; //);
		(nativetcpstruct)->localAddress.port = /*ntohs(*/ sa.sin_port; //);
	}
	else {
		mysock = nullptr;
		return;
	}
	if(mysock) {
		listensocketset = SDLNet_AllocSocketSet(1);
		if(!listensocketset) return;
		SDLNet_TCP_AddSocket(listensocketset, mysock);
		isopen=true;
		return;
	}
	return;
}
#endif // NATIVESOCKETS

TCPClientSocket::TCPClientSocket(TCPsocket source)
{
	if (!NetWrapper_InitializeSDLNet())
		return;

	if (source) {
		mysock = source;
		listensocketset = SDLNet_AllocSocketSet(1);
		if(!listensocketset) return;
		SDLNet_TCP_AddSocket(listensocketset, source);
#ifdef NATIVESOCKETS
		SetTcpNoDelay(mysock);
		SetTcpSendTimeout(mysock);
#endif
		isopen=true;
	}
}

TCPClientSocket::TCPClientSocket(const char *destination, uint16_t port)
{
	if (!NetWrapper_InitializeSDLNet())
		return;

	IPaddress openip;
	//Ancient versions of SDL_net had this as char*. People still appear to be using this one.
	if (!SDLNet_ResolveHost(&openip,const_cast<char*>(destination),port)) {
		listensocketset = SDLNet_AllocSocketSet(1);
		if(!listensocketset) return;
		mysock = SDLNet_TCP_Open(&openip);
		if (!mysock)
			return;
		SDLNet_TCP_AddSocket(listensocketset, mysock);
#ifdef NATIVESOCKETS
		SetTcpNoDelay(mysock);
		SetTcpSendTimeout(mysock);
#endif
		isopen=true;
	}
}

TCPClientSocket::~TCPClientSocket()
{
#ifdef NATIVESOCKETS
	delete nativetcpstruct;
#endif
	if(mysock) {
		if(listensocketset)
			SDLNet_TCP_DelSocket(listensocketset, mysock);
		SDLNet_TCP_Close(mysock);
		LOG_MSG("SDLNET: Closed client TCP listening socket");
	}

	if(listensocketset) SDLNet_FreeSocketSet(listensocketset);
}

bool TCPClientSocket::GetRemoteAddressString(char *buffer)
{
	IPaddress *remote_ip;
	uint8_t b1, b2, b3, b4;
	remote_ip=SDLNet_TCP_GetPeerAddress(mysock);
	if(!remote_ip) return false;
	b4=remote_ip->host>>24;
	b3=(remote_ip->host>>16)&0xff;
	b2=(remote_ip->host>>8)&0xff;
	b1=remote_ip->host&0xff;
	sprintf((char*)buffer,"%u.%u.%u.%u",b1,b2,b3,b4);
	return true;
}

bool TCPClientSocket::ReceiveArray(uint8_t *data, size_t &n)
{
	assert(data);
	if (SDLNet_CheckSockets(listensocketset, 0)) {
		const int result = SDLNet_TCP_Recv(mysock, data, static_cast<int>(n));
		if(result < 1) {
			isopen = false;
			n = 0;
			return false;
		} else {
			n = result;
			return true;
		}
	} else {
		n = 0;
		return true;
	}
}

SocketState TCPClientSocket::GetcharNonBlock(uint8_t &val)
{
	SocketState state = SocketState::Empty;
	if(SDLNet_CheckSockets(listensocketset,0))
	{
		if (SDLNet_TCP_Recv(mysock, &val, 1) == 1)
			state = SocketState::Good;
		else {
			isopen = false;
			state = SocketState::Closed;
		}
	}
	return state;
}

bool TCPClientSocket::Putchar(uint8_t val)
{
	return SendArray(&val, 1);
}

bool TCPClientSocket::SendArray(const uint8_t *data, const size_t n)
{
	assert(data);
	if (SDLNet_TCP_Send(mysock, data, static_cast<int>(n))
	    != static_cast<int>(n)) {
		isopen = false;
		return false;
	}
	return true;
}

TCPServerSocket::TCPServerSocket(const uint16_t port)
{
	isopen = false;
	mysock = nullptr;

	if (!NetWrapper_InitializeSDLNet())
		return;

	if (port) {
		IPaddress listen_ip;
		SDLNet_ResolveHost(&listen_ip, nullptr, port);
		mysock = SDLNet_TCP_Open(&listen_ip);
		if (!mysock)
			return;
	} else {
		return;
	}
	isopen = true;
}

TCPServerSocket::~TCPServerSocket()
{
	if (mysock) {
		SDLNet_TCP_Close(mysock);
		LOG_MSG("SDLNET: closed server TCP listening socket");
	}
}

NETClientSocket *TCPServerSocket::Accept()
{
	TCPsocket new_tcpsock;

	new_tcpsock=SDLNet_TCP_Accept(mysock);
	if(!new_tcpsock) {
		//printf("SDLNet_TCP_Accept: %s\n", SDLNet_GetError());
		return nullptr;
	}
	
	return new TCPClientSocket(new_tcpsock);
}

// --- LOCAL NAMED PIPE / AF_UNIX NET INTERFACE -----------------------------

NamedPipeClientSocket::NamedPipeClientSocket(const char *path)
{
	LocalPipeOpenResult r = LocalPipe_Open(path ? path : "", /*serverMode*/false);
	if (r.handle == LOCALPIPE_INVALID) {
		LOG_MSG("NAMEDPIPE: %s", r.error.c_str());
		return;
	}
	handle = r.handle;
	LocalPipe_SetNonBlocking(handle);
	isopen = true;
}

NamedPipeClientSocket::NamedPipeClientSocket(localpipe_t alreadyConnected)
{
	handle = alreadyConnected;
	if (handle != LOCALPIPE_INVALID) {
		LocalPipe_SetNonBlocking(handle);
		isopen = true;
	}
}

NamedPipeClientSocket::~NamedPipeClientSocket()
{
	LocalPipe_Close(handle);
	handle = LOCALPIPE_INVALID;
}

SocketState NamedPipeClientSocket::GetcharNonBlock(uint8_t &val)
{
	uint8_t b;
	long g = LocalPipe_Recv(handle, &b, 1);
	if (g < 0) { isopen = false; return SocketState::Closed; }
	if (g == 0) return SocketState::Empty;
	val = b;
	return SocketState::Good;
}

bool NamedPipeClientSocket::SendArray(const uint8_t *data, size_t n)
{
	// Best-effort: a local pipe/socket almost never refuses a small write,
	// but spin briefly if it does rather than dropping bytes.
	size_t done = 0;
	int spins = 0;
	while (done < n) {
		long put = LocalPipe_Send(handle, data + done, n - done);
		if (put < 0) { isopen = false; return false; }
		if (put == 0) {
			if (++spins > 1000) { isopen = false; return false; } // ~1s
			SDL_Delay(1);
			continue;
		}
		done += (size_t)put;
		spins = 0;
	}
	return true;
}

bool NamedPipeClientSocket::ReceiveArray(uint8_t *data, size_t &n)
{
	long g = LocalPipe_Recv(handle, data, n);
	if (g < 0) { isopen = false; n = 0; return false; }
	n = (size_t)g;
	return true;
}

bool NamedPipeClientSocket::Putchar(uint8_t val)
{
	return SendArray(&val, 1);
}

bool NamedPipeClientSocket::GetRemoteAddressString(char *buffer)
{
	// A local pipe peer is by definition on this host; report a loopback
	// address so callers applying a "localhost only" policy accept it.
	strcpy(buffer, "127.0.0.1");
	return true;
}

NamedPipeServerSocket::NamedPipeServerSocket(const char *path)
	: bindpath(path ? path : "")
{
	std::string err;
	listener = LocalPipe_Listen(bindpath, &err);
	if (listener == LOCALPIPE_INVALID) {
		LOG_MSG("NAMEDPIPE: %s", err.c_str());
		return;
	}
	isopen = true;
}

NamedPipeServerSocket::~NamedPipeServerSocket()
{
	LocalPipe_Close(listener);
	listener = LOCALPIPE_INVALID;
	LocalPipe_Unlink(bindpath); // POSIX: don't leave the socket file behind
}

NETClientSocket *NamedPipeServerSocket::Accept()
{
	bool consumed = false;
	localpipe_t c = LocalPipe_TryAccept(listener, &consumed);
	if (c == LOCALPIPE_INVALID) return nullptr;
	if (consumed) listener = LOCALPIPE_INVALID; // Windows: the handle became the client
	return new NamedPipeClientSocket(c);
}

/* Remote play (src/hardware/remoteplay.cpp): bigger kernel buffers for an SDL_net UDP socket. SDL_net gives no way to
 * the native socket, but both SDL_net 1.2 and 2 keep it right after the "ready" field of struct _UDPsocket. An 800x600
 * frame is a burst of a hundred datagrams and more; the default buffers (64 KB on Windows, 208 KB on Linux) dropped part
 * of it whenever the receiver was busy for a few milliseconds, and loss makes the host pace its video. */
#if defined(NATIVESOCKETS) && !defined(EMSCRIPTEN)
void NetWrapper_WidenUdpBuffers(UDPsocket sock, int bytes)
{
	if (!sock) return;
	struct UdpSocketPrefix { int ready; SOCKET channel; };
	const SOCKET fd = ((UdpSocketPrefix *)sock)->channel;
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, (const char *)&bytes, sizeof(bytes));
	setsockopt(fd, SOL_SOCKET, SO_SNDBUF, (const char *)&bytes, sizeof(bytes));
}
#else
void NetWrapper_WidenUdpBuffers(UDPsocket, int) { }
#endif

#endif // #if C_MODEM
