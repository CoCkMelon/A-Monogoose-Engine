/* memory_game — Stage 1 netcode implementation (see mem_net.h).
 *
 * Socket layer is POSIX (BSD sockets) with a thin Winsock2 mapping so the
 * SAME file cross-compiles for the Windows CI job (winsock2.h ships the
 * BSD constants; error codes come from WSAGetLastError, hence the MEM_E*
 * indirection and mem_close/poll wrappers). */
#include "mem_net.h"

#include <string.h> /* the shared codec tail: memcpy/memset on every target */

#if defined(__wasi__)
/* NO SOCKET TRANSPORT ON THE WASI TARGET (S6): wasm32-wasi has no BSD
 * sockets at all - the Emscripten bundle this replaces got them from
 * its JS host. The multiplayer transport is the S24 seam (#242: a
 * WebSocket transport behind mem_net.h's shape); until it lands the
 * socket layer refuses by name instead of failing to compile. The
 * mirror and the state codec below are pure code and stay live. */
#include <stdio.h>
static void mem_net_no_transport(void) {
    static int said;
    if (!said) {
        said = 1;
        fprintf(stderr, "mem_net: no transport on this build "
                        "(the S24 WebSocket seam)\n");
    }
}
int mem_net_listen(uint16_t port) {
    (void)port; mem_net_no_transport(); return -1;
}
void mem_net_close(int fd) { (void)fd; }
int mem_net_accept(int lst) { (void)lst; return -1; }
int mem_net_connect(const char *host, uint16_t port, int timeout_ms) {
    (void)host; (void)port; (void)timeout_ms;
    mem_net_no_transport(); return -1;
}
int mem_net_send(int fd, uint8_t type, uint8_t a, uint8_t b, uint8_t c,
                 const void *payload, uint16_t len) {
    (void)fd; (void)type; (void)a; (void)b; (void)c; (void)payload; (void)len;
    return -1;
}
void mem_net_rx_init(mem_net_rx *rx) { if (rx) rx->have = 0; }
int mem_net_rx_step(mem_net_rx *rx, int fd, mem_msgv *out) {
    (void)rx; (void)fd; (void)out; return -1; /* peer gone: there is none */
}
#else
#ifdef _WIN32
#  include <winsock2.h>
#  include <ws2tcpip.h>
/* NOT <sys/types.h> for ssize_t: MinGW has that type, MSVC's clang does not,
 * which is why the native Windows CI job - whose whole point is compiling the
 * real sources with MSVC's clang - failed here with "use of undeclared
 * identifier 'ssize_t'" the moment tests were switched on. The comment used
 * to say this file "cross-compiles for the Windows CI job"; that was true of
 * the MinGW cross job only, and it hid the gap. Winsock's send/recv return
 * int, so int is not a narrowing here - it is the actual signature. */
