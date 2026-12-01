/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          NVIDIA NV15 GeForce2: optional Vulkan compute backend.
 *
 * Authors: xp5-org
 *
 *          Copyright 2026 xp5-org
 */
#ifndef VID_NV15_GPU_H
#define VID_NV15_GPU_H

#include <stdint.h>

enum {
    NV15_GPU_OFF    = 0,
    NV15_GPU_ON     = 1,
    NV15_GPU_VERIFY = 2
};

/* One solid rect as the kernel reads it: bytes x0b to x1b of rows y0 to y1 - 1, row y at base + y * pitch, every
   byte at address a set to byte a mod 4 of pat. */
typedef struct nv15_gpu_rect_t {
    uint32_t base, pitch, pat, x0b, x1b, y0, y1, pad;
} nv15_gpu_rect_t;

/* Texture unit of a triangle, nv_tex_t as the triangle kernel reads it */
typedef struct nv15_gpu_tex_t {
    int32_t  on, rect, fmt, bpp, lw, lh, w, h, wrap_s, wrap_t, min, mag, lod, maxlev, minlod, bias, dxt;
    uint32_t pitch, base, pal;
    uint32_t lofs[12];
} nv15_gpu_tex_t;

/* Set-up triangle, nv_tri_t as the triangle kernel reads it; layout matches struct Tri of vid_nv15_gpu_tri.comp.
   tw holds the doubles s / w, t / w, q / w of vertex i, unit k at 6 i + 3 k + c. Colours are r in the low byte. */
typedef struct nv15_gpu_tri_t {
    int64_t        area, dx[3], dy[3];
    uint64_t       tw[18];
    int32_t        p[6];
    int32_t        x0, x1, y0, y1;
    uint32_t       flags; /* NV15_GPU_TRI_* */
    uint32_t       st, rec;
    uint32_t       zv[3];
    uint32_t       col[3], col2[3], pcol, pcol2;
    float          fog[3], w[3], wz[2];
    uint32_t       cbase, zbase, fmt, cpitch, zpitch, cbpp, zbpp, swz, lw, lh;
    nv15_gpu_tex_t tx[2];
} nv15_gpu_tri_t;

#define NV15_GPU_TRI_FLAT 1u
#define NV15_GPU_TRI_WBUF 2u
#define NV15_GPU_TRI_TL0  4u  /* edge 0 is top or left; TL1 and TL2 follow */
#define NV15_GPU_TRI_NOZ  32u /* no depth surface */

/* Pixel-stage registers of one interned draw state */
typedef struct nv15_gpu_state_t {
    uint32_t ia[2], ic[2], kc[2], oa[2], oc[2], f0, f1, fogc, fogon;
    uint32_t atest, afunc, aref, ztest, zfunc, zwrite, blend, bsf, bdf, bkc, beq, mask;
    uint32_t pad[6];
} nv15_gpu_state_t;

#define NV15_GPU_MAX_TRIS   16384
#define NV15_GPU_MAX_STATES 4096
#define NV15_GPU_MAX_RECS   16384

typedef struct nv15_gpu_t nv15_gpu_t;

typedef void (*nv15_gpu_log_fn)(const char *fmt, ...);

/* Mode from the NV15_GPU environment variable, 0, 1 or verify, else the config value */
extern int nv15_gpu_mode(int cfg);

/* Bring the backend up over *vram, vram_size bytes. *vram is moved to a 16 KB aligned block the device imports,
   and *changed, the svga dirty map, is kept. NULL when the host cannot run it; the reason is logged. */
extern nv15_gpu_t *nv15_gpu_init(int mode, uint8_t **vram, uint32_t vram_size, nv15_gpu_log_fn log);

/* Fill n rects, n at most NV15_GPU_MAX_RECTS, and wait. Returns 0 when the caller must fill them itself. */
#define NV15_GPU_MAX_RECTS 256
extern int nv15_gpu_rects(nv15_gpu_t *g, const nv15_gpu_rect_t *r, uint32_t n);

/* Triangle slots, one per render ring slot: each has its own buffers, command buffer and fence, so a slot's batch
   can be in flight while the next slot is filled. */
#define NV15_GPU_SLOTS 6

/* Buffers of a slot the caller fills before submitting it: NV15_GPU_MAX_TRIS triangles, NV15_GPU_MAX_STATES
   states. NULL when the triangle kernel is not up. */
extern nv15_gpu_tri_t   *nv15_gpu_tri_buf(nv15_gpu_t *g, int slot);
extern nv15_gpu_state_t *nv15_gpu_state_buf(nv15_gpu_t *g, int slot);

/* Queue triangles 0 to n - 1 of the slot over pixels x0..x1, y0..y1 without waiting. Dispatches run in submission
   order. Returns 0 when the caller must draw them itself. Submits come from one thread only. */
extern int nv15_gpu_tris_submit(nv15_gpu_t *g, int slot, uint32_t n, uint32_t nrec, int x0, int y0, int x1, int y1);

/* Wait for the slot's dispatch; its pixels written per draw record come back, nrec of them, and the slot is free.
   Any one thread may wait on a slot. */
extern const uint32_t *nv15_gpu_tris_wait(nv15_gpu_t *g, int slot);

/* Submit and wait: *counts as nv15_gpu_tris_wait returns it. */
extern int nv15_gpu_tris(nv15_gpu_t *g, int slot, uint32_t n, uint32_t nrec, int x0, int y0, int x1, int y1,
                         const uint32_t **counts);

/* Verify result of one triangle batch, for the statistics line */
extern void nv15_gpu_tri_verified(nv15_gpu_t *g, uint64_t bytes, uint64_t bad);

/* Statistics line through the log function */
extern void nv15_gpu_stats(nv15_gpu_t *g);

/* Tear down; *vram goes back to a block free() can release */
extern void nv15_gpu_close(nv15_gpu_t *g, uint8_t **vram, uint32_t vram_size);

#endif
