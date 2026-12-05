/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Remote machine monitor video stream.
 *
 *          A listener of its own, apart from the monitor's one connection, so
 *          frames never wait behind a debug call and a debug call never waits
 *          behind a frame. The blitter thread copies a frame into a staging
 *          buffer only when one is due and the sender is free, so a slow viewer
 *          drops frames and never slows the machine. The sender thread turns
 *          the frame into RGB24 and, per client, XORs it against the last one
 *          that client got, so an unchanged screen compresses to a few bytes.
 *          A client gets a key frame first, after a size change and every
 *          RMM_STREAM_KEY_MS. A stopped machine draws nothing, so a client that
 *          has no frame yet, or none for RMM_STREAM_KEY_MS, gets the last one
 *          drawn, through the monitor's capture.screenshot copy: a viewer of a
 *          paused machine sees its screen. The wire format is in
 *          doc/specifications/rmm_stream.md.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#    include <winsock2.h>
#    include <ws2tcpip.h>
#    define rs_closesocket closesocket
typedef SOCKET rs_socket_t;
#    define RS_BAD_SOCKET INVALID_SOCKET
#else
#    include <arpa/inet.h>
#    include <netinet/in.h>
#    include <netinet/tcp.h>
#    include <sys/socket.h>
#    include <unistd.h>
#    define rs_closesocket close
typedef int rs_socket_t;
#    define RS_BAD_SOCKET (-1)
#endif
#include <zstd.h>
#define HAVE_STDARG_H
#include <86box/86box.h>
#include <86box/plat.h>
#include <86box/thread.h>
#include <86box/rmm.h>
#include <86box/rmm_stream.h>

#define RMM_STREAM_KEY_MS     2000 /* a key frame at least this often, so a lost base heals */
#define RMM_STREAM_SEND_MS    2000 /* a client that takes longer for one frame is dropped */
#define RMM_STREAM_MAX_PIXELS (2048 * 2048)
#define RMM_STREAM_LEVEL      1    /* zstd level: speed over size, the deltas are mostly zero */
#define RMM_STREAM_HDR        24

typedef struct {
    rs_socket_t sock;
    uint8_t    *prev;      /* the RGB24 frame this client has, for the next delta */
    int         prev_w;
    int         prev_h;
    uint64_t    last_key;  /* plat_get_ticks of its last key frame */
    uint64_t    last_sent; /* plat_get_ticks of its last frame */
} rs_client_t;

int rmm_stream_port_cmdline = 0;

static rs_socket_t        listen_sock = RS_BAD_SOCKET;
static volatile int       running     = 0;
static volatile int       port_now    = 0;
static volatile int       fps_now     = RMM_STREAM_FPS_DEFAULT;
static volatile int       nclients    = 0;
static mutex_t           *lock        = NULL; /* clients[] and the counters */
static rs_client_t        clients[RMM_STREAM_CLIENTS_MAX];
static uint64_t           sent_frames, sent_bytes;
static volatile uint64_t  dropped;

/* staging frame: written by the blitter while stage_busy is 0, read by the sender once it is set */
static mutex_t           *stage_lock = NULL;
static event_t           *stage_ev   = NULL;
static volatile int       stage_busy = 0;
static uint32_t          *stage_px   = NULL;
static int                stage_cap  = 0;
static int                stage_w, stage_h;
static volatile uint32_t  stage_seq  = 0;
static uint64_t           next_due   = 0;

static void
rs_close_client(rs_client_t *c)
{
    if (c->sock != RS_BAD_SOCKET) {
        shutdown(c->sock, 2);
        rs_closesocket(c->sock);
    }
    free(c->prev);
    memset(c, 0, sizeof(*c));
    c->sock = RS_BAD_SOCKET;
}

static int
rs_send_all(rs_socket_t s, const uint8_t *p, size_t n)
{
    while (n > 0) {
        int k = send(s, (const char *) p, (int) ((n > 0x40000000) ? 0x40000000 : n),
#ifdef MSG_NOSIGNAL
                     MSG_NOSIGNAL
#else
                     0
#endif
        );
        if (k <= 0)
            return 0;
        p += k;
        n -= (size_t) k;
    }
    return 1;
}