typedef int mem_ssize_t;
typedef int mem_socklen_t; /* Winsock writes the SO_ERROR length as int* */
#  define MEM_NOSIGNAL 0
#  define MEM_SOCKOPT_IN(p)  ((const char *)(p))
#  define MEM_SOCKOPT_OUT(p) ((char *)(p))
#  define MEM_SEND_BUF(p)    ((const char *)(p))
#  define MEM_RECV_BUF(p)    ((char *)(p))
#  define MEM_EINTR    WSAEINTR
#  define MEM_EAGAIN   WSAEWOULDBLOCK /* winsock: one code for both */
#  define MEM_EINPROGRESS WSAEINPROGRESS
static int mem_sock_errno(void) { return WSAGetLastError(); }
static void mem_close(int fd) { closesocket((SOCKET)fd); }
static int mem_poll(struct pollfd *p, unsigned long n, int ms)
{
    return WSAPoll(p, n, ms);
}
static void set_nonblock(int fd)
{
    u_long nb = 1;
    ioctlsocket((SOCKET)fd, FIONBIO, &nb);
}
static void mem_wsa_once(void)
{
    static WSADATA wd;
    static int done;
    if (!done) {
        WSAStartup(MAKEWORD(2, 2), &wd);
        done = 1;
    }
}
#else
#  include <arpa/inet.h>
#  include <errno.h>
#  include <fcntl.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <sys/types.h>
#  include <unistd.h>
#  define MEM_NOSIGNAL MSG_NOSIGNAL
#  define MEM_SOCKOPT_IN(p)  (p)
#  define MEM_SOCKOPT_OUT(p) (p)
#  define MEM_SEND_BUF(p)    (p)
#  define MEM_RECV_BUF(p)    (p)
#  define MEM_EINTR    EINTR
#  define MEM_EAGAIN   EAGAIN
#  define MEM_EINPROGRESS EINPROGRESS
typedef ssize_t mem_ssize_t;
typedef socklen_t mem_socklen_t;
static int mem_sock_errno(void) { return errno; }
static void mem_close(int fd) { close(fd); }
static int mem_poll(struct pollfd *p, unsigned long n, int ms)
{
    return poll(p, (nfds_t)n, ms);
}
static void set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0)
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}
static void mem_wsa_once(void) { }
#endif

#include <stdio.h>
#include <string.h>

void mem_net_close(int fd) { mem_close(fd); }

/* --- sockets -------------------------------------------------------------- */

int mem_net_listen(uint16_t port) {
    mem_wsa_once();
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, MEM_SOCKOPT_IN(&one), sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    /* SECURITY SCOPE (audit note): binds INADDR_ANY with NO auth or
     * rate limiting - anyone on the LAN can claim a player slot. This
     * is deliberate for LAN/loopback play (spec: network is Stage 1);
     * a join token is the documented next step before any exposure
     * beyond a trusted LAN. Do not port-forward this server. */
    a.sin_addr.s_addr = htonl(INADDR_ANY); /* loopback CI + LAN alike */
    a.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 4) < 0) {
        mem_close(fd);
        return -1;
    }
    return fd;
}

int mem_net_accept(int lst) {
    struct pollfd p = { .fd = lst, .events = POLLIN };
    if (mem_poll(&p, 1, 0) != 1)
        return -1;
    int fd = accept(lst, NULL, NULL);
    if (fd < 0)
        return -1;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, MEM_SOCKOPT_IN(&one), sizeof one);
    set_nonblock(fd);
    return fd;
}

int mem_net_connect(const char *host, uint16_t port, int timeout_ms) {
    mem_wsa_once();
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (!host || !*host || strcmp(host, "localhost") == 0)
        host = "127.0.0.1";
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1) {
        mem_close(fd);
        return -1;
    }
    set_nonblock(fd);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0
        && mem_sock_errno() != MEM_EINPROGRESS) {
        mem_close(fd);
        return -1;
    }
    struct pollfd p = { .fd = fd, .events = POLLOUT };
    if (mem_poll(&p, 1, timeout_ms) != 1 || !(p.revents & POLLOUT)) {
        mem_close(fd);
        return -1;
    }
    int err = 0;
    mem_socklen_t el = sizeof err;
    getsockopt(fd, SOL_SOCKET, SO_ERROR, MEM_SOCKOPT_OUT(&err), &el);
    if (err != 0) {
        mem_close(fd);
        return -1;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, MEM_SOCKOPT_IN(&one), sizeof one);
    return fd;
}

