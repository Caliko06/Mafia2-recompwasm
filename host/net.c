// Winsock for an offline PC: ws2_32.dll (Galaxy.dll) and wsock32.dll (PhysXCore.dll, by ordinal). WSAAPI is __stdcall.
//
// The machine: one Ethernet adapter at 192.168.1.100/24, gateway 192.168.1.1, host name PLAYER (host/mafia.c
// GetAdaptersInfo), and no Internet behind the gateway. So:
// - Sockets on this machine work as on Windows: UDP and TCP over loopback or to 192.168.1.100 reach sockets bound
//   here; a datagram to a port nobody bound is dropped and the sender's next recvfrom fails WSAECONNRESET (the ICMP
//   port-unreachable Windows reports); a TCP connect to a port nobody listens on is refused.
// - Nothing outside answers: DNS knows only this machine (WSAHOST_NOT_FOUND otherwise), UDP to other hosts leaves and
//   is lost, a TCP connect to another host times out after XP's 21 s of SYN retries (3 + 6 + 12 s).
// - XP without the IPv6 stack: AF_INET only (WSAEAFNOSUPPORT). Vista/7 (NT 6 profile) have IPv6 on by default: an
//   AF_INET6 socket is created and closed (Galaxy 0x111fbc71, curl Curl_ipv6works: success at 0x111fbc77 sets the flag
//   [0x116000a4] that lets resolution ask AF_UNSPEC; census/wine-vs-windows.md row 5); any other use of one halts.
// Errors are the thread's LastError (TEB+0x34), which WSAGetLastError reads, as in Windows.
//
// Galaxy.dll's first use, matched against the Wine oracle (~/mafia-apitrace/runs/o3/oracle.tsv) and
// Capstone (tools/recomp/calls_at.py): a UDP self-wake socket. socket(2,2,0) at 0x11065ded; setsockopt SO_RCVBUF,
// SO_LINGER, SO_SNDBUF at 0x11066748..0x11066780 and SO_BROADCAST at 0x11066673, IP_HDRINCL (level 0, opt 2) at
// 0x110666d0, all unchecked (the oracle's IP_HDRINCL returns -1); FIONBIO; bind 0.0.0.0:0 at 0x11065e4f;
// getsockname; sendto of 4 bytes to 127.0.0.1:<its own port>; recvfrom on another Galaxy thread.
#include "host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void host_wait(uint64_t deadline_us);   // host/threads.c: give up the GIL until some object changes or the deadline
void host_notify(void);

#define IP_LO 0x0100007fu               // 127.0.0.1 as the 4 bytes of a sockaddr_in read little-endian
#define IP_ME 0x6401a8c0u               // 192.168.1.100
#define IP_LANBC 0xff01a8c0u            // 192.168.1.255
#define IP_BC 0xffffffffu
#define NSOCK 256
#define SOCK0 0x2000u                   // SOCKET values: SOCK0 + 4k, apart from host/win32.c handles (0x100..0x8fc)
#define SOCKET_ERROR 0xffffffffu
#define CONNECT_TIMEOUT_US 21000000ull

enum {
    E_ACCES = 10013, E_FAULT = 10014, E_INVAL = 10022, E_WOULDBLOCK = 10035, E_ALREADY = 10037, E_NOTSOCK = 10038,
    E_DESTADDRREQ = 10039, E_MSGSIZE = 10040, E_NOPROTOOPT = 10042, E_PROTONOSUPPORT = 10043, E_SOCKTNOSUPPORT = 10044,
    E_OPNOTSUPP = 10045, E_AFNOSUPPORT = 10047, E_ADDRINUSE = 10048, E_ADDRNOTAVAIL = 10049, E_CONNRESET = 10054,
    E_ISCONN = 10056, E_NOTCONN = 10057, E_SHUTDOWN = 10058, E_TIMEDOUT = 10060, E_CONNREFUSED = 10061,
    E_NOTINITIALISED = 10093, E_TYPE_NOT_FOUND = 10109, E_HOST_NOT_FOUND = 11001,
};
#define wsa_fail(e) (set_error(c, (e)), SOCKET_ERROR)

typedef struct Dgram { struct Dgram *next; uint32_t ip, port, len; uint8_t data[]; } Dgram;
typedef struct {
    int used, type, nb;                 // type 1 SOCK_STREAM, 2 SOCK_DGRAM; nb: FIONBIO
    uint32_t ip, port;                  // bound address; port (host order) 0 = unbound
    int listening, backlog, acc[64], nacc;   // listener: connected sockets accept has not taken yet
    int peer;                           // stream: 1 + index of the other end, 0 none
    int state;                          // stream: 0 idle, 1 connecting, 2 connected, 3 connect failed
    uint64_t due;                       // connecting: when the outcome `cerr` is known
    uint32_t cerr, err;                 // err: SO_ERROR
    uint32_t pip, pport;                // peer address (stream, or a connected datagram socket)
    int rd_shut, wr_shut, eof;          // eof: the other end shut down sending or closed
    uint8_t *buf; uint32_t len, cap;    // stream receive queue
    Dgram *dq, **dtail; uint32_t dbytes;
    int reset;                          // datagram: an ICMP port unreachable is pending
    int v6;                             // AF_INET6: only created and closed (Curl_ipv6works)
    uint32_t rcvbuf, sndbuf, reuse, excl, bcast, keepalive, nodelay, linger, rcvtimeo, sndtimeo, oobinline;
} Sock;
static Sock socks[NSOCK];
static int wsa_users;
// Ephemeral ports: XP 1025..5000; NT 6 49152..65535 (KB929851; Wine oracle o5: Galaxy's getsockname at +0x3661f6 gets 54322).
static uint32_t next_eph;
static uint32_t eph_lo(void) { return rn_winver >= 0x0600 ? 49152 : 1025; }
static uint32_t eph_hi(void) { return rn_winver >= 0x0600 ? 65535 : 5000; }