static void
put16(uint8_t *p, uint32_t v)
{
    p[0] = v & 0xff;
    p[1] = (v >> 8) & 0xff;
}

static void
put32(uint8_t *p, uint32_t v)
{
    put16(p, v & 0xffff);
    put16(p + 2, v >> 16);
}

void
rmm_stream_blit(uint32_t *const *line, int x, int y, int w, int h)
{
    uint64_t now;

    if (!nclients || !stage_lock)
        return;
    if ((w <= 0) || (h <= 0) || (x < 0) || (y < 0) || ((x + w) > 2048) || ((y + h) > 2048))
        return;
    now = plat_get_ticks();
    if (now < next_due)
        return;
    if (stage_busy) {
        dropped++;
        return;
    }
    thread_wait_mutex(stage_lock);
    if ((w * h) > stage_cap) {
        uint32_t *n = realloc(stage_px, (size_t) w * h * sizeof(uint32_t));
        if (!n) {
            thread_release_mutex(stage_lock);
            return;
        }
        stage_px  = n;
        stage_cap = w * h;
    }
    for (int r = 0; r < h; r++)
        memcpy(&stage_px[r * w], &line[y + r][x], (size_t) w * sizeof(uint32_t));
    stage_w = w;
    stage_h = h;
    stage_seq++;
    stage_busy = 1;
    /* the due time steps by the interval, so a 70 Hz guest at 30 fps averages 30, taking every second or third
       frame; a stall does not bank frames for later */
    next_due += (uint64_t) (1000 / fps_now);
    if (next_due <= now)
        next_due = now + (uint64_t) (1000 / fps_now);
    thread_release_mutex(stage_lock);
    thread_set_event(stage_ev);
}

static void
rs_listen_thread(void *priv)
{
    (void) priv;
    listen(listen_sock, 4);
    while (running) {
        struct sockaddr_in addr;
        socklen_t          sl = sizeof(addr);
        rs_socket_t        s  = accept(listen_sock, (struct sockaddr *) &addr, &sl);
        int                slot = -1;

        if (s == RS_BAD_SOCKET) {
            if (!running)
                break;
            plat_delay_ms(50);
            continue;
        }
        if (!rmm_peer_allowed(ntohl(addr.sin_addr.s_addr))) {
            always_log("RMM stream: refused a client outside the allowed network\n");
            rs_closesocket(s);
            continue;
        }
#ifdef _WIN32
        {
            DWORD ms = RMM_STREAM_SEND_MS;
            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *) &ms, sizeof(ms));
        }
#else
        {
            struct timeval tv = { RMM_STREAM_SEND_MS / 1000, (RMM_STREAM_SEND_MS % 1000) * 1000 };
            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const void *) &tv, sizeof(tv));
        }
#endif
#ifdef SO_NOSIGPIPE
        {
            int one = 1;
            setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, (const void *) &one, sizeof(one));
        }
#endif
        {
            int one = 1;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *) &one, sizeof(one));
        }
        thread_wait_mutex(lock);
        for (int i = 0; i < RMM_STREAM_CLIENTS_MAX; i++)
            if (clients[i].sock == RS_BAD_SOCKET) {
                slot = i;
                break;
            }
        if (slot >= 0) {
            static const char hello[] = "RMMSTREAM 1 rgb24 zstd\n";
            if (rs_send_all(s, (const uint8_t *) hello, sizeof(hello) - 1)) {
                clients[slot].sock = s;
                nclients++;
                always_log("RMM stream: client connected, %d now\n", nclients);
                s = RS_BAD_SOCKET;
            }
        }
        thread_release_mutex(lock);
        if (s != RS_BAD_SOCKET) {
            if (slot < 0)
                always_log("RMM stream: refused a client, %d viewers at most\n", RMM_STREAM_CLIENTS_MAX);
            rs_closesocket(s);
        }
    }
}

/* A client with no frame yet, or none for RMM_STREAM_KEY_MS: the machine may be stopped. */
static int
rs_need_still(void)
{
    const uint64_t now  = plat_get_ticks();
    int            need = 0;

    thread_wait_mutex(lock);
    for (int c = 0; c < RMM_STREAM_CLIENTS_MAX; c++)
        if ((clients[c].sock != RS_BAD_SOCKET) && (!clients[c].prev || ((now - clients[c].last_sent) >= RMM_STREAM_KEY_MS)))
            need = 1;
    thread_release_mutex(lock);
    return need;
}

