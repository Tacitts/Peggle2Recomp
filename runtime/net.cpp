// Network (NetDll_*) imports.
//
// The offline title still requires RakPeer::Startup to create and bind a VDP
// socket. Keep its address and handle in memory. No host port or packets are
// needed for single-player, and refusing the bind breaks game initialization.
//
// Every NetDll_ function takes a leading `caller` argument (r3); the BSD arguments follow.
// Guest sockaddr_in = host layout except sin_family, which is big-endian on the guest.
#include "runtime.h"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <unordered_map>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
constexpr uint32_t WSAEINVAL = 10022;
constexpr uint32_t WSAENETDOWN = 10050;
#endif

constexpr uint32_t XNET_GET_XNADDR_NONE = 0x00000001;
constexpr uint32_t kSocketError = 0xFFFFFFFF;

namespace
{
    constexpr int kVdpProtocol = 254;

    struct GuestSocket
    {
        uint16_t portBe = 0;
        uint8_t raw[16]{};
        bool bound = false;
    };

    std::mutex g_lock;
    std::condition_variable g_closed;
    std::unordered_map<uint32_t, GuestSocket> g_sockets;
    uint32_t g_nextSocket = 0x100;

    bool IsOpen(uint32_t id)
    {
        std::lock_guard<std::mutex> guard(g_lock);
        return g_sockets.contains(id);
    }
}

IMPORT(NetDll_XNetStartup) { ctx.r3.u64 = 0; }
IMPORT(NetDll_XNetCleanup) { ctx.r3.u64 = 0; }

// int WSAStartup(caller, u16 version, WSADATA*)
IMPORT(NetDll_WSAStartup)
{
    if (uint32_t data = ctx.r5.u32)
    {
        memset(GuestPtr(data), 0, 0x190);
        Store16(data + 0, uint16_t(ctx.r4.u32));   // wVersion
        Store16(data + 2, 0x0202);                 // wHighVersion
    }
    ctx.r3.u64 = 0;
}
IMPORT(NetDll_WSACleanup) { ctx.r3.u64 = 0; }

// DWORD XNetGetTitleXnAddr(caller, XNADDR* addr): no network, but the Ethernet MAC is
// always reported, as on hardware. XNADDR: +0 ina, +4 inaOnline, +8 wPortOnline,
// +10 abEnet[6], +16 abOnline[20]. RakNet derives its GUID from abEnet and fails startup
// with Reason=10 (COULD_NOT_GENERATE_GUID) when it is all zero.
IMPORT(NetDll_XNetGetTitleXnAddr)
{
    if (uint32_t a = ctx.r4.u32)
    {
        memset(GuestPtr(a), 0, 0x24);
        static const uint8_t kMac[6] = { 0x02, 0x50, 0x32, 0x00, 0x00, 0x01 };   // locally administered
        memcpy(GuestPtr(a + 10), kMac, 6);
    }
    ctx.r3.u64 = XNET_GET_XNADDR_NONE;
}

// DWORD XNetGetEthernetLinkStatus(caller): 0 = no link
IMPORT(NetDll_XNetGetEthernetLinkStatus) { ctx.r3.u64 = 0; }

// ---- Sockets ------------------------------------------------------------------------------
IMPORT(NetDll_socket)
{
    const uint32_t protocol = ctx.r6.u32;
    if (ctx.r4.u32 != AF_INET || ctx.r5.u32 != SOCK_DGRAM ||
        (protocol != kVdpProtocol && protocol != IPPROTO_UDP && protocol != 0))
    {
        ctx.r3.u64 = kSocketError;
        return;
    }
    std::lock_guard<std::mutex> guard(g_lock);
    const uint32_t id = g_nextSocket;
    g_nextSocket += 4;
    g_sockets.emplace(id, GuestSocket{});
    ctx.r3.u64 = id;
}

IMPORT(NetDll_closesocket)
{
    std::lock_guard<std::mutex> guard(g_lock);
    ctx.r3.u64 = g_sockets.erase(ctx.r4.u32) ? 0 : kSocketError;
    g_closed.notify_all();
}

