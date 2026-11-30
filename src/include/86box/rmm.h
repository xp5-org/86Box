/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Definitions for the remote machine monitor (RMM).
 */
#ifndef EMU_RMM_H
#define EMU_RMM_H

#ifdef __cplusplus
extern "C" {
#endif

#ifdef USE_RMM

extern int rmm_port;             /* [General] rmm_port, 0 = off */
extern int rmm_port_cmdline;     /* --monitor-port, overrides rmm_port, never saved */
extern int rmm_pause_on_connect; /* [General] rmm_pause_on_connect, default 1 */
extern int rmm_sticky_cmdline;   /* --monitor-sticky-pause, never saved */
extern int rmm_start_paused_cmdline; /* --monitor-start-paused: the guest runs only once a client resumes it */
extern int rmm_sticky_pause;     /* [General] rmm_sticky_pause */
extern volatile int rmm_hard_resets; /* bumped at the end of pc_reset_hard_init() */
extern int rmm_disk_track;      /* [General] rmm_disk_track */
extern int rmm_snap_persist;    /* [General] rmm_snap_persist: keep snapshots across power off */
extern char rmm_listen_addr[64]; /* [General] rmm_listen_addr, IPv4 to bind, default 127.0.0.1 */
extern char rmm_allow_addr[64];  /* [General] rmm_allow_addr, client network, "" = any host */
extern char rmm_allow_mask[64];  /* [General] rmm_allow_mask, dotted mask or prefix length */
/* Parse a dotted IPv4 address into host order; 1 on success. */
extern int rmm_parse_ipv4(const char *s, uint32_t *out);
/* Parse a mask given as dotted quad or prefix length 0-32 into host order; 1 on success. */
extern int rmm_parse_mask(const char *s, uint32_t *out);

extern void rmm_init(void);
extern void rmm_close(void);
/* Snapshots across hard resets and power off, see rmm_snap.c. */
extern void rmm_snap_reset_begin(void);
extern void rmm_snap_reset_end(void);
extern void rmm_snap_persist_load(void);
extern void rmm_snap_exit(void);
/* Apply config keys staged by config.set. Called at the start of pc_reset_hard_init(). */
extern void rmm_pending_reset_apply(void);

/* Debug executor: exec386_rmm is exec386 with a hook before each instruction,
   used while a breakpoint or step is armed. */
extern void         exec386_rmm(int32_t cycs);  /* cpu/386_dynarec.c */
extern int          rmm_cpu_instruction(void);  /* CPU thread, before each instruction: 1 = stop */
extern volatile int rmm_cpu_halted;             /* stopped, until the monitor has paused */
/* End of cpu_set(): reinstall the debug executor if something is armed. */
extern void rmm_cpu_init(void);

/* mem/mem.c: physical access for the monitor. */
extern uint8_t mem_rmm_readb_phys(uint32_t addr);
extern void    mem_rmm_writeb_phys(uint32_t addr, uint8_t val);

/* video/video.c: capture.screenshot frame copy, 0x00RRGGBB pixels. On 1 the buffer
   is valid until video_rmm_capture_release(). */
extern void video_rmm_capture_init(void);
extern int  video_rmm_capture(const uint32_t **buf, int *w, int *h, uint32_t *seq, int *fresh, int timeout_ms);
extern void video_rmm_capture_release(void);

/* Trigger a main-window QAction by object name on the UI thread:
   1 triggered, 0 no such action, -1 disabled. */
extern int plat_rmm_trigger_action(const char *name);
/* Media slots: dev 0 floppy, 1 CD-ROM. Insert or eject through the media menu,
   path NULL ejects. Blocks until the UI thread has run it. */
extern int  plat_rmm_media_slots(int dev, int *out, int max);
extern void plat_rmm_media(int dev, int slot, const char *path, int wp);
/* Power the emulator off without the exit confirmation. */
extern void plat_rmm_quit(void);

/* Device spaces: a device's VRAM, register file or other memory, addressed by device offset.
   peek reads `len` bytes at a multiple of the space's unit without side effects; poke writes
   as the guest would. Both are called on the monitor thread with the machine paused. A space
   name that is taken gets #2, #3 and so on. Returns a handle, or -1. */
typedef uint32_t (*rmm_dev_peek_fn)(void *priv, uint32_t off, int len);
typedef void     (*rmm_dev_poke_fn)(void *priv, uint32_t off, uint32_t val, int len);
extern int  rmm_dev_space_add(const char *name, uint32_t size, int unit, rmm_dev_peek_fn peek, rmm_dev_poke_fn poke,
                              void *priv, const char *doc);
extern void rmm_dev_space_remove(int handle);
/* Names a device event for dev.spaces; name and doc must outlive the device. */
extern void rmm_dev_event_declare(const char *name, const char *doc);
/* CPU thread only. A device reports guest accesses to its spaces through RMM_DEV_ACCESS,
   a write before it is applied, and named conditions through RMM_DEV_EVENT. Each costs one
   test while nothing it serves is armed: an access while no device watch is set, an event while
   no watch or event is. */
#define RMM_DEV_R 1
#define RMM_DEV_W 2
extern volatile int rmm_dev_armed;
extern volatile int rmm_dev_watching;
extern void         rmm_dev_access(int handle, uint32_t off, int len, int kind, uint32_t val);
extern void         rmm_dev_event(const char *name, uint32_t a, uint32_t b);
#    define RMM_DEV_ACCESS(h, off, len, kind, val)                                   \
        do {                                                                         \
            if (rmm_dev_watching)                                                    \
                rmm_dev_access((h), (uint32_t) (off), (len), (kind), (uint32_t) (val)); \
        } while (0)
#    define RMM_DEV_EVENT(name, a, b)                     \
        do {                                              \
            if (rmm_dev_armed)                            \
                rmm_dev_event((name), (uint32_t) (a), (uint32_t) (b)); \
        } while (0)

#else

#    define rmm_init()
#    define rmm_close()
#    define rmm_pending_reset_apply()
#    define rmm_cpu_init()
#    define rmm_dev_space_add(name, size, unit, peek, poke, priv, doc) (-1)
#    define rmm_dev_space_remove(handle)
#    define rmm_dev_event_declare(name, doc)
#    define RMM_DEV_R 1
#    define RMM_DEV_W 2
#    define RMM_DEV_ACCESS(h, off, len, kind, val)
#    define RMM_DEV_EVENT(name, a, b)

#endif

#ifdef __cplusplus
}
#endif

#endif /*EMU_RMM_H*/