/* Stage the last frame drawn, as capture.screenshot takes it, when the blitter has staged none. */
static int
rs_stage_still(void)
{
    const uint32_t *px;
    int             w, h, fresh;
    uint32_t        seq;
    int             ok = 0;

    if (!video_rmm_capture(&px, &w, &h, &seq, &fresh, 0))
        return 0;
    thread_wait_mutex(stage_lock);
    if (!stage_busy && ((w * h) <= RMM_STREAM_MAX_PIXELS)) {
        if ((w * h) > stage_cap) {
            uint32_t *n = realloc(stage_px, (size_t) w * h * sizeof(uint32_t));
            if (n) {
                stage_px  = n;
                stage_cap = w * h;
            }
        }
        if ((w * h) <= stage_cap) {
            memcpy(stage_px, px, (size_t) w * h * sizeof(uint32_t));
            stage_w = w;
            stage_h = h;
            stage_seq++;
            stage_busy = 1;
            ok         = 1;
        }
    }
    thread_release_mutex(stage_lock);
    video_rmm_capture_release();
    return ok;
}

static void
rs_send_thread(void *priv)
{
    uint8_t   *rgb = NULL, *work = NULL, *z = NULL;
    size_t     rgb_cap = 0, z_cap = 0;
    ZSTD_CCtx *cctx = ZSTD_createCCtx();

    (void) priv;
    while (running) {
        uint32_t seq;
        int      w, h;
        size_t   n;

        thread_wait_event(stage_ev, 500);
        thread_reset_event(stage_ev);
        if (!running)
            break;
        if (!stage_busy && !(rs_need_still() && rs_stage_still()))
            continue;

        /* RGB24 of the staged frame, in the order capture.screenshot sends */
        thread_wait_mutex(stage_lock);
        w   = stage_w;
        h   = stage_h;
        seq = stage_seq;
        n   = (size_t) w * h * 3;
        if (n > rgb_cap) {
            uint8_t *a = realloc(rgb, n), *b = a ? realloc(work, n) : NULL;
            if (a)
                rgb = a;
            if (b)
                work = b;
            if (!a || !b) {
                stage_busy = 0;
                thread_release_mutex(stage_lock);
                continue;
            }
            rgb_cap = n;
        }
        for (int i = 0; i < w * h; i++) {
            const uint32_t p = stage_px[i];
            rgb[i * 3]       = (p >> 16) & 0xff;
            rgb[i * 3 + 1]   = (p >> 8) & 0xff;
            rgb[i * 3 + 2]   = p & 0xff;
        }
        stage_busy = 0; /* the blitter may stage the next one while this one goes out */
        thread_release_mutex(stage_lock);

        if (ZSTD_compressBound(n) > z_cap) {
            uint8_t *a = realloc(z, RMM_STREAM_HDR + ZSTD_compressBound(n));
            if (!a)
                continue;
            z     = a;
            z_cap = ZSTD_compressBound(n);
        }

        thread_wait_mutex(lock);
        for (int c = 0; c < RMM_STREAM_CLIENTS_MAX; c++) {
            rs_client_t   *cl = &clients[c];
            const uint64_t now = plat_get_ticks();
            const uint8_t *src = rgb;
            int            key;
            size_t         zn;

            if (cl->sock == RS_BAD_SOCKET)
                continue;
            key = !cl->prev || (cl->prev_w != w) || (cl->prev_h != h) || ((now - cl->last_key) >= RMM_STREAM_KEY_MS);
            if (!key) {
                for (size_t i = 0; i < n; i++)
                    work[i] = rgb[i] ^ cl->prev[i];
                src = work;
            }
            zn = ZSTD_compressCCtx(cctx, z + RMM_STREAM_HDR, z_cap, src, n, RMM_STREAM_LEVEL);
            if (ZSTD_isError(zn))
                continue;
            memcpy(z, "RMF1", 4);
            put32(z + 4, seq);
            put16(z + 8, (uint32_t) w);
            put16(z + 10, (uint32_t) h);
            z[12] = key ? 1 : 0;
            z[13] = 1; /* RGB24 */
            put16(z + 14, 0);
            put32(z + 16, (uint32_t) n);
            put32(z + 20, (uint32_t) zn);
            if (!rs_send_all(cl->sock, z, RMM_STREAM_HDR + zn)) {
                rs_close_client(cl);
                nclients--;
                always_log("RMM stream: client gone, %d left\n", nclients);
                continue;
            }
            if ((cl->prev_w * cl->prev_h) != (w * h) || !cl->prev) {
                uint8_t *p = realloc(cl->prev, n);
                if (!p) {
                    rs_close_client(cl);
                    nclients--;
                    continue;
                }
                cl->prev = p;
            }
            memcpy(cl->prev, rgb, n);
            cl->prev_w    = w;
            cl->prev_h    = h;
            cl->last_sent = now;
            if (key)
                cl->last_key = now;
            sent_frames++;
            sent_bytes += RMM_STREAM_HDR + zn;
        }
        thread_release_mutex(lock);
    }
    ZSTD_freeCCtx(cctx);
    free(rgb);
    free(work);
    free(z);
}