int mem_net_send(int fd, uint8_t type, uint8_t a, uint8_t b, uint8_t c,
                 const void *payload, uint16_t len) {
    uint8_t hdr[6] = { type, a, b, c,
                       (uint8_t)(len & 0xff), (uint8_t)(len >> 8) };
    struct pollfd p = { .fd = fd, .events = POLLOUT };
    int deadline = 40; /* x50ms = 2s */
    size_t sent = 0;
    const uint8_t *buf = hdr;
    uint16_t n = 6;
    while (sent < n) {
        mem_ssize_t w = send(fd, MEM_SEND_BUF(buf + sent), n - sent, MEM_NOSIGNAL);
        if (w > 0) {
            sent += (size_t)w;
        } else if (w < 0 && (mem_sock_errno() == MEM_EAGAIN)) {
            if (mem_poll(&p, 1, 50) != 1)
                if (--deadline <= 0)
                    return -1;
        } else if (w < 0 && mem_sock_errno() == MEM_EINTR) {
            continue;
        } else {
            return -1;
        }
    }
    sent = 0;
    buf = payload;
    n = len;
    while (sent < n) {
        mem_ssize_t w = send(fd, MEM_SEND_BUF(buf + sent), n - sent, MEM_NOSIGNAL);
        if (w > 0) {
            sent += (size_t)w;
        } else if (w < 0 && (mem_sock_errno() == MEM_EAGAIN)) {
            if (mem_poll(&p, 1, 50) != 1)
                if (--deadline <= 0)
                    return -1;
        } else if (w < 0 && mem_sock_errno() == MEM_EINTR) {
            continue;
        } else {
            return -1;
        }
    }
    return 0;
}

/* --- frame reassembly ------------------------------------------------------ */

void mem_net_rx_init(mem_net_rx *rx) {
    rx->have = 0;
}

int mem_net_rx_step(mem_net_rx *rx, int fd, mem_msgv *out) {
    for (;;) {
        if (rx->have >= 6) {
            uint16_t len = (uint16_t)(rx->buf[4] | (rx->buf[5] << 8));
            if (len > MEM_NET_MAX_PAYLOAD)
                return -1; /* protocol garbage */
            if (rx->have >= 6u + len) {
                out->type = rx->buf[0];
                out->a = rx->buf[1];
                out->b = rx->buf[2];
                out->c = rx->buf[3];
                out->len = len;
                memcpy(out->payload, rx->buf + 6, len);
                rx->have -= 6u + len;
                memmove(rx->buf, rx->buf + 6 + len, rx->have);
                return 1;
            }
        }
        mem_ssize_t r = recv(fd, MEM_RECV_BUF(rx->buf + rx->have),
                         sizeof rx->buf - rx->have, 0);
        if (r > 0) {
            rx->have += (unsigned)r;
            continue;
        }
        if (r == 0)
            return -1; /* orderly close */
        if (mem_sock_errno() == MEM_EAGAIN)
            return 0;
        if (mem_sock_errno() == MEM_EINTR)
            continue;
        return -1;
    }
}

/* --- STATE codec + client mirror ------------------------------------------ */

/* payload: cols,rows,count,phase,turn,score0,score1,winner + per card
 * pair,state,matched,angle(f32 bits; same-host loopback, documented) */
/* Wire floats are LITTLE-ENDIAN byte-serialised (audit fix, port of
 * the sibling branch's codec): a host-endian memcpy would silently
 * corrupt card angles on mixed-endian peers. The float is bit-cast to
 * uint32 IN MEMORY (host), then SERIALIZED as explicit LE bytes. */
#endif /* !__wasi__ */

static void put_f32_le(uint8_t *p, float v) {
    uint32_t b;
    memcpy(&b, &v, 4);
    p[0] = (uint8_t)(b);
    p[1] = (uint8_t)(b >> 8);
    p[2] = (uint8_t)(b >> 16);
    p[3] = (uint8_t)(b >> 24);
}
static float get_f32_le(const uint8_t *p) {
    uint32_t b = (uint32_t)p[0] | ((uint32_t)p[1] << 8)
               | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    float v;
    memcpy(&v, &b, 4);
    return v;
}