static int is_local(uint32_t ip) { return (ip & 0xff) == 127 || ip == IP_ME; }
static uint32_t sock_val(int k) { return SOCK0 + 4u * (uint32_t)k; }
static Sock *sock_any(Ctx *c, uint32_t s) {
    uint32_t k = (s - SOCK0) / 4;
    if (!wsa_users) { set_error(c, E_NOTINITIALISED); return NULL; }
    if (s < SOCK0 || (s & 3) || k >= NSOCK || !socks[k].used) { set_error(c, E_NOTSOCK); return NULL; }
    return &socks[k];
}
static Sock *sock_of(Ctx *c, uint32_t s) {
    Sock *x = sock_any(c, s);
    if (x && x->v6) { rn_halt(c, "use of an AF_INET6 socket %08x beyond create/close", s); return NULL; }
    return x;
}
static int new_sock(int type) {
    for (int k = 0; k < NSOCK; k++)
        if (!socks[k].used) {
            memset(&socks[k], 0, sizeof socks[k]);
            socks[k].used = 1; socks[k].type = type;
            socks[k].rcvbuf = socks[k].sndbuf = 8192;            // XP's AFD defaults
            socks[k].dtail = &socks[k].dq;
            return k;
        }
    return -1;
}
// sockaddr_in {short family; u_short port (network order); in_addr addr; char zero[8]}
static void put_addr(Ctx *c, uint32_t sa, uint32_t lenp, uint32_t ip, uint32_t port) {
    if (!sa) return;
    if (lenp) st(c, lenp, 16, 4);
    memset(G(sa), 0, 16);
    st(c, sa, 2, 2);
    st(c, sa + 2, (port >> 8 | port << 8) & 0xffff, 2);
    st(c, sa + 4, ip, 4);
}
static uint32_t addr_port(Ctx *c, uint32_t sa) { uint32_t v = ld(c, sa + 2, 2); return (v >> 8 | v << 8) & 0xffff; }
static int port_taken(int self, int type, uint32_t ip, uint32_t port) {
    for (int k = 0; k < NSOCK; k++)
        if (k != self && socks[k].used && socks[k].type == type && socks[k].port == port &&
            (!socks[k].ip || !ip || socks[k].ip == ip))
            return 1;
    return 0;
}
static uint32_t bind_to(int k, uint32_t ip, uint32_t port) {
    if (ip && !is_local(ip)) return E_ADDRNOTAVAIL;
    if (!port) {
        if (!next_eph) next_eph = eph_lo();
        for (uint32_t n = 0; n <= eph_hi() - eph_lo() && !port; n++) {
            uint32_t p = next_eph;
            next_eph = next_eph >= eph_hi() ? eph_lo() : next_eph + 1;
            if (!port_taken(k, socks[k].type, ip, p)) port = p;
        }
        if (!port) return E_ADDRINUSE;
    } else if (port_taken(k, socks[k].type, ip, port) && !socks[k].reuse) return E_ADDRINUSE;
    socks[k].ip = ip; socks[k].port = port;
    return 0;
}
static uint32_t local_ip_for(uint32_t bound, uint32_t dst) { return bound ? bound : (dst & 0xff) == 127 ? IP_LO : IP_ME; }