IMPORT(NetDll_bind)
{
    const uint32_t id = ctx.r4.u32, addr = ctx.r5.u32;
    std::lock_guard<std::mutex> guard(g_lock);
    auto it = g_sockets.find(id);
    if (it == g_sockets.end() || it->second.bound || !addr ||
        ctx.r6.u32 < sizeof(sockaddr_in) || Load16(addr) != AF_INET)
    {
        ctx.r3.u64 = kSocketError;
        return;
    }
    auto& socket = it->second;
    memcpy(socket.raw, GuestPtr(addr), 16);
    memcpy(&socket.portBe, socket.raw + 2, 2);
    socket.bound = true;
    Log("[net] offline socket 0x%X, guest port %u (no host socket)", id, unsigned(ntohs(socket.portBe)));
    ctx.r3.u64 = 0;
}

IMPORT(NetDll_getsockname)
{
    const uint32_t addr = ctx.r5.u32, len = ctx.r6.u32;
    std::lock_guard<std::mutex> guard(g_lock);
    auto it = g_sockets.find(ctx.r4.u32);
    if (it == g_sockets.end() || !it->second.bound || !addr || (len && Load32(len) < sizeof(sockaddr_in)))
    {
        ctx.r3.u64 = kSocketError;
        return;
    }
    memcpy(GuestPtr(addr), it->second.raw, 16);
    Store16(addr, AF_INET);
    if (len) Store32(len, 16);
    ctx.r3.u64 = 0;
}

// No remote peers exist, so there are never any bytes waiting.
IMPORT(NetDll_setsockopt) { ctx.r3.u64 = IsOpen(ctx.r4.u32) ? 0 : kSocketError; }

IMPORT(NetDll_ioctlsocket)
{
    if (!IsOpen(ctx.r4.u32)) { ctx.r3.u64 = kSocketError; return; }
    if (ctx.r5.u32 == FIONREAD && ctx.r6.u32) Store32(ctx.r6.u32, 0);
    ctx.r3.u64 = 0;
}

// Accept RakNet's startup probe locally. Nothing is sent to the host network.
IMPORT(NetDll_sendto) { ctx.r3.u64 = IsOpen(ctx.r4.u32) ? ctx.r6.u32 : kSocketError; }
IMPORT(NetDll_recvfrom)
{
    // The only caller is RakNet's dedicated receive loop (822FC4EC). Returning
    // immediately spins that worker. Wake on close or periodically so it can
    // observe the title's stop flag even when shutdown precedes closesocket.
    const uint32_t id = ctx.r4.u32;
    std::unique_lock<std::mutex> guard(g_lock);
    g_closed.wait_for(guard, std::chrono::milliseconds(200), [id] { return !g_sockets.contains(id); });
    ctx.r3.u64 = kSocketError;
}

IMPORT(NetDll_WSASendTo)
{
    const uint32_t bufs = ctx.r5.u32, count = ctx.r6.u32;
    if (!IsOpen(ctx.r4.u32) || count > 16 || (count && !bufs))
    {
        ctx.r3.u64 = kSocketError;
        return;
    }
    uint32_t sent = 0;
    for (uint32_t i = 0; i < count; ++i) sent += Load32(bufs + i * 8);
    if (ctx.r7.u32) Store32(ctx.r7.u32, sent);
    ctx.r3.u64 = 0;
}

// The following take NO leading `caller` argument.

// u32 inet_addr(const char* cp): network-order address as a big-endian value
IMPORT(NetDll_inet_addr)
{
    std::string s = LoadCString(ctx.r3.u32, 64);
    in_addr a{};
    ctx.r3.u64 = inet_pton(AF_INET, s.c_str(), &a) == 1 ? ntohl(a.s_addr) : 0xFFFFFFFF;
}

// HANDLE WSACreateEvent(void) / BOOL WSACloseEvent(HANDLE)
IMPORT(NetDll_WSACreateEvent) { ctx.r3.u64 = CreateEventHandle(false, false); }
IMPORT(NetDll_WSACloseEvent) { CloseHandle(ctx.r3.u32); ctx.r3.u64 = 1; }

// Xbox-specific address helpers: no secure network, so translation fails.
IMPORT(NetDll_XNetXnAddrToInAddr) { ctx.r3.u64 = WSAEINVAL; }
IMPORT(NetDll_XNetInAddrToString) { ctx.r3.u64 = WSAEINVAL; }

// DNS / QoS lookups fail immediately.
IMPORT(NetDll_XNetDnsLookup) { if (ctx.r6.u32) Store32(ctx.r6.u32, 0); ctx.r3.u64 = WSAENETDOWN; }
IMPORT(NetDll_XNetQosServiceLookup) { ctx.r3.u64 = WSAENETDOWN; }