void mem_net_encode_state(const mem_game *g, uint8_t *out, uint16_t *len) {
    /* ONE clamped count feeds the tag, the card loop and the length.
     * The unclamped g->count used to drive out[2] and *len while the loop
     * wrote at most MEM_MAX_CARDS cards: a larger count claimed a payload
     * longer than what was written (uninitialised bytes on the wire) and
     * longer than a 512-byte caller buffer, so mem_net_send would READ
     * past its end. Clamp low too: a negative count must not wrap the
     * u16 length. */
    int n = g->count;
    if (n < 0)
        n = 0;
    if (n > MEM_MAX_CARDS)
        n = MEM_MAX_CARDS;
    out[0] = (uint8_t)g->cols;
    out[1] = (uint8_t)g->rows;
    out[2] = (uint8_t)n;
    out[3] = (uint8_t)g->phase;
    out[4] = (uint8_t)g->turn;
    out[5] = (uint8_t)g->score[0];
    out[6] = (uint8_t)g->score[1];
    out[7] = (uint8_t)(mem_over(g) ? mem_winner(g) : -2);
    out[8] = (uint8_t)(int8_t)g->first;
    out[9] = (uint8_t)(int8_t)g->second;
    for (int i = 0; i < n; i++) {
        uint8_t *p = out + 10 + i * 7;
        /* anti-peep: face-down cards keep their pair secret; open /
         * matched / closing cards are public (a flip showed them) */
        p[0] = g->card[i].state == MEM_CARD_DOWN
            ? MEM_PAIR_HIDDEN
            : g->card[i].pair;
        p[1] = g->card[i].state;
        p[2] = g->card[i].matched;
        put_f32_le(p + 3, g->card[i].angle);
    }
    *len = (uint16_t)(10 + n * 7);
}

static void decode_state(mem_game *g, const uint8_t *in, uint16_t len) {
    if (len < 10)
        return;
    int count = in[2];
    if (count < 0 || count > MEM_MAX_CARDS || (uint16_t)(10 + count * 7) != len)
        return; /* refuse malformed */
    if (in[3] > MEM_PHASE_OVER)
        return; /* audit fix: refuse undefined phase (hostile server) */
    int first = (int)(int8_t)in[8];
    int second = (int)(int8_t)in[9];
    if (first < -1 || first >= count || second < -1 || second >= count)
        return;
    int pair_max = count / 2;
    for (int i = 0; i < count; i++) {
        const uint8_t *p = in + 10 + i * 7;
        if (p[0] != MEM_PAIR_HIDDEN && p[0] >= pair_max)
            return; /* audit fix: pair id out of range -> garbage frame */
        if (p[1] > MEM_CARD_CLOSING)
            return; /* audit fix: refuse undefined card state */
    }
    mem_reset(g, in[0] > 0 ? in[0] : 4, in[1] > 0 ? in[1] : 4, 1);
    g->net_mirror = true;
    g->count = count;
    g->phase = (mem_phase)in[3];
    g->turn = in[4] < 2 ? in[4] : 0;
    g->score[0] = in[5];
    g->score[1] = in[6];
    g->first = first;
    g->second = second;
    g->resolved = (g->phase == MEM_PHASE_RESOLVE);
    for (int i = 0; i < count; i++) {
        const uint8_t *p = in + 10 + i * 7;
        g->card[i].pair = p[0];
        g->card[i].state = (mem_card_state)p[1];
        g->card[i].matched = p[2] ? 1 : 0;
        g->card[i].angle = get_f32_le(p + 3);
    }
    g->was_match = (g->resolved && first >= 0 && second >= 0
                    && g->card[first].matched && g->card[second].matched);
}

void mem_client_init(mem_client *c) {
    memset(c, 0, sizeof *c);
    c->you = -1;
    c->opp_left = -1;
    c->g.net_mirror = true;
}

static void snap_mirror_cards(mem_game *g) {
    for (int i = 0; i < g->count; i++) {
        if (g->card[i].matched) {
            g->card[i].state = MEM_CARD_UP;
            g->card[i].angle = 180.0f;
        } else {
            g->card[i].state = MEM_CARD_DOWN;
            g->card[i].angle = 0.0f;
        }
    }
}