// ---- datagrams ----
static int bound_here(Sock *s, uint32_t ip) { return !s->ip || s->ip == ip || ((s->ip & 0xff) == 127 && (ip & 0xff) == 127); }
static void deliver(Sock *s, uint32_t ip, uint32_t port, const uint8_t *data, uint32_t len) {
    if (s->dbytes + len > s->rcvbuf && s->dq) return;            // receive buffer full: the datagram is lost
    Dgram *d = malloc(sizeof *d + len);
    d->next = NULL; d->ip = ip; d->port = port; d->len = len;
    memcpy(d->data, data, len);
    *s->dtail = d; s->dtail = &d->next; s->dbytes += len;
}
static uint32_t dgram_send(Ctx *c, int k, uint32_t buf, uint32_t len, uint32_t ip, uint32_t port) {
    Sock *s = &socks[k];
    if (!ip && !port) return wsa_fail(E_ADDRNOTAVAIL);
    if (len > 65507) return wsa_fail(E_MSGSIZE);
    if (!s->port) { uint32_t e = bind_to(k, 0, 0); if (e) return wsa_fail(e); }
    uint32_t from = local_ip_for(s->ip, ip);
    if (ip == IP_BC || ip == IP_LANBC) {                         // broadcasts loop back to this machine's sockets
        if (!s->bcast) return wsa_fail(E_ACCES);
        for (int j = 0; j < NSOCK; j++)
            if (socks[j].used && socks[j].type == 2 && socks[j].port == port && !((socks[j].ip & 0xff) == 127))
                deliver(&socks[j], IP_ME, s->port, (const uint8_t *)G(buf), len);
    } else if (is_local(ip)) {
        int hit = 0;
        for (int j = 0; j < NSOCK && !hit; j++)
            if (socks[j].used && socks[j].type == 2 && socks[j].port == port && bound_here(&socks[j], ip)) {
                deliver(&socks[j], from, s->port, (const uint8_t *)G(buf), len);
                hit = 1;
            }
        if (!hit) s->reset = 1;
    }                                                            // other hosts: sent, never answered
    host_notify();
    return len;
}
static uint32_t dgram_recv(Ctx *c, Sock *s, uint32_t buf, uint32_t len, uint32_t flags, uint32_t from, uint32_t fromlen) {
    if (!s->port) return wsa_fail(E_INVAL);
    if (from && fromlen && ld(c, fromlen, 4) < 16) return wsa_fail(E_FAULT);
    uint64_t dl = s->rcvtimeo ? now_us() + (uint64_t)s->rcvtimeo * 1000 : 0;
    for (;;) {
        if (s->reset) { s->reset = 0; return wsa_fail(E_CONNRESET); }
        if (s->dq) {
            Dgram *d = s->dq;
            uint32_t n = d->len < len ? d->len : len;
            memcpy(G(buf), d->data, n);
            put_addr(c, from, fromlen, d->ip, d->port);
            if (flags & 2) return n;                             // MSG_PEEK
            s->dq = d->next;
            if (!s->dq) s->dtail = &s->dq;
            s->dbytes -= d->len;
            int trunc = d->len > len;
            free(d);
            return trunc ? wsa_fail(E_MSGSIZE) : n;
        }
        if (s->nb) return wsa_fail(E_WOULDBLOCK);
        if (dl && now_us() >= dl) return wsa_fail(E_TIMEDOUT);
        host_wait(dl);
    }
}

// ---- streams ----
static void conn_resolve(Sock *s) {
    if (s->state == 1 && now_us() >= s->due) {
        s->state = s->cerr ? 3 : 2;
        s->err = s->cerr;
    }
}
static void stream_append(Sock *s, const uint8_t *p, uint32_t n) {
    if (s->len + n > s->cap) {
        s->cap = (s->len + n) * 2;
        s->buf = realloc(s->buf, s->cap);
    }
    memcpy(s->buf + s->len, p, n);
    s->len += n;
}
static void drop_peer(Sock *s) {
    if (s->peer) {
        Sock *p = &socks[s->peer - 1];
        p->eof = 1; p->peer = 0;
        s->peer = 0;
    }
}
static void free_sock(int k) {
    Sock *s = &socks[k];
    drop_peer(s);
    for (int j = 0; j < s->nacc; j++) free_sock(s->acc[j]);
    while (s->dq) { Dgram *d = s->dq; s->dq = d->next; free(d); }
    free(s->buf);
    memset(s, 0, sizeof *s);
}