int
rmm_stream_start(int port, int fps, char *err)
{
    struct sockaddr_in a;
    int                yes = 1;

    if ((fps <= 0) || (fps > RMM_STREAM_FPS_MAX))
        fps = RMM_STREAM_FPS_DEFAULT;
    if (running) {
        fps_now = fps;
        if (port && (port != port_now)) {
            snprintf(err, 128, "already streaming on port %d; stop it first", port_now);
            return -1;
        }
        return 0;
    }
    if ((port < 0) || (port > 65535)) {
        snprintf(err, 128, "port must be 0..65535, 0 for any free one");
        return -1;
    }
#ifdef _WIN32
    {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
    }
#endif
    video_rmm_capture_init(); /* the still frames for a stopped machine; the monitor may be off */
    if (!lock) {
        lock       = thread_create_mutex();
        stage_lock = thread_create_mutex();
        stage_ev   = thread_create_event();
        for (int i = 0; i < RMM_STREAM_CLIENTS_MAX; i++)
            clients[i].sock = RS_BAD_SOCKET;
    }
    listen_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_sock == RS_BAD_SOCKET) {
        snprintf(err, 128, "no socket");
        return -1;
    }
#ifdef _WIN32
    setsockopt(listen_sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *) &yes, sizeof(yes));
#else
    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, (const void *) &yes, sizeof(yes));
#endif
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(rmm_listen_ip());
    a.sin_port        = htons((uint16_t) port);
    if (bind(listen_sock, (struct sockaddr *) &a, sizeof(a)) != 0) {
        snprintf(err, 128, "cannot bind port %d", port);
        rs_closesocket(listen_sock);
        listen_sock = RS_BAD_SOCKET;
        return -1;
    }
    {
        socklen_t al = sizeof(a);
        if (getsockname(listen_sock, (struct sockaddr *) &a, &al) == 0)
            port = ntohs(a.sin_port);
    }
    fps_now  = fps;
    port_now = port;
    running  = 1;
    thread_create(rs_listen_thread, NULL);
    thread_create(rs_send_thread, NULL);
    always_log("RMM stream: listening on port %d, %d fps at most\n", port, fps);
    return 0;
}

void
rmm_stream_stop(void)
{
    if (!running)
        return;
    running = 0;
#ifndef _WIN32
    shutdown(listen_sock, SHUT_RDWR);
#endif
    rs_closesocket(listen_sock);
    listen_sock = RS_BAD_SOCKET;
    thread_set_event(stage_ev);
    thread_wait_mutex(lock);
    for (int i = 0; i < RMM_STREAM_CLIENTS_MAX; i++)
        if (clients[i].sock != RS_BAD_SOCKET)
            rs_close_client(&clients[i]);
    nclients = 0;
    port_now = 0;
    thread_release_mutex(lock);
    always_log("RMM stream: stopped\n");
}

void
rmm_stream_status(rmm_stream_status_t *st)
{
    memset(st, 0, sizeof(*st));
    st->port    = port_now;
    st->fps     = fps_now;
    st->clients = nclients;
    st->dropped = dropped;
    if (lock) {
        thread_wait_mutex(lock);
        st->frames = sent_frames;
        st->bytes  = sent_bytes;
        thread_release_mutex(lock);
    }
}