void mem_client_on(mem_client *c, const mem_msgv *m) {
    switch (m->type) {
    case MEM_MSG_WELCOME:
        c->you = m->a;
        break;
    case MEM_MSG_STATE:
        decode_state(&c->g, m->payload, m->len);
        c->states++;
        c->opp_left = -1;
        break;
    case MEM_MSG_OPENED:
        /* authoritative pick echo: replays the flip animation and
         * reveals the card's pair (anti-peep: only now knowable) */
        if (m->b < c->g.count) {
            if (m->a < 2)
                c->g.turn = m->a;
            if (c->g.phase == MEM_PHASE_REVEAL1) {
                if (c->g.first >= 0 && c->g.first < c->g.count) {
                    c->g.card[c->g.first].state = MEM_CARD_UP;
                    c->g.card[c->g.first].angle = 180.0f;
                }
                c->g.phase = MEM_PHASE_PICK2;
            }
            (void)mem_pick(&c->g, m->b);
            c->g.card[m->b].pair = m->c;
        }
        break;
    case MEM_MSG_MATCH:
        if (m->b < c->g.count && m->c < c->g.count) {
            c->g.first = m->b;
            c->g.second = m->c;
            if (c->g.phase == MEM_PHASE_REVEAL2)
                c->g.phase = MEM_PHASE_RESOLVE;
            c->g.card[m->b].matched = 1;
            c->g.card[m->c].matched = 1;
            c->g.card[m->b].state = MEM_CARD_UP;
            c->g.card[m->c].state = MEM_CARD_UP;
            c->g.card[m->b].angle = 180.0f;
            c->g.card[m->c].angle = 180.0f;
            if (!c->g.resolved) {
                c->g.resolved = true;
                c->g.was_match = true;
                c->g.card[m->b].matched_at = c->g.t;
                c->g.card[m->c].matched_at = c->g.t;
                if (m->a < 2)
                    c->g.score[m->a]++;
            }
        }
        break;
    case MEM_MSG_NOMATCH:
        if (m->b < c->g.count && m->c < c->g.count) {
            c->g.first = m->b;
            c->g.second = m->c;
            if (c->g.phase == MEM_PHASE_REVEAL2)
                c->g.phase = MEM_PHASE_RESOLVE;
            if (!c->g.resolved) {
                c->g.resolved = true;
                c->g.was_match = false;
                c->g.card[m->b].state = MEM_CARD_CLOSING;
                c->g.card[m->c].state = MEM_CARD_CLOSING;
            }
        }
        break;
    case MEM_MSG_TURN: {
        int next_turn = m->a < 2 ? m->a : 0;
        if (c->g.phase == MEM_PHASE_OVER)
            break;
        /* send_state_to() follows a mid-turn STATE with TURN for the same
         * turn; preserve PICK2/REVEAL1 and `first` when turn didn't change */
        if ((c->g.phase == MEM_PHASE_PICK2 || c->g.phase == MEM_PHASE_REVEAL1)
            && c->g.turn == next_turn)
            break;
        snap_mirror_cards(&c->g);
        c->g.turn = next_turn;
        c->g.first = c->g.second = -1;
        c->g.resolved = false;
        c->g.phase = MEM_PHASE_PICK1;
        c->g.phase_t = 0.0f;
        break;
    }
    case MEM_MSG_WIN:
        c->g.score[0] = m->b;
        c->g.score[1] = m->c;
        snap_mirror_cards(&c->g);
        c->g.first = c->g.second = -1;
        c->g.resolved = false;
        c->g.phase = MEM_PHASE_OVER;
        if (c->g.over_t <= 0.0f)
            c->g.over_t = c->g.t;
        break;
    case MEM_MSG_LEFT:
        c->opp_left = m->a;
        break;
    case MEM_MSG_BYE:
        c->bye = 1;
        break;
    default:
        break;
    }
}