// ---- API ----
static uint32_t WSAStartup_(Ctx *c) {
    uint32_t d = ARG(1);
    if (!d) return E_FAULT;
    memset(G(d), 0, 400);                                        // WSADATA
    st(c, d, 0x0202, 2); st(c, d + 2, 0x0202, 2);
    snprintf((char *)G(d + 4), 257, "WinSock 2.0");
    snprintf((char *)G(d + 261), 129, "Running");
    wsa_users++;
    return 0;
}
static uint32_t WSACleanup_(Ctx *c) {
    if (!wsa_users) return wsa_fail(E_NOTINITIALISED);
    wsa_users--;
    return 0;
}
static uint32_t WSAGetLastError_(Ctx *c) { return ld(c, c->fs + 0x34, 4); }
static uint32_t WSASetLastError_(Ctx *c) { set_error(c, ARG(0)); return 0; }
static uint32_t make_socket(Ctx *c, uint32_t af, uint32_t type, uint32_t proto) {
    if (!wsa_users) return wsa_fail(E_NOTINITIALISED);
    if (af != 2 && !(af == 23 && rn_winver >= 0x0600)) return wsa_fail(E_AFNOSUPPORT);
    if (type != 1 && type != 2) { rn_halt(c, "socket type %u", type); return SOCKET_ERROR; }
    if (proto && proto != (type == 1 ? 6u : 17u)) return wsa_fail(E_PROTONOSUPPORT);
    int k = new_sock((int)type);
    if (k < 0) return wsa_fail(10024);                           // WSAEMFILE
    socks[k].v6 = af == 23;
    return sock_val(k);
}
static uint32_t socket_(Ctx *c) { return make_socket(c, ARG(0), ARG(1), ARG(2)); }
// WSASocketW(af, type, protocol, lpProtocolInfo, g, dwFlags): WSA_FLAG_OVERLAPPED changes nothing here.
static uint32_t WSASocketW_(Ctx *c) {
    if (ARG(3) || ARG(4)) { rn_halt(c, "WSASocketW with protocol info or a group"); return SOCKET_ERROR; }
    return make_socket(c, ARG(0), ARG(1), ARG(2));
}
static uint32_t closesocket_(Ctx *c) {
    Sock *s = sock_any(c, ARG(0));
    if (!s) return SOCKET_ERROR;
    free_sock((int)(s - socks));
    host_notify();
    return 0;
}
static uint32_t bind_(Ctx *c) {
    Sock *s = sock_of(c, ARG(0));
    uint32_t sa = ARG(1);
    if (!s) return SOCKET_ERROR;
    if (!sa || (int32_t)ARG(2) < 16) return wsa_fail(E_FAULT);
    if (ld(c, sa, 2) != 2) return wsa_fail(E_AFNOSUPPORT);
    if (s->port) return wsa_fail(E_INVAL);
    uint32_t e = bind_to((int)(s - socks), ld(c, sa + 4, 4), addr_port(c, sa));
    return e ? wsa_fail(e) : 0;
}
static uint32_t getsockname_(Ctx *c) {
    Sock *s = sock_of(c, ARG(0));
    if (!s) return SOCKET_ERROR;
    if (!ARG(1) || !ARG(2) || ld(c, ARG(2), 4) < 16) return wsa_fail(E_FAULT);
    if (!s->port) return wsa_fail(E_INVAL);
    uint32_t ip = s->ip;
    if (!ip && s->type == 1 && s->state == 2) ip = local_ip_for(0, s->pip);
    put_addr(c, ARG(1), ARG(2), ip, s->port);
    return 0;
}
static uint32_t getpeername_(Ctx *c) {
    Sock *s = sock_of(c, ARG(0));
    if (!s) return SOCKET_ERROR;
    if (!ARG(1) || !ARG(2) || ld(c, ARG(2), 4) < 16) return wsa_fail(E_FAULT);
    if (s->type == 1) conn_resolve(s);
    if (s->type == 1 ? s->state != 2 : !s->pport) return wsa_fail(E_NOTCONN);
    put_addr(c, ARG(1), ARG(2), s->pip, s->pport);
    return 0;
}
static uint32_t listen_(Ctx *c) {
    Sock *s = sock_of(c, ARG(0));
    if (!s) return SOCKET_ERROR;
    if (s->type != 1) return wsa_fail(E_OPNOTSUPP);
    if (s->state) return wsa_fail(E_ISCONN);
    if (!s->port) return wsa_fail(E_INVAL);
    int32_t b = (int32_t)ARG(1);
    s->listening = 1;
    s->backlog = b < 1 ? 1 : b > 64 ? 64 : b;
    return 0;
}
static uint32_t accept_(Ctx *c) {
    Sock *s = sock_of(c, ARG(0));
    if (!s) return SOCKET_ERROR;
    if (!s->listening) return wsa_fail(E_INVAL);
    for (;;) {
        if (s->nacc) {
            int k = s->acc[0];
            memmove(s->acc, s->acc + 1, (size_t)--s->nacc * sizeof s->acc[0]);
            put_addr(c, ARG(1), ARG(2), socks[k].pip, socks[k].pport);
            return sock_val(k);
        }
        if (s->nb) return wsa_fail(E_WOULDBLOCK);
        host_wait(0);
        if (!s->used) return wsa_fail(E_INVAL);
    }
}
static uint32_t connect_(Ctx *c) {
    Sock *s = sock_of(c, ARG(0));
    uint32_t sa = ARG(1);
    if (!s) return SOCKET_ERROR;
    if (!sa || (int32_t)ARG(2) < 16) return wsa_fail(E_FAULT);
    if (ld(c, sa, 2) != 2) return wsa_fail(E_AFNOSUPPORT);
    int k = (int)(s - socks);
    uint32_t ip = ld(c, sa + 4, 4), port = addr_port(c, sa);
    if (s->type == 2) {                                          // a datagram socket's default peer
        if (!s->port) { uint32_t e = bind_to(k, 0, 0); if (e) return wsa_fail(e); }
        s->pip = ip; s->pport = port;
        return 0;
    }
    if (s->listening) return wsa_fail(E_INVAL);
    conn_resolve(s);
    if (s->state == 2) return wsa_fail(E_ISCONN);
    if (s->state == 1) return wsa_fail(E_ALREADY);
    if (!ip || !port) return wsa_fail(E_ADDRNOTAVAIL);
    if (!s->port) { uint32_t e = bind_to(k, 0, 0); if (e) return wsa_fail(e); }
    s->pip = ip; s->pport = port;
    uint32_t err = 0;
    uint64_t due = now_us();
    if (is_local(ip)) {
        int l = -1;
        for (int j = 0; j < NSOCK && l < 0; j++)
            if (socks[j].used && socks[j].listening && socks[j].port == port && bound_here(&socks[j], ip)) l = j;
        int a = l >= 0 && socks[l].nacc < socks[l].backlog ? new_sock(1) : -1;
        if (a < 0) err = E_CONNREFUSED;
        else {
            Sock *srv = &socks[a];
            srv->ip = local_ip_for(socks[l].ip, ip); srv->port = port; srv->state = 2;
            srv->pip = local_ip_for(s->ip, ip); srv->pport = s->port;
            srv->peer = k + 1; s->peer = a + 1;
            socks[l].acc[socks[l].nacc++] = a;
        }
    } else {
        err = E_TIMEDOUT;
        due += CONNECT_TIMEOUT_US;
    }
    s->state = 1; s->due = due; s->cerr = err;
    host_notify();
    if (s->nb) return wsa_fail(E_WOULDBLOCK);
    while (conn_resolve(s), s->state == 1) host_wait(s->due);
    return s->state == 2 ? 0 : wsa_fail(s->err);
}
static uint32_t send_to(Ctx *c, Sock *s, uint32_t buf, uint32_t len) {
    conn_resolve(s);
    if (s->state != 2) return wsa_fail(E_NOTCONN);
    if (s->wr_shut) return wsa_fail(E_SHUTDOWN);
    if (!s->peer) return wsa_fail(E_CONNRESET);
    stream_append(&socks[s->peer - 1], (const uint8_t *)G(buf), len);
    host_notify();
    return len;
}
static uint32_t send_(Ctx *c) {
    Sock *s = sock_of(c, ARG(0));
    if (!s) return SOCKET_ERROR;
    if (s->type == 2) return s->pport ? dgram_send(c, (int)(s - socks), ARG(1), ARG(2), s->pip, s->pport) : wsa_fail(E_NOTCONN);
    return send_to(c, s, ARG(1), ARG(2));
}
static uint32_t sendto_(Ctx *c) {
    Sock *s = sock_of(c, ARG(0));
    uint32_t to = ARG(4);
    if (!s) return SOCKET_ERROR;
    if (s->type == 1) return send_to(c, s, ARG(1), ARG(2));      // a stream ignores the address
    if (!to) return s->pport ? dgram_send(c, (int)(s - socks), ARG(1), ARG(2), s->pip, s->pport) : wsa_fail(E_DESTADDRREQ);
    if ((int32_t)ARG(5) < 16) return wsa_fail(E_FAULT);
    if (ld(c, to, 2) != 2) return wsa_fail(E_AFNOSUPPORT);
    return dgram_send(c, (int)(s - socks), ARG(1), ARG(2), ld(c, to + 4, 4), addr_port(c, to));
}
static uint32_t stream_recv(Ctx *c, Sock *s, uint32_t buf, uint32_t len, uint32_t flags) {
    uint64_t dl = s->rcvtimeo ? now_us() + (uint64_t)s->rcvtimeo * 1000 : 0;
    for (;;) {
        conn_resolve(s);
        if (s->state != 2) return wsa_fail(E_NOTCONN);
        if (s->rd_shut) return wsa_fail(E_SHUTDOWN);
        if (s->len) {
            uint32_t n = s->len < len ? s->len : len;
            memcpy(G(buf), s->buf, n);
            if (!(flags & 2)) { memmove(s->buf, s->buf + n, s->len - n); s->len -= n; }
            return n;
        }
        if (s->eof) return 0;
        if (s->nb) return wsa_fail(E_WOULDBLOCK);
        if (dl && now_us() >= dl) return wsa_fail(E_TIMEDOUT);
        host_wait(dl);
    }
}
static uint32_t recv_(Ctx *c) {
    Sock *s = sock_of(c, ARG(0));
    if (!s) return SOCKET_ERROR;
    return s->type == 1 ? stream_recv(c, s, ARG(1), ARG(2), ARG(3)) : dgram_recv(c, s, ARG(1), ARG(2), ARG(3), 0, 0);
}
static uint32_t recvfrom_(Ctx *c) {
    Sock *s = sock_of(c, ARG(0));
    if (!s) return SOCKET_ERROR;
    if (s->type == 1) return stream_recv(c, s, ARG(1), ARG(2), ARG(3));
    return dgram_recv(c, s, ARG(1), ARG(2), ARG(3), ARG(4), ARG(5));
}
static uint32_t shutdown_(Ctx *c) {
    Sock *s = sock_of(c, ARG(0));
    uint32_t how = ARG(1);
    if (!s) return SOCKET_ERROR;
    if (how > 2) return wsa_fail(E_INVAL);
    if (s->type == 1) {
        conn_resolve(s);
        if (s->state != 2) return wsa_fail(E_NOTCONN);
    }
    if (how != 1) s->rd_shut = 1;
    if (how != 0) {
        s->wr_shut = 1;
        if (s->peer) socks[s->peer - 1].eof = 1;
    }
    host_notify();
    return 0;
}
static uint32_t ioctlsocket_(Ctx *c) {
    Sock *s = sock_of(c, ARG(0));
    uint32_t cmd = ARG(1), p = ARG(2);
    if (!s) return SOCKET_ERROR;
    if (!p) return wsa_fail(E_FAULT);
    switch (cmd) {
    case 0x8004667e: s->nb = ld(c, p, 4) != 0; return 0;        // FIONBIO
    case 0x4004667f: st(c, p, s->type == 1 ? s->len : s->dbytes, 4); return 0;   // FIONREAD
    case 0x40047307: st(c, p, 1, 4); return 0;                   // SIOCATMARK: no urgent data
    }
    return wsa_fail(E_INVAL);
}
// The SOL_SOCKET and IPPROTO_TCP options a socket keeps. IP-level options this stack does not model are reported
// unsupported (WSAENOPROTOOPT), as Windows does for IP_HDRINCL on a non-raw socket; any other unknown option halts.
static uint32_t *opt_slot(Sock *s, uint32_t level, uint32_t opt) {
    if (level == 0xffff)
        switch (opt) {
        case 4: return &s->reuse;                                // SO_REUSEADDR
        case 0xfffffffbu: return &s->excl;                       // SO_EXCLUSIVEADDRUSE
        case 8: return &s->keepalive;
        case 0x20: return &s->bcast;
        case 0x80: return &s->linger;                            // struct linger {u_short onoff, linger}
        case 0x100: return &s->oobinline;
        case 0x1001: return &s->sndbuf;
        case 0x1002: return &s->rcvbuf;
        case 0x1005: return &s->sndtimeo;
        case 0x1006: return &s->rcvtimeo;
        }
    if (level == 6 && opt == 1) return &s->nodelay;              // TCP_NODELAY
    return NULL;
}
static uint32_t setsockopt_(Ctx *c) {
    Sock *s = sock_of(c, ARG(0));
    uint32_t level = ARG(1), opt = ARG(2), val = ARG(3), len = ARG(4);
    if (!s) return SOCKET_ERROR;
    if (!val || (int32_t)len < 4) return wsa_fail(E_FAULT);
    if (level == 0xffff && opt == 0xff7f) { s->linger = 0; return 0; }   // SO_DONTLINGER
    if (level == 0xffff && (opt == 0x700b || opt == 0x7010)) return 0;   // SO_UPDATE_ACCEPT/CONNECT_CONTEXT
    if (level == 0 && opt == 2) return wsa_fail(E_NOPROTOOPT);   // IP_HDRINCL: raw sockets only
    if (level == 6 && s->type != 1) return wsa_fail(E_NOPROTOOPT);
    uint32_t *slot = opt_slot(s, level, opt);
    if (!slot) { rn_halt(c, "setsockopt level %x option %x", level, opt); return SOCKET_ERROR; }
    *slot = ld(c, val, 4);
    return 0;
}
static uint32_t getsockopt_(Ctx *c) {
    Sock *s = sock_of(c, ARG(0));
    uint32_t level = ARG(1), opt = ARG(2), val = ARG(3), lenp = ARG(4);
    if (!s) return SOCKET_ERROR;
    if (!val || !lenp || (int32_t)ld(c, lenp, 4) < 4) return wsa_fail(E_FAULT);
    uint32_t v;
    if (level == 0xffff && opt == 0x1008) v = (uint32_t)s->type;                 // SO_TYPE
    else if (level == 0xffff && opt == 0x1007) { if (s->type == 1) conn_resolve(s); v = s->err; s->err = 0; }   // SO_ERROR
    else if (level == 0xffff && opt == 2) v = (uint32_t)s->listening;             // SO_ACCEPTCONN
    else if (level == 0xffff && opt == 0x2003) v = s->type == 2 ? 65507u : 0xffffffffu;   // SO_MAX_MSG_SIZE
    else {
        uint32_t *slot = opt_slot(s, level, opt);
        if (!slot) { rn_halt(c, "getsockopt level %x option %x", level, opt); return SOCKET_ERROR; }
        v = *slot;
    }
    st(c, val, v, 4);
    st(c, lenp, 4, 4);
    return 0;
}
// fd_set {u_int fd_count; SOCKET fd_array[64]}; timeval {long sec, usec}, NULL = wait forever.
static int ready(Sock *s, int which) {
    if (s->type == 1) conn_resolve(s);
    switch (which) {
    case 0: return s->listening ? s->nacc > 0 : s->type == 2 ? s->dq || s->reset : s->len || s->eof || s->rd_shut;
    case 1: return s->type == 2 || (s->state == 2 && !s->wr_shut);
    default: return s->type == 1 && s->state == 3;               // a failed non-blocking connect
    }
}
static uint32_t select_(Ctx *c) {
    uint32_t sets[3] = {ARG(1), ARG(2), ARG(3)}, tv = ARG(4), n = 0;
    for (int i = 0; i < 3; i++)
        if (sets[i]) {
            uint32_t cnt = ld(c, sets[i], 4);
            if (cnt > 64) return wsa_fail(E_INVAL);
            for (uint32_t j = 0; j < cnt; j++) if (!sock_of(c, ld(c, sets[i] + 4 + 4 * j, 4))) return SOCKET_ERROR;
            n += cnt;
        }
    if (!n) return wsa_fail(E_INVAL);
    uint64_t dl = tv ? now_us() + (uint64_t)ld(c, tv, 4) * 1000000 + ld(c, tv + 4, 4) + 1 : 0;
    for (;;) {
        uint32_t total = 0;
        uint64_t wake = dl;
        for (int i = 0; i < 3; i++)
            if (sets[i]) for (uint32_t j = 0, cnt = ld(c, sets[i], 4); j < cnt; j++) {
                Sock *s = sock_of(c, ld(c, sets[i] + 4 + 4 * j, 4));
                total += (uint32_t)ready(s, i);
                if (s->type == 1 && s->state == 1 && (!wake || s->due < wake)) wake = s->due;
            }
        if (total || (dl && now_us() >= dl)) {
            for (int i = 0; i < 3; i++)
                if (sets[i]) {
                    uint32_t cnt = ld(c, sets[i], 4), out = 0;
                    for (uint32_t j = 0; j < cnt; j++) {
                        uint32_t v = ld(c, sets[i] + 4 + 4 * j, 4);
                        if (ready(sock_of(c, v), i)) st(c, sets[i] + 4 + 4 * out++, v, 4);
                    }
                    st(c, sets[i], out, 4);
                }
            return total;
        }
        host_wait(wake);
    }
}
static uint32_t WSAFDIsSet_(Ctx *c) {
    uint32_t s = ARG(0), set = ARG(1), cnt = ld(c, set, 4);
    for (uint32_t j = 0; j < cnt && j < 64; j++) if (ld(c, set + 4 + 4 * j, 4) == s) return 1;
    return 0;
}

