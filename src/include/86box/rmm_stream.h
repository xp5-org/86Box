/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Remote machine monitor video stream: monitor 0's frames pushed
 *          to TCP clients as zstd-compressed RGB24, each frame a key frame
 *          or the XOR of the one before. See doc/specifications/rmm_stream.md.
 */
#ifndef EMU_RMM_STREAM_H
#define EMU_RMM_STREAM_H

#include <stdint.h>

#define RMM_STREAM_FPS_DEFAULT 30
#define RMM_STREAM_FPS_MAX     60
#define RMM_STREAM_CLIENTS_MAX 4

typedef struct rmm_stream_status_t {
    int      port;    /* 0 when not listening */
    int      fps;     /* frames a second at most */
    int      clients; /* connected viewers */
    uint64_t frames;  /* frames sent, every client counted */
    uint64_t bytes;   /* bytes sent, headers included */
    uint64_t dropped; /* frames the blitter drew while the sender was still busy */
} rmm_stream_status_t;

#ifdef __cplusplus
extern "C" {
#endif

extern int rmm_stream_port_cmdline; /* --monitor-stream-port, never saved */

/* Listen on port, 0 for any free one, on the address the monitor binds and with its allow rule. 0 on success,
   else -1 with a reason in err, which holds at least 128 bytes. Starting again while listening changes only fps.
   rmm_stream_status tells the port taken. */
extern int  rmm_stream_start(int port, int fps, char *err);
extern void rmm_stream_stop(void);
extern void rmm_stream_status(rmm_stream_status_t *st);

/* Blitter thread, after each frame of monitor 0: never waits on the sender. */
extern void rmm_stream_blit(uint32_t *const *line, int x, int y, int w, int h);

/* In rmm.c: the monitor's bind address and client rule, host byte order. */
extern uint32_t rmm_listen_ip(void);
extern int      rmm_peer_allowed(uint32_t ip);

#ifdef __cplusplus
}
#endif

#endif /*EMU_RMM_STREAM_H*/