// ---- byte order, addresses, names ----
static uint32_t htonl_(Ctx *c) { return __builtin_bswap32(ARG(0)); }
static uint32_t htons_(Ctx *c) { uint32_t v = ARG(0) & 0xffff; return (v >> 8 | v << 8) & 0xffff; }
static int parse_ipv4(const char *p, uint32_t *out) {
    uint32_t a[4], n = 0;
    char *e = (char *)p;
    for (; n < 4; n++) {
        unsigned long v = strtoul(p, &e, 0);
        if (e == p || v > 255) return 0;
        a[n] = (uint32_t)v;
        if (*e != '.') { n++; break; }
        p = e + 1;
    }
    if (n != 4 || *e) return 0;
    *out = a[0] | a[1] << 8 | a[2] << 16 | a[3] << 24;         // network byte order in memory
    return 1;
}
static uint32_t inet_addr_(Ctx *c) {
    uint32_t a;
    return parse_ipv4((const char *)G(ARG(0)), &a) ? a : 0xffffffffu;   // INADDR_NONE
}
// inet_ntoa(in_addr by value): one buffer, rewritten by each call, as Winsock's per-thread one.
static uint32_t inet_ntoa_(Ctx *c) {
    static uint32_t b;
    uint32_t a = ARG(0);
    if (!b) b = guest_alloc(16);
    snprintf((char *)G(b), 16, "%u.%u.%u.%u", a & 0xff, a >> 8 & 0xff, a >> 16 & 0xff, a >> 24);
    return b;
}
// This machine's names: "PLAYER" and "" are 192.168.1.100, "localhost" is 127.0.0.1. Nothing else resolves.
static int resolve(const char *n, uint32_t *ip) {
    if (!*n || !strcasecmp(n, "PLAYER")) { *ip = IP_ME; return 1; }
    if (!strcasecmp(n, "localhost")) { *ip = IP_LO; return 1; }
    return parse_ipv4(n, ip);
}
// hostent {h_name, h_aliases, h_addrtype (short), h_length (short), h_addr_list}
static uint32_t hostent_of(Ctx *c, const char *name, uint32_t addr) {
    static uint32_t h;
    if (!h) h = guest_alloc(128);
    snprintf((char *)G(h + 64), 32, "%s", name);
    st(c, h, h + 64, 4); st(c, h + 4, h + 24, 4); st(c, h + 8, 2, 2); st(c, h + 10, 4, 2); st(c, h + 12, h + 28, 4);
    st(c, h + 24, 0, 4);                                         // no aliases
    st(c, h + 28, h + 36, 4); st(c, h + 32, 0, 4); st(c, h + 36, addr, 4);
    return h;
}
static uint32_t gethostbyname_(Ctx *c) {
    const char *n = ARG(0) ? (const char *)G(ARG(0)) : "";
    uint32_t ip;
    if (!strcasecmp(n, "localhost") || !*n || !strcasecmp(n, "PLAYER")) { resolve(n, &ip); return hostent_of(c, "PLAYER", ip); }
    if (parse_ipv4(n, &ip)) return hostent_of(c, n, ip);
    set_error(c, E_HOST_NOT_FOUND);
    return 0;
}
static uint32_t gethostbyaddr_(Ctx *c) {
    uint32_t a = ARG(1) >= 4 ? ld(c, ARG(0), 4) : 0;
    if (a == IP_LO || a == IP_ME) return hostent_of(c, "PLAYER", a);
    set_error(c, E_HOST_NOT_FOUND);
    return 0;
}
// gethostname(name, namelen): Galaxy.dll 0x111d193a passes a 0x100-byte buffer and copies the C string into a
// std::string on 0 (0x111d197d..0x111d19cc; Capstone, tools/recomp/calls_at.py).
static uint32_t gethostname_(Ctx *c) {
    uint32_t b = ARG(0), n = ARG(1);
    if (!b || n < 7) return wsa_fail(E_FAULT);
    memcpy(G(b), "PLAYER", 7);
    return 0;
}
// getaddrinfo(node, service, hints, res) -> 0 or a WSA error. ADDRINFOA {flags, family, socktype, protocol, addrlen,
// canonname, addr, next} = 32 bytes, followed here by its sockaddr_in in the same block.
static uint32_t getaddrinfo_(Ctx *c) {
    uint32_t node = ARG(0), serv = ARG(1), hints = ARG(2), res = ARG(3);
    uint32_t flags = hints ? ld(c, hints, 4) : 0, fam = hints ? ld(c, hints + 4, 4) : 0;
    uint32_t type = hints ? ld(c, hints + 8, 4) : 0, proto = hints ? ld(c, hints + 12, 4) : 0;
    uint32_t e = 0, ip = 0, port = 0;
    if (!res) e = E_INVAL;
    else if (!node && !serv) e = E_HOST_NOT_FOUND;
    else if (fam != 0 && fam != 2) e = E_AFNOSUPPORT;
    if (!e && serv) {
        const char *s = (const char *)G(serv);
        char *end;
        unsigned long v = strtoul(s, &end, 10);
        if (*s && !*end && v < 65536) port = (uint32_t)v;
        else if (!strcasecmp(s, "http")) port = 80;
        else if (!strcasecmp(s, "https")) port = 443;
        else e = E_TYPE_NOT_FOUND;
    }
    if (!e) {
        if (!node) ip = flags & 1 ? 0 : IP_LO;                   // AI_PASSIVE: INADDR_ANY
        else {
            const char *n = (const char *)G(node);
            if (flags & 4 ? !parse_ipv4(n, &ip) : !resolve(n, &ip)) e = E_HOST_NOT_FOUND;   // AI_NUMERICHOST
        }
    }
    if (e) { set_error(c, e); return e; }
    uint32_t a = guest_alloc(48 + 64);
    st(c, a, flags, 4); st(c, a + 4, 2, 4); st(c, a + 8, type, 4); st(c, a + 12, proto, 4); st(c, a + 16, 16, 4);
    if ((flags & 2) && node) { snprintf((char *)G(a + 48), 64, "%s", (const char *)G(node)); st(c, a + 20, a + 48, 4); }  // AI_CANONNAME
    st(c, a + 24, a + 32, 4);
    put_addr(c, a + 32, 0, ip, port);
    st(c, res, a, 4);
    return 0;
}
static uint32_t freeaddrinfo_(Ctx *c) {
    for (uint32_t a = ARG(0), next; a; a = next) { next = ld(c, a + 28, 4); guest_free(a); }
    return 0;
}

#define W(name, n) {"wsock32.dll", #name, n, name##_}
#define W2(name, n) {"ws2_32.dll", #name, n, name##_}
const Api net_apis[] = {
    W(WSAStartup, 2), W(WSAGetLastError, 0), W(socket, 3), W(closesocket, 1), W(connect, 3), W(send, 4), W(recv, 4),
    W(ioctlsocket, 3), W(htons, 1), W(inet_addr, 1), W(gethostbyname, 1), W(gethostbyaddr, 3),
    W2(WSAStartup, 2), W2(WSACleanup, 0), W2(WSAGetLastError, 0), W2(WSASetLastError, 1), W2(socket, 3), W2(WSASocketW, 6),
    W2(closesocket, 1), W2(bind, 3), W2(listen, 2), W2(accept, 3), W2(connect, 3), W2(send, 4), W2(recv, 4),
    W2(sendto, 6), W2(recvfrom, 6), W2(shutdown, 2), W2(select, 5), {"ws2_32.dll", "__WSAFDIsSet", 2, WSAFDIsSet_},
    W2(ioctlsocket, 3), W2(setsockopt, 5), W2(getsockopt, 5), W2(getsockname, 3), W2(getpeername, 3),
    W2(htons, 1), W2(htonl, 1), {"ws2_32.dll", "ntohs", 1, htons_}, {"ws2_32.dll", "ntohl", 1, htonl_},
    W2(inet_addr, 1), W2(inet_ntoa, 1), W2(gethostbyname, 1), W2(gethostname, 2), W2(getaddrinfo, 4), W2(freeaddrinfo, 1),
};
const int net_api_count = sizeof net_apis / sizeof net_apis[0];
