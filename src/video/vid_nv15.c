/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          NVIDIA NV15 GeForce2 Ultra AGP.
 *
 * Authors: xp5-org
 *
 *          Copyright 2026 xp5-org
 */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>
#include <86box/86box.h>
#include <86box/device.h>
#include <86box/io.h>
#include <86box/mem.h>
#include <86box/pci.h>
#include <86box/plat.h>
#include <86box/path.h>
#include <86box/rom.h>
#include <86box/timer.h>
#include <86box/video.h>
#include <86box/vid_svga.h>
#include <86box/vid_svga_render.h>
#include <86box/dma.h>
#include <86box/i2c.h>
#include <86box/vid_ddc.h>
#include <86box/thread.h>
#include <86box/vid_nv15_gpu.h>
#ifdef USE_RMM
#    include <86box/rmm.h>
#    define NV15_DEV_WATCHING rmm_dev_watching
#else
#    define RMM_DEV_R 1
#    define RMM_DEV_W 2
#    define RMM_DEV_ACCESS(h, off, len, kind, val)
#    define RMM_DEV_EVENT(name, a, b)
#    define NV15_DEV_WATCHING 0
#endif
#include "cpu.h"

#define NV15_ROM_PATH    "roms/video/nvidia/nv15/elsa_gladiac_ultra.rom"
#define NV15_ROM_SIZE    0x10000
#define NV_PCI_VENDOR    0x10de
#define NV15_PCI_DEVICE  0x0152 /* GeForce2 Ultra: the id the ELSA ROM carries */
#define NV15_PCI_REV     0xa4
#define NV15_BOOT0       0x015000a4 /* chipset 0x15 in bits 28:20, revision in 7:0 */
#define NV15_STRAP       0x00000040 /* PEXTDEV_BOOT_0 bit 6: 14.318 MHz crystal */
#define NV15_CRYSTAL_KHZ 14318

#define NV_BAR0_SIZE   0x01000000
#define NV_PRAMIN_SIZE 0x00100000

#define NV_REGS_BITS 16
#define NV_REGS_SIZE (1u << NV_REGS_BITS)
#define NV_REG_USED  0x01
#define NV_REG_WRIT  0x02

#define NV_CRTC_BIT8             0x100 /* CR2D bits add bit 8 to the horizontal counts */
#define NV_CRTC_BIT10            0x400 /* CR25 bits add bit 10 to the vertical counts */
#define NV_CRTC_BIT11            0x800 /* CR41 bits add bit 11 to the vertical counts, CR42 to the offset */
#define NV_LINECMP_OFF           0x3ff /* CR18 with CR07 bit 4 and CR09 bit 6 all set */
#define NV_SPLIT_NEVER           0xffffff
#define NV_HBLANKEND_MASK        0x7f  /* hblank end is 7 bits with CR25 bit 4 */
#define NV_CR25_HBLANKEND_BIT    0x40
#define NV_HBLANKEND_7BIT_SEL    0x80  /* outside NV_HBLANKEND_MASK: makes svga compare all 7 bits */
#define NV_C3D_WORDS             0x800 /* method shadow: one dword per method offset 0..0x1ffc */

/* BAR0 register shadow: open-addressed hash */
typedef struct nv_reg_t {
    uint32_t addr;
    uint32_t val;
    uint32_t reads;
    uint32_t writes;
    uint8_t  flags;
} nv_reg_t;

/* M2MF, class 39: memory-to-memory copy objects */
#define NV_M2MF_OBJS 8
#define NV_NTF_OBJS  32
typedef struct nv_m2mf_t {
    uint32_t inst; /* PRAMIN instance, 0 = free slot */
    uint32_t dma_notify, dma_in, dma_out; /* PRAMIN instances of the bound DMA objects */
    uint32_t off_in, off_out, pitch_in, pitch_out, line_len, line_count, format;
    int      notify_pending;
} nv_m2mf_t;

#define NV_SIFM_OBJS 8 /* SIFM objects a channel keeps the image DMA and surface of */

/* Context of one SIFM object, keyed by its instance. */
typedef struct nv_sifm_obj_t {
    uint32_t inst, dma; /* object instance, image DMA instance */
    int      swz;       /* its surface is the swizzled one */
} nv_sifm_obj_t;

/* PGRAPH 2D state per channel: nouveau binds one object per class per channel. NOTES: 2D classes */
typedef struct nv_2d_t {
    uint32_t dma_src, dma_dst; /* surface 2D: source and destination DMA instances */
    uint32_t surf_fmt, pitch_src, pitch_dst, off_src, off_dst;
    uint8_t  rop;
    uint32_t patt_fmt, patt_mono_fmt, patt_shape, patt_color[2], patt_mono[2];
    uint32_t patt_select;                 /* 1 mono, 2 the 8x8 colour pattern */
    uint32_t patt_rgb[64];                /* colour pattern, row-major, as sent */
    int      patt_rgb_kind, patt_rgb_bpp; /* its colour kind and bytes a pixel */
    int32_t  clip_x, clip_y, clip_w, clip_h;
    uint32_t blit_op, blit_in, blit_out;
    uint32_t gdi_op, gdi_mono_fmt, gdi_color1a, gdi_rect_point;
    uint32_t gdi_clipc_tl, gdi_clipc_br, gdi_color0c, gdi_color1c, gdi_size_inc, gdi_size_outc, gdi_pointc;
    uint32_t gdi_bit; /* GDI type C/E: mono bits consumed */
    uint32_t gdi_color_fmt;
    uint32_t gdi_color1t, gdi_size_t, gdi_point_t; /* GDI colour 1 of types B, C, F; type C size and point */
    uint32_t ifc_op, ifc_fmt, ifc_point, ifc_size_out, ifc_size_in; /* class 61 image from CPU */
    uint32_t idx_lut, idx_op, idx_fmt, idx_index_fmt, idx_lut_off, idx_point, idx_size_out, idx_size_in;
    uint32_t img_x, img_y; /* image from CPU: next pixel in its size-in rect */
    uint32_t rect_op, rect_fmt, rect_color, rect_point;   /* class 5E solid rectangle */
    uint32_t swz_dma, swz_fmt, swz_off;                   /* class 52 swizzled surface */
    uint32_t ckey_fmt, ckey_color;                        /* class 57 colour key */
    int      sifm_swz;                                    /* SIFM writes the swizzled surface */
    uint32_t cur_inst;                                    /* instance of the object the method is for */
    nv_sifm_obj_t sifm_obj[NV_SIFM_OBJS];
    int      sifm_obj_next;
    uint32_t sifm_fmt, sifm_op, sifm_clip_pt, sifm_clip_sz, sifm_out_pt, sifm_out_sz, sifm_dsdx, sifm_dtdy;
    uint32_t sifm_dma, sifm_in_sz, sifm_in_fmt, sifm_in_off; /* class 89 scaled image from memory */
    uint32_t sifc_op, sifc_fmt, sifc_size_in, sifc_dxdu, sifc_dydv, sifc_clip_pt, sifc_clip_sz, sifc_point;
    uint32_t tfc_dst; /* TFC target class: 052 swizzled, 062 surface 2D, 0 none */
    uint32_t tfc_fmt, tfc_point, tfc_size, tfc_clip_h, tfc_clip_v, tfc_x, tfc_y, tfc_drops; /* class 7B TFC */
    uint32_t rects, lim_drops; /* rects logged; writes past the DMA limit */
} nv_2d_t;

/* FIFO channel: DMA pusher state and subchannel bindings. */
typedef struct nv_chan_t {
    uint32_t  put, get, ref, ret, dma_inst;
    uint32_t  dcount, mthd;
    int       subc, nonincr;
    uint32_t  subc_inst[8], subc_class[8], subc_engine[8];
    nv_m2mf_t m2mf[NV_M2MF_OBJS];
    nv_2d_t   g2d;
    uint32_t  ntf_inst[NV_NTF_OBJS], ntf_dma[NV_NTF_OBJS]; /* 2D object instance and its notify DMA */
} nv_chan_t;

/* Post-transform vertex: window x y, z in depth units, clip w, rgba8 colours, s t r q per unit before the divide.
   c = clip position for near/far clip. proj 0 = D3D pretransformed XYZRHW. fog 1 = no fog. */
typedef struct nv_vtx_t {
    float   x, y, z, w;
    float   c[4];
    float   fog;
    int     proj;
    uint8_t col[4], col2[4];
    float   tc[2][4];
} nv_vtx_t;

/* Celsius 3D, classes 56/96/98/99: GL and D3D7 fixed function. m[] = last data per method offset, read at draw. */
typedef struct nv_3d_t {
    uint32_t m[NV_C3D_WORDS];
    uint32_t dma_notify, dma_tex[2], dma_vtxbuf, dma_color, dma_zeta; /* PRAMIN instances */
    int      chid, notify_pending;
    uint8_t  cur_col[4], cur_col2[4]; /* current primary/secondary colour: glColor, glSecondaryColor */
    uint32_t inl[64], inl_n; /* VTXBUF_DATA dwords of the inline vertex so far */
    int      inl_on;         /* fetch reads the inline vertex */
    int      vb_draw;        /* draw used DMA_VTXBUF; kept for the snapshot layout */
    float    cur_tc[2][4];            /* current texcoords: glTexCoord */
    float    cur_nor[3];              /* current normal: glNormal */
    uint32_t prim, nvtx;              /* open BEGIN primitive, 0 = none; vertices since BEGIN */
    nv_vtx_t v[3];                    /* held vertices for strip/fan assembly */
    uint32_t draws, tris, pixels;     /* per-draw counts; draws = draw number for the log */
    uint32_t clipped;                 /* triangles near/far clipped, all draws */
} nv_3d_t;

/* DMA object words 0-2, cached at epoch. */
typedef struct nv_dmac_t {
    uint64_t epoch;
    uint32_t inst, w0, limit, w2;
} nv_dmac_t;

typedef struct nv15_t {
    svga_t svga;
    rom_t  bios_rom;

    mem_mapping_t mmio_mapping;
    mem_mapping_t lfb_mapping;

    uint8_t  pci_regs[256];
    uint8_t  pci_slot;
    uint8_t  int_line;
    uint32_t mmio_base;
    uint32_t lfb_base;
    uint32_t vram_size;

    uint8_t  crtc_unlocked; /* CR1F: 57h unlocks extended CRTC */
    uint32_t rma_addr;
    uint32_t rma_latch;

    void *i2c[3]; /* I2C bus 0: CR3F/CR3E monitor DDC; bus 1 CR37/CR36, bus 2 CR51/CR50: empty */
    void *ddc;

    int64_t  ptimer_offset; /* ns added to the emulated clock; set by TIME writes */

    uint32_t intr[6];   /* pending bits per nv15_isrc entry */
    uint8_t  irq_state; /* pci_irq's handle for INTA */
    int      irq_level; /* last INTA level sent */
    int      sw_stall;  /* software method parked in CACHE1; pusher waits */
    pc_timer_t ptimer_alarm; /* PTIMER ALARM_0 */
    /* Fill-rate throttle: each 3D fragment costs 1000 / fill_mpix ns; 0 = off. See geforce2_agp/FILL_THROTTLE.md. */
    int        fill_mpix;
    uint64_t   gpu_frags;   /* fragments not yet charged */
    double     gpu_owed_ns; /* owed ns not yet waited */
    int        gpu_busy;    /* gpu_timer running; pusher waits */
    uint64_t   gpu_frags_total;  /* fragments counted, never reset; the nv15.gpu.flip event carries it */
    uint64_t   gpu_waited_ns;    /* emulated ns gpu_timer has been set to wait, never reset */
    pc_timer_t gpu_timer;
    /* Host-paced charge: host ns the emulation thread spends in the stub cost gpu_pace / 100 times as many emulated
       ns; 0 = off. Adds to the fill_mpix charge. See geforce2_agp/FILL_THROTTLE.md. */
    int        gpu_pace;
    uint64_t   gpu_host_ns;      /* host ns charged by gpu_pace, never reset */

    nv_chan_t chan[32];
    int       chan_loaded;
    int       in_pusher;

    /* DMA object cache, valid while epoch == dmac_epoch. See nv15_dma_obj. */
    uint64_t  dmac_epoch;
    nv_dmac_t dmac[16];

    int rmm_bar0, rmm_vram, rmm_pramin, rmm_crtc, rmm_perf; /* RMM device-space handles, -1 when none */

    nv_3d_t c3d;

    uint32_t reg_count;
    nv_reg_t regs[NV_REGS_SIZE];
} nv15_t;

#define NV_C1_PUSH0       0x003200
#define NV_C1_PUT         0x003210
#define NV_C1_STATUS      0x003214 /* bit 4: empty, GET == PUT */
#define NV_RUNOUT_STATUS  0x002400 /* bit 4: runout FIFO empty; never used */
#define NV_C1_PULL0       0x003250
#define NV_C1_GET         0x003270
#define NV_C1_METHOD      0x003800 /* METHOD(i) at 3800 + 8i, DATA(i) at 3804 + 8i, 32 entries */
#define NV_PFIFO_CACHES   0x002500
#define NV_PMC_INTR_EN    0x000140
#define NV_PFIFO_INTR_CACHE_ERROR 0x00000001
#define NV_PCRTC_INTR_VBLANK      0x00000001
#define NV_PTIMER_INTR_ALARM      0x00000001
#define NV_PTIMER_ALARM_0         0x009420

/* BAR0 units: each starts at its BASE and runs to the next BASE unless noted */
#define NV_PMC_BASE     0x000000
#define NV_PBUS_BASE    0x001000
#define NV_PFIFO_BASE   0x002000
#define NV_PCLOCK_BASE  0x004000
#define NV_PVIDEO_BASE  0x008000
#define NV_PTIMER_BASE  0x009000
#define NV_PCIO_BASE    0x00a000
#define NV_PCIO_END     0x00c000
#define NV_PRMVIO_BASE  0x0c0000
#define NV_PFB_BASE     0x100000
#define NV_PEXTDEV_BASE 0x101000
#define NV_PROM_BASE    0x300000
#define NV_PROM_SIZE    0x010000
#define NV_PGRAPH_BASE  0x400000
#define NV_PGRAPH_SIZE  0x002000
#define NV_PCRTC_BASE   0x600000
#define NV_PRMCIO_BASE  0x601000
#define NV_PRAMDAC_BASE 0x680000
#define NV_PRMDIO_BASE  0x681000
#define NV_PRAMIN_BASE  0x700000
#define NV_USER_BASE    0x800000
#define NV_UNIT_4K      0x001000 /* PTIMER, PRMVIO, PFB, PEXTDEV, PCRTC, PRMCIO, PRAMDAC, PRMDIO size */

/* Every interrupt unit: status at +0x100 (write 1 clears), enable at +0x140 */
#define NV_INTR_STAT_OFF 0x100
#define NV_INTR_EN_OFF   0x140
/* PMC_INTR_0 bit of each unit */
#define NV_PMC_INTR_PFIFO  (1u << 8)
#define NV_PMC_INTR_PGRAPH (1u << 12)
#define NV_PMC_INTR_PVIDEO (1u << 16)
#define NV_PMC_INTR_PTIMER (1u << 20)
#define NV_PMC_INTR_PCRTC  (1u << 24)
#define NV_PMC_INTR_PBUS   (1u << 28)
#define NV_PMC_INTR_EN_HW  0x1 /* PMC_INTR_EN_0 bit 0: drive INTA */

/* PRAMDAC and PCRTC registers */
#define NV_PRAMDAC_VPLL             (NV_PRAMDAC_BASE + 0x508)
#define NV_PRAMDAC_GENERAL_CONTROL  (NV_PRAMDAC_BASE + 0x600)
#define NV_PRAMDAC_GC_ALT_MODE_SEL  (1u << 12)
#define NV_PCRTC_START              (NV_PCRTC_BASE + 0x800)
/* PLL word: M 7:0, N 15:8, log2 P 18:16 */
#define NV_PLL_M_MASK  0xff
#define NV_PLL_N_SHIFT 8
#define NV_PLL_N_MASK  0xff
#define NV_PLL_P_SHIFT 16
#define NV_PLL_P_MASK  0x7
#define NV_PLL_MIN_HZ  1e6 /* below this the VPLL word is unprogrammed; keep the svga default clock */

/* VGA I/O ports and the BAR0 aliases of them */
#define VGA_MONO_CRTC_PORT   0x3b0 /* 3b0-3bf */
#define VGA_COLOR_CRTC_PORT  0x3d0 /* 3d0-3df */
#define VGA_CRTC_PORT_MASK   0xfff0
#define VGA_CRTC_MONO_XOR    (VGA_MONO_CRTC_PORT ^ VGA_COLOR_CRTC_PORT)
#define VGA_MISC_IO_SEL      0x01 /* miscout bit 0: CRTC at 3dx, clear = 3bx */
#define VGA_CRTC_INDEX_PORT  0x3d4
#define VGA_CRTC_DATA_PORT   0x3d5
#define VGA_ATTR_PORT        0x3c0 /* PRMVIO alias base: 3c0-3cf */
#define VGA_DAC_PORT         0x3c6 /* PRMDIO alias: 3c6-3c9 */
#define NV_ALIAS_VIO_FIRST   (NV_PRMVIO_BASE + 0x3c0)
#define NV_ALIAS_VIO_LAST    (NV_PRMVIO_BASE + 0x3cf)
#define NV_ALIAS_CIO_FIRST   (NV_PRMCIO_BASE + 0x3b0)
#define NV_ALIAS_CIO_LAST    (NV_PRMCIO_BASE + 0x3df)
#define NV_ALIAS_DIO_FIRST   (NV_PRMDIO_BASE + 0x3c6)
#define NV_ALIAS_DIO_LAST    (NV_PRMDIO_BASE + 0x3c9)
#define NV_ALIAS_CRTC_DATA_A (NV_PRMCIO_BASE + 0x3d5)
#define NV_ALIAS_CRTC_DATA_B (NV_PRMVIO_BASE + 0x3d5)

/* CRTC indexes. Standard VGA ones first */
#define VGA_CR_CURSOR_LOC_HI 0x0e
#define VGA_CR_VRETRACE_START 0x10
#define VGA_CR_VRETRACE_END  0x11 /* bit 7: write-protect CR0-CR7 */
#define VGA_CR11_PROTECT     0x80
#define VGA_CR_OVERFLOW      0x07
#define VGA_CR7_LINECMP8     0x10 /* CR7 bit 4: still writable under CR11 protect */
#define VGA_CR_PROTECT_LAST  7
/* NVIDIA extended CRTC */
#define NV_CR_EXT_FIRST      0x19 /* CR19 and up are extended; locked until CR1F = NV_CR_UNLOCK_KEY */
#define NV_CR_START_OFFSET   0x19 /* start address 20:16 in 4:0, row offset 10:8 in 7:5 */
#define NV_CR19_START_MASK   0x1f
#define NV_CR19_OFFSET_MASK  0xe0
#define NV_CR_LOCK           0x1f
#define NV_CR_UNLOCK_KEY     0x57
#define NV_CR1F_READ_UNLOCKED 0x03
#define NV_CR1F_READ_LOCKED  0x01
#define NV_CR_TIMING_HI      0x25 /* bit 10 of vertical total, display end, sync start, blank start */
#define NV_CR25_VTOTAL       0x01
#define NV_CR25_DISPEND      0x02
#define NV_CR25_VSYNCSTART   0x04
#define NV_CR25_VBLANKSTART  0x08
#define NV_CR25_HBLANKEND6   0x10
#define NV_CR_PIXEL_FORMAT   0x28 /* bits 1:0 */
#define NV_CR28_FMT_MASK     0x03
#define NV_CR28_FMT_8BPP     1
#define NV_CR28_FMT_16BPP    2
#define NV_CR28_FMT_32BPP    3
#define NV_CR_HORIZ_HI       0x2d /* bit 8 of htotal, display end, hblank start, hsync start in bits 0 to 3 */
#define NV_CR2D_HTOTAL8      0x01
#define NV_CR2D_HDISP8       0x02
#define NV_CR2D_HBLANKSTART8 0x04
#define NV_CR_VERT_HI        0x41 /* bit 11 of vtotal, display end, vsync start, vblank start in bits 0, 2, 4, 6 */
#define NV_CR41_VTOTAL       0x01
#define NV_CR41_DISPEND      0x04
#define NV_CR41_VSYNCSTART   0x10
#define NV_CR41_VBLANKSTART  0x40
#define NV_CR_OFFSET_HI      0x42 /* bit 6: bit 11 of the row offset */
#define NV_CR42_OFFSET11     0x40
#define NV_CR_RMA            0x38 /* bit 0 enable, 2:1 mode */
#define NV_CR38_ENABLE       0x01
#define NV_CR38_MODE_SHIFT   1
#define NV_CR38_MODE_MASK    3
#define NV_CR_I2C0_READ      0x3e
#define NV_CR_I2C0_WRITE     0x3f
#define NV_CR_I2C1_READ      0x36
#define NV_CR_I2C1_WRITE     0x37
#define NV_CR_I2C2_READ      0x50
#define NV_CR_I2C2_WRITE     0x51
#define NV_CR_I2C_WR_SCL     0x20 /* write register: SCL bit 5, SDA bit 4 */
#define NV_CR_I2C_WR_SDA     0x10
#define NV_CR_I2C_RD_SCL_SHIFT 2  /* read register: SCL bit 2, SDA bit 3 */
#define NV_CR_I2C_RD_SDA_SHIFT 3
#define NV_CR_I2C_RD_MASK    0x0c
#define NV_CR_RMM_LOG_FIRST  0x40 /* extended CRTC reads from here on go to the RMM event stream */

/* RMA window: CR38 mode 0 reads the signature, 1 sets the pointer, 2 reads, 3 writes; port 3d0 + byte lane */
#define NV_RMA_SIGNATURE     0x2b16d065
#define NV_RMA_MODE_SIGNATURE 0
#define NV_RMA_MODE_POINTER  1
#define NV_RMA_MODE_READ     2
#define NV_RMA_MODE_WRITE    3
#define NV_RMA_LANE_MASK     3
#define NV_RMA_LAST_LANE     3 /* a mode 2/3 write acts on byte 3 */

/* Hash and size helpers */
#define NV_REG_HASH_MUL      2654435761u /* Knuth multiplicative hash, 2^32 / golden ratio */
#define NV_LOG_READS_PER_REG 8   /* register log: reads logged before they are counted as polls */
#define NV_LOG_POLL_FIRST    256 /* first poll count logged; then each power of two */
#define NV_LOG_CR_STR        8
#define NV_PRAMIN_BLOCK_SHIFT 16
#define NV_PRAMIN_BLOCK      (1u << NV_PRAMIN_BLOCK_SHIFT)
#define NV_VRAM_PAGE_SHIFT   12 /* svga changedvram granule, also the DMA page */
#define NS_PER_US            1000.0
#define TIMER_FRAC           4294967296.0 /* TIMER_USEC is TSC ticks per us in 32.32 fixed point */
#define NV_PTIMER_NS_MASK    0x1full /* the PTIMER counter ticks in 32 ns steps */
#define NV_PTIMER_WRAP       0xffffffffu /* 32 bit counter: also the "no alarm" distance */
#define NV_PTIMER_ALARM_SLACK_NS 32.0

/* Interrupt sources: status reg, write 1 clears; enable reg; PMC_INTR_0 bit. */
enum { NV_IS_PBUS, NV_IS_PFIFO, NV_IS_PVIDEO, NV_IS_PTIMER, NV_IS_PGRAPH, NV_IS_PCRTC, NV_IS_N };
static const struct {
    uint32_t    stat, en, pmc;
    const char *name;
} nv15_isrc[NV_IS_N] = {
    { NV_PBUS_BASE + NV_INTR_STAT_OFF, NV_PBUS_BASE + NV_INTR_EN_OFF, NV_PMC_INTR_PBUS, "PBUS" },
    { NV_PFIFO_BASE + NV_INTR_STAT_OFF, NV_PFIFO_BASE + NV_INTR_EN_OFF, NV_PMC_INTR_PFIFO, "PFIFO" },
    { NV_PVIDEO_BASE + NV_INTR_STAT_OFF, NV_PVIDEO_BASE + NV_INTR_EN_OFF, NV_PMC_INTR_PVIDEO, "PVIDEO" },
    { NV_PTIMER_BASE + NV_INTR_STAT_OFF, NV_PTIMER_BASE + NV_INTR_EN_OFF, NV_PMC_INTR_PTIMER, "PTIMER" },
    { NV_PGRAPH_BASE + NV_INTR_STAT_OFF, NV_PGRAPH_BASE + NV_INTR_EN_OFF, NV_PMC_INTR_PGRAPH, "PGRAPH" },
    { NV_PCRTC_BASE + NV_INTR_STAT_OFF, NV_PCRTC_BASE + NV_INTR_EN_OFF, NV_PMC_INTR_PCRTC, "PCRTC" },
};

static video_timings_t timing_nv15_agp = { .type = VIDEO_AGP, .write_b = 2, .write_w = 2, .write_l = 1, .read_b = 20, .read_w = 20, .read_l = 21 };

/* Process-local, never in snapshots. */
static FILE    *nv15_logf;
static int      nv15_log_on = 1;
static uint64_t nv15_log_bytes;
static int      nv15_2d_mode_logs; /* 2D operations logged since the last PCRTC mode line */
static uint64_t nv15_log_max = 512ull << 20;
/* Set on render workers. The pixel probe runs on the submitting thread only. */
static _Thread_local int nv15_in_worker;
/* Set on the 3D front end thread. */
static _Thread_local int nv15_on_a3d;
/* 3D front end host ns running methods, and methods run, since the perf counters were reset */
static uint64_t nv15_a3d_busy_ns, nv15_a3d_n;
static int      nv15_a3d_on;
/* Submit-thread wait counts by cause. NEXT_* = all slots out. */
enum {
    NV_RBW_NEXT_PUSH,
    NV_RBW_NEXT_RT,
    NV_RBW_NEXT_TEX,
    NV_RBW_NEXT_WAR,
    NV_RBW_NEXT_FULL,
    NV_RBW_NEXT_GEO,
    NV_RBW_NEXT_2D,
    NV_RBW_METHOD,
    NV_RBW_NOTIFY,
    NV_RBW_FLIP,
    NV_RBW_VRAM,
    NV_RBW_DRAWEND,
    NV_RBW_SERIAL,
    NV_RBW_SERIAL_SWZ,
    NV_RBW_SERIAL_SELF,
    NV_RBW_LOG,
    NV_RBW_DEVICE,
    NV_RBW_A3D_METHOD,
    NV_RBW_A3D_REG,
    NV_RBW_A3D_VRAM,
    NV_RBW_A3D_OTHER,
    NV_RBW_N
};
/* Host ns of render waits on the emulation thread outside the pusher, charged at the next pusher run */
static uint64_t nv15_pace_wait_ns;
static int      nv15_pace_on, nv15_pace_in_pusher;
/* Render batch seq: being filled, last finished. JIT blocks used by unfinished batches are not evicted. */
static uint64_t nv15_rb_fill_seq = 1, nv15_rb_done_seq;
static int      nv15_rb_on;   /* the worker pool exists */
static int      nv15_rb_busy; /* a submitted batch is drawing on the workers */
static int      nv15_rb_held; /* filled batch held at pusher end, all slots out */
/* Pushbuffer generation: bumps on PRAMIN write, RMM poke, snapshot load. */
static uint64_t nv15_pb_gen;
/* NV15_OPT speedup bits. NOTES: NV15_OPT bits */
static int      nv15_opt;
static void     nv15_rb_touch(nv15_t *nv, uint32_t off, int len, int kind);
static int      nv15_rb_pending(void);
static int      nv15_rb_rect(nv15_t *nv, nv_2d_t *g, uint32_t op, int64_t base, int bpp, int x0, int x1, int y0,
                             int y1, uint32_t c);
static void     nv15_crtc_flip(nv15_t *nv, uint32_t val, int now);
static void     nv15_rb_vblank(nv15_t *nv);

static void     nv15_mmio_write_l(uint32_t addr, uint32_t val, void *priv);
static uint32_t nv15_mmio_read_l(uint32_t addr, void *priv);
static void     nv15_pci_write_reg(nv15_t *nv, int addr, uint8_t val);
static int      nv15_cur_chan(nv15_t *nv);
static int      nv15_a3d_busy(void);
static void     nv15_a3d_drain(int cause);
#ifdef USE_RMM
static void     nv15_a3d_event(const char *name, uint32_t a, uint32_t b);
/* RMM device hooks the 3D front end may call: its events are queued for the emulation thread. */
#    undef RMM_DEV_EVENT
#    define RMM_DEV_EVENT(name, a, b)                                                  \
        do {                                                                           \
            if (rmm_dev_armed) {                                                       \
                if (nv15_on_a3d)                                                       \
                    nv15_a3d_event((name), (uint32_t) (a), (uint32_t) (b));            \
                else                                                                   \
                    rmm_dev_event((name), (uint32_t) (a), (uint32_t) (b));             \
            }                                                                          \
        } while (0)
#    undef RMM_DEV_ACCESS
#    define RMM_DEV_ACCESS(h, off, len, kind, val)                                     \
        do {                                                                           \
            if (rmm_dev_watching && !nv15_on_a3d)                                      \
                rmm_dev_access((h), (uint32_t) (off), (len), (kind), (uint32_t) (val)); \
        } while (0)
#endif

/* Append to nv15_mmio.log, capped at NV15_LOG_MAX_MB. */
static void
nv15_logline(const char *fmt, ...)
{
    va_list ap;

    int     n;

    if (!nv15_logf || nv15_log_bytes >= nv15_log_max)
        return;
    va_start(ap, fmt);
    n = vfprintf(nv15_logf, fmt, ap);
    va_end(ap);
    if (n > 0)
        nv15_log_bytes += (uint64_t) n;
    if (nv15_log_bytes >= nv15_log_max)
        fprintf(nv15_logf, "log stopped at %llu MB: NV15_LOG_MAX_MB sets the cap\n",
                (unsigned long long) (nv15_log_bytes >> 20));
}

/* BAR0 unit name of an offset. */
static const char *
nv15_block(uint32_t a)
{
    if (a < NV_PBUS_BASE) return "PMC";
    if (a < NV_PFIFO_BASE) return "PBUS";
    if (a < NV_PCLOCK_BASE) return "PFIFO";
    if (a < NV_PCLOCK_BASE + NV_UNIT_4K) return "PCLOCK";
    if (a >= NV_PTIMER_BASE && a < NV_PTIMER_BASE + NV_UNIT_4K) return "PTIMER";
    if (a >= NV_PCIO_BASE && a < NV_PCIO_END) return "PCIO";
    if (a >= NV_PRMVIO_BASE && a < NV_PRMVIO_BASE + NV_UNIT_4K) return "PRMVIO";
    if (a >= NV_PFB_BASE && a < NV_PFB_BASE + NV_UNIT_4K) return "PFB";
    if (a >= NV_PEXTDEV_BASE && a < NV_PEXTDEV_BASE + NV_UNIT_4K) return "PEXTDEV";
    if (a >= NV_PROM_BASE && a < NV_PROM_BASE + NV_PROM_SIZE) return "PROM";
    if (a >= NV_PGRAPH_BASE && a < NV_PGRAPH_BASE + NV_PGRAPH_SIZE) return "PGRAPH";
    if (a >= NV_PCRTC_BASE && a < NV_PCRTC_BASE + NV_UNIT_4K) return "PCRTC";
    if (a >= NV_PRMCIO_BASE && a < NV_PRMCIO_BASE + NV_UNIT_4K) return "PRMCIO";
    if (a >= NV_PRAMDAC_BASE && a < NV_PRAMDAC_BASE + NV_UNIT_4K) return "PRAMDAC";
    if (a >= NV_PRMDIO_BASE && a < NV_PRMDIO_BASE + NV_UNIT_4K) return "PRMDIO";
    if (a >= NV_PRAMIN_BASE && a < NV_USER_BASE) return "PRAMIN";
    if (a >= NV_USER_BASE) return "USER";
    return "?";
}

/* Register shadow slot for addr; create allocates. */
static nv_reg_t *
nv15_reg(nv15_t *nv, uint32_t addr, int create)
{
    uint32_t h = (addr >> 2) * NV_REG_HASH_MUL;
    uint32_t i = h >> (32 - NV_REGS_BITS);

    for (uint32_t n = 0; n < NV_REGS_SIZE; n++) {
        nv_reg_t *r = &nv->regs[(i + n) & (NV_REGS_SIZE - 1)];
        if (r->flags & NV_REG_USED) {
            if (r->addr == addr)
                return r;
            continue;
        }
        if (!create || nv->reg_count >= NV_REGS_SIZE - 1)
            return NULL;
        r->addr  = addr;
        r->flags = NV_REG_USED;
        nv->reg_count++;
        return r;
    }
    return NULL;
}

/* Shadowed register value last written, else def. */
static uint32_t
nv15_store_get(nv15_t *nv, uint32_t addr, uint32_t def)
{
    nv_reg_t *r = nv15_reg(nv, addr, 0);

    return (r && (r->flags & NV_REG_WRIT)) ? r->val : def;
}

static void
nv15_store_set(nv15_t *nv, uint32_t addr, uint32_t val)
{
    nv_reg_t *r = nv15_reg(nv, addr, 1);

    if (r) {
        r->val = val;
        r->flags |= NV_REG_WRIT;
    }
}

/* VGA port aliases in BAR0 */
static int
nv15_vga_alias_quiet(uint32_t a)
{
    return (a >= NV_ALIAS_VIO_FIRST && a <= NV_ALIAS_VIO_LAST) || (a >= NV_ALIAS_CIO_FIRST && a <= NV_ALIAS_CIO_LAST)
           || (a >= NV_ALIAS_DIO_FIRST && a <= NV_ALIAS_DIO_LAST);
}

/* Register log: first 8 reads per register, then poll counts; every write except VGA aliases. */
static void
nv15_note(nv15_t *nv, uint32_t addr, uint32_t val, int write, int via_rma)
{
    nv_reg_t *r = nv15_reg(nv, addr, 1);
    uint32_t  n;

    if (!r)
        return;
    if (write)
        n = ++r->writes;
    else
        n = ++r->reads;
    if (write && nv15_vga_alias_quiet(addr))
        return;
    if (!nv15_logf)
        return;
    /* CRTC data read via BAR0: log the CR index */
    char cr[NV_LOG_CR_STR] = "";
    if (!write && (addr == NV_ALIAS_CRTC_DATA_A || addr == NV_ALIAS_CRTC_DATA_B))
        snprintf(cr, sizeof(cr), " CR%02x", nv->svga.crtcreg);
    if (write || n <= NV_LOG_READS_PER_REG) {
        nv15_logline("%c%s %06x %08x %-7s%s%s\n", write ? 'W' : 'R', via_rma ? "rma" : "   ",
                     addr, val, nv15_block(addr), cr, (!write && n == NV_LOG_READS_PER_REG) ? " (further reads not logged)" : "");
    } else if (n >= NV_LOG_POLL_FIRST && !(n & (n - 1))) {
        /* poll: logged at each power of two from 256 */
        nv15_logline("Rpoll %06x %08x %-7s read %u times%s\n", addr, val, nv15_block(addr), n, cr);
    }
}

/* PMC_INTR_0: one bit per source with an enabled pending bit. */
static uint32_t
nv15_pmc_intr(nv15_t *nv)
{
    uint32_t v = 0;

    for (int i = 0; i < NV_IS_N; i++)
        if (nv->intr[i] & nv15_store_get(nv, nv15_isrc[i].en, 0))
            v |= nv15_isrc[i].pmc;
    return v;
}

/* INTA = PMC_INTR_0 != 0 and PMC_INTR_EN_0 bit 0. */
static void
nv15_irq_update(nv15_t *nv)
{
    int level = nv15_pmc_intr(nv) && (nv15_store_get(nv, NV_PMC_INTR_EN, 0) & NV_PMC_INTR_EN_HW);

    /* only on change: reset runs before pci_add_card assigns the slot */
    if (level == nv->irq_level)
        return;
    nv->irq_level = level;
    if (level)
        pci_set_irq(nv->pci_slot, PCI_INTA, &nv->irq_state);
    else
        pci_clear_irq(nv->pci_slot, PCI_INTA, &nv->irq_state);
}

/* Set pending bits of source src, update INTA. */
static void
nv15_intr_raise(nv15_t *nv, int src, uint32_t bits)
{
    if ((nv->intr[src] & bits) != bits)
        RMM_DEV_EVENT("nv15.intr", (src << 24) | 1, bits);
    nv->intr[src] |= bits;
    nv15_irq_update(nv);
}

/* Status register -> source index, or -1. */
static int
nv15_isrc_stat(uint32_t a)
{
    for (int i = 0; i < NV_IS_N; i++)
        if (nv15_isrc[i].stat == a)
            return i;
    return -1;
}

/* Enable register -> source index; NV_IS_N for PMC_INTR_EN; -1 otherwise. */
static int
nv15_isrc_en(uint32_t a)
{
    if (a == NV_PMC_INTR_EN)
        return NV_IS_N;
    for (int i = 0; i < NV_IS_N; i++)
        if (nv15_isrc[i].en == a)
            return i;
    return -1;
}

static uint64_t nv15_ptimer_ns(nv15_t *nv);

/* Arm the PTIMER alarm for low 32 bits == ALARM_0. Wraps: 0xFFFFFFFF = 4.3 s tick. */
static void
nv15_alarm_arm(nv15_t *nv)
{
    uint32_t now   = (uint32_t) nv15_ptimer_ns(nv);
    uint32_t delta = nv15_store_get(nv, NV_PTIMER_ALARM_0, NV_PTIMER_WRAP) - now;

    timer_on_auto(&nv->ptimer_alarm, ((double) (delta ? delta : NV_PTIMER_WRAP) + NV_PTIMER_ALARM_SLACK_NS) / NS_PER_US);
}

/* PTIMER ALARM interrupt, then rearm. */
static void
nv15_alarm_fire(void *priv)
{
    nv15_t *nv = (nv15_t *) priv;

    nv15_intr_raise(nv, NV_IS_PTIMER, NV_PTIMER_INTR_ALARM);
    nv15_alarm_arm(nv);
}

/* svga vblank hook: latch a waiting flip, raise PCRTC VBLANK. */
static void
nv15_vblank_start(svga_t *svga)
{
    nv15_rb_vblank((nv15_t *) svga->priv);
    nv15_intr_raise((nv15_t *) svga->priv, NV_IS_PCRTC, NV_PCRTC_INTR_VBLANK);
}

/* PTIMER clock in ns from the emulated TSC, low 5 bits clear. */
static uint64_t
nv15_ptimer_ns(nv15_t *nv)
{
    double ns = ((double) tsc * NS_PER_US * TIMER_FRAC) / (double) TIMER_USEC;

    return ((uint64_t) ((int64_t) ns + nv->ptimer_offset)) & ~NV_PTIMER_NS_MASK;
}

/* PRAMIN offset -> VRAM offset. PRAMIN = last 1 MB of VRAM in reversed 64 KB blocks; self-inverse. */
static uint32_t
nv15_ramin_vram(nv15_t *nv, uint32_t off)
{
    off &= NV_PRAMIN_SIZE - 1;
    return nv->vram_size - ((off >> NV_PRAMIN_BLOCK_SHIFT) + 1) * NV_PRAMIN_BLOCK + (off & (NV_PRAMIN_BLOCK - 1));
}

/* Report a VRAM access to RMM: VRAM space, plus PRAMIN for the last 1 MB. */
static void
nv15_vram_note(nv15_t *nv, uint32_t off, int len, int kind, uint32_t val)
{
    RMM_DEV_ACCESS(nv->rmm_vram, off, len, kind, val);
    if (off + len > nv->vram_size - NV_PRAMIN_SIZE && kind == RMM_DEV_W) {
        nv->dmac_epoch++;
        nv15_pb_gen++;
    }
    if (off >= nv->vram_size - NV_PRAMIN_SIZE)
        RMM_DEV_ACCESS(nv->rmm_pramin, nv15_ramin_vram(nv, off) - (nv->vram_size - NV_PRAMIN_SIZE), len, kind, val);
}

/* Guest VRAM access: drain render batches it hits, then report. */
static void
nv15_vram_hook(nv15_t *nv, uint32_t off, int len, int kind, uint32_t val)
{
    /* 3D work queued to the front end never draws into PRAMIN, and the guest changes no instance object that queued
       work uses, so a PRAMIN access does not wait for the front end */
    if (nv15_a3d_busy() && off >= nv->vram_size - NV_PRAMIN_SIZE) {
        nv15_vram_note(nv, off, len, kind, val);
        return;
    }
    nv15_a3d_drain(NV_RBW_A3D_VRAM);
    if (nv15_rb_pending())
        nv15_rb_touch(nv, off, len, kind);
    nv15_vram_note(nv, off, len, kind, val);
}

/* Stub VRAM dword read: drains render batches it hits, reports to RMM. */
static uint32_t
nv15_vram_l(nv15_t *nv, uint32_t off)
{
    uint32_t v;

    off &= nv->vram_size - 1;
    if (!nv15_a3d_busy() || off < nv->vram_size - NV_PRAMIN_SIZE) {
        nv15_a3d_drain(NV_RBW_A3D_VRAM);
        if (nv15_rb_pending())
            nv15_rb_touch(nv, off & ~3u, 4, RMM_DEV_R);
    }
    v = *(uint32_t *) &nv->svga.vram[off & ~3u];
    nv15_vram_note(nv, off & ~3u, 4, RMM_DEV_R, v);
    return v;
}

/* Stub VRAM dword write; marks the display page dirty. */
static void
nv15_vram_set_l(nv15_t *nv, uint32_t off, uint32_t val)
{
    off &= nv->vram_size - 1;
    nv15_vram_hook(nv, off & ~3u, 4, RMM_DEV_W, val);
    *(uint32_t *) &nv->svga.vram[off & ~3u] = val;
    nv->svga.changedvram[off >> NV_VRAM_PAGE_SHIFT] = changeframecount;
}

/* PRAMDAC PLL 680500/680504/680508: M 7:0, N 15:8, log2 P 18:16. */
static double
nv15_pll_hz(uint32_t pll)
{
    uint32_t m = pll & NV_PLL_M_MASK;
    uint32_t n = (pll >> NV_PLL_N_SHIFT) & NV_PLL_N_MASK;
    uint32_t p = (pll >> NV_PLL_P_SHIFT) & NV_PLL_P_MASK;

    if (!m || !n)
        return 0.0;
    return (double) NV15_CRYSTAL_KHZ * 1000.0 * n / m / (double) (1 << p);
}

/* svga recalctimings: extended CRTC bits, CR28 pixel depth, PCRTC_START, VPLL clock. */
static void
nv15_recalctimings(svga_t *svga)
{
    nv15_t  *nv  = (nv15_t *) svga->priv;
    uint8_t  fmt = svga->crtc[NV_CR_PIXEL_FORMAT] & NV_CR28_FMT_MASK;
    uint32_t vpll;

    /* CR19: start 20:16 in 4:0, offset 10:8 in 7:5. CR42 bit 6: offset bit 11.
       CR25: vertical timing bit 10, hblank end bit 6 in bit 4. CR41: vertical timing bit 11.
       CR2D: bit 8 of htotal in bit 0, display end in bit 1, hblank start in bit 2, hsync start in bit 3. */
    svga->memaddr_latch += (uint32_t) (svga->crtc[NV_CR_START_OFFSET] & NV_CR19_START_MASK) << 16;
    svga->rowoffset += (svga->crtc[NV_CR_START_OFFSET] & NV_CR19_OFFSET_MASK) << 3;
    if (svga->crtc[NV_CR_OFFSET_HI] & NV_CR42_OFFSET11)
        svga->rowoffset += NV_CRTC_BIT11;
    if (svga->crtc[NV_CR_TIMING_HI] & NV_CR25_VTOTAL)
        svga->vtotal += NV_CRTC_BIT10;
    if (svga->crtc[NV_CR_TIMING_HI] & NV_CR25_DISPEND)
        svga->dispend += NV_CRTC_BIT10;
    if (svga->crtc[NV_CR_TIMING_HI] & NV_CR25_VSYNCSTART)
        svga->vsyncstart += NV_CRTC_BIT10;
    if (svga->crtc[NV_CR_TIMING_HI] & NV_CR25_VBLANKSTART)
        svga->vblankstart += NV_CRTC_BIT10;
    if (svga->crtc[NV_CR_VERT_HI] & NV_CR41_VTOTAL)
        svga->vtotal += NV_CRTC_BIT11;
    if (svga->crtc[NV_CR_VERT_HI] & NV_CR41_DISPEND)
        svga->dispend += NV_CRTC_BIT11;
    if (svga->crtc[NV_CR_VERT_HI] & NV_CR41_VSYNCSTART)
        svga->vsyncstart += NV_CRTC_BIT11;
    if (svga->crtc[NV_CR_VERT_HI] & NV_CR41_VBLANKSTART)
        svga->vblankstart += NV_CRTC_BIT11;
    if (svga->crtc[NV_CR_HORIZ_HI] & NV_CR2D_HTOTAL8)
        svga->htotal += NV_CRTC_BIT8;
    if (svga->crtc[NV_CR_HORIZ_HI] & NV_CR2D_HDISP8) {
        svga->hdisp += NV_CRTC_BIT8 * svga->dots_per_clock;
        svga->hdisp_time += NV_CRTC_BIT8;
    }
    if (svga->crtc[NV_CR_HORIZ_HI] & NV_CR2D_HBLANKSTART8)
        svga->hblankstart += NV_CRTC_BIT8;
    /* hblank end, 7 bits with bit 6 from CR25. NOTES: CRTC extension bits */
    if (svga->crtc[NV_CR_TIMING_HI] & NV_CR25_HBLANKEND6)
        svga->hblank_end_val |= NV_CR25_HBLANKEND_BIT;
    svga->hblank_end_mask = NV_HBLANKEND_MASK;
    if (svga->hblankstart + ((svga->hblank_end_val - svga->hblankstart) & NV_HBLANKEND_MASK) < svga->htotal)
        svga->hblank_end_val |= NV_HBLANKEND_7BIT_SEL;
    /* Line compare has no extended bits: all ones, 3FF, is off at every height, as Detonator leaves it for modes
       taller than 1024 lines. */
    if (svga->split == NV_LINECMP_OFF + 1)
        svga->split = NV_SPLIT_NEVER;

    if (fmt) {
        svga->fb_only = 1;
        svga->lowres  = 0;
        switch (fmt) {
            case NV_CR28_FMT_8BPP:
                svga->bpp    = 8;
                svga->render = svga_render_8bpp_highres;
                break;
            case NV_CR28_FMT_16BPP:
                /* PRAMDAC_GENERAL_CONTROL ALT_MODE_SEL: 565 over 555 */
                if (nv15_store_get(nv, NV_PRAMDAC_GENERAL_CONTROL, 0) & NV_PRAMDAC_GC_ALT_MODE_SEL) {
                    svga->bpp    = 16;
                    svga->render = svga_render_16bpp_highres;
                } else {
                    svga->bpp    = 15;
                    svga->render = svga_render_15bpp_highres;
                }
                break;
            default:
                svga->bpp    = 32;
                svga->render = svga_render_32bpp_highres;
                break;
        }
        /* PCRTC_START: scanout base in bytes, plus VGA start */
        svga->memaddr_latch += nv15_store_get(nv, NV_PCRTC_START, 0) >> 2;
        vpll = nv15_store_get(nv, NV_PRAMDAC_VPLL, 0);
        if (nv15_pll_hz(vpll) > NV_PLL_MIN_HZ)
            svga->clock = (cpuclock * (double) (1ULL << 32)) / nv15_pll_hz(vpll);
        {
            /* one line per new mode, start address left out so flips stay quiet */
            static int last[8];
            int        cur[8] = { svga->hdisp, svga->dispend, svga->htotal, svga->vtotal, svga->rowoffset,
                                  svga->bpp, svga->split, svga->hblankstart };

            if (memcmp(cur, last, sizeof cur)) {
                memcpy(last, cur, sizeof cur);
                nv15_2d_mode_logs = 0;
                nv15_logline("PCRTC mode %dx%d %d bpp: htotal %d hblank %d-%02x vtotal %d offset %d split %d; "
                             "CR00 %02x CR01 %02x CR02 %02x CR03 %02x CR05 %02x CR07 %02x CR09 %02x CR12 %02x "
                             "CR13 %02x CR18 %02x CR19 %02x CR25 %02x CR2D %02x CR41 %02x CR42 %02x\n",
                             svga->hdisp, svga->dispend, svga->bpp, svga->htotal, svga->hblankstart,
                             svga->hblank_end_val, svga->vtotal, svga->rowoffset, svga->split, svga->crtc[0],
                             svga->crtc[1], svga->crtc[2], svga->crtc[3], svga->crtc[5], svga->crtc[7],
                             svga->crtc[9], svga->crtc[0x12], svga->crtc[0x13], svga->crtc[0x18],
                             svga->crtc[NV_CR_START_OFFSET], svga->crtc[NV_CR_TIMING_HI],
                             svga->crtc[NV_CR_HORIZ_HI], svga->crtc[NV_CR_VERT_HI], svga->crtc[NV_CR_OFFSET_HI]);
            }
        }
    } else
        svga->fb_only = 0;
}

static uint8_t nv15_in(uint16_t addr, void *priv);
static void    nv15_out(uint16_t addr, uint8_t val, void *priv);

/* RMA, real-mode BAR0 window via CR38: 0 signature, 1 pointer, 2 read, 3 write on byte 3. Pointer >= 16 MB = VRAM.
   NOTES: RMA */
static uint8_t
nv15_rma_in(nv15_t *nv, uint16_t port)
{
    uint8_t  mode = (nv->svga.crtc[NV_CR_RMA] >> NV_CR38_MODE_SHIFT) & NV_CR38_MODE_MASK;
    uint32_t a    = nv->rma_addr & (NV_BAR0_SIZE - 4);
    uint32_t v;

    switch (mode) {
        case NV_RMA_MODE_SIGNATURE:
            v = NV_RMA_SIGNATURE;
            break;
        case NV_RMA_MODE_POINTER:
            v = nv->rma_addr;
            break;
        case NV_RMA_MODE_READ:
            if (nv->rma_addr >= NV_BAR0_SIZE)
                v = nv15_vram_l(nv, nv->rma_addr - NV_BAR0_SIZE);
            else
                v = nv15_mmio_read_l(nv->mmio_base + a, nv);
            break;
        default:
            v = nv->rma_latch;
            break;
    }
    return (v >> ((port & NV_RMA_LANE_MASK) * 8)) & 0xff;
}

/* RMA port write. See nv15_rma_in. */
static void
nv15_rma_out(nv15_t *nv, uint16_t port, uint8_t val)
{
    uint8_t mode  = (nv->svga.crtc[NV_CR_RMA] >> NV_CR38_MODE_SHIFT) & NV_CR38_MODE_MASK;
    int     shift = (port & NV_RMA_LANE_MASK) * 8;

    switch (mode) {
        case NV_RMA_MODE_POINTER:
            nv->rma_addr = (nv->rma_addr & ~(0xffu << shift)) | ((uint32_t) val << shift);
            break;
        case NV_RMA_MODE_READ:
        case NV_RMA_MODE_WRITE:
            nv->rma_latch = (nv->rma_latch & ~(0xffu << shift)) | ((uint32_t) val << shift);
            if ((port & NV_RMA_LANE_MASK) != NV_RMA_LAST_LANE)
                break;
            if (nv->rma_addr >= NV_BAR0_SIZE)
                nv15_vram_set_l(nv, nv->rma_addr - NV_BAR0_SIZE, nv->rma_latch);
            else
                nv15_mmio_write_l(nv->mmio_base + (nv->rma_addr & (NV_BAR0_SIZE - 4)), nv->rma_latch, nv);
            break;
        default:
            break;
    }
}

/* ---- VGA I/O: extended CRTC, CR1F lock, CR38 RMA window, CR3F/37/51 I2C ---- */
static void
nv15_out(uint16_t addr, uint8_t val, void *priv)
{
    nv15_t  *nv   = (nv15_t *) priv;
    svga_t  *svga = &nv->svga;
    uint8_t  old;
    uint8_t  idx;

    if (((addr & VGA_CRTC_PORT_MASK) == VGA_COLOR_CRTC_PORT || (addr & VGA_CRTC_PORT_MASK) == VGA_MONO_CRTC_PORT)
        && !(svga->miscout & VGA_MISC_IO_SEL))
        addr ^= VGA_CRTC_MONO_XOR;

    switch (addr) {
        case VGA_COLOR_CRTC_PORT + 0:
        case VGA_COLOR_CRTC_PORT + 1:
        case VGA_COLOR_CRTC_PORT + 2:
        case VGA_COLOR_CRTC_PORT + 3:
            if (svga->crtc[NV_CR_RMA] & NV_CR38_ENABLE)
                nv15_rma_out(nv, addr, val);
            return;
        case VGA_CRTC_INDEX_PORT:
            svga->crtcreg = val;
            return;
        case VGA_CRTC_DATA_PORT:
            idx = svga->crtcreg;
            if (idx < VGA_CR_PROTECT_LAST && (svga->crtc[VGA_CR_VRETRACE_END] & VGA_CR11_PROTECT))
                return;
            if (idx == VGA_CR_PROTECT_LAST && (svga->crtc[VGA_CR_VRETRACE_END] & VGA_CR11_PROTECT))
                val = (svga->crtc[VGA_CR_OVERFLOW] & ~VGA_CR7_LINECMP8) | (val & VGA_CR7_LINECMP8);
            if (idx == NV_CR_LOCK) {
                nv->crtc_unlocked = (val == NV_CR_UNLOCK_KEY);
                svga->crtc[NV_CR_LOCK] = val;
                return;
            }
            if (idx >= NV_CR_EXT_FIRST && !nv->crtc_unlocked)
                return;
            old             = svga->crtc[idx];
            svga->crtc[idx] = val;
            if (idx == NV_CR_I2C0_WRITE || idx == NV_CR_I2C1_WRITE || idx == NV_CR_I2C2_WRITE) {
                i2c_gpio_set(nv->i2c[idx == NV_CR_I2C0_WRITE ? 0 : idx == NV_CR_I2C1_WRITE ? 1 : 2],
                             !!(val & NV_CR_I2C_WR_SCL), !!(val & NV_CR_I2C_WR_SDA));
                return;
            }
            if (idx == NV_CR_RMA || idx == NV_CR_I2C0_READ || idx == NV_CR_I2C1_READ)
                return;
            if (idx >= NV_CR_EXT_FIRST && old != val)
                nv15_logline("Wcr  CR%02x %02x\n", idx, val);
            if (old != val && (idx < VGA_CR_CURSOR_LOC_HI || idx > VGA_CR_VRETRACE_START)) {
                svga->fullchange = changeframecount;
                svga_recalctimings(svga);
            }
            return;
        default:
            break;
    }
    svga_out(addr, val, svga);
}

static uint8_t
nv15_in(uint16_t addr, void *priv)
{
    nv15_t *nv   = (nv15_t *) priv;
    svga_t *svga = &nv->svga;

    if (((addr & VGA_CRTC_PORT_MASK) == VGA_COLOR_CRTC_PORT || (addr & VGA_CRTC_PORT_MASK) == VGA_MONO_CRTC_PORT)
        && !(svga->miscout & VGA_MISC_IO_SEL))
        addr ^= VGA_CRTC_MONO_XOR;

    switch (addr) {
        case VGA_COLOR_CRTC_PORT + 0:
        case VGA_COLOR_CRTC_PORT + 1:
        case VGA_COLOR_CRTC_PORT + 2:
        case VGA_COLOR_CRTC_PORT + 3:
            return (svga->crtc[NV_CR_RMA] & NV_CR38_ENABLE) ? nv15_rma_in(nv, addr) : 0xff;
        case VGA_CRTC_INDEX_PORT:
            return svga->crtcreg;
        case VGA_CRTC_DATA_PORT:
            if (svga->crtcreg == NV_CR_LOCK)
                return nv->crtc_unlocked ? NV_CR1F_READ_UNLOCKED : NV_CR1F_READ_LOCKED;
            if (svga->crtcreg >= NV_CR_EXT_FIRST && !nv->crtc_unlocked)
                return 0x00;
            if (svga->crtcreg == NV_CR_I2C0_READ || svga->crtcreg == NV_CR_I2C1_READ || svga->crtcreg == NV_CR_I2C2_READ) {
                void *bus = nv->i2c[svga->crtcreg == NV_CR_I2C0_READ ? 0 : svga->crtcreg == NV_CR_I2C1_READ ? 1 : 2];
                return (svga->crtc[svga->crtcreg] & ~NV_CR_I2C_RD_MASK) | (i2c_gpio_get_scl(bus) << NV_CR_I2C_RD_SCL_SHIFT)
                       | (i2c_gpio_get_sda(bus) << NV_CR_I2C_RD_SDA_SHIFT);
            }
            if (svga->crtcreg >= NV_CR_RMM_LOG_FIRST)
                RMM_DEV_EVENT("nv15.crtc.read", svga->crtcreg, svga->crtc[svga->crtcreg]);
            return svga->crtc[svga->crtcreg];
        default:
            break;
    }
    return svga_in(addr, svga);
}

/* VGA port aliases in BAR0, byte access. Returns 1 if addr is one. */
static int
nv15_vga_alias(uint32_t a, uint16_t *port)
{
    if (a >= NV_ALIAS_VIO_FIRST && a <= NV_ALIAS_VIO_LAST) {
        *port = VGA_ATTR_PORT + (a & 0xf);
        return 1;
    }
    if (a >= NV_ALIAS_CIO_FIRST && a <= NV_ALIAS_CIO_LAST) {
        *port = VGA_MONO_CRTC_PORT + (a - NV_ALIAS_CIO_FIRST);
        return 1;
    }
    if (a >= NV_ALIAS_DIO_FIRST && a <= NV_ALIAS_DIO_LAST) {
        *port = VGA_ATTR_PORT + (a & 0xf);
        return 1;
    }
    return 0;
}

/* ---- PFIFO: NV10 DMA pusher, synchronous inside the PUT write. NOTES: PFIFO pusher ---- */

#define NV_PFIFO_RAMHT    0x002210
#define NV_PFIFO_RAMFC    0x002214
#define NV_PFIFO_MODE     0x002504
#define NV_C1_PUSH1       0x003204
#define NV_C1_DMA_PUSH    0x003220
#define NV_C1_DMA_FETCH   0x003224
#define NV_C1_DMA_STATE   0x003228
#define NV_C1_DMA_INST    0x00322c
#define NV_C1_DMA_PUT     0x003240
#define NV_C1_DMA_GET     0x003244
#define NV_C1_REF_CNT     0x003248
#define NV_C1_ENGINE      0x003280
#define NV_C1_PULL1       0x003254
#define NV_C1_DMA_DCOUNT  0x0032a0
#define NV_RAMFC_STRIDE   32

/* RAMHT: config 15:0 = base >> 8, 17:16 = log2 size - 9; entry = handle, context (8 bytes) */
#define NV_RAMHT_BASE_MASK    0xffff
#define NV_RAMHT_BASE_SHIFT   8
#define NV_RAMHT_SIZE_SHIFT   16
#define NV_RAMHT_SIZE_MASK    3
#define NV_RAMHT_MIN_BITS     9
#define NV_RAMHT_ENTRY_SHIFT  3
#define NV_RAMHT_CTX_OFF      4
#define NV_RAMHT_CTX_VALID    0x80000000u
#define NV_RAMHT_CTX_CHID_SHIFT 24
#define NV_RAMHT_CTX_CHID_MASK  0x1f
#define NV_RAMHT_CTX_INST_MASK  0xffff /* instance in 16 byte units */
#define NV_RAMHT_CTX_ENGINE_SHIFT 16   /* 17:16: 0 software, else a graphics engine */
#define NV_RAMHT_CTX_ENGINE_MASK  3
#define NV_INST_SHIFT        4         /* instance units are 16 bytes */
#define NV_RAMHT_HASH_CHID_SHIFT 4     /* channel is xored in at (bits - 4) */

/* DMA object in PRAMIN: word 0 flags, word 1 limit, word 2 base (linear) or page table from +8 (4 bytes a page) */
#define NV_DMA_LIMIT_OFF     4
#define NV_DMA_ADDR_OFF      8
#define NV_DMA_ADJUST_SHIFT  20      /* w0 31:20 */
#define NV_DMA_TARGET_SHIFT  16      /* w0 17:16: 0 = VRAM, else system memory */
#define NV_DMA_TARGET_MASK   3
#define NV_DMA_LINEAR        0x2000  /* w0 bit 13 */
#define NV_DMA_PAGE_SHIFT    12
#define NV_DMA_PAGE_MASK     0xfffu
#define NV_DMAC_ENTRIES      16      /* direct-mapped cache, indexed by instance >> 4 */

/* Notifier: 16 byte entries, timestamp lo/hi, data word, status word */
#define NV_NTF_ENTRY_SIZE    16
#define NV_NTF_TIME_LO       0x0
#define NV_NTF_TIME_HI       0x4
#define NV_NTF_DATA          0x8
#define NV_NTF_STATUS        0xc

/* Method key in the shadow hash: bit 31 set, class at 31:16 below it, method in 15:0 */
#define NV_MTHD_KEY_FLAG     0x80000000u
#define NV_MTHD_NOTE_MAX     4

/* M2MF format word: bytes per pixel input 2:0, output 15:8 */
#define NV_M2MF_FMT_MASK     7
#define NV_M2MF_FMT_OUT_SHIFT 8

/* 2D: surface format (class 42/62 SURF_FORMAT), operation, mono bit order */
#define NV_SURF_Y8               1
#define NV_SURF_X1R5G5B5_Z1R5G5B5 2
#define NV_SURF_X1R5G5B5_X1R5G5B5 3
#define NV_SURF_R5G6B5           4
#define NV_SURF_Y16              5
#define NV_2D_OP_ROP_AND         1 /* operation: combine through the ROP3 */
#define NV_MONO_FMT_LSB_FIRST    2 /* mono format 1 is MSB first, 2 LSB first */
#define NV_PATT_DIM              8 /* 8x8 pattern, 64 bits in two words */
#define NV_PATT_SELECT_COLOR     2 /* class 44 PATTERN_SELECT: the 8x8 colour pattern */
#define NV_PATT_MASK             7
#define NV_MONO_BITS             32 /* mono bits in one data dword */
/* Colour kinds for nv15_2d_conv */
#define NV_CK_X8R8G8B8           0
#define NV_CK_R5G6B5             1
#define NV_CK_X1R5G5B5           2
#define NV_C5_MAX                31
/* 32-bit colour A8R8G8B8: alpha 31:24, red 23:16, green 15:8, blue 7:0 */
#define NV_PX_A8_SHIFT           24
#define NV_PX_R8_SHIFT           16
#define NV_PX_G8_SHIFT           8
/* R5G6B5: red 15:11, green 10:5, blue 4:0. X1R5G5B5 and A1R5G5B5: red 14:10, green 9:5, blue 4:0. A4R4G4B4: alpha 15:12, red 11:8, green 7:4, blue 3:0 */
#define NV_PX565_R_SHIFT         11
#define NV_PX565_G_SHIFT         5
#define NV_PX1555_R_SHIFT        10
#define NV_PX1555_G_SHIFT        5
#define NV_PX4444_A_SHIFT        12
#define NV_PX4444_R_SHIFT        8
#define NV_PX4444_G_SHIFT        4
/* FOG_COLOR: red 7:0, green 15:8, blue 23:16 */
#define NV_FOGCOL_G_SHIFT        8
#define NV_FOGCOL_B_SHIFT        16
#define NV_C6_MAX                63
/* Packed 16 bit pairs: points x low y high (signed); sizes w low h high (unsigned) */
#define NV_PT_X(v) ((int16_t) ((v) & 0xffff))
#define NV_CK_Y8                 3 /* 8 bit grey, replicated to all channels */
#define NV_Y8_REPLICATE          0x010101u
#define NV_2D_OP_SRCCOPY         3
#define NV_CLS_SWIZZLED_SURF     0x052
#define NV_CLS_SURF2D            0x062
/* Colour formats of the source: IFC and indexed LUT */
#define NV_SRCFMT_R5G6B5         1
#define NV_SRCFMT_X1R5G5B5_A     2
#define NV_SRCFMT_X1R5G5B5_B     3
/* GDI and rectangle colour format */
#define NV_GDIFMT_A16R5G6B5      1
#define NV_GDIFMT_X16A1R5G5B5    2
#define NV_GDIFMT_A8R8G8B8       3
/* SIFC source formats */
#define NV_SIFC_FMT_X1R5G5B5_A   1
#define NV_SIFC_FMT_X1R5G5B5_B   2
#define NV_SIFC_FMT_R5G6B5       5
#define NV_IDX_INDEX_4BIT        1 /* index format: 4 bit indexes, else 8 bit */
#define NV_RECT_LOG_MAX          16
#define NV_2D_MODE_LOG_MAX       256 /* GDI fills, blits, rectangles and image uploads logged after each new display mode */
#define NV_2D_LOG_MIN_PX         1024 /* smaller operations, such as icon and cursor work, are not logged */
#define NV_C3D_TARGET_DIFF_WORDS 0x400 /* methods 0 to FFC compared at each new 3D target */
#define NV_C3D_TARGET_DIFF_MAX   96
/* Swizzled surface format word: surface format 7:0, log2 width 23:16, log2 height 31:24 */
#define NV_SWZ_FMT_SURF(f)       ((f) & 0xff)
#define NV_SWZ_FMT_LW(f)         (((f) >> 16) & 0xff)
#define NV_SWZ_FMT_LH(f)         (((f) >> 24) & 0xff)
/* SIFM */
#define NV_SIFM_FMTS             10 /* source formats in the kind table */
#define NV_SIFM_PITCH_MASK       0xffff
#define NV_SIFM_ORIGIN_CENTER    1 /* in_fmt 23:16: sample at texel centres */
#define NV_SIFM_FILTER_SHIFT     24 /* in_fmt 31:24: 0 point sample, 1 bilinear */
#define NV_SIFM_FILTER_BILINEAR  1
#define NV_SIFM_HALF_TEXEL       (1 << (NV_SIFM_STEP_FRAC - 1))
#define NV_SIFM_WEIGHT_SHIFT     (NV_SIFM_STEP_FRAC - 8) /* bilinear weights in 1/256 */
#define NV_SURF_A8R8G8B8         10 /* surface format with 8-bit channels and alpha, for filtering */
#define NV_SIFM_POINT_FRAC       16 /* source start point is 16.16 */
#define NV_SIFM_STEP_FRAC        20 /* du/dv are 12.20, so sample = value >> 20 */
/* NV15_OPT speedup bits, see VID_NV15_NOTES.md */
#define NV_OPT_HOLD_BATCH        1     /* keep a batch back at pusher end while every slot is out */
#define NV_OPT_DEEP_BATCHES      2     /* 3 batches out to the workers instead of 1 */
#define NV_OPT_VTX_BLOCK_READ    4     /* read a vertex slot in one block read */
#define NV_OPT_RANGES            16    /* batch samples as ranges*/
#define NV_OPT_FAST_LOW_METHODS  32    /* methods below 0x100 pass without a flush */
#define NV_OPT_ASYNC_DRAW_END    64    /* end a draw without waiting for its triangles in submitted batches */
#define NV_OPT_FAST_SW_METHODS   128   /* software methods pass without a flush */
#define NV_OPT_VTX_PAGE_CACHE    256   /* keep the last vertex buffer page's translation */
#define NV_OPT_FLIP_AFTER_REAP   1024  /* latch a flip once earlier batches are reaped */
#define NV_OPT_WORKER_SETUP      2048  /* clip and set up triangles on the workers */
#define NV_OPT_WORKER_XFORM      4096  /* with WORKER_SETUP: transform vertices on the workers */
#define NV_OPT_SIX_BATCHES       8192  /* with DEEP_BATCHES: 6 batches out */
#define NV_OPT_HAZARD_PER_STATE  16384 /* with WORKER_SETUP: check hazards once per state in a batch */
#define NV_OPT_VRAM_UNION_FIRST  32768 /* test a host VRAM access against the union of submitted batches first */
#define NV_OPT_PB_RUNS           65536 /* read the pushbuffer in runs */
#define NV_OPT_VTX_COPY_READ      131072 /* with WORKER_XFORM and VTX_PAGE_CACHE: copy a vertex buffer vertex in one read, decode on the workers */
#define NV_OPT_RECT_RING         262144 /* with DEEP_BATCHES: solid rectangles in the batches, 2D surface, clip and rectangle state methods pass without flush */
#define NV_OPT_DXT_CACHE         8     /* per-worker DXT block cache */
#define NV_OPT_CENSUS_OFF        512   /* no fragment count when fill_mpix is 0 */
#define NV_OPT_SERIAL_SCOPED     524288 /* a draw on the emulation thread waits only for the batches it overlaps */
#define NV_OPT_RING_YIELD        1048576 /* a full batch ring stops the pusher until a batch is done, the guest runs on */
#define NV_OPT_METHOD_SCOPED     2097152 /* 2D engine methods pass without a flush; their VRAM access waits only for the batches it overlaps */
#define NV_OPT_ASYNC_3D          4194304 /* the pusher queues 3D methods to the 3D front end thread */
#define NV_OPT_ALL               7340031 /* the default when NV15_OPT is unset: every bit above but NV_OPT_RING_YIELD */

#define NV_PT_Y(v) ((int16_t) ((v) >> 16))
#define NV_SZ_W(v) ((v) & 0xffff)
#define NV_SZ_H(v) ((v) >> 16)

/* PRAMIN dword read/write through the reversed-block mapping. */
static uint32_t
nv15_pri_rd(nv15_t *nv, uint32_t off)
{
    return nv15_vram_l(nv, nv15_ramin_vram(nv, off & ~3u));
}

static void
nv15_pri_wr(nv15_t *nv, uint32_t off, uint32_t val)
{
    nv15_vram_set_l(nv, nv15_ramin_vram(nv, off & ~3u), val);
}

/* RAMHT entry: handle, context. Context: 31 valid, 28:24 channel, 17:16 engine, 15:0 instance >> 4. */
static uint32_t
nv15_ramht_find(nv15_t *nv, int chid, uint32_t handle)
{
    uint32_t cfg  = nv15_store_get(nv, NV_PFIFO_RAMHT, 0);
    uint32_t base = (cfg & NV_RAMHT_BASE_MASK) << NV_RAMHT_BASE_SHIFT;
    int      bits = ((cfg >> NV_RAMHT_SIZE_SHIFT) & NV_RAMHT_SIZE_MASK) + NV_RAMHT_MIN_BITS;
    uint32_t n    = 1u << bits;
    uint32_t h    = 0;
    uint32_t k    = handle;

    while (k) {
        h ^= k & (n - 1);
        k >>= bits;
    }
    h ^= (uint32_t) chid << (bits - NV_RAMHT_HASH_CHID_SHIFT);
    h &= n - 1;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t e   = base + (((h + i) & (n - 1)) << NV_RAMHT_ENTRY_SHIFT);
        uint32_t ctx = nv15_pri_rd(nv, e + NV_RAMHT_CTX_OFF);
        if (nv15_pri_rd(nv, e) == handle && (ctx & NV_RAMHT_CTX_VALID)
            && (int) ((ctx >> NV_RAMHT_CTX_CHID_SHIFT) & NV_RAMHT_CTX_CHID_MASK) == chid)
            return ctx;
        if (!(ctx & NV_RAMHT_CTX_VALID) && !nv15_pri_rd(nv, e))
            break;
    }
    nv15_logline("FIFO ch%d RAMHT miss for handle %08x\n", chid, handle);
    return 0;
}

/* NV04 DMA object at inst -> VRAM or bus address; 0 past the limit. NOTES: DMA objects */
static int
nv15_dma_addr_rd(nv15_t *nv, uint32_t inst, uint32_t off, uint32_t *addr, int *sys)
{
    uint32_t w0    = nv15_pri_rd(nv, inst);
    uint32_t limit = nv15_pri_rd(nv, inst + NV_DMA_LIMIT_OFF);
    uint32_t adj   = w0 >> NV_DMA_ADJUST_SHIFT;
    uint32_t o     = off + adj;

    if (off > limit) {
        nv15_logline("FIFO DMA object %05x: offset %08x past limit %08x\n", inst, off, limit);
        RMM_DEV_EVENT("nv15.dma.limit", inst, off);
        return 0;
    }
    *sys = ((w0 >> NV_DMA_TARGET_SHIFT) & NV_DMA_TARGET_MASK) != 0;
    if (w0 & NV_DMA_LINEAR)
        *addr = (nv15_pri_rd(nv, inst + NV_DMA_ADDR_OFF) & ~NV_DMA_PAGE_MASK) + o;
    else
        *addr = (nv15_pri_rd(nv, inst + NV_DMA_ADDR_OFF + ((o >> NV_DMA_PAGE_SHIFT) << 2)) & ~NV_DMA_PAGE_MASK)
                | (o & NV_DMA_PAGE_MASK);
    return 1;
}

/* DMA object words 0-2 via direct-mapped cache, invalidated by dmac_epoch. NOTES: DMA objects */
static nv_dmac_t nv15_a3d_dmac[NV_DMAC_ENTRIES]; /* the 3D front end's own cache */

static const nv_dmac_t *
nv15_dma_obj(nv15_t *nv, uint32_t inst)
{
    nv_dmac_t *e = &(nv15_on_a3d ? nv15_a3d_dmac : nv->dmac)[(inst >> NV_INST_SHIFT) & (NV_DMAC_ENTRIES - 1)];

    if (e->epoch != nv->dmac_epoch || e->inst != inst) {
        e->epoch = nv->dmac_epoch;
        e->inst  = inst;
        e->w0    = nv15_pri_rd(nv, inst);
        e->limit = nv15_pri_rd(nv, inst + NV_DMA_LIMIT_OFF);
        e->w2    = nv15_pri_rd(nv, inst + NV_DMA_ADDR_OFF);
    }
    return e;
}

/* nv15_dma_addr_rd through the cache; uncached while RMM watches. */
static int
nv15_dma_addr(nv15_t *nv, uint32_t inst, uint32_t off, uint32_t *addr, int *sys)
{
    const nv_dmac_t *e;
    uint32_t         o;

    if (NV15_DEV_WATCHING)
        return nv15_dma_addr_rd(nv, inst, off, addr, sys);
    e = nv15_dma_obj(nv, inst);
    o = off + (e->w0 >> NV_DMA_ADJUST_SHIFT);
    if (off > e->limit) {
        nv15_logline("FIFO DMA object %05x: offset %08x past limit %08x\n", inst, off, e->limit);
        RMM_DEV_EVENT("nv15.dma.limit", inst, off);
        return 0;
    }
    *sys = ((e->w0 >> NV_DMA_TARGET_SHIFT) & NV_DMA_TARGET_MASK) != 0;
    if (e->w0 & NV_DMA_LINEAR)
        *addr = (e->w2 & ~NV_DMA_PAGE_MASK) + o;
    else if (!(o >> NV_DMA_PAGE_SHIFT))
        *addr = (e->w2 & ~NV_DMA_PAGE_MASK) | (o & NV_DMA_PAGE_MASK);
    else
        *addr = (nv15_pri_rd(nv, inst + NV_DMA_ADDR_OFF + ((o >> NV_DMA_PAGE_SHIFT) << 2)) & ~NV_DMA_PAGE_MASK)
                | (o & NV_DMA_PAGE_MASK);
    return 1;
}

/* Last page entry of each paged DMA object, cached beside nv->dmac by index and epoch. */
static struct {
    uint64_t epoch;
    uint32_t inst, addr;
    int      sys, ok, valid;
    uint32_t w0, limit, w2, pte_off, pte;
} nv15_dmal[NV_DMAC_ENTRIES];

static int nv15_rb_pramin_clear(nv15_t *nv);

/* PRAMIN dword at off, read with no batch wait and no RMM report */
static uint32_t
nv15_pri_raw(nv15_t *nv, uint32_t off)
{
    return *(uint32_t *) &nv->svga.vram[nv15_ramin_vram(nv, off & ~3u)];
}

/* Last byte offset of DMA object inst. */
static int
nv15_dma_last(nv15_t *nv, uint32_t inst, uint32_t *addr, int *sys)
{
    int i = (inst >> NV_INST_SHIFT) & (NV_DMAC_ENTRIES - 1);

    if (NV15_DEV_WATCHING)
        return nv15_dma_addr_rd(nv, inst, nv15_pri_rd(nv, inst + NV_DMA_LIMIT_OFF), addr, sys);
    if (nv15_dmal[i].valid && nv15_dmal[i].inst == inst && nv15_dmal[i].epoch != nv->dmac_epoch
        && nv15_rb_pramin_clear(nv) && nv15_pri_raw(nv, inst) == nv15_dmal[i].w0
        && nv15_pri_raw(nv, inst + NV_DMA_LIMIT_OFF) == nv15_dmal[i].limit
        && nv15_pri_raw(nv, inst + NV_DMA_ADDR_OFF) == nv15_dmal[i].w2
        && (nv15_dmal[i].pte_off == ~0u || nv15_pri_raw(nv, nv15_dmal[i].pte_off) == nv15_dmal[i].pte))
        nv15_dmal[i].epoch = nv->dmac_epoch;
    if (!nv15_dmal[i].valid || nv15_dmal[i].epoch != nv->dmac_epoch || nv15_dmal[i].inst != inst) {
        const nv_dmac_t *e = nv15_dma_obj(nv, inst);
        uint32_t         o = e->limit + (e->w0 >> NV_DMA_ADJUST_SHIFT);

        nv15_dmal[i].ok      = nv15_dma_addr(nv, inst, e->limit, &nv15_dmal[i].addr, &nv15_dmal[i].sys);
        nv15_dmal[i].epoch   = nv->dmac_epoch;
        nv15_dmal[i].inst    = inst;
        nv15_dmal[i].w0      = e->w0;
        nv15_dmal[i].limit   = e->limit;
        nv15_dmal[i].w2      = e->w2;
        nv15_dmal[i].pte_off = (!(e->w0 & NV_DMA_LINEAR) && (o >> NV_DMA_PAGE_SHIFT))
                                 ? inst + NV_DMA_ADDR_OFF + ((o >> NV_DMA_PAGE_SHIFT) << 2) : ~0u;
        nv15_dmal[i].pte     = (nv15_dmal[i].pte_off == ~0u) ? 0 : nv15_pri_raw(nv, nv15_dmal[i].pte_off);
        nv15_dmal[i].valid   = 1;
    }
    *addr = nv15_dmal[i].addr;
    *sys  = nv15_dmal[i].sys;
    return nv15_dmal[i].ok;
}

/* DMA object accessors: offset through nv15_dma_addr to VRAM or system memory. */
static int
nv15_dma_rd32(nv15_t *nv, uint32_t inst, uint32_t off, uint32_t *val)
{
    uint32_t a;
    int      sys;

    if (!nv15_dma_addr(nv, inst, off, &a, &sys))
        return 0;
    if (sys)
        dma_bm_read(a, (uint8_t *) val, 4, 4);
    else
        *val = nv15_vram_l(nv, a);
    return 1;
}

static int
nv15_dma_rd8(nv15_t *nv, uint32_t inst, uint32_t off, uint8_t *val)
{
    uint32_t a;
    int      sys;

    if (!nv15_dma_addr(nv, inst, off, &a, &sys))
        return 0;
    if (sys)
        dma_bm_read(a, val, 1, 1);
    else {
        if (nv15_rb_pending())
            nv15_rb_touch(nv, a & (nv->vram_size - 1), 1, RMM_DEV_R);
        *val = nv->svga.vram[a & (nv->vram_size - 1)];
    }
    return 1;
}

static int
nv15_dma_wr8(nv15_t *nv, uint32_t inst, uint32_t off, uint8_t val)
{
    uint32_t a;
    int      sys;

    if (!nv15_dma_addr(nv, inst, off, &a, &sys))
        return 0;
    if (sys)
        dma_bm_write(a, &val, 1, 1);
    else {
        a &= nv->vram_size - 1;
        nv15_vram_hook(nv, a, 1, RMM_DEV_W, val);
        nv->svga.vram[a]               = val;
        nv->svga.changedvram[a >> NV_VRAM_PAGE_SHIFT] = changeframecount;
    }
    return 1;
}

static void
nv15_dma_wr32(nv15_t *nv, uint32_t inst, uint32_t off, uint32_t val)
{
    for (int i = 0; i < 4; i++)
        nv15_dma_wr8(nv, inst, off + i, (val >> (i * 8)) & 0xff);
}

/* Logged once per class and method. */
static void
nv15_mthd_note(nv15_t *nv, int chid, int subc, uint32_t cls, uint32_t mthd, uint32_t data, const char *what)
{
    nv_reg_t *r = nv15_reg(nv, NV_MTHD_KEY_FLAG | (cls << 16) | mthd, 1);

    if (r && r->writes++ >= NV_MTHD_NOTE_MAX)
        return;
    nv15_logline("M    ch%d s%d class %03x mthd %04x data %08x %s\n", chid, subc, cls, mthd, data, what);
}

/* M2MF object by instance: new on first method, slot 0 reused when full. */
static nv_m2mf_t *
nv15_m2mf_obj(nv_chan_t *ch, uint32_t inst)
{
    nv_m2mf_t *free = NULL;

    for (int i = 0; i < NV_M2MF_OBJS; i++) {
        if (ch->m2mf[i].inst == inst)
            return &ch->m2mf[i];
        if (!free && !ch->m2mf[i].inst)
            free = &ch->m2mf[i];
    }
    if (!free)
        free = &ch->m2mf[0];
    memset(free, 0, sizeof(*free));
    free->inst = inst;
    return free;
}

/* M2MF copy: line_count lines of line_len bytes, DMA in -> DMA out at their pitches. Run by BUFFER_NOTIFY. */
static void
nv15_m2mf_copy(nv15_t *nv, nv_m2mf_t *m, uint32_t data)
{
    uint32_t   iin  = m->format & NV_M2MF_FMT_MASK;
    uint32_t   iout = (m->format >> NV_M2MF_FMT_OUT_SHIFT) & NV_M2MF_FMT_MASK;
    uint32_t   n    = 0;
    uint8_t    b;

    if (!iin)
        iin = 1;
    if (!iout)
        iout = 1;
    for (uint32_t l = 0; l < m->line_count; l++)
        for (uint32_t x = 0; x < m->line_len; x++) {
            if (!nv15_dma_rd8(nv, m->dma_in, m->off_in + l * m->pitch_in + x * iin, &b))
                goto out;
            if (!nv15_dma_wr8(nv, m->dma_out, m->off_out + l * m->pitch_out + x * iout, b))
                goto out;
            n++;
        }
out:
    nv15_logline("M2MF %05x copy %u x %u bytes, in %05x+%08x pitch %u, out %05x+%08x pitch %u: %u bytes moved, "
                 "notifier %05x\n", m->inst, m->line_len, m->line_count, m->dma_in, m->off_in, m->pitch_in, m->dma_out,
                 m->off_out, m->pitch_out, n, m->dma_notify);
    /* M2MF BUFFER_NOTIFY: notifier 1; a prior NOTIFY 0x104 also writes notifier 0 */
    if (m->dma_notify) {
        uint64_t t = nv15_ptimer_ns(nv);
        for (uint32_t e = m->notify_pending ? 0 : 1; e < 2; e++) {
            nv15_dma_wr32(nv, m->dma_notify, e * NV_NTF_ENTRY_SIZE + NV_NTF_TIME_LO, (uint32_t) t);
            nv15_dma_wr32(nv, m->dma_notify, e * NV_NTF_ENTRY_SIZE + NV_NTF_TIME_HI, (uint32_t) (t >> 32));
            nv15_dma_wr32(nv, m->dma_notify, e * NV_NTF_ENTRY_SIZE + NV_NTF_DATA, e ? 0 : data);
            nv15_dma_wr32(nv, m->dma_notify, e * NV_NTF_ENTRY_SIZE + NV_NTF_STATUS, 0x00000000); /* info16 0, status 0: done */
        }
    }
    m->notify_pending = 0;
}

/* RAMHT handle -> DMA object instance, 0 if absent. */
static uint32_t
nv15_ctxdma(nv15_t *nv, int chid, uint32_t handle)
{
    uint32_t ctx = nv15_ramht_find(nv, chid, handle);

    return ctx ? (ctx & NV_RAMHT_CTX_INST_MASK) << NV_INST_SHIFT : 0;
}

/* ---- PGRAPH 2D: NV04-NV10 classes for nouveau fbcon and Detonator GDI/DirectDraw. NOTES: 2D classes ---- */

static int
nv15_2d_bpp(uint32_t fmt)
{
    switch (fmt) {
        case NV_SURF_Y8: return 1;
        case NV_SURF_X1R5G5B5_Z1R5G5B5: case NV_SURF_X1R5G5B5_X1R5G5B5: case NV_SURF_R5G6B5: case NV_SURF_Y16:
            return 2;
        default: return 4;              /* X8R8G8B8 variants, A8R8G8B8, Y32 */
    }
}

/* VRAM offset of byte off in a linear VRAM DMA object, or -1. */
static int64_t
nv15_2d_base(nv15_t *nv, uint32_t inst, uint32_t off)
{
    uint32_t a;
    int      sys;

    if (!inst || !nv15_dma_addr(nv, inst, off, &a, &sys) || sys)
        return -1;
    return a;
}

/* Raw VRAM pixel access, bpp bytes; write goes through nv15_vram_hook. */
static uint32_t
nv15_px_rd(nv15_t *nv, uint32_t a, int bpp)
{
    uint8_t *v = &nv->svga.vram[a & (nv->vram_size - 1)];

    return (bpp == 1) ? v[0] : (bpp == 2) ? *(uint16_t *) v : *(uint32_t *) v;
}

/* 2D engine pixel read on the emulation thread: waits for the batches that write it first. */
static uint32_t
nv15_px_rd2d(nv15_t *nv, uint32_t a, int bpp)
{
    if (nv15_rb_pending())
        nv15_rb_touch(nv, a & (nv->vram_size - 1), bpp, RMM_DEV_R);
    return nv15_px_rd(nv, a, bpp);
}

static void
nv15_px_wr(nv15_t *nv, uint32_t a, int bpp, uint32_t c)
{
    uint8_t *v = &nv->svga.vram[(a &= nv->vram_size - 1)];

    nv15_vram_hook(nv, a, bpp, RMM_DEV_W, c);
    if (bpp == 1)
        v[0] = c;
    else if (bpp == 2)
        *(uint16_t *) v = c;
    else
        *(uint32_t *) v = c;
    nv->svga.changedvram[a >> NV_VRAM_PAGE_SHIFT] = changeframecount;
}

/* ROP3 of pattern, source, destination: GDI raster op. */
static uint32_t
nv15_rop3(uint8_t rop, uint32_t p, uint32_t s, uint32_t d)
{
    uint32_t r = 0;

    for (int i = 0; i < 8; i++)
        if (rop & (1 << i))
            r |= ((i & 4) ? p : ~p) & ((i & 2) ? s : ~s) & ((i & 1) ? d : ~d);
    return r;
}

static uint32_t nv15_px_conv(uint32_t c, int k, int sbpp, uint32_t dfmt);

/* Pattern colour at a pixel: the 8x8 colour pattern in the surface format when PATTERN_SELECT is 2, else the mono
   pattern. Shape 0 = 8x8; mono fmt 1 = MSB first. Both repeat on the destination x and y. */
static uint32_t
nv15_patt(nv_2d_t *g, int x, int y)
{
    int bit = ((y & NV_PATT_MASK) * NV_PATT_DIM) + (x & NV_PATT_MASK);
    int w   = bit >> 5; /* 32 bits a word */
    int b   = bit & (NV_MONO_BITS - 1);

    if (g->patt_select == NV_PATT_SELECT_COLOR)
        return nv15_px_conv(g->patt_rgb[bit], g->patt_rgb_kind, g->patt_rgb_bpp, g->surf_fmt);

    if (g->patt_mono_fmt != NV_MONO_FMT_LSB_FIRST)
        b = (b & ~7) | (7 - (b & 7));
    return g->patt_color[(g->patt_mono[w] >> b) & 1];
}

/* One 2D pixel at x, y: ROP, DMA limit, system memory. */
static void
nv15_2d_put(nv15_t *nv, nv_2d_t *g, uint32_t op, int64_t base, int bpp, int x, int y, uint32_t src)
{
    uint32_t a = (uint32_t) base + y * g->pitch_dst + x * bpp;
    uint32_t m = (bpp == 4) ? 0xffffffff : ((1u << (bpp * 8)) - 1);

    uint32_t lim;
    int      sys;

    if (x < 0 || y < 0)
        return;
    /* Pixels past the DMA limit are dropped, as hardware faults them. */
    if (nv15_dma_last(nv, g->dma_dst, &lim, &sys) && a + bpp - 1 > lim) {
        if (!g->lim_drops++)
            nv15_logline("2D write at VRAM %08x past the limit %08x of destination DMA %05x dropped\n", a, lim,
                         g->dma_dst);
        return;
    }
    if (op == NV_2D_OP_ROP_AND)
        src = nv15_rop3(g->rop, nv15_patt(g, x, y), src, nv15_px_rd2d(nv, a, bpp));
    nv15_px_wr(nv, a, bpp, src & m);
}

/* Fill x0..x1-1 of row y. Per-pixel path for ROP, address wrap, PRAMIN, RMM watch. */
static void
nv15_2d_span(nv15_t *nv, nv_2d_t *g, uint32_t op, int64_t base, int bpp, int x0, int x1, int y, uint32_t src)
{
    uint32_t m = (bpp == 4) ? 0xffffffff : ((1u << (bpp * 8)) - 1);
    uint32_t a0, n, keep, lim, c = src & m;
    uint8_t *v;
    int      sys;

    if (y < 0)
        return;
    if (x0 < 0)
        x0 = 0;
    if (x1 <= x0)
        return;
    a0 = (uint32_t) base + y * g->pitch_dst + x0 * bpp;
    n  = (uint32_t) (x1 - x0);
    if (op == NV_2D_OP_ROP_AND || NV15_DEV_WATCHING || (uint64_t) a0 + (uint64_t) n * bpp > nv->vram_size - NV_PRAMIN_SIZE) {
        for (int x = x0; x < x1; x++)
            nv15_2d_put(nv, g, op, base, bpp, x, y, src);
        return;
    }
    keep = n;
    if (nv15_dma_last(nv, g->dma_dst, &lim, &sys))
        keep = (a0 + bpp - 1 > lim) ? 0 : (((lim - (a0 + bpp - 1)) / bpp + 1 < n) ? (lim - (a0 + bpp - 1)) / bpp + 1 : n);
    if (keep < n) {
        if (!g->lim_drops)
            nv15_logline("2D write at VRAM %08x past the limit %08x of destination DMA %05x dropped\n",
                         a0 + keep * bpp, lim, g->dma_dst);
        g->lim_drops += n - keep;
    }
    if (!keep)
        return;
    if (nv15_rb_pending())
        nv15_rb_touch(nv, a0, (int) (keep * bpp), RMM_DEV_W);
    v = &nv->svga.vram[a0];
    if (bpp == 1)
        memset(v, (int) c, keep);
    else if (bpp == 2)
        for (uint32_t i = 0; i < keep; i++)
            ((uint16_t *) v)[i] = (uint16_t) c;
    else
        for (uint32_t i = 0; i < keep; i++)
            ((uint32_t *) v)[i] = c;
    for (uint32_t pg = a0 >> NV_VRAM_PAGE_SHIFT; pg <= (a0 + (keep - 1) * bpp) >> NV_VRAM_PAGE_SHIFT; pg++)
        nv->svga.changedvram[pg] = changeframecount;
}

/* Solid fill of the 2D destination, row spans. */
static void
nv15_2d_fill(nv15_t *nv, nv_2d_t *g, int x0, int y0, int w, int h, uint32_t color)
{
    int     bpp  = nv15_2d_bpp(g->surf_fmt);
    int64_t base = nv15_2d_base(nv, g->dma_dst, g->off_dst);

    if (base < 0) {
        nv15_logline("2D fill: destination DMA %05x is not linear VRAM\n", g->dma_dst);
        return;
    }
    if (w * h >= NV_2D_LOG_MIN_PX && nv15_2d_mode_logs++ < NV_2D_MODE_LOG_MAX)
        nv15_logline("2D GDI fill %d,%d size %dx%d colour %08x fmt %u op %u rop %02x pattern %08x %08x mono %08x %08x "
                     "fmt %u mono fmt %u select %u first colour %08x surface %u pitch %u offset %08x\n", x0, y0, w, h,
                     color, g->gdi_color_fmt, g->gdi_op, g->rop, g->patt_color[0], g->patt_color[1], g->patt_mono[0],
                     g->patt_mono[1], g->patt_fmt, g->patt_mono_fmt, g->patt_select, g->patt_rgb[0], g->surf_fmt,
                     g->pitch_dst, g->off_dst);
    for (int y = y0; y < y0 + h; y++)
        nv15_2d_span(nv, g, g->gdi_op, base, bpp, x0, x0 + w, y, color);
}

/* Class 5F/9F image blit, screen to screen: DirectDraw Blt, fbcon copyarea. */
static void
nv15_2d_blit(nv15_t *nv, nv_2d_t *g, uint32_t size)
{
    int      bpp = nv15_2d_bpp(g->surf_fmt);
    int64_t  sb  = nv15_2d_base(nv, g->dma_src, g->off_src);
    int64_t  db  = nv15_2d_base(nv, g->dma_dst, g->off_dst);
    int      sx = NV_PT_X(g->blit_in), sy = NV_PT_Y(g->blit_in);
    int      dx = NV_PT_X(g->blit_out), dy = NV_PT_Y(g->blit_out);
    int      w = NV_SZ_W(size), h = NV_SZ_H(size);
    int      ystep = 1, xstep = 1, y0 = 0, x0 = 0;

    if (sb < 0 || db < 0) {
        nv15_logline("2D blit: DMA %05x/%05x is not linear VRAM\n", g->dma_src, g->dma_dst);
        return;
    }
    if (w * h >= NV_2D_LOG_MIN_PX && nv15_2d_mode_logs++ < NV_2D_MODE_LOG_MAX)
        nv15_logline("2D blit %d,%d to %d,%d size %dx%d op %u rop %02x pattern %08x %08x mono %08x %08x, offsets "
                     "%08x to %08x pitch %u to %u\n", sx, sy, dx, dy, w, h, g->blit_op, g->rop, g->patt_color[0],
                     g->patt_color[1], g->patt_mono[0], g->patt_mono[1], g->off_src, g->off_dst, g->pitch_src,
                     g->pitch_dst);
    /* copy away from overlap: bottom up moving down, right to left moving right */
    if (sb + (int64_t) sy * g->pitch_src < db + (int64_t) dy * g->pitch_dst) {
        ystep = -1;
        y0    = h - 1;
    }
    if (sy == dy && sx < dx) {
        xstep = -1;
        x0    = w - 1;
    }
    for (int j = 0, y = y0; j < h; j++, y += ystep)
        for (int i = 0, x = x0; i < w; i++, x += xstep) {
            if (sx + x < 0 || sy + y < 0)
                continue;
            uint32_t c = nv15_px_rd2d(nv, (uint32_t) sb + (sy + y) * g->pitch_src + (sx + x) * bpp, bpp);
            nv15_2d_put(nv, g, g->blit_op, db, bpp, dx + x, dy + y, c);
        }
}

static uint32_t nv15_gdi_color(nv_2d_t *g, uint32_t c);

/* GDI type E: one dword of mono bits, colour 1 or 0, clipped to clip E. */
static void
nv15_2d_mono(nv15_t *nv, nv_2d_t *g, uint32_t data)
{
    int     bpp  = nv15_2d_bpp(g->surf_fmt);
    int64_t base = nv15_2d_base(nv, g->dma_dst, g->off_dst);
    int     win  = NV_SZ_W(g->gdi_size_inc);
    int     hin  = NV_SZ_H(g->gdi_size_inc);
    int     px   = NV_PT_X(g->gdi_pointc), py = NV_PT_Y(g->gdi_pointc);
    int     cx0  = NV_PT_X(g->gdi_clipc_tl), cy0 = NV_PT_Y(g->gdi_clipc_tl);
    int     cx1  = NV_PT_X(g->gdi_clipc_br), cy1 = NV_PT_Y(g->gdi_clipc_br);

    if (base < 0 || !win)
        return;
    for (int i = 0; i < NV_MONO_BITS; i++, g->gdi_bit++) {
        int x   = px + (int) (g->gdi_bit % win);
        int y   = py + (int) (g->gdi_bit / win);
        int b   = (g->gdi_mono_fmt == NV_MONO_FMT_LSB_FIRST) ? i : ((i & ~7) | (7 - (i & 7)));
        int set = (data >> b) & 1;

        if ((int) (g->gdi_bit / win) >= hin)
            return;
        if (x < cx0 || x >= cx1 || y < cy0 || y >= cy1)
            continue;
        nv15_2d_put(nv, g, g->gdi_op, base, bpp, x, y, nv15_gdi_color(g, set ? g->gdi_color1c : g->gdi_color0c));
    }
}

/* Colour kind k -> surface format. k: 0 8-bit channels, 1 R5G6B5, 2 X1R5G5B5. */
static uint32_t
nv15_2d_conv(uint32_t c, int k, int bpp, uint32_t surf_fmt)
{
    uint32_t r, g, b;

    if (k == NV_CK_R5G6B5) {
        r = ((c >> NV_PX565_R_SHIFT) & NV_C5_MAX) * 255 / NV_C5_MAX;
        g = ((c >> NV_PX565_G_SHIFT) & NV_C6_MAX) * 255 / NV_C6_MAX;
        b = (c & NV_C5_MAX) * 255 / NV_C5_MAX;
    } else if (k == NV_CK_X1R5G5B5) {
        r = ((c >> NV_PX1555_R_SHIFT) & NV_C5_MAX) * 255 / NV_C5_MAX;
        g = ((c >> NV_PX1555_G_SHIFT) & NV_C5_MAX) * 255 / NV_C5_MAX;
        b = (c & NV_C5_MAX) * 255 / NV_C5_MAX;
    } else {
        r = (c >> NV_PX_R8_SHIFT) & 0xff;
        g = (c >> NV_PX_G8_SHIFT) & 0xff;
        b = c & 0xff;
    }
    if (bpp == 4)
        return (r << NV_PX_R8_SHIFT) | (g << NV_PX_G8_SHIFT) | b;
    if (bpp == 2) {
        if (surf_fmt == NV_SURF_X1R5G5B5_Z1R5G5B5 || surf_fmt == NV_SURF_X1R5G5B5_X1R5G5B5)
            return ((r >> 3) << NV_PX1555_R_SHIFT) | ((g >> 3) << NV_PX1555_G_SHIFT) | (b >> 3);
        return ((r >> 3) << NV_PX565_R_SHIFT) | ((g >> 2) << NV_PX565_G_SHIFT) | (b >> 3);
    }
    return c & 0xff;
}

/* GDI colour -> surface format. 1 A16R5G6B5, 2 X16A1R5G5B5, 3 A8R8G8B8; unset or same size passes. */
static uint32_t nv15_fmt_color(nv_2d_t *g, uint32_t fmt, uint32_t c);

/* GDI colour -> surface format; see nv15_fmt_color. */
static uint32_t
nv15_gdi_color(nv_2d_t *g, uint32_t c)
{
    return nv15_fmt_color(g, g->gdi_color_fmt, c);
}

/* GDI fill [l, r) x [t, b) clipped to ctl/cbr, x in 15:0. */
static void
nv15_2d_fill_clip(nv15_t *nv, nv_2d_t *g, int l, int t, int r, int b, uint32_t ctl, uint32_t cbr, uint32_t color)
{
    int cl = NV_PT_X(ctl), ct = NV_PT_Y(ctl);
    int cr = NV_PT_X(cbr), cb = NV_PT_Y(cbr);

    l = (l > cl) ? l : cl;
    t = (t > ct) ? t : ct;
    r = (r < cr) ? r : cr;
    b = (b < cb) ? b : cb;
    if (r > l && b > t)
        nv15_2d_fill(nv, g, l, t, r - l, b - t, color);
}

/* GDI type C: one dword; 1 bits = colour 1 inside clip C, 0 bits skip. */
static void
nv15_2d_mono_t(nv15_t *nv, nv_2d_t *g, uint32_t data)
{
    int     bpp  = nv15_2d_bpp(g->surf_fmt);
    int64_t base = nv15_2d_base(nv, g->dma_dst, g->off_dst);
    int     w    = NV_SZ_W(g->gdi_size_t), h = NV_SZ_H(g->gdi_size_t);
    int     px   = NV_PT_X(g->gdi_point_t), py = NV_PT_Y(g->gdi_point_t);
    int     cx0  = NV_PT_X(g->gdi_clipc_tl), cy0 = NV_PT_Y(g->gdi_clipc_tl);
    int     cx1  = NV_PT_X(g->gdi_clipc_br), cy1 = NV_PT_Y(g->gdi_clipc_br);

    if (base < 0 || !w)
        return;
    for (int i = 0; i < NV_MONO_BITS; i++, g->gdi_bit++) {
        int x = px + (int) (g->gdi_bit % w);
        int y = py + (int) (g->gdi_bit / w);
        int b = (g->gdi_mono_fmt == NV_MONO_FMT_LSB_FIRST) ? i : ((i & ~7) | (7 - (i & 7)));

        if ((int) (g->gdi_bit / w) >= h)
            return;
        if (!((data >> b) & 1) || x < cx0 || x >= cx1 || y < cy0 || y >= cy1)
            continue;
        nv15_2d_put(nv, g, g->gdi_op, base, bpp, x, y, nv15_gdi_color(g, g->gdi_color1t));
    }
}

/* Class 61 IFC: one pixel at img_x, img_y. Returns 0 at row end: rest of dword is padding. */
static int
nv15_2d_img_px(nv15_t *nv, nv_2d_t *g, uint32_t point, uint32_t size_out, uint32_t size_in, uint32_t op, uint32_t c)
{
    int     bpp  = nv15_2d_bpp(g->surf_fmt);
    int64_t base = nv15_2d_base(nv, g->dma_dst, g->off_dst);
    int     win  = NV_SZ_W(size_in), hin = NV_SZ_H(size_in);
    int     x    = NV_PT_X(point) + (int) g->img_x;
    int     y    = NV_PT_Y(point) + (int) g->img_y;

    if (!win || (int) g->img_y >= hin)
        return 0;
    if (base >= 0 && (int) g->img_x < (int) NV_SZ_W(size_out) && (int) g->img_y < (int) NV_SZ_H(size_out)
        && (!g->clip_w || (x >= g->clip_x && x < g->clip_x + g->clip_w && y >= g->clip_y && y < g->clip_y + g->clip_h)))
        nv15_2d_put(nv, g, op, base, bpp, x, y, c);
    if (++g->img_x < (uint32_t) win)
        return 1;
    g->img_x = 0;
    g->img_y++;
    return 0;
}

/* Class 61 IFC: one dword. fmt 1 R5G6B5, 2/3 X1R5G5B5, two per dword; 4/5 8-bit channels. */
static void
nv15_2d_ifc(nv15_t *nv, nv_2d_t *g, uint32_t data)
{
    int bpp = nv15_2d_bpp(g->surf_fmt);
    int k   = (g->ifc_fmt == NV_SRCFMT_R5G6B5) ? NV_CK_R5G6B5
              : (g->ifc_fmt == NV_SRCFMT_X1R5G5B5_A || g->ifc_fmt == NV_SRCFMT_X1R5G5B5_B) ? NV_CK_X1R5G5B5 : NV_CK_X8R8G8B8;

    if (k) {
        for (int i = 0; i < 2; i++)
            if (!nv15_2d_img_px(nv, g, g->ifc_point, g->ifc_size_out, g->ifc_size_in, g->ifc_op,
                                nv15_2d_conv((data >> (16 * i)) & 0xffff, k, bpp, g->surf_fmt)))
                return;
    } else
        nv15_2d_img_px(nv, g, g->ifc_point, g->ifc_size_out, g->ifc_size_in, g->ifc_op,
                       nv15_2d_conv(data, NV_CK_X8R8G8B8, bpp, g->surf_fmt));
}

/* Class 64 indexed IFC: one dword of indices through the LUT, X8R8G8B8 or R5G6B5. */
static void
nv15_2d_idx(nv15_t *nv, nv_2d_t *g, uint32_t data)
{
    int bpp  = nv15_2d_bpp(g->surf_fmt);
    int bits = (g->idx_index_fmt == NV_IDX_INDEX_4BIT) ? 4 : 8;
    int k    = (g->idx_fmt == NV_SRCFMT_R5G6B5) ? NV_CK_R5G6B5
               : (g->idx_fmt == NV_SRCFMT_X1R5G5B5_A || g->idx_fmt == NV_SRCFMT_X1R5G5B5_B) ? NV_CK_X1R5G5B5 : NV_CK_X8R8G8B8;

    for (int i = 0; i < 32 / bits; i++) {
        uint32_t ix = (data >> (i * bits)) & ((1u << bits) - 1);
        uint32_t c  = 0;

        if (k) {
            uint8_t lo = 0, hi = 0;
            nv15_dma_rd8(nv, g->idx_lut, g->idx_lut_off + ix * 2, &lo);
            nv15_dma_rd8(nv, g->idx_lut, g->idx_lut_off + ix * 2 + 1, &hi);
            c = lo | (hi << 8);
        } else
            nv15_dma_rd32(nv, g->idx_lut, g->idx_lut_off + ix * 4, &c);
        if (!nv15_2d_img_px(nv, g, g->idx_point, g->idx_size_out, g->idx_size_in, g->idx_op,
                            nv15_2d_conv(c, k, bpp, g->surf_fmt)))
            return;
    }
}

static uint32_t nv15_tex_swizzle(uint32_t x, uint32_t y, int lw, int lh);

/* Colour fmt -> surface format. 1 A16R5G6B5, 2 X16A1R5G5B5, 3 A8R8G8B8; unset or same size passes. */
static uint32_t
nv15_fmt_color(nv_2d_t *g, uint32_t fmt, uint32_t c)
{
    int bpp = nv15_2d_bpp(g->surf_fmt);

    if (fmt == NV_GDIFMT_A8R8G8B8 && bpp == 2)
        return nv15_2d_conv(c, NV_CK_X8R8G8B8, bpp, g->surf_fmt);
    if ((fmt == NV_GDIFMT_A16R5G6B5 || fmt == NV_GDIFMT_X16A1R5G5B5) && bpp == 4)
        return nv15_2d_conv(c, fmt, bpp, g->surf_fmt);
    return c;
}

/* Surface format -> colour kind for nv15_2d_conv: 0 8-bit channels, 1 R5G6B5, 2 X1R5G5B5. */
static int
nv15_surf_kind(uint32_t fmt)
{
    int bpp = nv15_2d_bpp(fmt);

    return (bpp == 4) ? NV_CK_X8R8G8B8 : (fmt == NV_SURF_X1R5G5B5_Z1R5G5B5 || fmt == NV_SURF_X1R5G5B5_X1R5G5B5) ? NV_CK_X1R5G5B5 : NV_CK_R5G6B5;
}

/* Pixel of kind k, sbpp bytes -> surface dfmt. Same kind and size passes. */
static uint32_t
nv15_px_conv(uint32_t c, int k, int sbpp, uint32_t dfmt)
{
    int dbpp = nv15_2d_bpp(dfmt);

    if (sbpp == 1)
        c = (c & 0xff) * NV_Y8_REPLICATE;
    else if (sbpp == dbpp && k == nv15_surf_kind(dfmt))
        return c;
    return nv15_2d_conv(c, (sbpp == 1) ? NV_CK_X8R8G8B8 : k, dbpp, dfmt);
}

/* Class 5E solid rectangle: fill inside the clip. D3D Clear uses it. */
static void
nv15_2d_rect(nv15_t *nv, nv_2d_t *g, uint32_t size)
{
    int     bpp  = nv15_2d_bpp(g->surf_fmt);
    int64_t base = nv15_2d_base(nv, g->dma_dst, g->off_dst);
    int     x0   = NV_PT_X(g->rect_point), y0 = NV_PT_Y(g->rect_point);
    int     x1   = x0 + (int) NV_SZ_W(size), y1 = y0 + (int) NV_SZ_H(size);
    uint32_t c   = nv15_fmt_color(g, g->rect_fmt, g->rect_color);

    if (base < 0) {
        nv15_logline("2D rectangle: destination DMA %05x is not linear VRAM\n", g->dma_dst);
        return;
    }
    if (g->rects++ < NV_RECT_LOG_MAX
        || (NV_SZ_W(size) * NV_SZ_H(size) >= NV_2D_LOG_MIN_PX && nv15_2d_mode_logs++ < NV_2D_MODE_LOG_MAX))
        nv15_logline("2D rectangle %d,%d size %ux%u colour %08x: surface format %u pitch %u offset %08x, DMA %05x "
                     "limit %08x\n", x0, y0, NV_SZ_W(size), NV_SZ_H(size), c, g->surf_fmt, g->pitch_dst, g->off_dst,
                     g->dma_dst, nv15_pri_rd(nv, g->dma_dst + NV_DMA_LIMIT_OFF));
    if (g->clip_w) {
        x0 = (x0 > g->clip_x) ? x0 : g->clip_x;
        y0 = (y0 > g->clip_y) ? y0 : g->clip_y;
        x1 = (x1 < g->clip_x + g->clip_w) ? x1 : g->clip_x + g->clip_w;
        y1 = (y1 < g->clip_y + g->clip_h) ? y1 : g->clip_y + g->clip_h;
    }
    /* NV_OPT_RECT_RING: queue to the render workers, else flush and fill here */
    if ((nv15_opt & NV_OPT_RECT_RING) && nv15_rb_rect(nv, g, g->rect_op, base, bpp, x0, x1, y0, y1, c))
        return;
    for (int y = y0; y < y1; y++)
        nv15_2d_span(nv, g, g->rect_op, base, bpp, x0, x1, y, c);
}

/* bpp-byte pixel at off of a DMA object, VRAM or system memory; 0 if unresolved. */
static uint32_t
nv15_dma_px(nv15_t *nv, uint32_t dma, uint32_t off, int bpp)
{
    uint32_t v = 0;
    uint8_t  b;

    if (bpp == 4) {
        nv15_dma_rd32(nv, dma, off, &v);
        return v;
    }
    for (int i = 0; i < bpp; i++)
        if (nv15_dma_rd8(nv, dma, off + i, &b))
            v |= (uint32_t) b << (8 * i);
    return v;
}

/* SIFM source texel sx, sy clamped to the source size, as A8R8G8B8. */
static uint32_t
nv15_sifm_texel(nv15_t *nv, nv_2d_t *g, int k, int sbpp, int sw, int sh, int pitch, int sx, int sy)
{
    sx = (sx < 0) ? 0 : (sx >= sw) ? sw - 1 : sx;
    sy = (sy < 0) ? 0 : (sy >= sh) ? sh - 1 : sy;
    return nv15_px_conv(nv15_dma_px(nv, g->sifm_dma, g->sifm_in_off + sy * pitch + sx * sbpp, sbpp),
                        k == NV_CK_Y8 ? NV_CK_X8R8G8B8 : k, sbpp, NV_SURF_A8R8G8B8);
}

/* SIFM bilinear sample at source position u, v in 12.20 texels. NOTES: 2D classes */
static uint32_t
nv15_sifm_bilinear(nv15_t *nv, nv_2d_t *g, int k, int sbpp, int sw, int sh, int pitch, int64_t u, int64_t v, int half)
{
    int64_t  back = NV_SIFM_HALF_TEXEL + (half ? NV_SIFM_HALF_TEXEL : 0);
    int64_t  pu = u - back, pv = v - back;
    int      sx = (int) (pu >> NV_SIFM_STEP_FRAC), sy = (int) (pv >> NV_SIFM_STEP_FRAC);
    uint32_t fu = (uint32_t) (pu >> NV_SIFM_WEIGHT_SHIFT) & 0xff, fv = (uint32_t) (pv >> NV_SIFM_WEIGHT_SHIFT) & 0xff;
    uint32_t t[4], r = 0;

    t[0] = nv15_sifm_texel(nv, g, k, sbpp, sw, sh, pitch, sx, sy);
    t[1] = nv15_sifm_texel(nv, g, k, sbpp, sw, sh, pitch, sx + 1, sy);
    t[2] = nv15_sifm_texel(nv, g, k, sbpp, sw, sh, pitch, sx, sy + 1);
    t[3] = nv15_sifm_texel(nv, g, k, sbpp, sw, sh, pitch, sx + 1, sy + 1);
    for (int sh8 = 0; sh8 < 32; sh8 += 8) {
        uint32_t top = ((t[0] >> sh8) & 0xff) * (256 - fu) + ((t[1] >> sh8) & 0xff) * fu;
        uint32_t bot = ((t[2] >> sh8) & 0xff) * (256 - fu) + ((t[3] >> sh8) & 0xff) * fu;

        r |= ((top * (256 - fv) + bot * fv + (1u << 15)) >> 16) << sh8;
    }
    return r;
}

/* Per-object SIFM context: image DMA and whether its surface is the swizzled one. NOTES: 2D classes */
static nv_sifm_obj_t *
nv15_sifm_ctx(nv_2d_t *g, uint32_t inst)
{
    int i;

    for (i = 0; i < NV_SIFM_OBJS; i++)
        if (g->sifm_obj[i].inst == inst)
            return &g->sifm_obj[i];
    i = g->sifm_obj_next;
    g->sifm_obj_next = (i + 1) % NV_SIFM_OBJS;
    g->sifm_obj[i].inst = inst;
    g->sifm_obj[i].dma  = g->sifm_dma;
    g->sifm_obj[i].swz  = 0;
    return &g->sifm_obj[i];
}

/* Class 89 SIFM: scaled copy into surface 2D or the swizzled surface, point sampled or bilinear by in_fmt 31:24.
   Detonator texture upload and the multisampling downfilter. */
static void
nv15_2d_sifm(nv15_t *nv, nv_2d_t *g, uint32_t point)
{
    /* colour kind per SIFM source format, -1 = not modelled */
    static const int8_t kind[NV_SIFM_FMTS] = { -1, NV_CK_X1R5G5B5, NV_CK_X1R5G5B5, NV_CK_X8R8G8B8, NV_CK_X8R8G8B8, -1, -1,
                                               NV_CK_R5G6B5, NV_CK_Y8, NV_CK_Y8 };
    int      k    = (g->sifm_fmt < NV_SIFM_FMTS) ? kind[g->sifm_fmt] : -1;
    int      sbpp = (k == NV_CK_X8R8G8B8) ? 4 : (k == NV_CK_Y8) ? 1 : 2;
    uint32_t dfmt = g->sifm_swz ? NV_SWZ_FMT_SURF(g->swz_fmt) : g->surf_fmt;
    int      dbpp = nv15_2d_bpp(dfmt);
    int      lw = NV_SWZ_FMT_LW(g->swz_fmt), lh = NV_SWZ_FMT_LH(g->swz_fmt);
    int64_t  base = g->sifm_swz ? nv15_2d_base(nv, g->swz_dma, g->swz_off) : nv15_2d_base(nv, g->dma_dst, g->off_dst);
    int      sw = NV_SZ_W(g->sifm_in_sz), sh = NV_SZ_H(g->sifm_in_sz), pitch = g->sifm_in_fmt & NV_SIFM_PITCH_MASK;
    int      ox = NV_PT_X(g->sifm_out_pt), oy = NV_PT_Y(g->sifm_out_pt);
    int      x0 = ox, y0 = oy, x1 = ox + (int) NV_SZ_W(g->sifm_out_sz), y1 = oy + (int) NV_SZ_H(g->sifm_out_sz);
    int      cx = NV_PT_X(g->sifm_clip_pt), cy = NV_PT_Y(g->sifm_clip_pt);
    int      half = (((g->sifm_in_fmt >> 16) & 0xff) == NV_SIFM_ORIGIN_CENTER);
    int64_t  u0 = (int64_t) NV_SZ_W(point) << NV_SIFM_POINT_FRAC, v0 = (int64_t) NV_SZ_H(point) << NV_SIFM_POINT_FRAC;
    int64_t  du = (int32_t) g->sifm_dsdx, dv = (int32_t) g->sifm_dtdy;
    int      bil = ((g->sifm_in_fmt >> NV_SIFM_FILTER_SHIFT) & 0xff) == NV_SIFM_FILTER_BILINEAR;

    if (NV_SZ_W(g->sifm_out_sz) * NV_SZ_H(g->sifm_out_sz) >= NV_2D_LOG_MIN_PX && nv15_2d_mode_logs++ < NV_2D_MODE_LOG_MAX)
        nv15_logline("2D scaled image %ux%u at %08x pitch %d fmt %u in_fmt %08x point %08x step %08x %08x to %d,%d size "
                     "%ux%u clip %08x %08x op %u, %s surface %u offset %08x\n", sw, sh, g->sifm_in_off, pitch,
                     g->sifm_fmt, g->sifm_in_fmt, point, g->sifm_dsdx, g->sifm_dtdy, ox, oy, NV_SZ_W(g->sifm_out_sz),
                     NV_SZ_H(g->sifm_out_sz), g->sifm_clip_pt, g->sifm_clip_sz, g->sifm_op,
                     g->sifm_swz ? "swizzled" : "2D", dfmt, g->sifm_swz ? g->swz_off : g->off_dst);
    if (k < 0 || base < 0 || !sw || !sh) {
        nv15_logline("2D scaled image: source format %u, destination %s DMA %05x, size %ux%u not modelled\n",
                     g->sifm_fmt, g->sifm_swz ? "swizzled" : "2D", g->sifm_swz ? g->swz_dma : g->dma_dst, sw, sh);
        return;
    }
    if (g->sifm_clip_sz) {
        int cx1 = cx + (int) NV_SZ_W(g->sifm_clip_sz), cy1 = cy + (int) NV_SZ_H(g->sifm_clip_sz);
        x0 = (x0 > cx) ? x0 : cx;
        y0 = (y0 > cy) ? y0 : cy;
        x1 = (x1 < cx1) ? x1 : cx1;
        y1 = (y1 < cy1) ? y1 : cy1;
    }
    for (int y = y0; y < y1; y++) {
        int64_t vf = v0 + (y - oy) * dv + (half ? dv / 2 : 0);
        int     sy = (int) (vf >> NV_SIFM_STEP_FRAC);

        sy = (sy < 0) ? 0 : (sy >= sh) ? sh - 1 : sy;
        for (int x = x0; x < x1; x++) {
            int64_t  uf = u0 + (x - ox) * du + (half ? du / 2 : 0);
            int      sx = (int) (uf >> NV_SIFM_STEP_FRAC);
            uint32_t c;

            sx = (sx < 0) ? 0 : (sx >= sw) ? sw - 1 : sx;
            if (bil)
                c = nv15_px_conv(nv15_sifm_bilinear(nv, g, k, sbpp, sw, sh, pitch, uf, vf, half), NV_CK_X8R8G8B8, 4, dfmt);
            else
                c = nv15_px_conv(nv15_dma_px(nv, g->sifm_dma, g->sifm_in_off + sy * pitch + sx * sbpp, sbpp),
                                 k == NV_CK_Y8 ? NV_CK_X8R8G8B8 : k, sbpp, dfmt);
            if (!g->sifm_swz)
                nv15_2d_put(nv, g, (g->sifm_op == NV_2D_OP_ROP_AND) ? NV_2D_OP_ROP_AND : NV_2D_OP_SRCCOPY, base, dbpp, x, y, c);
            else if (x >= 0 && y >= 0 && x < (1 << lw) && y < (1 << lh))
                nv15_px_wr(nv, (uint32_t) base + nv15_tex_swizzle(x, y, lw, lh) * dbpp, dbpp,
                           c & ((dbpp == 4) ? 0xffffffffu : ((1u << (dbpp * 8)) - 1)));
        }
    }
}

/* Class 7B TFC: one dword of texels into the 184-bound surface, 052 swizzled or 062 linear. fmt 1 only.
   NOTES: 2D classes */
static void
nv15_2d_tfc(nv15_t *nv, nv_2d_t *g, uint32_t data)
{
    int      swz = (g->tfc_dst == NV_CLS_SWIZZLED_SURF);
    int      bpp = nv15_2d_bpp(swz ? NV_SWZ_FMT_SURF(g->swz_fmt) : g->surf_fmt);
    int      lw = NV_SWZ_FMT_LW(g->swz_fmt), lh = NV_SWZ_FMT_LH(g->swz_fmt);
    int      w = NV_SZ_W(g->tfc_size), h = NV_SZ_H(g->tfc_size);
    int      px = NV_SZ_W(g->tfc_point), py = NV_SZ_H(g->tfc_point);
    int      cx = NV_SZ_W(g->tfc_clip_h), cx1 = cx + (int) NV_SZ_H(g->tfc_clip_h);
    int      cy = NV_SZ_W(g->tfc_clip_v), cy1 = cy + (int) NV_SZ_H(g->tfc_clip_v);
    int64_t  base = swz ? nv15_2d_base(nv, g->swz_dma, g->swz_off) : nv15_2d_base(nv, g->dma_dst, g->off_dst);
    int      n = 4 / bpp; /* texels in one dword */

    if ((g->tfc_dst != NV_CLS_SWIZZLED_SURF && g->tfc_dst != NV_CLS_SURF2D) || base < 0 || !w) {
        if (!g->tfc_drops++)
            nv15_logline("2D texture from CPU: destination class %03x, base %llx, size %ux%u not modelled\n",
                         g->tfc_dst, (long long) base, w, h);
        return;
    }
    for (int i = 0; i < n && (int) g->tfc_y < h; i++) {
        uint32_t c = (bpp == 4) ? data : (data >> (i * 8 * bpp)) & ((1u << (8 * bpp)) - 1);
        int      x = px + (int) g->tfc_x, y = py + (int) g->tfc_y;

        if (x >= cx && x < cx1 && y >= cy && y < cy1) {
            if (!swz)
                nv15_2d_put(nv, g, NV_2D_OP_SRCCOPY, base, bpp, x, y, c);
            else if (x < (1 << lw) && y < (1 << lh))
                nv15_px_wr(nv, (uint32_t) base + nv15_tex_swizzle(x, y, lw, lh) * bpp, bpp, c);
        }
        if ((int) ++g->tfc_x >= w) {
            g->tfc_x = 0;
            g->tfc_y++;
        }
    }
}

/* Class 76 SIFC: one source pixel onto every dest pixel it covers, inside the clip. Returns 0 at row end. */
static int
nv15_2d_sifc_px(nv15_t *nv, nv_2d_t *g, uint32_t c)
{
    int     bpp  = nv15_2d_bpp(g->surf_fmt);
    int64_t base = nv15_2d_base(nv, g->dma_dst, g->off_dst);
    int     w = NV_SZ_W(g->sifc_size_in), h = NV_SZ_H(g->sifc_size_in);
    int64_t px = (int64_t) NV_SZ_W(g->sifc_point) << NV_SIFM_POINT_FRAC, py = (int64_t) NV_SZ_H(g->sifc_point) << NV_SIFM_POINT_FRAC;
    int64_t du = g->sifc_dxdu, dv = g->sifc_dydv;
    int     xa = (int) ((px + g->img_x * du) >> NV_SIFM_STEP_FRAC), xb = (int) ((px + (g->img_x + 1) * du) >> NV_SIFM_STEP_FRAC);
    int     ya = (int) ((py + g->img_y * dv) >> NV_SIFM_STEP_FRAC), yb = (int) ((py + (g->img_y + 1) * dv) >> NV_SIFM_STEP_FRAC);
    int     cx = NV_PT_X(g->sifc_clip_pt), cy = NV_PT_Y(g->sifc_clip_pt);
    int     cx1 = cx + (int) NV_SZ_W(g->sifc_clip_sz), cy1 = cy + (int) NV_SZ_H(g->sifc_clip_sz);

    if (!w || (int) g->img_y >= h)
        return 0;
    xb = (xb > xa) ? xb : xa + 1;
    yb = (yb > ya) ? yb : ya + 1;
    if (base >= 0)
        for (int y = ya; y < yb; y++)
            for (int x = xa; x < xb; x++)
                if (x >= cx && x < cx1 && y >= cy && y < cy1)
                    nv15_2d_put(nv, g, g->sifc_op, base, bpp, x, y, c);
    if (++g->img_x < (uint32_t) w)
        return 1;
    g->img_x = 0;
    g->img_y++;
    return 0;
}

/* Class 76 SIFC: one dword of source pixels. */
static void
nv15_2d_sifc(nv15_t *nv, nv_2d_t *g, uint32_t data)
{
    int k = (g->sifc_fmt == NV_SIFC_FMT_R5G6B5) ? NV_CK_R5G6B5
            : (g->sifc_fmt == NV_SIFC_FMT_X1R5G5B5_A || g->sifc_fmt == NV_SIFC_FMT_X1R5G5B5_B) ? NV_CK_X1R5G5B5 : NV_CK_X8R8G8B8;

    if (k) {
        for (int i = 0; i < 2; i++)
            if (!nv15_2d_sifc_px(nv, g, nv15_px_conv((data >> (16 * i)) & 0xffff, k, 2, g->surf_fmt)))
                return;
    } else
        nv15_2d_sifc_px(nv, g, nv15_px_conv(data, NV_CK_X8R8G8B8, 4, g->surf_fmt));
}

/* 2D object classes */
#define NV_CLS_SURF2D_NV04   0x042
#define NV_CLS_ROP           0x043
#define NV_CLS_PATTERN       0x044
#define NV_CLS_GDI           0x04a
#define NV_CLS_SWIZZLED      0x052
#define NV_CLS_CKEY          0x057
#define NV_CLS_RECT          0x05e
#define NV_CLS_BLIT          0x05f
#define NV_CLS_IFC           0x061
#define NV_CLS_INDEXED_IFC   0x064
#define NV_CLS_SIFC          0x076
#define NV_CLS_TFC           0x07b
#define NV_CLS_SIFM          0x089
#define NV_CLS_BLIT_NV10     0x09f
#define NV_CLS_CLIP          0x019

/* Method offsets shared by the 2D classes. Context objects bound with SET_CONTEXT_* sit at 0x184 + 4 * i */
#define NV_MTHD_CTX(i)       (0x0184 + 4 * (i))
#define NV_MTHD_DATA_FIRST   0x0400 /* pixel data FIFO of IFC, indexed IFC, TFC, SIFC */
#define NV_MTHD_DATA_END     0x2000
#define NV_MTHD_COLOR_CONV   0x02f8 /* NV05 colour conversion: dithering, ignored */
#define NV_MTHD_OPERATION    0x02fc

/* Surface 2D, class 42 and 62 */
#define NV_SURF_DMA_SRC      NV_MTHD_CTX(0)
#define NV_SURF_DMA_DST      NV_MTHD_CTX(1)
#define NV_SURF_FORMAT       0x0300
#define NV_SURF_PITCH        0x0304 /* source 15:0, destination 31:16 */
#define NV_SURF_OFFSET_SRC   0x0308
#define NV_SURF_OFFSET_DST   0x030c
/* ROP 43 */
#define NV_ROP_SET           0x0300
/* Pattern 44 */
#define NV_PATT_COLOR_FORMAT 0x0300
#define NV_PATT_MONO_FORMAT  0x0304
#define NV_PATT_SHAPE        0x0308
#define NV_PATT_SELECT       0x030c /* 1 mono, 2 colour */
#define NV_PATT_Y8           0x0400 /* colour pattern, 64 pixels in 16 dwords, first pixel in the low byte */
#define NV_PATT_R5G6B5       0x0500 /* 32 dwords, two pixels each, first in the low half */
#define NV_PATT_X1R5G5B5     0x0600 /* 32 dwords */
#define NV_PATT_X8R8G8B8     0x0700 /* 64 dwords */
#define NV_PATT_PIXELS       64
#define NV_PATT_COLOR0       0x0310
#define NV_PATT_COLOR1       0x0314
#define NV_PATT_MONO0        0x0318
#define NV_PATT_MONO1        0x031c
/* Clip 19 */
#define NV_CLIP_POINT        0x0300
#define NV_CLIP_SIZE         0x0304
/* Image blit 5F and 9F */
#define NV_BLIT_FLIP_SYNC_FIRST 0x0120 /* NV15 flip sync, no effect here: 0x120, 0x124, 0x128 */
#define NV_BLIT_FLIP_SYNC_LAST  0x0128
#define NV_BLIT_POINT_IN     0x0300
#define NV_BLIT_POINT_OUT    0x0304
#define NV_BLIT_SIZE         0x0308 /* runs the blit */
/* GDI text and rectangle, class 4A. Types A to F are the Windows 2D unit's submission formats; B, C and F share colour 1 */
#define NV_GDI_RECT_A_FIRST  0x0400 /* type A: colour 1 rectangles, point then size */
#define NV_GDI_RECT_A_END    0x0500
#define NV_GDI_RECT_B_FIRST  0x0600 /* type B: rectangles clipped by clip B */
#define NV_GDI_RECT_B_END    0x0700
#define NV_GDI_MONO_C_FIRST  0x0800 /* type C: mono bits */
#define NV_GDI_MONO_C_END    0x0a00
#define NV_GDI_MONO_E_FIRST  0x0c00 /* type E: mono bits with colour 0 and 1 */
#define NV_GDI_MONO_E_END    0x0e00
#define NV_GDI_COLOR_FORMAT  0x0300
#define NV_GDI_MONO_FORMAT   0x0304
#define NV_GDI_COLOR1_A      0x03fc
#define NV_GDI_CLIP_TL_B     0x05f4
#define NV_GDI_CLIP_BR_B     0x05f8
#define NV_GDI_COLOR1_B      0x05fc
#define NV_GDI_CLIP_TL_C     0x07ec
#define NV_GDI_CLIP_BR_C     0x07f0
#define NV_GDI_COLOR1_C      0x07f4
#define NV_GDI_SIZE_C        0x07f8
#define NV_GDI_POINT_C       0x07fc
#define NV_GDI_CLIP_TL_E     0x0be4
#define NV_GDI_CLIP_BR_E     0x0be8
#define NV_GDI_COLOR0_E      0x0bec
#define NV_GDI_COLOR1_E      0x0bf0
#define NV_GDI_SIZE_IN_E     0x0bf4
#define NV_GDI_SIZE_OUT_E    0x0bf8
#define NV_GDI_POINT_E       0x0bfc
#define NV_GDI_CLIP_TL_F     0x0ff4
#define NV_GDI_CLIP_BR_F     0x0ff8
#define NV_GDI_COLOR1_F      0x0ffc
/* IFC, class 61 */
#define NV_IFC_COLOR_FORMAT  0x0300
#define NV_IFC_POINT         0x0304
#define NV_IFC_SIZE_OUT      0x0308
#define NV_IFC_SIZE_IN       0x030c
/* Indexed IFC, class 64 */
#define NV_IDX_DMA_LUT       NV_MTHD_CTX(0)
#define NV_IDX_UNUSED_3E0    0x03e0
#define NV_IDX_OPERATION     0x03e4
#define NV_IDX_COLOR_FORMAT  0x03e8
#define NV_IDX_INDEX_FORMAT  0x03ec
#define NV_IDX_LUT_OFFSET    0x03f0
#define NV_IDX_POINT         0x03f4
#define NV_IDX_SIZE_OUT      0x03f8
#define NV_IDX_SIZE_IN       0x03fc
/* Solid rectangle, class 5E */
#define NV_RECT_FIRST        0x0400 /* point then size, 8 pairs */
#define NV_RECT_END          0x0480
#define NV_RECT_COLOR_FORMAT 0x0300
#define NV_RECT_COLOR        0x0304
/* Swizzled surface 52 */
#define NV_SWZ_DMA           NV_MTHD_CTX(0)
#define NV_SWZ_FORMAT        0x0300
#define NV_SWZ_OFFSET        0x0304
/* Colour key 57 */
#define NV_CKEY_FORMAT       0x0300
#define NV_CKEY_COLOR        0x0304
/* TFC, class 7B */
#define NV_TFC_DST_CTX       NV_MTHD_CTX(0)
#define NV_TFC_FORMAT        0x0300
#define NV_TFC_POINT         0x0304
#define NV_TFC_SIZE          0x0308
#define NV_TFC_CLIP_H        0x030c
#define NV_TFC_CLIP_V        0x0310
#define NV_TFC_FMT_Y8_ONLY   1 /* the only colour format modelled */
#define NV_CLASS_MASK        0xfff /* class number in a PRAMIN object's word 0 */
/* SIFM, class 89 */
#define NV_SIFM_DMA          NV_MTHD_CTX(0)
#define NV_SIFM_SURFACE_CTX  NV_MTHD_CTX(5)
#define NV_SIFM_COLOR_CONV   0x02fc /* colour conversion: dithering, ignored */
#define NV_SIFM_COLOR_FORMAT 0x0300
#define NV_SIFM_OPERATION    0x0304
#define NV_SIFM_CLIP_POINT   0x0308
#define NV_SIFM_CLIP_SIZE    0x030c
#define NV_SIFM_OUT_POINT    0x0310
#define NV_SIFM_OUT_SIZE     0x0314
#define NV_SIFM_DSDX         0x0318
#define NV_SIFM_DTDY         0x031c
#define NV_SIFM_IN_SIZE      0x0400
#define NV_SIFM_IN_FORMAT    0x0404
#define NV_SIFM_IN_OFFSET    0x0408
#define NV_SIFM_IN_POINT     0x040c /* runs the copy */
/* SIFC, class 76 */
#define NV_SIFC_COLOR_FORMAT 0x0300
#define NV_SIFC_SIZE_IN      0x0304
#define NV_SIFC_DXDU         0x0308
#define NV_SIFC_DYDV         0x030c
#define NV_SIFC_CLIP_POINT   0x0310
#define NV_SIFC_CLIP_SIZE    0x0314
#define NV_SIFC_POINT        0x0318

/* Returns 1 if the method belongs to a modelled 2D class. */
static int
nv15_2d_method(nv15_t *nv, int chid, uint32_t cls, uint32_t mthd, uint32_t data)
{
    nv_2d_t *g = &nv->chan[chid].g2d;

    switch (cls) {
        case NV_CLS_SURF2D_NV04:
        case NV_CLS_SURF2D:
            switch (mthd) {
                case NV_SURF_DMA_SRC: g->dma_src = nv15_ctxdma(nv, chid, data); return 1;
                case NV_SURF_DMA_DST: g->dma_dst = nv15_ctxdma(nv, chid, data); return 1;
                case NV_SURF_FORMAT: g->surf_fmt = data; return 1;
                case NV_SURF_PITCH:
                    g->pitch_src = NV_SZ_W(data);
                    g->pitch_dst = NV_SZ_H(data);
                    return 1;
                case NV_SURF_OFFSET_SRC: g->off_src = data; return 1;
                case NV_SURF_OFFSET_DST: g->off_dst = data; return 1;
                default: return 0;
            }
        case NV_CLS_ROP:
            if (mthd != NV_ROP_SET)
                return 0;
            g->rop = data;
            return 1;
        case NV_CLS_PATTERN:
            if (mthd >= NV_PATT_Y8 && mthd < NV_PATT_Y8 + NV_PATT_PIXELS) {
                for (int i = 0; i < 4; i++)
                    g->patt_rgb[(mthd - NV_PATT_Y8) + i] = (data >> (8 * i)) & 0xff;
                g->patt_rgb_kind = NV_CK_X8R8G8B8, g->patt_rgb_bpp = 1;
                return 1;
            }
            if ((mthd >= NV_PATT_R5G6B5 && mthd < NV_PATT_R5G6B5 + 2 * NV_PATT_PIXELS)
                || (mthd >= NV_PATT_X1R5G5B5 && mthd < NV_PATT_X1R5G5B5 + 2 * NV_PATT_PIXELS)) {
                uint32_t first = mthd & ~0xffu;
                uint32_t i     = (mthd - first) >> 1;

                g->patt_rgb[i]     = data & 0xffff;
                g->patt_rgb[i + 1] = data >> 16;
                g->patt_rgb_kind   = (first == NV_PATT_R5G6B5) ? NV_CK_R5G6B5 : NV_CK_X1R5G5B5;
                g->patt_rgb_bpp    = 2;
                return 1;
            }
            if (mthd >= NV_PATT_X8R8G8B8 && mthd < NV_PATT_X8R8G8B8 + 4 * NV_PATT_PIXELS) {
                g->patt_rgb[(mthd - NV_PATT_X8R8G8B8) >> 2] = data;
                g->patt_rgb_kind = NV_CK_X8R8G8B8, g->patt_rgb_bpp = 4;
                return 1;
            }
            switch (mthd) {
                case NV_PATT_COLOR_FORMAT: g->patt_fmt = data; return 1;
                case NV_PATT_MONO_FORMAT: g->patt_mono_fmt = data; return 1;
                case NV_PATT_SHAPE: g->patt_shape = data; return 1;
                case NV_PATT_SELECT: g->patt_select = data; return 1;
                case NV_PATT_COLOR0: g->patt_color[0] = data; return 1;
                case NV_PATT_COLOR1: g->patt_color[1] = data; return 1;
                case NV_PATT_MONO0: g->patt_mono[0] = data; return 1;
                case NV_PATT_MONO1: g->patt_mono[1] = data; return 1;
                default: return 0;
            }
        case NV_CLS_CLIP:
            if (mthd == NV_CLIP_POINT) {
                g->clip_x = NV_PT_X(data);
                g->clip_y = NV_PT_Y(data);
                return 1;
            }
            if (mthd == NV_CLIP_SIZE) {
                g->clip_w = NV_SZ_W(data);
                g->clip_h = NV_SZ_H(data);
                return 1;
            }
            return 0;
        case NV_CLS_BLIT:
        case NV_CLS_BLIT_NV10:
            switch (mthd) {
                case NV_BLIT_FLIP_SYNC_FIRST: case NV_BLIT_FLIP_SYNC_FIRST + 4: case NV_BLIT_FLIP_SYNC_LAST: return 1;
                case NV_MTHD_CTX(0): case NV_MTHD_CTX(1): case NV_MTHD_CTX(2): case NV_MTHD_CTX(3): case NV_MTHD_CTX(4):
                case NV_MTHD_CTX(5): case NV_MTHD_CTX(6):
                    return 1; /* context objects: held in channel state */
                case NV_MTHD_OPERATION: g->blit_op = data; return 1;
                case NV_BLIT_POINT_IN: g->blit_in = data; return 1;
                case NV_BLIT_POINT_OUT: g->blit_out = data; return 1;
                case NV_BLIT_SIZE: nv15_2d_blit(nv, g, data); return 1;
                default: return 0;
            }
        case NV_CLS_GDI:
            if (mthd >= NV_GDI_RECT_A_FIRST && mthd < NV_GDI_RECT_A_END) {
                if (!(mthd & 4))
                    g->gdi_rect_point = data;
                else
                    nv15_2d_fill(nv, g, NV_SZ_H(g->gdi_rect_point), NV_SZ_W(g->gdi_rect_point), NV_SZ_H(data), NV_SZ_W(data),
                                 nv15_gdi_color(g, g->gdi_color1a));
                return 1;
            }
            if (mthd >= NV_GDI_MONO_E_FIRST && mthd < NV_GDI_MONO_E_END) {
                nv15_2d_mono(nv, g, data);
                return 1;
            }
            if (mthd >= NV_GDI_RECT_B_FIRST && mthd < NV_GDI_RECT_B_END) {
                if (!(mthd & 4))
                    g->gdi_rect_point = data;
                else
                    nv15_2d_fill_clip(nv, g, NV_PT_X(g->gdi_rect_point), NV_PT_Y(g->gdi_rect_point),
                                      NV_PT_X(data), NV_PT_Y(data), g->gdi_clipc_tl,
                                      g->gdi_clipc_br, nv15_gdi_color(g, g->gdi_color1t));
                return 1;
            }
            if (mthd >= NV_GDI_MONO_C_FIRST && mthd < NV_GDI_MONO_C_END) {
                nv15_2d_mono_t(nv, g, data);
                return 1;
            }
            switch (mthd) {
                case NV_MTHD_CTX(0): case NV_MTHD_CTX(1): case NV_MTHD_CTX(2): case NV_MTHD_CTX(3): case NV_MTHD_CTX(4):
                case NV_MTHD_CTX(5):
                    return 1;
                case NV_MTHD_OPERATION: g->gdi_op = data; return 1;
                case NV_GDI_COLOR_FORMAT: g->gdi_color_fmt = data; return 1;
                case NV_GDI_MONO_FORMAT: g->gdi_mono_fmt = data; return 1;
                case NV_GDI_COLOR1_A: g->gdi_color1a = data; return 1;
                case NV_GDI_CLIP_TL_B: case NV_GDI_CLIP_TL_C: case NV_GDI_CLIP_TL_E: case NV_GDI_CLIP_TL_F:
                    g->gdi_clipc_tl = data;
                    return 1;
                case NV_GDI_CLIP_BR_B: case NV_GDI_CLIP_BR_C: case NV_GDI_CLIP_BR_E: case NV_GDI_CLIP_BR_F:
                    g->gdi_clipc_br = data;
                    return 1;
                case NV_GDI_COLOR1_B: case NV_GDI_COLOR1_C: case NV_GDI_COLOR1_F: g->gdi_color1t = data; return 1;
                case NV_GDI_SIZE_C: g->gdi_size_t = data; return 1;
                case NV_GDI_POINT_C:
                    g->gdi_point_t = data;
                    g->gdi_bit     = 0;
                    return 1;
                case NV_GDI_COLOR0_E: g->gdi_color0c = data; return 1;
                case NV_GDI_COLOR1_E: g->gdi_color1c = data; return 1;
                case NV_GDI_SIZE_IN_E: g->gdi_size_inc = data; return 1;
                case NV_GDI_SIZE_OUT_E: g->gdi_size_outc = data; return 1;
                case NV_GDI_POINT_E:
                    g->gdi_pointc = data;
                    g->gdi_bit    = 0;
                    return 1;
                default: return 0;
            }
        case NV_CLS_IFC:
            if (mthd >= NV_MTHD_DATA_FIRST && mthd < NV_MTHD_DATA_END) {
                nv15_2d_ifc(nv, g, data);
                return 1;
            }
            switch (mthd) {
                case NV_MTHD_CTX(0): case NV_MTHD_CTX(1): case NV_MTHD_CTX(2): case NV_MTHD_CTX(3): case NV_MTHD_CTX(4):
                case NV_MTHD_CTX(5): case NV_MTHD_CTX(6):
                    return 1; /* context objects: held in channel state */
                case NV_MTHD_COLOR_CONV: return 1;
                case NV_MTHD_OPERATION: g->ifc_op = data; return 1;
                case NV_IFC_COLOR_FORMAT: g->ifc_fmt = data; return 1;
                case NV_IFC_POINT: g->ifc_point = data; return 1;
                case NV_IFC_SIZE_OUT: g->ifc_size_out = data; return 1;
                case NV_IFC_SIZE_IN:
                    g->ifc_size_in = data;
                    g->img_x = g->img_y = 0;
                    if (NV_SZ_W(data) * NV_SZ_H(data) >= NV_2D_LOG_MIN_PX && nv15_2d_mode_logs++ < NV_2D_MODE_LOG_MAX)
                        nv15_logline("2D image from CPU at %d,%d size in %ux%u out %ux%u fmt %u op %u rop %02x "
                                     "pattern %08x %08x mono %08x %08x\n", NV_PT_X(g->ifc_point), NV_PT_Y(g->ifc_point),
                                     NV_SZ_W(data), NV_SZ_H(data), NV_SZ_W(g->ifc_size_out), NV_SZ_H(g->ifc_size_out),
                                     g->ifc_fmt, g->ifc_op, g->rop, g->patt_color[0], g->patt_color[1],
                                     g->patt_mono[0], g->patt_mono[1]);
                    return 1;
                default: return 0;
            }
        case NV_CLS_INDEXED_IFC:
            if (mthd >= NV_MTHD_DATA_FIRST && mthd < NV_MTHD_DATA_END) {
                nv15_2d_idx(nv, g, data);
                return 1;
            }
            switch (mthd) {
                case NV_IDX_DMA_LUT: g->idx_lut = nv15_ctxdma(nv, chid, data); return 1;
                case NV_MTHD_CTX(1): case NV_MTHD_CTX(2): case NV_MTHD_CTX(3): case NV_MTHD_CTX(4): case NV_MTHD_CTX(5):
                case NV_MTHD_CTX(6): case NV_MTHD_CTX(7):
                    return 1;
                case NV_IDX_UNUSED_3E0: return 1;
                case NV_IDX_OPERATION: g->idx_op = data; return 1;
                case NV_IDX_COLOR_FORMAT: g->idx_fmt = data; return 1;
                case NV_IDX_INDEX_FORMAT: g->idx_index_fmt = data; return 1;
                case NV_IDX_LUT_OFFSET: g->idx_lut_off = data; return 1;
                case NV_IDX_POINT: g->idx_point = data; return 1;
                case NV_IDX_SIZE_OUT: g->idx_size_out = data; return 1;
                case NV_IDX_SIZE_IN:
                    g->idx_size_in = data;
                    g->img_x = g->img_y = 0;
                    return 1;
                default: return 0;
            }
        case NV_CLS_RECT:
            if (mthd >= NV_RECT_FIRST && mthd < NV_RECT_END) {
                if (!(mthd & 4))
                    g->rect_point = data;
                else
                    nv15_2d_rect(nv, g, data);
                return 1;
            }
            switch (mthd) {
                case NV_MTHD_CTX(0): case NV_MTHD_CTX(1): case NV_MTHD_CTX(2): case NV_MTHD_CTX(3): case NV_MTHD_CTX(4):
                case NV_MTHD_CTX(5):
                    return 1; /* context objects: held in channel state */
                case NV_MTHD_OPERATION: g->rect_op = data; return 1;
                case NV_RECT_COLOR_FORMAT: g->rect_fmt = data; return 1;
                case NV_RECT_COLOR: g->rect_color = data; return 1;
                default: return 0;
            }
        case NV_CLS_SWIZZLED:
            switch (mthd) {
                case NV_SWZ_DMA: g->swz_dma = nv15_ctxdma(nv, chid, data); return 1;
                case NV_SWZ_FORMAT: g->swz_fmt = data; return 1;
                case NV_SWZ_OFFSET: g->swz_off = data; return 1;
                default: return 0;
            }
        case NV_CLS_CKEY:
            switch (mthd) {
                case NV_CKEY_FORMAT: g->ckey_fmt = data; return 1;
                case NV_CKEY_COLOR: g->ckey_color = data; return 1;
                default: return 0;
            }
        case NV_CLS_TFC:
            if (mthd >= NV_MTHD_DATA_FIRST && mthd < NV_MTHD_DATA_END) {
                nv15_2d_tfc(nv, g, data);
                return 1;
            }
            switch (mthd) {
                case NV_TFC_DST_CTX: {
                    uint32_t ctx = nv15_ramht_find(nv, chid, data);
                    g->tfc_dst   = ctx ? (nv15_pri_rd(nv, (ctx & NV_RAMHT_CTX_INST_MASK) << NV_INST_SHIFT) & NV_CLASS_MASK) : 0;
                    return 1;
                }
                case NV_TFC_FORMAT:
                    if (data != NV_TFC_FMT_Y8_ONLY)
                        return 0;
                    g->tfc_fmt = data;
                    return 1;
                case NV_TFC_POINT: g->tfc_point = data; return 1;
                case NV_TFC_SIZE:
                    g->tfc_size = data;
                    g->tfc_x = g->tfc_y = 0;
                    return 1;
                case NV_TFC_CLIP_H: g->tfc_clip_h = data; return 1;
                case NV_TFC_CLIP_V: g->tfc_clip_v = data; return 1;
                default: return 0;
            }
        case NV_CLS_SIFM:
            switch (mthd) {
                case NV_SIFM_DMA:
                    g->sifm_dma = nv15_ctxdma(nv, chid, data);
                    nv15_sifm_ctx(g, g->cur_inst)->dma = g->sifm_dma;
                    return 1;
                case NV_MTHD_CTX(1): case NV_MTHD_CTX(2): case NV_MTHD_CTX(3): case NV_MTHD_CTX(4): return 1;
                case NV_SIFM_SURFACE_CTX: {
                    uint32_t ctx = nv15_ramht_find(nv, chid, data);
                    g->sifm_swz  = ctx && (nv15_pri_rd(nv, (ctx & NV_RAMHT_CTX_INST_MASK) << NV_INST_SHIFT) & NV_CLASS_MASK)
                                              == NV_CLS_SWIZZLED_SURF;
                    nv15_sifm_ctx(g, g->cur_inst)->swz = g->sifm_swz;
                    return 1;
                }
                case NV_SIFM_COLOR_CONV: return 1;
                case NV_SIFM_COLOR_FORMAT: g->sifm_fmt = data; return 1;
                case NV_SIFM_OPERATION: g->sifm_op = data; return 1;
                case NV_SIFM_CLIP_POINT: g->sifm_clip_pt = data; return 1;
                case NV_SIFM_CLIP_SIZE: g->sifm_clip_sz = data; return 1;
                case NV_SIFM_OUT_POINT: g->sifm_out_pt = data; return 1;
                case NV_SIFM_OUT_SIZE: g->sifm_out_sz = data; return 1;
                case NV_SIFM_DSDX: g->sifm_dsdx = data; return 1;
                case NV_SIFM_DTDY: g->sifm_dtdy = data; return 1;
                case NV_SIFM_IN_SIZE: g->sifm_in_sz = data; return 1;
                case NV_SIFM_IN_FORMAT: g->sifm_in_fmt = data; return 1;
                case NV_SIFM_IN_OFFSET: g->sifm_in_off = data; return 1;
                case NV_SIFM_IN_POINT: {
                    nv_sifm_obj_t *o = nv15_sifm_ctx(g, g->cur_inst);

                    g->sifm_dma = o->dma;
                    g->sifm_swz = o->swz;
                    nv15_2d_sifm(nv, g, data);
                    return 1;
                }
                default: return 0;
            }
        case NV_CLS_SIFC:
            if (mthd >= NV_MTHD_DATA_FIRST && mthd < NV_MTHD_DATA_END) {
                nv15_2d_sifc(nv, g, data);
                return 1;
            }
            switch (mthd) {
                case NV_MTHD_CTX(0): case NV_MTHD_CTX(1): case NV_MTHD_CTX(2): case NV_MTHD_CTX(3): case NV_MTHD_CTX(4):
                case NV_MTHD_CTX(5): case NV_MTHD_CTX(6):
                    return 1; /* context objects: held in channel state */
                case NV_MTHD_COLOR_CONV: return 1;
                case NV_MTHD_OPERATION: g->sifc_op = data; return 1;
                case NV_SIFC_COLOR_FORMAT: g->sifc_fmt = data; return 1;
                case NV_SIFC_SIZE_IN: g->sifc_size_in = data; return 1;
                case NV_SIFC_DXDU: g->sifc_dxdu = data; return 1;
                case NV_SIFC_DYDV: g->sifc_dydv = data; return 1;
                case NV_SIFC_CLIP_POINT: g->sifc_clip_pt = data; return 1;
                case NV_SIFC_CLIP_SIZE: g->sifc_clip_sz = data; return 1;
                case NV_SIFC_POINT:
                    g->sifc_point = data;
                    g->img_x = g->img_y = 0;
                    return 1;
                default: return 0;
            }
        default:
            return 0;
    }
}

/* ---- PGRAPH 3D Celsius: fetch, transform, assembly, raster, texture, combiners, fragment.
   NOTES: Celsius pipeline ---- */

/* Celsius (NV10 3D) method offsets, after Mesa's nv10_3d.xml.h. Array forms take the unit, light, row or slot. */
#define NV_C3D_RT_HORIZ               0x0200 /* size << 16 | origin */
#define NV_C3D_RT_VERT                0x0204
#define NV_C3D_RT_FORMAT              0x0208 /* colour 3:0, type 11:8, depth bit 4, log2 size 31:16 when swizzled */
#define NV_C3D_RT_PITCH               0x020c /* colour 15:0, depth 31:16 */
#define NV_C3D_COLOR_OFFSET           0x0210
#define NV_C3D_ZETA_OFFSET            0x0214
#define NV_C3D_TEX_OFFSET(t)          (0x0218 + 4 * (t))
#define NV_C3D_TEX_FORMAT(t)          (0x0220 + 4 * (t))
#define NV_C3D_TEX_ENABLE(t)          (0x0228 + 4 * (t))
#define NV_C3D_TEX_NPOT_PITCH(t)      (0x0230 + 4 * (t)) /* RECT only: pitch in 31:16 */
#define NV_C3D_TEX_NPOT_SIZE(t)       (0x0240 + 4 * (t)) /* RECT only: width 31:16, height 15:0 */
#define NV_C3D_TEX_FILTER(t)          (0x0248 + 4 * (t))
#define NV_C3D_TEX_PALETTE(t)         (0x0250 + 4 * (t))
#define NV_C3D_RC_IN_ALPHA(k)         (0x0260 + 4 * (k))
#define NV_C3D_RC_IN_RGB(k)           (0x0268 + 4 * (k))
#define NV_C3D_RC_COLOR(k)            (0x0270 + 4 * (k)) /* constant colours 0 and 1, ARGB */
#define NV_C3D_RC_OUT_ALPHA(k)        (0x0278 + 4 * (k))
#define NV_C3D_RC_OUT_RGB(k)          (0x0280 + 4 * (k))
#define NV_C3D_RC_FINAL0              0x0288
#define NV_C3D_RC_FINAL1              0x028c
#define NV_C3D_RC_WORD(i)             (0x0260 + 4 * (i)) /* all twelve combiner words, 260-28C, in order */
#define NV_C3D_WBUFFER_CTL            0x0290 /* bit 16: W buffer */
#define NV_C3D_LIGHT_MODEL            0x0294 /* bit 16: local viewer */
#define NV_C3D_COLOR_MATERIAL         0x0298
#define NV_C3D_FOG_MODE               0x029c
#define NV_C3D_FOG_COORD              0x02a0
#define NV_C3D_FOG_ENABLE             0x02a4
#define NV_C3D_FOG_COLOR              0x02a8 /* R in 7:0 */
#define NV_C3D_VIEWPORT_CLIP_HORIZ(i) (0x02c0 + 4 * (i)) /* right 26:16 enable 27, left 10:0 enable 11 */
#define NV_C3D_VIEWPORT_CLIP_VERT(i)  (0x02e0 + 4 * (i))
#define NV_C3D_ALPHA_FUNC_ENABLE      0x0300
#define NV_C3D_BLEND_FUNC_ENABLE      0x0304
#define NV_C3D_CULL_FACE_ENABLE       0x0308
#define NV_C3D_DEPTH_TEST_ENABLE      0x030c
#define NV_C3D_DITHER_ENABLE          0x0310
#define NV_C3D_LIGHTING_ENABLE        0x0314
#define NV_C3D_POINT_SMOOTH_ENABLE    0x031c /* 31C-338: the enables the model leaves out, see nv15_3d_check */
#define NV_C3D_LINE_SMOOTH_ENABLE     0x0320
#define NV_C3D_POLYGON_SMOOTH_ENABLE  0x0324
#define NV_C3D_SKIN_ENABLE            0x0328
#define NV_C3D_STENCIL_ENABLE         0x032c
#define NV_C3D_POLYGON_OFFSET_POINT_ENABLE 0x0330
#define NV_C3D_POLYGON_OFFSET_LINE_ENABLE  0x0334
#define NV_C3D_POLYGON_OFFSET_FILL_ENABLE  0x0338
#define NV_C3D_ALPHA_FUNC_FUNC        0x033c /* 0x200 + GL index */
#define NV_C3D_ALPHA_FUNC_REF         0x0340
#define NV_C3D_BLEND_FUNC_SRC         0x0344
#define NV_C3D_BLEND_FUNC_DST         0x0348
#define NV_C3D_BLEND_COLOR            0x034c /* ARGB */
#define NV_C3D_BLEND_EQUATION         0x0350
#define NV_C3D_DEPTH_FUNC             0x0354
#define NV_C3D_COLOR_MASK             0x0358 /* B bit 0, G bit 8, R bit 16, A bit 24 */
#define NV_C3D_DEPTH_WRITE_ENABLE     0x035c
#define NV_C3D_SHADE_MODEL            0x037c
#define NV_C3D_DEPTH_RANGE_NEAR       0x0394
#define NV_C3D_DEPTH_RANGE_FAR        0x0398
#define NV_C3D_CULL_FACE              0x039c
#define NV_C3D_FRONT_FACE             0x03a0
#define NV_C3D_NORMALIZE_ENABLE       0x03a4
#define NV_C3D_MATERIAL_FACTOR_R      0x03a8
#define NV_C3D_MATERIAL_FACTOR_G      0x03ac
#define NV_C3D_MATERIAL_FACTOR_B      0x03b0
#define NV_C3D_MATERIAL_FACTOR_A      0x03b4
#define NV_C3D_SEPARATE_SPECULAR_ENABLE 0x03b8
#define NV_C3D_ENABLED_LIGHTS         0x03bc /* 2 bits a light: 1 infinite, 2 positional, 3 spot */
#define NV_C3D_TEX_GEN_MODE(u, j)     (0x03c0 + 16 * (u) + 4 * (j)) /* unit u, component S T R Q = j */
#define NV_C3D_TEX_GEN_MODE_ALL(i)    (0x03c0 + 4 * (i))
#define NV_C3D_TEX_GEN_FIRST          0x03c0
#define NV_C3D_TEX_GEN_LAST           0x03dc
#define NV_C3D_TEX_MATRIX_ENABLE(u)   (0x03e0 + 4 * (u))
#define NV_C3D_VIEW_MATRIX_ENABLE     0x03e8 /* bit 0: vertices arrive transformed (Direct3D XYZRHW) */
/* 4x4 matrices, row-major, 16 bytes a row. Transformed-vertex depth and rhw scale sit in the second modelview bank */
#define NV_C3D_MODELVIEW(r, c)         (0x0400 + 16 * (r) + 4 * (c))
#define NV_C3D_XFORM_X_SCALE           0x0440 /* 2.0 while Detonator renders a multisampled scene at twice the size */
#define NV_C3D_XFORM_Y_SCALE           0x0444
#define NV_C3D_XFORM_Z_SCALE           0x0448
#define NV_C3D_XFORM_RHW_SCALE         0x044c
#define NV_C3D_XFORM_Z_OFFSET          0x0458
#define NV_C3D_INVERSE_MODELVIEW(r, c) (0x0480 + 16 * (r) + 4 * (c))
#define NV_C3D_PROJECTION(r, c)        (0x0500 + 16 * (r) + 4 * (c))
#define NV_C3D_TEX_MATRIX(u, i)        (0x0540 + 0x40 * (u) + 4 * (i))
#define NV_C3D_TEX_GEN_COEFF(u, i)     (0x0600 + 0x40 * (u) + 4 * (i))
#define NV_C3D_FOG_COEFF(i)            (0x0680 + 4 * (i))
#define NV_C3D_MATERIAL_SHININESS(i)   (0x06a0 + 4 * (i))
#define NV_C3D_LIGHT_MODEL_AMBIENT(i)  (0x06c4 + 4 * (i)) /* R G B */
#define NV_C3D_VIEWPORT_TRANSLATE(i)   (0x06e8 + 4 * (i)) /* X Y Z */
#define NV_C3D_POS_3F_FIRST            0x0c00
#define NV_C3D_POS_4F_W                0x0c24
#define NV_C3D_VTX_FOG_1F              0x0ce0
#define NV_C3D_VTXBUF_OFFSET(s)        (0x0d00 + 8 * (s)) /* slot: 0 position, 1 colour, 2 secondary, 3-4 texcoords, 5 normal, 7 fog */
#define NV_C3D_VTXBUF_FMT(s)           (0x0d04 + 8 * (s)) /* stride 15:8, fields 7:4, type 3:0 */
#define NV_C3D_VTXBUF_SLOTS            8
#define NV_C3D_TEX_UNITS               2 /* texture units on Celsius */
#define NV_C3D_TEX_GEN_SLOTS           8 /* TEX_GEN_MODE_ALL words, one per unit and coordinate pair */
#define NV_C3D_RC_WORDS                12 /* NV_C3D_RC_WORD(i) combiner words */
#define NV_C3D_BEGIN_END               0x13fc
#define NV_C3D_BEGIN_END_ALT           0x0dfc /* the other BEGIN_END, same effect */
/* GL enumerants the registers carry */
#define NV_GL_FLAT           0x1d00
#define NV_GL_EYE_LINEAR     0x2400
#define NV_GL_OBJECT_LINEAR  0x2401
#define NV_GL_SPHERE_MAP     0x2402
#define NV_GL_NORMAL_MAP     0x8511
#define NV_GL_REFLECTION_MAP 0x8512
/* Compare function index, ALPHA_FUNC_FUNC and DEPTH_FUNC low 3 bits: GL_NEVER .. GL_ALWAYS */
#define NV_CMP_NEVER    0
#define NV_CMP_LESS     1
#define NV_CMP_EQUAL    2
#define NV_CMP_LEQUAL   3
#define NV_CMP_GREATER  4
#define NV_CMP_NOTEQUAL 5
#define NV_CMP_GEQUAL   6
#define NV_CMP_ALWAYS   7
#define NV_CMP_MASK     7
/* Blend: GL factor and equation codes */
#define NV_GL_ZERO                     0x0000
#define NV_GL_ONE                      0x0001
#define NV_GL_SRC_COLOR                0x0300
#define NV_GL_ONE_MINUS_SRC_COLOR      0x0301
#define NV_GL_SRC_ALPHA                0x0302
#define NV_GL_ONE_MINUS_SRC_ALPHA      0x0303
#define NV_GL_DST_ALPHA                0x0304
#define NV_GL_ONE_MINUS_DST_ALPHA      0x0305
#define NV_GL_DST_COLOR                0x0306
#define NV_GL_ONE_MINUS_DST_COLOR      0x0307
#define NV_GL_SRC_ALPHA_SATURATE       0x0308
#define NV_GL_CONSTANT_COLOR           0x8001
#define NV_GL_ONE_MINUS_CONSTANT_COLOR 0x8002
#define NV_GL_CONSTANT_ALPHA           0x8003
#define NV_GL_ONE_MINUS_CONSTANT_ALPHA 0x8004
#define NV_GL_MIN                      0x8007
#define NV_GL_MAX                      0x8008
#define NV_GL_FUNC_SUBTRACT            0x800a
#define NV_GL_FUNC_REVERSE_SUBTRACT    0x800b
/* RT_FORMAT colour code 3:0 */
#define NV_RT_FMT_MASK       15
#define NV_RT_FMT_R5G6B5     3
#define NV_RT_FMT_A8R8G8B8   8
#define NV_RT_FMT_B8         9
/* Colour mask bit of channel i (r g b a): R 16, G 8, B 0, A 24 */
#define NV_COLOR_MASK_BIT(i) (((i) == 3) ? 24 : (16 - 8 * (i)))
/* Z24S8: depth in 31:8, stencil in 7:0 */
#define NV_Z24_SHIFT         8
#define NV_Z24_STENCIL_MASK  0xff
/* Register combiners: 255 is 1.0. Register file index, see nv_rc_t */
#define NV_RC_ONE            255
#define NV_RC_HALF           128
#define NV_RC_REG_ZERO       0
#define NV_RC_REG_COLOR0     1
#define NV_RC_REG_COLOR1     2
#define NV_RC_REG_FOG        3
#define NV_RC_REG_PRIMARY    4
#define NV_RC_REG_SECONDARY  5
#define NV_RC_REG_TEX0       8
#define NV_RC_REG_TEX1       9
#define NV_RC_REG_SPARE0     12
#define NV_RC_REG_SPARE1     13
#define NV_RC_REG_SPARE0_PLUS_SECONDARY 14 /* input only */
#define NV_RC_REG_EF_PRODUCT 15 /* final combiner E * F */
#define NV_RC_REGS           16
/* Input variable: register 3:0, alpha usage bit 4, mapping 7:5 */
#define NV_RC_VAR_REG_MASK   15
#define NV_RC_VAR_ALPHA_BIT  4
#define NV_RC_VAR_MAP_SHIFT  5
#define NV_RC_MAP_MASK       7
#define NV_RC_MAP_UNSIGNED_IDENTITY 0
#define NV_RC_MAP_UNSIGNED_INVERT   1
#define NV_RC_MAP_EXPAND_NORMAL     2
#define NV_RC_MAP_EXPAND_NEGATE     3
#define NV_RC_MAP_HALF_BIAS_NORMAL  4
#define NV_RC_MAP_HALF_BIAS_NEGATE  5
#define NV_RC_MAP_SIGNED_IDENTITY   6
#define NV_RC_MAP_SIGNED_NEGATE     7
/* Output word: cd 3:0, ab 7:4, sum 11:8 destination registers; dot products, mux, bias, scale */
#define NV_RC_OUT_CD_SHIFT   0
#define NV_RC_OUT_AB_SHIFT   4
#define NV_RC_OUT_SUM_SHIFT  8
#define NV_RC_OUT_REG_MASK   15
#define NV_RC_OUT_CD_DOT     0x1000
#define NV_RC_OUT_AB_DOT     0x2000
#define NV_RC_OUT_MUX        0x4000 /* sum = spare0 alpha >= 128 ? cd : ab */
#define NV_RC_OUT_BIAS       0x8000 /* subtract 128 */
#define NV_RC_OUT_SCALE_SHIFT 16
#define NV_RC_OUT_SCALE_MASK 3
#define NV_RC_SCALE_X2       1
#define NV_RC_SCALE_X4       2
#define NV_RC_SCALE_HALF     3
#define NV_RC_FINAL_CLAMP_SUM 0x80 /* FINAL1 bit 7: clamp spare0 + secondary */
/* Final combiner: A 31:24 down to D 7:0 in FINAL0, E 31:24 and F 23:16 and G 15:8 in FINAL1 */
#define NV_RC_FINAL_A_SHIFT  24
#define NV_RC_FINAL_B_SHIFT  16
#define NV_RC_FINAL_C_SHIFT  8
#define NV_RC_FINAL_D_SHIFT  0
/* TEX_FORMAT */
#define NV_TEXFMT_DMA1_BIT       2         /* bit 1: texture in DMA_TEXTURE1 (GART) */
#define NV_TEXFMT_FORMAT_SHIFT   7         /* 11:7 */
#define NV_TEXFMT_FORMAT_MASK    31
#define NV_TEXFMT_MIPMAP         (1u << 15)
#define NV_TEXFMT_LW_SHIFT       16        /* log2 width 19:16 */
#define NV_TEXFMT_LH_SHIFT       20        /* log2 height 23:20 */
#define NV_TEXFMT_WRAP_S_SHIFT   24        /* 27:24 */
#define NV_TEXFMT_WRAP_T_SHIFT   28        /* 31:28 */
#define NV_TEX_ENABLE_ON         0x40000000 /* TEX_ENABLE bit 30 */
/* Texture formats: 11:7 of TEX_FORMAT. Formats from 0x10 are rectangle (linear, unnormalised) */
#define NV_TEX_L8                0x00
#define NV_TEX_I8                0x01
#define NV_TEX_A1R5G5B5          0x02
#define NV_TEX_A4R4G4B4          0x04
#define NV_TEX_R5G6B5            0x05
#define NV_TEX_A8R8G8B8          0x06
#define NV_TEX_X8R8G8B8          0x07
#define NV_TEX_INDEX8            0x0b
#define NV_TEX_DXT1              0x0c
#define NV_TEX_DXT3              0x0e
#define NV_TEX_DXT5              0x0f
#define NV_TEX_RECT_FIRST        0x10
#define NV_TEX_A1R5G5B5_RECT     0x10
#define NV_TEX_R5G6B5_RECT       0x11
#define NV_TEX_A8R8G8B8_RECT     0x12
#define NV_TEX_I8_RECT           0x13
#define NV_TEX_DXT1_BLOCK_BYTES  8
#define NV_TEX_DXT35_BLOCK_BYTES 16
/* Texture wrap (TEX_FORMAT 27:24 S, 31:28 T) */
#define NV_WRAP_REPEAT           1
#define NV_WRAP_MIRRORED_REPEAT  2
#define NV_WRAP_CLAMP_TO_EDGE    3
/* TEX_FILTER: minify 27:24, magnify 31:28, LOD bias 11:8 signed whole levels */
#define NV_FILTER_MIN_SHIFT      24
#define NV_FILTER_MAG_SHIFT      28
#define NV_FILTER_BIAS_SHIFT_UP  20 /* shift left to put bit 11 at bit 31, then arithmetic right by 28 */
#define NV_FILTER_BIAS_SHIFT_DOWN 28
#define NV_FILTER_NEAREST        1
#define NV_FILTER_LINEAR         2
#define NV_FILTER_LINEAR_MIPMAP_LINEAR 6 /* the last of the six GL minify filters */
#define NV_TEXFMT_CUBEMAP        4
#define NV_TEXFMT_DIM_MASK       15
#define NV_TEX_ENABLE_UNMODELLED 0x3f /* TEX_ENABLE 5:0: anisotropy and cull */
#define NV_TEX_ENABLE_MAXLOD_SHIFT 14 /* 17:14 */
#define NV_TEX_ENABLE_MINLOD_SHIFT 26 /* 29:26 */
#define NV_TEX_LOD_MASK          15
#define NV_TEX_MAX_LOG2          11   /* 2048 texels */
#define NV_TEX_LEVEL_ALIGN       64   /* a level larger than 16 bytes starts here */
#define NV_TEX_LEVEL_ALIGN_ABOVE 16
#define NV_TEX_PALETTE_DMA1      1    /* TEX_PALETTE bit 0 */
#define NV_TEX_PALETTE_ADDR_MASK (~63u) /* offset 31:6 */
#define NV_TEX_PALETTE_BYTES     1024 /* 256 entries of A8R8G8B8 */
#define NV_DXT_COLOR_BLOCK_BYTES 8    /* the colour half is the last 8 bytes of a block */
#define NV_DXT_CACHE_SLOTS       256
/* Texture coordinates are 24.8 texels; LOD is in 1/256 levels; bilinear weights are 8 bit */
#define NV_TEX_FRAC_BITS         8
#define NV_TEX_FRAC_ONE          256
#define NV_TEX_UV_LIMIT          4194304.0 /* 2^22 texels, keeps u * 256 inside int64 */
#define NV_TEX_BILINEAR_ROUND    32768     /* half of 256 * 256 */
#define NV_LOD_RHO_MAX           ((int64_t) 1 << 40)
#define NV_LOD_NONE              (-16 * NV_TEX_FRAC_ONE)
#define NV_FILTER_NEAREST_MIPMAP_NEAREST 3
#define NV_FILTER_LINEAR_MIPMAP_NEAREST  4
#define NV_FILTER_NEAREST_MIPMAP_LINEAR  5
/* Window coordinates are 28.4 fixed point */
#define NV_FIX4_ONE              16.0f
#define NV_FOG_NONE              255 /* fog factor: no fog */
#define NV_FLT_BIG               3.4e38f
#define NV_DROP_LOG_MAX          16
/* Span JIT row channels: 0-3 primary colour, 4-7 secondary, 8 depth */
#define NV_JIT_CHANNELS          9
#define NV_JIT_CH_SECONDARY      4
#define NV_JIT_CH_DEPTH          8
#define NV_FIX4_UNIT             16 /* 1/16 pixel units in a pixel */
#define NV_FIX4_HALF             8
/* Log line caps */
#define NV_PIXPROBE_LINES_MAX    40000
#define NV_PROBE_VERIFY_LOG_MAX  32  /* mismatch lines per verify path */
#define NV_PROBE_WARN_MAX        8   /* serial-fallback and flush warnings */
#define NV_PROBE_DRAW_LINES      64  /* draws that get a one-line summary */
#define NV_PROBE_FRAME_LINES_MAX 4000
#define NV_PROBE_FLIP_FIRST      64  /* flip lines logged unconditionally */
#define NV_PROBE_FLIP_EVERY      500
/* RT_HORIZ and RT_VERT: origin 15:0, size 31:16. Viewport clip: low edge 10:0 enable bit 11, high edge 26:16 enable bit 27 */
#define NV_RT_ORIGIN_MASK        0xffff
#define NV_CLIP_LO_ENABLE        0x800
#define NV_CLIP_HI_ENABLE        0x08000000
#define NV_CLIP_COORD_MASK       0x7ff
#define NV_CLIP_HI_SHIFT         16
#define NV_CLIP_LO(c)            ((c) & NV_CLIP_COORD_MASK)
#define NV_CLIP_HI(c)            (((c) >> NV_CLIP_HI_SHIFT) & NV_CLIP_COORD_MASK)
#define NV_RT_MAX_COORD          4095
#define NV_RT_MAX_LOG2           11
/* RT_FORMAT: colour 3:0, depth bit 4 (set = Z16, else Z24S8), layout 11:8, log2 width 23:16 and height 31:24 */
#define NV_RT_FMT_Z16            0x10
#define NV_RT_TYPE_SHIFT         8
#define NV_RT_TYPE_MASK          15
#define NV_RT_TYPE_LINEAR        1
#define NV_RT_TYPE_SWIZZLED      2
#define NV_RT_LW_SHIFT           16
#define NV_RT_LH_SHIFT           24
#define NV_Z16_MAX               65535.0f
#define NV_Z24_MAX               16777215.0f
#define NV_WBUFFER_BIT           16
/* GL_CW and GL_CCW, then GL_FRONT, GL_BACK, GL_FRONT_AND_BACK */
#define NV_GL_CW                 0x0900
#define NV_GL_CCW                0x0901
#define NV_GL_FRONT              0x0404
#define NV_GL_BACK               0x0405
#define NV_GL_FRONT_AND_BACK     0x0408
#define NV_FIX4_SHIFT            4
#define NV_BOUNDS_LOG_MAX        8
#define NV_ROWCHECK_LOG_MAX      16
/* Draw-state key texture word: on 0, rect 1, format 6:2, dxt bytes 11:7, minify 14:12, magnify 17:15, lod 18, wrap S 22:19, wrap T 26:23 */
#define NV_DKEY_TEX_ON           1u
#define NV_DKEY_TEX_RECT_SHIFT   1
#define NV_DKEY_TEX_FMT_SHIFT    2
#define NV_DKEY_TEX_DXT_SHIFT    7
#define NV_DKEY_TEX_MIN_SHIFT    12
#define NV_DKEY_TEX_MAG_SHIFT    15
#define NV_DKEY_TEX_LOD_SHIFT    18
#define NV_DKEY_TEX_WRAP_S_SHIFT 19
#define NV_DKEY_TEX_WRAP_T_SHIFT 23
#define NV_FNV_OFFSET            2166136261u
#define NV_FNV_PRIME             16777619u
#define NV_CENSUS_PROBES         16
#define NV_CENSUS_TOP            24
#define NV_CENSUS_DUMP_LOG2      20 /* dump every 2^20 triangles */
#define NV_C3D_RC_OUT_WORD(i)    (0x0278 + 4 * (i)) /* OUT_ALPHA 0, 1, OUT_RGB 0, 1 */
/* Class numbers of the 3D object: NV10 Celsius and its NV15, NV11 and NV17 variants; M2MF */
#define NV_CLS_CELSIUS_NV10      0x056
#define NV_CLS_CELSIUS_NV15      0x096
#define NV_CLS_CELSIUS_NV11      0x098
#define NV_CLS_CELSIUS_NV17      0x099
#define NV_CLS_IS_CELSIUS(c)     ((c) == NV_CLS_CELSIUS_NV10 || (c) == NV_CLS_CELSIUS_NV15 || (c) == NV_CLS_CELSIUS_NV11 \
                                  || (c) == NV_CLS_CELSIUS_NV17)
#define NV_CLS_M2MF              0x039
/* Methods every object takes, and the PFIFO methods below 0x100 */
#define NV_MTHD_BIND_OBJECT      0x0000 /* subchannel object handle */
#define NV_MTHD_SET_REF          0x0050
#define NV_MTHD_CLASS_FIRST      0x0100 /* methods from here belong to the bound class */
#define NV_MTHD_NOP              0x0100
#define NV_MTHD_NOTIFY           0x0104
#define NV_MTHD_DMA_NOTIFY       0x0180
/* M2MF */
#define NV_M2MF_DMA_IN           NV_MTHD_CTX(0)
#define NV_M2MF_DMA_OUT          NV_MTHD_CTX(1)
#define NV_M2MF_OFFSET_IN        0x030c
#define NV_M2MF_OFFSET_OUT       0x0310
#define NV_M2MF_PITCH_IN         0x0314
#define NV_M2MF_PITCH_OUT        0x0318
#define NV_M2MF_LINE_LENGTH      0x031c
#define NV_M2MF_LINE_COUNT       0x0320
#define NV_M2MF_FORMAT           0x0324
#define NV_M2MF_BUFFER_NOTIFY    0x0328 /* runs the copy */
/* Celsius context objects and vertex-input methods */
#define NV_C3D_DMA_TEXTURE(i)    (0x0184 + 4 * (i))
#define NV_C3D_DMA_VTXBUF        0x018c
#define NV_C3D_DMA_COLOR         0x0194
#define NV_C3D_DMA_ZETA          0x0198
#define NV_C3D_POS_3F(i)         (0x0c00 + 4 * (i)) /* the Z write emits the vertex, w = 1 */
#define NV_C3D_POS_4F(i)         (0x0c18 + 4 * (i)) /* the W write emits the vertex */
#define NV_C3D_NOR_3F(i)         (0x0c30 + 4 * (i))
#define NV_C3D_COL_4F(i)         (0x0c50 + 4 * (i))
#define NV_C3D_COL_3F(i)         (0x0c60 + 4 * (i))
#define NV_C3D_COL_4B            0x0c6c /* R in 7:0 */
#define NV_C3D_COL2_3F(i)        (0x0c80 + 4 * (i))
#define NV_C3D_TX_2F(u, i)       ((u) ? 0x0cb8 + 4 * (i) : 0x0c90 + 4 * (i))
#define NV_C3D_TX0_2F            0x0c90
#define NV_C3D_TX0_2I            0x0c98
#define NV_C3D_TX0_4F            0x0ca0
#define NV_C3D_TX0_4I            0x0cb0 /* s t word at 0xcb0, r q word at 0xcb4 */
#define NV_C3D_TX1_2F            0x0cb8
#define NV_C3D_TX1_2I            0x0cc0
#define NV_C3D_TX1_4F            0x0cc8
#define NV_C3D_TX1_4I            0x0cd8
#define NV_C3D_VERTEX_ATTR_FIRST 0x0c00 /* per-vertex attribute methods, 0xc00-0xdff, which the pixel stage never reads */
#define NV_C3D_VERTEX_ATTR_END   0x0e00
#define NV_C3D_ELEMENT_U16       0x0e00 /* two 16 bit indices a method, 0xe00-0x10ff */
#define NV_C3D_ELEMENT_U32       0x1100 /* one index a method, 0x1100-0x13fb */
#define NV_C3D_BATCH             0x1400 /* count - 1 in 31:24, first index 23:0 */
#define NV_C3D_BEGIN_END_INLINE  0x17fc /* BEGIN_END for the inline vertex path */
#define NV_C3D_VTXBUF_DATA       0x1800 /* inline vertex dwords, 0x1800-0x1ffc */
#define NV_C3D_INLINE_MAX_DWORDS 64
/* CACHE1: METHOD(i) at +8 i is subchannel 15:13, method 12:2; PULL0 bit 0 enable, bit 8 stalled */
#define NV_C1_GET_MASK           0x7c
#define NV_C1_ENTRY_STRIDE       8
#define NV_C1_METHOD_SUBC_SHIFT  13
#define NV_PULL0_ENABLE          0x00000001
#define NV_PULL0_STALL           0x00000100
/* DMA pusher command words: header, jump, call, return */
#define NV_PB_JUMP_MASK          0xe0000003
#define NV_PB_JUMP_BITS          0x20000000 /* old-style jump: bit 29 set, target 28:2 */
#define NV_PB_JUMP_TARGET        0x1ffffffc
#define NV_PB_CALL_MASK          3
#define NV_PB_CALL_BITS          2          /* call: target | 2 */
#define NV_PB_RETURN             0x00020000
#define NV_PB_HDR_MASK           0xa0000003 /* method header: bits 31, 29, 1:0 clear */
#define NV_PB_HDR_COUNT_SHIFT    18         /* data words 28:18 */
#define NV_PB_HDR_COUNT_MASK     0x7ff
#define NV_PB_HDR_SUBC_SHIFT     13         /* subchannel 15:13 */
#define NV_PB_HDR_SUBC_MASK      7
#define NV_PB_HDR_METHOD_MASK    0x1ffc     /* method 12:2 */
#define NV_PB_HDR_NONINCR_BIT    30
#define NV_PUSHER_GUARD          0x400000   /* words one run may fetch */
#define NV_PACE_CHECK_EVERY      64         /* words between host-clock reads under gpu_pace */
#define NV_DMA_PAGE_SIZE         0x1000
/* PFIFO CACHE1 and RAMFC */
#define NV_C1_PUSH1_CHID_MASK    0x1f
#define NV_C1_PUSH1_DMA          0x100      /* bit 8: DMA mode */
#define NV_C1_STATUS_EMPTY       0x10       /* STATUS bit 4: GET == PUT */
#define NV_C1_DMA_PUSH_BUSY      0x10       /* DMA_PUSH bit 4 */
#define NV_C1_DMA_PUSH_EMPTY     0x100      /* DMA_PUSH bit 8 */
#define NV_RAMFC_BASE_MASK       0xffff
#define NV_RAMFC_BASE_SHIFT      8
#define NV_RAMFC_PUT             0x00
#define NV_RAMFC_GET             0x04
#define NV_RAMFC_REF_CNT         0x08
#define NV_RAMFC_DMA_INST_DCOUNT 0x0c       /* instance >> 4 in 15:0, DCOUNT in 31:16 */
#define NV_RAMFC_DCOUNT_SHIFT    16
/* USER area: 0x10000 a channel, DMA PUT/GET/REF at +0x40, or PIO methods */
#define NV_USER_CHAN_SHIFT       16
#define NV_USER_CHAN_MASK        0x1f
#define NV_USER_OFF_MASK         0xffff
#define NV_USER_DMA_PUT          0x40
#define NV_USER_DMA_GET          0x44
#define NV_USER_REF_CNT          0x48
/* BAR0 registers */
#define NV_PMC_BOOT_0            (NV_PMC_BASE + 0x000)
#define NV_PMC_BOOT_1            (NV_PMC_BASE + 0x004)
#define NV_PMC_INTR_0            (NV_PMC_BASE + 0x100)
#define NV_PBUS_PCI_BASE         (NV_PBUS_BASE + 0x800) /* PCI config space mirror, 256 bytes */
#define NV_PBUS_PCI_END          (NV_PBUS_BASE + 0x900)
#define NV_PTIMER_TIME_0         (NV_PTIMER_BASE + 0x400)
#define NV_PTIMER_TIME_1         (NV_PTIMER_BASE + 0x410)
#define NV_PFB_CSTATUS           (NV_PFB_BASE + 0x20c) /* RAM size in 31:24 */
#define NV_PEXTDEV_BOOT_0        (NV_PEXTDEV_BASE + 0x000)
#define NV_PCRTC_CONFIG          (NV_PCRTC_BASE + 0x804)
#define NV_PCRTC_CONFIG_START_ADDRESS_HSYNC 0x2 /* latch a new START at the next line, else the next frame */
#define NV_PCRTC_RASTER          (NV_PCRTC_BASE + 0x808) /* current line; bit 16 vblank */
#define NV_PCRTC_RASTER_VBLANK   0x10000
#define NV_CGASTAT_VRETRACE      8
/* VGA decode: I/O 3b0-3df, legacy window a0000, 128 KB */
#define NV_VGA_IO_BASE           VGA_MONO_CRTC_PORT
#define NV_VGA_IO_LEN            0x30
#define NV_VGA_MEM_BASE          0xa0000
#define NV_VGA_MEM_SIZE          0x20000
#define VGA_MONO_CRTC_INDEX_PORT 0x3b4
/* PCI config space of function 0 */
#define NV_PCI_VENDOR_ID         0x00
#define NV_PCI_DEVICE_ID         0x02
#define NV_PCI_COMMAND_HI        0x05
#define NV_PCI_STATUS_LO         0x06
#define NV_PCI_STATUS_HI         0x07 /* bits 15:11 write one to clear */
#define NV_PCI_REVISION          0x08
#define NV_PCI_PROG_IF           0x09
#define NV_PCI_SUBCLASS          0x0a
#define NV_PCI_CLASS             0x0b
#define NV_PCI_LATENCY           0x0d
#define NV_PCI_HEADER_TYPE       0x0e
#define NV_PCI_BAR0              0x10 /* 16 MB registers; byte 3 holds base 31:24 */
#define NV_PCI_BAR0_BASE_BYTE    0x13
#define NV_PCI_BAR1              0x14 /* VRAM, prefetchable, sized to the VRAM */
#define NV_PCI_SUBSYSTEM         0x2c
#define NV_PCI_ROM_BAR           0x30
#define NV_PCI_CAP_PTR           0x34
#define NV_PCI_INT_LINE          0x3c
#define NV_PCI_INT_PIN           0x3d
#define NV_PCI_MIN_GNT           0x3e
#define NV_PCI_MAX_LAT           0x3f
#define NV_PCI_AGP_CAP           0x44 /* AGP 2.0 capability: header, version, status, command */
#define NV_PCI_AGP_VERSION       0x46
#define NV_PCI_AGP_STATUS        0x48
#define NV_PCI_AGP_COMMAND       0x4c
#define NV_PCI_ROM_SHADOW        0x50
#define NV_PCI_PM_CAP            0x60 /* power management capability */
#define NV_PCI_CMD_WRITABLE      0x07 /* I/O, memory, bus master */
#define NV_PCI_CMD_HI_WRITABLE   0x03
#define NV_PCI_STATUS_W1C        0xf8
#define NV_PCI_STATUS_LO_VALUE   0xb0 /* capability list, 66 MHz, fast back to back */
#define NV_PCI_STATUS_DEVSEL_MED 0x02
#define NV_PCI_CLASS_DISPLAY     0x03
#define NV_PCI_SUBCLASS_VGA      0x00
#define NV_PCI_LATENCY_VALUE     0xf8
#define NV_PCI_BAR_PREFETCH      0x08
#define NV_PCI_CAP_ID_PM         0x01
#define NV_PCI_CAP_ID_AGP        0x02
#define NV_PCI_AGP_VERSION_2_0   0x20
#define NV_PCI_AGP_RATES_FW      0x17 /* 1x 2x 4x, fast writes */
#define NV_PCI_AGP_SBA           0x02 /* sideband addressing, in byte 0x49 */
#define NV_PCI_AGP_RQ_DEPTH      0x1f /* request queue depth 32, in byte 0x4b */
#define NV_PCI_MIN_GNT_VALUE     0x05
#define NV_PCI_MAX_LAT_VALUE     0x01
#define NV_PCI_PM_VERSION        0x01
#define NV_PCI_ROM_ENABLE        0x01
#define NV_PCI_ROM_BASE_SHIFT_B2 16
#define NV_PCI_ROM_BASE_SHIFT_B3 24
/* Light l: 0x80 bytes at 0x800 + 0x80 l. Offsets inside it; vectors are three floats */
#define NV_C3D_LIGHTS            8
#define NV_C3D_LIGHT(l)          (0x0800 + 0x80 * (l))
#define NV_LIGHT_AMBIENT         0x00
#define NV_LIGHT_DIFFUSE         0x0c
#define NV_LIGHT_SPECULAR        0x18
#define NV_LIGHT_HALF_VECTOR     0x28 /* light at infinity */
#define NV_LIGHT_DIRECTION       0x34 /* light at infinity */
#define NV_LIGHT_SPOT_EXPONENT   0x44 /* spot coefficient 1, decoded to the exponent by nv15_unshine */
#define NV_LIGHT_SPOT_RAMP       0x4c /* coefficients 3-5, the ramp's direction, then 6, its offset at 0x58 */
#define NV_LIGHT_SPOT_RAMP_OFS   0x58
#define NV_LIGHT_POSITION        0x5c /* positional and spot lights */
#define NV_LIGHT_ATTEN_CONST     0x68
#define NV_LIGHT_ATTEN_LINEAR    0x6c
#define NV_LIGHT_ATTEN_QUAD      0x70
/* ENABLED_LIGHTS: two bits a light */
#define NV_LIGHT_MODE_OFF        0
#define NV_LIGHT_MODE_INFINITE   1
#define NV_LIGHT_MODE_POSITIONAL 2
#define NV_LIGHT_MODE_SPOT       3
#define NV_LIGHT_MODE_MASK       3
/* COLOR_MATERIAL bits: the vertex colour replaces this material */
#define NV_CM_MASK               15
#define NV_CM_EMISSION           1
#define NV_CM_AMBIENT            2
#define NV_CM_DIFFUSE            4
#define NV_CM_SPECULAR           8
#define NV_LIGHT_MODEL_LOCAL_VIEWER_BIT 16
/* FOG_MODE and FOG_COORD */
#define NV_FOG_EXP               0x800
#define NV_FOG_EXP2              0x801
#define NV_FOG_EXP_ABS           0x802
#define NV_FOG_EXP2_ABS          0x803
#define NV_FOG_SRC_RADIAL        1 /* distance from the eye */
#define NV_FOG_SRC_EYE_Z         2 /* eye z, else its absolute value */
#define NV_FOG_EXP_BIAS          1.5f
#define NV_FOG_EXP_SCALE         16.0f
#define NV_FOG_EXP2_SCALE        (-32.0f)
#define NV_WINDOW_BIAS           2048.0f /* window x and y carry this offset after VIEWPORT_TRANSLATE */
/* VTXBUF_FMT: type 3:0, field count 7:4, stride 15:8. Types */
#define NV_VTXFMT_TYPE_MASK      15
#define NV_VTXFMT_FIELDS_SHIFT   4
#define NV_VTXFMT_FIELDS_MASK    15
#define NV_VTXFMT_STRIDE_SHIFT   8
#define NV_VTXFMT_TYPE_B8G8R8A8  0 /* unsigned bytes, blue first */
#define NV_VTXFMT_TYPE_FLOAT     2
#define NV_VTXFMT_TYPE_U8        4 /* unsigned bytes in component order */
/* BEGIN_END primitive codes; 0 ends the draw */
#define NV_PRIM_POINTS           1
#define NV_PRIM_LINES            2
#define NV_PRIM_LINE_LOOP        3
#define NV_PRIM_LINE_STRIP       4
#define NV_PRIM_TRIANGLES        5
#define NV_PRIM_TRIANGLE_STRIP   6
#define NV_PRIM_TRIANGLE_FAN     7
#define NV_PRIM_QUADS            8
#define NV_PRIM_QUAD_STRIP       9
#define NV_PRIM_POLYGON          10
#define NV_GL_FUNC_ADD           0x8006
#define NV_GL_FILL               0x1b02
#define NV_C3D_POLYGON_MODE_FRONT 0x038c
#define NV_C3D_POLYGON_MODE_BACK  0x0390
#define NV_C3D_VIEWPORT_CLIP_MODE 0x02b4 /* rectangles 1-7 follow rectangle 0 up to 0x2fc */
#define NV_C3D_VIEWPORT_CLIP_LAST 0x02fc
#define NV_RT_FMT_X8R8G8B8_D3D   4 /* Detonator renders into 4, Mesa into 5 */
#define NV_RT_FMT_X8R8G8B8_GL    5
#define NV_VTXFMT_HOMOGENEOUS    0x01000000 /* VTXBUF_FMT bit 24: four fields are x y z w */
#define NV_A1R5G5B5_ALPHA        0x8000
#define NV_RB_STATS_EVERY        1024 /* submits between render-batch stat lines */
#define NV_RB_VERIFY_LOG_EVERY   1024 /* verified flushes between summary lines */
#define NV_RB_PEND_SLOTS         64   /* reaped-pixel slots, indexed by draw number modulo this */
#define NV_RB_WAKE_MS            10   /* gpu_behind wait slice */
#define NV_RB_DONE_WAIT_MS       1000 /* batch wait slice */
#define NV_RB_STUCK_SLICES       10   /* slices before a stuck batch is reported, 10 s */
#define NV_RB_GEOCHECK_LOG_MAX   48
#define NV_RB_CAPST_FIRST        16
#define NV_RB_CAPREC_FIRST       64
#define NV_RB_CAPCMD_FIRST       256
#define NV_DRAW_REC_PRIM_SHIFT   24 /* draw record: primitive 31:24, triangles 23:0 */
#define NV_DRAW_REC_TRIS_MASK    0xffffff
#define NV_BATCH_FIRST_MASK      0xffffff /* BATCH: first index 23:0, count - 1 in 31:24 */
#define NV_BATCH_COUNT_SHIFT     24
#define NV_VGA_BIOS_BASE         0xc0000 /* legacy option ROM segment */
/* nv15_mthd_note key for 3D state checks: not a class, a bucket of its own */
#define NV_NOTE_CLS_C3D_STATE 0x3d0

/* Celsius method ranges from Mesa nv10_3d.xml.h, generated by geforce2_agp/puppet/gen_c3d_methods.py. */
#define NV_C3D_KNOWN_MAP_END 0x2000 /* method offsets a pushbuffer header can name: 11 bits of words */
static const uint16_t nv15_c3d_known[][2] = {
    { 0x0000, 0x0004 }, { 0x0100, 0x0104 }, { 0x0120, 0x0128 }, { 0x0180, 0x018c }, { 0x0194, 0x0198 },
    { 0x0200, 0x0234 }, { 0x0240, 0x0254 }, { 0x0260, 0x02a8 }, { 0x02b4, 0x02b4 }, { 0x02c0, 0x03f4 },
    { 0x0400, 0x04ac }, { 0x04c0, 0x04ec }, { 0x0500, 0x05bc }, { 0x0600, 0x0688 }, { 0x06a0, 0x06b4 },
    { 0x06c4, 0x06cc }, { 0x06e8, 0x0714 }, { 0x0800, 0x0820 }, { 0x0828, 0x0870 }, { 0x0880, 0x08a0 },
    { 0x08a8, 0x08f0 }, { 0x0900, 0x0920 }, { 0x0928, 0x0970 }, { 0x0980, 0x09a0 }, { 0x09a8, 0x09f0 },
    { 0x0a00, 0x0a20 }, { 0x0a28, 0x0a70 }, { 0x0a80, 0x0aa0 }, { 0x0aa8, 0x0af0 }, { 0x0b00, 0x0b20 },
    { 0x0b28, 0x0b70 }, { 0x0b80, 0x0ba0 }, { 0x0ba8, 0x0bf0 }, { 0x0c00, 0x0c08 }, { 0x0c18, 0x0c24 },
    { 0x0c30, 0x0c38 }, { 0x0c50, 0x0c6c }, { 0x0c80, 0x0c98 }, { 0x0ca0, 0x0cc0 }, { 0x0cc8, 0x0ce4 },
    { 0x0cec, 0x0cf0 }, { 0x0d00, 0x0d3c }, { 0x0dfc, 0x1ffc },
};

#define C3D(g, mthd) ((g)->m[(mthd) >> 2])

/* Method dword as float. */
static float
nv15_f(uint32_t v)
{
    float f;

    memcpy(&f, &v, 4);
    return f;
}

/* Float 0..1 -> byte, rounded. */
static uint8_t
nv15_unorm8(float f)
{
    if (!(f > 0.0f))
        return 0;
    if (f >= 1.0f)
        return 255;
    return (uint8_t) (f * 255.0f + 0.5f);
}

/* Method lies in a Celsius range above. */
static int
nv15_c3d_is_known(uint32_t mthd)
{
    /* one bit a method word below NV_C3D_KNOWN_MAP_END, filled from the table on first use */
    static uint8_t map[NV_C3D_KNOWN_MAP_END >> 5];
    static int     filled;

    if (!filled) {
        for (unsigned i = 0; i < sizeof(nv15_c3d_known) / sizeof(nv15_c3d_known[0]); i++)
            for (uint32_t m = nv15_c3d_known[i][0] & ~3u; m <= nv15_c3d_known[i][1] && m < NV_C3D_KNOWN_MAP_END; m += 4)
                map[m >> 5] |= 1u << ((m >> 2) & 7);
        filled = 1;
    }
    if (mthd < NV_C3D_KNOWN_MAP_END)
        return (map[mthd >> 5] >> ((mthd >> 2) & 7)) & 1;
    for (unsigned i = 0; i < sizeof(nv15_c3d_known) / sizeof(nv15_c3d_known[0]); i++)
        if (mthd >= nv15_c3d_known[i][0] && mthd <= nv15_c3d_known[i][1])
            return 1;
    return 0;
}

/* DEPTH_FUNC / ALPHA_FUNC_FUNC: 0x200 + GL_NEVER-relative index. */
static int
nv15_c3d_cmp(uint32_t func, uint32_t a, uint32_t b)
{
    switch (func & NV_CMP_MASK) {
        case NV_CMP_NEVER: return 0;
        case NV_CMP_LESS: return a < b;
        case NV_CMP_EQUAL: return a == b;
        case NV_CMP_LEQUAL: return a <= b;
        case NV_CMP_GREATER: return a > b;
        case NV_CMP_NOTEQUAL: return a != b;
        case NV_CMP_GEQUAL: return a >= b;
        default: return 1;
    }
}

/* ---- register combiners, GL NV_register_combiners: 255 = 1.0, signed -255..255 ---- */

static int
nv15_rc_mul(int a, int b)
{
    int p = a * b;

    return (p >= 0) ? (p + 127) / NV_RC_ONE : -((-p + 127) / NV_RC_ONE);
}

/* Clamp to lo..255. */
static int
nv15_rc_clamp(int v, int lo)
{
    return (v < lo) ? lo : (v > NV_RC_ONE) ? NV_RC_ONE : v;
}

/* Combiner input mapping 0-7, GL_UNSIGNED_IDENTITY_NV etc. */
static int
nv15_rc_map(int v, int map)
{
    int u = nv15_rc_clamp(v, 0);

    switch (map & NV_RC_MAP_MASK) {
        case NV_RC_MAP_UNSIGNED_IDENTITY: return u;
        case NV_RC_MAP_UNSIGNED_INVERT: return NV_RC_ONE - u;
        case NV_RC_MAP_EXPAND_NORMAL: return 2 * u - NV_RC_ONE;
        case NV_RC_MAP_EXPAND_NEGATE: return NV_RC_ONE - 2 * u;
        case NV_RC_MAP_HALF_BIAS_NORMAL: return u - NV_RC_HALF;
        case NV_RC_MAP_HALF_BIAS_NEGATE: return NV_RC_HALF - u;
        case NV_RC_MAP_SIGNED_IDENTITY: return v;
        default: return -v; /* signed negate */
    }
}

/* Register file of one fragment: 0 zero, 1/2 RC_COLOR 0/1, 3 fog, 4 primary, 5 secondary, 8-11 textures,
   12/13 spare 0/1, each r g b a. */
typedef struct nv_rc_t {
    int r[NV_RC_REGS][4];
} nv_rc_t;

/* Combiner variable: input 3:0, alpha usage 4, mapping 7:5. NOTES: combiners */
static void
nv15_rc_var(const nv_rc_t *rc, uint8_t sel, int rgb, int sum_clamp, int out[3])
{
    int in = sel & NV_RC_VAR_REG_MASK, alpha = (sel >> NV_RC_VAR_ALPHA_BIT) & 1, map = sel >> NV_RC_VAR_MAP_SHIFT;
    int src[4];

    if (in == NV_RC_REG_SPARE0_PLUS_SECONDARY) {
        for (int i = 0; i < 4; i++) {
            src[i] = rc->r[NV_RC_REG_SPARE0][i] + rc->r[NV_RC_REG_SECONDARY][i];
            if (sum_clamp)
                src[i] = nv15_rc_clamp(src[i], 0);
        }
    } else
        memcpy(src, rc->r[in], sizeof(src));
    for (int i = 0; i < 3; i++) {
        int c = rgb ? (alpha ? src[3] : src[i]) : (alpha ? src[3] : src[2]);
        out[i] = nv15_rc_map(c, map);
    }
}

/* Combiner output: bias, scale, clamp. */
static int
nv15_rc_out(int v, uint32_t out)
{
    if (out & NV_RC_OUT_BIAS)
        v -= NV_RC_HALF;
    switch ((out >> NV_RC_OUT_SCALE_SHIFT) & NV_RC_OUT_SCALE_MASK) {
        case NV_RC_SCALE_X2: v *= 2; break;
        case NV_RC_SCALE_X4: v *= 4; break;
        case NV_RC_SCALE_HALF: v /= 2; break;
        default: break;
    }
    return (v < -NV_RC_ONE) ? -NV_RC_ONE : (v > NV_RC_ONE) ? NV_RC_ONE : v;
}

/* General combiner stage, RGB or alpha. Inputs read before outputs written; reg 0 = discard. */
static void
nv15_rc_general(nv_rc_t *rc, uint32_t in, uint32_t out, int rgb)
{
    int v[4][3], ab[3], cd[3], sum[3], n = rgb ? 3 : 1;
    int abo = (out >> NV_RC_OUT_AB_SHIFT) & NV_RC_OUT_REG_MASK, cdo = (out >> NV_RC_OUT_CD_SHIFT) & NV_RC_OUT_REG_MASK,
        sumo = (out >> NV_RC_OUT_SUM_SHIFT) & NV_RC_OUT_REG_MASK;

    for (int k = 0; k < 4; k++)
        nv15_rc_var(rc, (in >> (NV_RC_FINAL_A_SHIFT - 8 * k)) & 0xff, rgb, 0, v[k]);
    for (int i = 0; i < n; i++) {
        ab[i] = nv15_rc_mul(v[0][i], v[1][i]);
        cd[i] = nv15_rc_mul(v[2][i], v[3][i]);
    }
    if (rgb && (out & NV_RC_OUT_AB_DOT))
        ab[0] = ab[1] = ab[2] = ab[0] + ab[1] + ab[2];
    if (rgb && (out & NV_RC_OUT_CD_DOT))
        cd[0] = cd[1] = cd[2] = cd[0] + cd[1] + cd[2];
    for (int i = 0; i < n; i++) {
        if (out & NV_RC_OUT_MUX)
            sum[i] = (rc->r[NV_RC_REG_SPARE0][3] >= NV_RC_HALF) ? cd[i] : ab[i];
        else
            sum[i] = ab[i] + cd[i];
        ab[i]  = nv15_rc_out(ab[i], out);
        cd[i]  = nv15_rc_out(cd[i], out);
        sum[i] = nv15_rc_out(sum[i], out);
    }
    for (int i = 0; i < n; i++) {
        int c = rgb ? i : 3;
        if (abo)
            rc->r[abo][c] = ab[i];
        if (cdo)
            rc->r[cdo][c] = cd[i];
        if (sumo)
            rc->r[sumo][c] = sum[i];
    }
}

/* Register combiners: colours and unit 0/1 texels in, fragment rgba8 out. */
static void
nv15_3d_combine(nv_3d_t *g, const uint8_t *col, const uint8_t *col2, const uint8_t tex[2][4], uint8_t fog,
                uint8_t *res)
{
    nv_rc_t  rc;
    uint32_t f0 = C3D(g, NV_C3D_RC_FINAL0), f1 = C3D(g, NV_C3D_RC_FINAL1);
    int      a[3], b[3], c[3], d[3], e[3], f[3], gg[3];

    memset(&rc, 0, sizeof(rc));
    for (int k = 0; k < 2; k++) {
        uint32_t kc = C3D(g, NV_C3D_RC_COLOR(k));
        rc.r[NV_RC_REG_COLOR0 + k][0] = (kc >> NV_PX_R8_SHIFT) & 0xff;
        rc.r[NV_RC_REG_COLOR0 + k][1] = (kc >> NV_PX_G8_SHIFT) & 0xff;
        rc.r[NV_RC_REG_COLOR0 + k][2] = kc & 0xff;
        rc.r[NV_RC_REG_COLOR0 + k][3] = kc >> NV_PX_A8_SHIFT;
    }
    {
        uint32_t fc = C3D(g, NV_C3D_FOG_COLOR);
        rc.r[NV_RC_REG_FOG][0] = fc & 0xff;
        rc.r[NV_RC_REG_FOG][1] = (fc >> NV_FOGCOL_G_SHIFT) & 0xff;
        rc.r[NV_RC_REG_FOG][2] = (fc >> NV_FOGCOL_B_SHIFT) & 0xff;
        rc.r[NV_RC_REG_FOG][3] = fog;
    }
    for (int i = 0; i < 4; i++) {
        rc.r[NV_RC_REG_PRIMARY][i]   = col[i];
        rc.r[NV_RC_REG_SECONDARY][i] = col2[i];
        rc.r[NV_RC_REG_TEX0][i]      = tex[0][i];
        rc.r[NV_RC_REG_TEX1][i]      = tex[1][i];
    }
    for (int k = 0; k < 2; k++) {
        uint32_t ia = C3D(g, NV_C3D_RC_WORD(k)), ic = C3D(g, NV_C3D_RC_IN_RGB(k));
        uint32_t oa = C3D(g, NV_C3D_RC_OUT_ALPHA(k)), oc = C3D(g, NV_C3D_RC_OUT_RGB(k));
        nv_rc_t  ra = rc; /* alpha portion reads registers as the stage found them */

        nv15_rc_general(&rc, ic, oc, 1);
        nv15_rc_general(&ra, ia, oa, 0);
        for (int r = 0; r < NV_RC_REGS; r++)
            rc.r[r][3] = ra.r[r][3];
    }
    /* E * F first: input 15 of A-D */
    nv15_rc_var(&rc, f1 >> NV_RC_FINAL_A_SHIFT, 1, f1 & NV_RC_FINAL_CLAMP_SUM, e);
    nv15_rc_var(&rc, (f1 >> NV_RC_FINAL_B_SHIFT) & 0xff, 1, f1 & NV_RC_FINAL_CLAMP_SUM, f);
    for (int i = 0; i < 3; i++)
        rc.r[NV_RC_REG_EF_PRODUCT][i] = nv15_rc_mul(e[i], f[i]);
    nv15_rc_var(&rc, f0 >> NV_RC_FINAL_A_SHIFT, 1, f1 & NV_RC_FINAL_CLAMP_SUM, a);
    nv15_rc_var(&rc, (f0 >> NV_RC_FINAL_B_SHIFT) & 0xff, 1, f1 & NV_RC_FINAL_CLAMP_SUM, b);
    nv15_rc_var(&rc, (f0 >> NV_RC_FINAL_C_SHIFT) & 0xff, 1, f1 & NV_RC_FINAL_CLAMP_SUM, c);
    nv15_rc_var(&rc, (f0 >> NV_RC_FINAL_D_SHIFT) & 0xff, 1, f1 & NV_RC_FINAL_CLAMP_SUM, d);
    nv15_rc_var(&rc, (f1 >> NV_RC_FINAL_C_SHIFT) & 0xff, 0, f1 & NV_RC_FINAL_CLAMP_SUM, gg);
    for (int i = 0; i < 3; i++)
        res[i] = nv15_rc_clamp(nv15_rc_mul(a[i], b[i]) + nv15_rc_mul(NV_RC_ONE - a[i], c[i]) + d[i], 0);
    res[3] = nv15_rc_clamp(gg[0], 0);
}

/* ---- fragment ops: alpha test, depth, blend, colour mask, write ---- */

static int
nv15_blend_factor_known(uint32_t fn)
{
    return fn <= NV_GL_ONE || (fn >= NV_GL_SRC_COLOR && fn <= NV_GL_SRC_ALPHA_SATURATE)
           || (fn >= NV_GL_CONSTANT_COLOR && fn <= NV_GL_ONE_MINUS_CONSTANT_ALPHA);
}

/* Blend factor fn for channel i, glBlendFunc / D3DRS_SRCBLEND codes. */
static uint32_t
nv15_blend_factor(uint32_t fn, int i, const uint8_t *s, const uint8_t *d, uint32_t kc)
{
    uint8_t k[4] = { (kc >> NV_PX_R8_SHIFT) & 0xff, (kc >> NV_PX_G8_SHIFT) & 0xff, kc & 0xff, kc >> NV_PX_A8_SHIFT };

    switch (fn) {
        case NV_GL_ZERO: return 0;
        case NV_GL_ONE: return 255;
        case NV_GL_SRC_COLOR: return s[i];
        case NV_GL_ONE_MINUS_SRC_COLOR: return 255 - s[i];
        case NV_GL_SRC_ALPHA: return s[3];
        case NV_GL_ONE_MINUS_SRC_ALPHA: return 255 - s[3];
        case NV_GL_DST_ALPHA: return d[3];
        case NV_GL_ONE_MINUS_DST_ALPHA: return 255 - d[3];
        case NV_GL_DST_COLOR: return d[i];
        case NV_GL_ONE_MINUS_DST_COLOR: return 255 - d[i];
        case NV_GL_SRC_ALPHA_SATURATE: return (i == 3) ? 255 : ((s[3] < 255 - d[3]) ? s[3] : 255 - d[3]);
        case NV_GL_CONSTANT_COLOR: return k[i];
        case NV_GL_ONE_MINUS_CONSTANT_COLOR: return 255 - k[i];
        case NV_GL_CONSTANT_ALPHA: return k[3];
        case NV_GL_ONE_MINUS_CONSTANT_ALPHA: return 255 - k[3];
        default: return 255;
    }
}

/* Blend: BLEND_FUNC_SRC/DST 344/348, BLEND_COLOR 34C, BLEND_EQUATION 350. */
static void
nv15_3d_blend(nv_3d_t *g, uint8_t *s, const uint8_t *d)
{
    uint32_t sf = C3D(g, NV_C3D_BLEND_FUNC_SRC), df = C3D(g, NV_C3D_BLEND_FUNC_DST), kc = C3D(g, NV_C3D_BLEND_COLOR), eq = C3D(g, NV_C3D_BLEND_EQUATION);
    uint8_t  r[4];

    for (int i = 0; i < 4; i++) {
        int a = nv15_rc_mul(s[i], nv15_blend_factor(sf, i, s, d, kc));
        int b = nv15_rc_mul(d[i], nv15_blend_factor(df, i, s, d, kc));
        int v;
        switch (eq) {
            case NV_GL_MIN: v = (s[i] < d[i]) ? s[i] : d[i]; break;
            case NV_GL_MAX: v = (s[i] > d[i]) ? s[i] : d[i]; break;
            case NV_GL_FUNC_SUBTRACT: v = a - b; break;
            case NV_GL_FUNC_REVERSE_SUBTRACT: v = b - a; break;
            default: v = a + b; break;
        }
        r[i] = nv15_rc_clamp(v, 0);
    }
    memcpy(s, r, 4);
}

/* Colour surface bytes per pixel: fmt 3 R5G6B5 = 2, 9 = 1, else 4. */
static int
nv15_3d_cbpp(uint32_t fmt)
{
    switch (fmt & NV_RT_FMT_MASK) {
        case NV_RT_FMT_R5G6B5: return 2;
        case NV_RT_FMT_B8: return 1;
        default: return 4;
    }
}

/* Colour surface pixel <-> rgba8. */
static void
nv15_3d_unpack(uint32_t fmt, uint32_t p, uint8_t *c)
{
    switch (fmt & NV_RT_FMT_MASK) {
        case NV_RT_FMT_R5G6B5:
            c[0] = ((p >> NV_PX565_R_SHIFT) << 3) | ((p >> 13) & 7);
            c[1] = (((p >> NV_PX565_G_SHIFT) & 63) << 2) | ((p >> 9) & 3);
            c[2] = ((p & 31) << 3) | ((p >> 2) & 7);
            c[3] = 255;
            break;
        case NV_RT_FMT_B8:
            c[0] = c[1] = c[2] = p & 0xff;
            c[3] = 255;
            break;
        default:
            c[0] = (p >> NV_PX_R8_SHIFT) & 0xff;
            c[1] = (p >> NV_PX_G8_SHIFT) & 0xff;
            c[2] = p & 0xff;
            c[3] = ((fmt & NV_RT_FMT_MASK) == NV_RT_FMT_A8R8G8B8) ? (p >> NV_PX_A8_SHIFT) : 255;
            break;
    }
}

static uint32_t
nv15_3d_pack(uint32_t fmt, const uint8_t *c)
{
    switch (fmt & NV_RT_FMT_MASK) {
        case NV_RT_FMT_R5G6B5: return ((c[0] >> 3) << NV_PX565_R_SHIFT) | ((c[1] >> 2) << NV_PX565_G_SHIFT) | (c[2] >> 3);
        case NV_RT_FMT_B8: return c[2];
        case NV_RT_FMT_A8R8G8B8: return ((uint32_t) c[3] << NV_PX_A8_SHIFT) | (c[0] << NV_PX_R8_SHIFT) | (c[1] << NV_PX_G8_SHIFT) | c[2];
        default: return (c[0] << NV_PX_R8_SHIFT) | (c[1] << NV_PX_G8_SHIFT) | c[2];
    }
}

/* The render target, linear or swizzled by RT_FORMAT 11:8. NOTES: render target layout */
typedef struct nv_rt_t {
    int64_t  cbase, zbase;
    uint32_t fmt, cpitch, zpitch;
    int      cbpp, zbpp;
    int      swz, lw, lh;
} nv_rt_t;

static uint32_t nv15_tex_swizzle(uint32_t x, uint32_t y, int lw, int lh);

/* VRAM address of pixel x, y of the colour or, with z set, the depth surface of rt. */
static uint32_t
nv15_rt_addr(const nv_rt_t *rt, int z, int x, int y)
{
    uint32_t base = (uint32_t) (z ? rt->zbase : rt->cbase);
    int      bpp  = z ? rt->zbpp : rt->cbpp;

    if (rt->swz)
        return base + nv15_tex_swizzle((uint32_t) x, (uint32_t) y, rt->lw, rt->lh) * (uint32_t) bpp;
    return base + (uint32_t) y * (z ? rt->zpitch : rt->cpitch) + (uint32_t) (x * bpp);
}

/* Fragment ops at x, y: alpha test, depth test/write, blend, colour mask, write. */
static void
nv15_3d_fragment(nv15_t *nv, nv_3d_t *g, const nv_rt_t *rt, int x, int y, const uint8_t *col, const uint8_t *col2,
                 const uint8_t tex[2][4], uint8_t fog, uint32_t z)
{
    uint8_t  c[4], d[4];
    uint32_t ca, mask, old, p;

    if (rt->swz && (x >= (1 << rt->lw) || y >= (1 << rt->lh)))
        return;
    ca = nv15_rt_addr(rt, 0, x, y);
    nv15_3d_combine(g, col, col2, tex, fog, c);
    if (C3D(g, NV_C3D_ALPHA_FUNC_ENABLE) && !nv15_c3d_cmp(C3D(g, NV_C3D_ALPHA_FUNC_FUNC), c[3], C3D(g, NV_C3D_ALPHA_FUNC_REF) & 0xff))
        return;
    if (C3D(g, NV_C3D_DEPTH_TEST_ENABLE) && rt->zbase >= 0) {
        uint32_t za = nv15_rt_addr(rt, 1, x, y);
        uint32_t zw = nv15_px_rd(nv, za, rt->zbpp);
        uint32_t zs = (rt->zbpp == 2) ? zw : (zw >> NV_Z24_SHIFT);

        if (!nv15_c3d_cmp(C3D(g, NV_C3D_DEPTH_FUNC), z, zs))
            return;
        if (C3D(g, NV_C3D_DEPTH_WRITE_ENABLE))
            nv15_px_wr(nv, za, rt->zbpp, (rt->zbpp == 2) ? z : ((z << NV_Z24_SHIFT) | (zw & NV_Z24_STENCIL_MASK)));
    }
    old = nv15_px_rd(nv, ca, rt->cbpp);
    nv15_3d_unpack(rt->fmt, old, d);
    if (C3D(g, NV_C3D_BLEND_FUNC_ENABLE))
        nv15_3d_blend(g, c, d);
    mask = C3D(g, NV_C3D_COLOR_MASK);
    for (int i = 0; i < 4; i++)
        if (!((mask >> NV_COLOR_MASK_BIT(i)) & 1))
            c[i] = d[i];
    p = nv15_3d_pack(rt->fmt, c);
    nv15_px_wr(nv, ca, rt->cbpp, p);
    g->pixels++;
}

/* ---- textures ---- */

/* Texture unit as drawn. w h = level 0; lw lh = log2 for swizzled; min/mag = TEX_FILTER; lofs = level offsets;
   pal = INDEX8 palette address. NOTES: textures */
typedef struct nv_tex_t {
    int      on, rect, fmt, bpp, lw, lh, w, h, wrap_s, wrap_t, min, mag, lod, maxlev, minlod, bias;
    int      dxt; /* bytes per 4x4 block of a DXT format, else 0 */
    uint32_t pitch, base, pal, lofs[12];
} nv_tex_t;

/* TEX_FORMAT 11:7 bytes per texel; 0 for INDEX8 and DXT. */
static int
nv15_tex_bpp(int fmt)
{
    switch (fmt) {
        case NV_TEX_L8:
        case NV_TEX_I8:
        case NV_TEX_INDEX8:
        case NV_TEX_I8_RECT:
            return 1;
        case NV_TEX_A1R5G5B5:
        case NV_TEX_A4R4G4B4:
        case NV_TEX_R5G6B5:
        case NV_TEX_A1R5G5B5_RECT:
        case NV_TEX_R5G6B5_RECT:
            return 2;
        case NV_TEX_A8R8G8B8:
        case NV_TEX_X8R8G8B8:
        case NV_TEX_A8R8G8B8_RECT:
            return 4;
        default:
            return 0;
    }
}

/* Texture unit t from TEX_FORMAT/OFFSET/ENABLE/FILTER/NPOT_*. Returns 0 with method and reason if unmodelled.
   NOTES: textures */
static int
nv15_3d_tex_state(nv15_t *nv, nv_3d_t *g, int t, nv_tex_t *o, uint32_t *m, const char **why)
{
    uint32_t en = C3D(g, NV_C3D_TEX_ENABLE(t)), f = C3D(g, NV_C3D_TEX_FORMAT(t)), flt = C3D(g, NV_C3D_TEX_FILTER(t));
    uint32_t dma = (f & NV_TEXFMT_DMA1_BIT) ? g->dma_tex[1] : g->dma_tex[0], off = C3D(g, NV_C3D_TEX_OFFSET(t)), size;
    int64_t  b0, b1;

    memset(o, 0, sizeof(*o));
    if (!(en & NV_TEX_ENABLE_ON))
        return 1;
    o->fmt    = (f >> NV_TEXFMT_FORMAT_SHIFT) & NV_TEXFMT_FORMAT_MASK;
    o->bpp    = nv15_tex_bpp(o->fmt);
    o->dxt    = (o->fmt == NV_TEX_DXT1) ? NV_TEX_DXT1_BLOCK_BYTES
                : (o->fmt == NV_TEX_DXT3 || o->fmt == NV_TEX_DXT5) ? NV_TEX_DXT35_BLOCK_BYTES : 0;
    o->rect   = (o->fmt >= NV_TEX_RECT_FIRST);
    o->wrap_s = (f >> NV_TEXFMT_WRAP_S_SHIFT) & NV_TEXFMT_DIM_MASK;
    o->wrap_t = f >> NV_TEXFMT_WRAP_T_SHIFT;
    o->min    = (flt >> NV_FILTER_MIN_SHIFT) & NV_TEXFMT_DIM_MASK;
    o->mag    = flt >> NV_FILTER_MAG_SHIFT;
    o->bias   = (int32_t) (flt << NV_FILTER_BIAS_SHIFT_UP) >> NV_FILTER_BIAS_SHIFT_DOWN;
    *m        = NV_C3D_TEX_FORMAT(t);
    if (!o->bpp && !o->dxt) {
        *why = "texture format not modelled";
        return 0;
    }
    if (o->fmt == NV_TEX_INDEX8) {
        uint32_t pw = C3D(g, NV_C3D_TEX_PALETTE(t));
        int64_t  p0 = nv15_2d_base(nv, (pw & NV_TEX_PALETTE_DMA1) ? g->dma_tex[1] : g->dma_tex[0], pw & NV_TEX_PALETTE_ADDR_MASK);
        int64_t  p1 = nv15_2d_base(nv, (pw & NV_TEX_PALETTE_DMA1) ? g->dma_tex[1] : g->dma_tex[0],
                                   (pw & NV_TEX_PALETTE_ADDR_MASK) + NV_TEX_PALETTE_BYTES - 1);

        if (p0 < 0 || p1 < 0) {
            *m   = NV_C3D_TEX_PALETTE(t);
            *why = "texture palette not in VRAM or past its DMA object's limit";
            return 0;
        }
        o->pal = (uint32_t) p0;
    }
    if (f & NV_TEXFMT_CUBEMAP) {
        *why = "cube map texture not modelled";
        return 0;
    }
    if ((f & NV_TEXFMT_MIPMAP) && o->rect) {
        *why = "mipmapped rectangle texture";
        return 0;
    }
    if (o->wrap_s < NV_WRAP_REPEAT || o->wrap_s > NV_WRAP_CLAMP_TO_EDGE || o->wrap_t < NV_WRAP_REPEAT
        || o->wrap_t > NV_WRAP_CLAMP_TO_EDGE) {
        *why = "texture wrap CLAMP or CLAMP_TO_BORDER not modelled";
        return 0;
    }
    if (o->mag < NV_FILTER_NEAREST || o->mag > NV_FILTER_LINEAR || o->min < NV_FILTER_NEAREST
        || o->min > NV_FILTER_LINEAR_MIPMAP_LINEAR) {
        *m   = NV_C3D_TEX_FILTER(t);
        *why = "texture filter not modelled: magnify must be NEAREST or LINEAR, minify one of the six GL filters";
        return 0;
    }
    if (en & NV_TEX_ENABLE_UNMODELLED) {
        *m   = NV_C3D_TEX_ENABLE(t);
        *why = "texture anisotropy or texture cull not modelled";
        return 0;
    }
    if (o->rect) {
        o->w     = C3D(g, NV_C3D_TEX_NPOT_SIZE(t)) >> 16;
        o->h     = C3D(g, NV_C3D_TEX_NPOT_SIZE(t)) & 0xffff;
        o->pitch = C3D(g, NV_C3D_TEX_NPOT_PITCH(t)) >> 16;
        if (!o->w || !o->h || o->pitch < (uint32_t) (o->w * o->bpp)) {
            *m   = NV_C3D_TEX_NPOT_SIZE(t);
            *why = "rectangle texture with a zero size or a pitch below its width";
            return 0;
        }
        size = (o->h - 1) * o->pitch + o->w * o->bpp;
    } else {
        uint32_t at = 0;

        o->lw = (f >> NV_TEXFMT_LW_SHIFT) & NV_TEXFMT_DIM_MASK;
        o->lh = (f >> NV_TEXFMT_LH_SHIFT) & NV_TEXFMT_DIM_MASK;
        if (o->lw > NV_TEX_MAX_LOG2 || o->lh > NV_TEX_MAX_LOG2) {
            *why = "texture larger than 2048 texels";
            return 0;
        }
        o->w = 1 << o->lw;
        o->h = 1 << o->lh;
        if (f & NV_TEXFMT_MIPMAP) {
            int top = (o->lw > o->lh) ? o->lw : o->lh;

            o->maxlev = (int) ((en >> NV_TEX_ENABLE_MAXLOD_SHIFT) & NV_TEX_LOD_MASK);
            o->maxlev = (o->maxlev < top) ? o->maxlev : top;
            o->minlod = (int) ((en >> NV_TEX_ENABLE_MINLOD_SHIFT) & NV_TEX_LOD_MASK);
        }
        for (int d = 0; d <= o->maxlev; d++) {
            uint32_t lw = o->w >> ((d < o->lw) ? d : o->lw), lh = o->h >> ((d < o->lh) ? d : o->lh);
            uint32_t ls = o->dxt ? ((lw + 3) / 4) * ((lh + 3) / 4) * o->dxt : lw * lh * o->bpp;

            if (ls > NV_TEX_LEVEL_ALIGN_ABOVE)
                at = (at + NV_TEX_LEVEL_ALIGN - 1) & ~(NV_TEX_LEVEL_ALIGN - 1u);
            o->lofs[d] = at;
            at += ls;
        }
        size = at;
    }
    o->lod = (o->min != o->mag) || o->bias;
    b0 = nv15_2d_base(nv, dma, off);
    b1 = nv15_2d_base(nv, dma, off + size - 1);
    if (b0 < 0 || b1 < 0) {
        *m   = NV_C3D_TEX_OFFSET(t);
        *why = "texture not in VRAM or past its DMA object's limit";
        return 0;
    }
    o->base = (uint32_t) b0;
    o->on   = 1;
    return 1;
}

/* Low 16 bits of v to even bit positions. */
static uint32_t
nv15_bit_spread(uint32_t v)
{
    v &= 0xffff;
    v = (v | (v << 8)) & 0x00ff00ffu;
    v = (v | (v << 4)) & 0x0f0f0f0fu;
    v = (v | (v << 2)) & 0x33333333u;
    return (v | (v << 1)) & 0x55555555u;
}

/* Swizzled texel index of x, y in 2^lw x 2^lh: low bits interleaved, x first; larger dimension's bits above. */
static uint32_t
nv15_tex_swizzle(uint32_t x, uint32_t y, int lw, int lh)
{
    int m = (lw < lh) ? lw : lh;

    x &= (1u << lw) - 1;
    y &= (1u << lh) - 1;
    return nv15_bit_spread(x & ((1u << m) - 1)) | (nv15_bit_spread(y & ((1u << m) - 1)) << 1)
         | ((x >> m) << (2 * m)) | ((y >> m) << (2 * m));
}

/* Wrap texel i in n: 1 repeat, 2 mirrored repeat, else clamp to edge. */
static int
nv15_tex_wrap(int i, int n, int mode)
{
    switch (mode) {
        case NV_WRAP_REPEAT:
            i %= n;
            return (i < 0) ? i + n : i;
        case NV_WRAP_MIRRORED_REPEAT:
            i %= 2 * n;
            i = (i < 0) ? i + 2 * n : i;
            return (i >= n) ? 2 * n - 1 - i : i;
        default: /* clamp to edge */
            return (i < 0) ? 0 : (i >= n) ? n - 1 : i;
    }
}

/* nv15_tex_wrap for n = 2^l. */
static int
nv15_tex_wrap2(int i, int l, int mode)
{
    int n = 1 << l;

    switch (mode) {
        case NV_WRAP_REPEAT:
            return i & (n - 1);
        case NV_WRAP_MIRRORED_REPEAT:
            i &= 2 * n - 1;
            return (i >= n) ? 2 * n - 1 - i : i;
        default:
            return (i < 0) ? 0 : (i >= n) ? n - 1 : i;
    }
}

/* DXT colour c from R5G6B5 endpoints: 4-colour, or DXT1 3-colour + transparent. NOTES: DXT */
static void
nv15_dxt_color(uint32_t e, int k, int three, uint8_t *c)
{
    uint8_t p[2][3];

    for (int n = 0; n < 2; n++) {
        uint32_t v = (e >> (16 * n)) & 0xffff;
        p[n][0]    = (uint8_t) (((v >> NV_PX565_R_SHIFT) << 3) | ((v >> 13) & 7));
        p[n][1]    = (uint8_t) ((((v >> NV_PX565_G_SHIFT) & 63) << 2) | ((v >> 9) & 3));
        p[n][2]    = (uint8_t) (((v & 31) << 3) | ((v >> 2) & 7));
    }
    c[3] = 255;
    for (int i = 0; i < 3; i++) {
        if (k < 2)
            c[i] = p[k][i];
        else if (three)
            c[i] = (k == 2) ? (uint8_t) ((p[0][i] + p[1][i]) / 2) : 0;
        else
            c[i] = (uint8_t) ((k == 2) ? (2 * p[0][i] + p[1][i]) / 3 : (p[0][i] + 2 * p[1][i]) / 3);
    }
    if (three && k == 3)
        c[3] = 0;
}

/* DXT texel i, j at a, bw blocks wide: DXT1/3/5. NOTES: DXT */
static uint8_t
nv15_dxt5_alpha(uint64_t q, int t)
{
    int a0 = q & 0xff, a1 = (q >> 8) & 0xff, k = (int) ((q >> (16 + 3 * t)) & 7);

    if (k < 2)
        return (uint8_t) (k ? a1 : a0);
    if (a0 > a1)
        return (uint8_t) (((8 - k) * a0 + (k - 1) * a1) / 7);
    if (k < 6)
        return (uint8_t) (((6 - k) * a0 + (k - 1) * a1) / 5);
    return (k == 6) ? 0 : 255;
}

/* All 16 texels of the DXT block at b, t = x + 4 y. */
static void
nv15_dxt_block(nv15_t *nv, const nv_tex_t *tx, uint32_t b, uint8_t c[16][4])
{
    uint32_t cb = b + tx->dxt - NV_DXT_COLOR_BLOCK_BYTES, e = nv15_px_rd(nv, cb, 4), ix = nv15_px_rd(nv, cb + 4, 4);
    int      three = (tx->fmt == NV_TEX_DXT1) && (e & 0xffff) <= (e >> 16);
    uint8_t  pal[4][4];

    for (int k = 0; k < 4; k++)
        nv15_dxt_color(e, k, three, pal[k]);
    for (int t = 0; t < 16; t++)
        memcpy(c[t], pal[(ix >> (2 * t)) & 3], 4);
    if (tx->fmt == NV_TEX_DXT3) {
        uint32_t w[2] = { nv15_px_rd(nv, b, 4), nv15_px_rd(nv, b + 4, 4) };

        for (int t = 0; t < 16; t++)
            c[t][3] = (uint8_t) (((w[t >> 3] >> (4 * (t & 7))) & 15) * 17);
    } else if (tx->fmt == NV_TEX_DXT5) {
        uint64_t q = nv15_px_rd(nv, b, 4) | ((uint64_t) nv15_px_rd(nv, b + 4, 4) << 32);

        for (int t = 0; t < 16; t++)
            c[t][3] = nv15_dxt5_alpha(q, t);
    }
}

/* NV_OPT_DXT_CACHE: per-worker DXT block cache for the batch drawn; nv15_dxt_gen 0 off a worker. */
typedef struct {
    uint64_t gen;
    uint32_t b;
    uint32_t fmt;
    uint8_t  c[16][4];
} nv_dxt_blk_t;
static _Thread_local uint64_t     nv15_dxt_gen;
static _Thread_local nv_dxt_blk_t nv15_dxt_cache[NV_DXT_CACHE_SLOTS];

/* DXT texel through the NV_OPT_DXT_CACHE per-worker block cache. */
static void
nv15_tex_dxt(nv15_t *nv, const nv_tex_t *tx, uint32_t a, int bw, int i, int j, uint8_t *c)
{
    uint32_t b = a + (uint32_t) ((j >> 2) * bw + (i >> 2)) * tx->dxt, t = (i & 3) + 4 * (j & 3);
    uint32_t cb, e, ix;
    int      three;

    if ((nv15_opt & NV_OPT_DXT_CACHE) && nv15_dxt_gen) {
        nv_dxt_blk_t *k = &nv15_dxt_cache[((b >> 3) ^ (b >> 11)) & (NV_DXT_CACHE_SLOTS - 1)];

        if (k->gen != nv15_dxt_gen || k->b != b || k->fmt != tx->fmt) {
            nv15_dxt_block(nv, tx, b, k->c);
            k->gen = nv15_dxt_gen;
            k->b   = b;
            k->fmt = tx->fmt;
        }
        memcpy(c, k->c[t], 4);
        return;
    }
    cb    = b + tx->dxt - NV_DXT_COLOR_BLOCK_BYTES;
    e     = nv15_px_rd(nv, cb, 4);
    ix    = nv15_px_rd(nv, cb + 4, 4);
    three = (tx->fmt == NV_TEX_DXT1) && (e & 0xffff) <= (e >> 16);
    nv15_dxt_color(e, (ix >> (2 * t)) & 3, three, c);
    if (tx->fmt == NV_TEX_DXT3) {
        uint32_t w = nv15_px_rd(nv, b + 4 * (t >> 3), 4);
        c[3]       = (uint8_t) (((w >> (4 * (t & 7))) & 15) * 17);
    } else if (tx->fmt == NV_TEX_DXT5)
        c[3] = nv15_dxt5_alpha(nv15_px_rd(nv, b, 4) | ((uint64_t) nv15_px_rd(nv, b + 4, 4) << 32), (int) t);
}


/* Non-DXT texel p -> rgba8; narrow channels bit-replicated. NOTES: textures */
static void
nv15_tex_decode(nv15_t *nv, const nv_tex_t *tx, uint32_t p, uint8_t *c)
{
    switch (tx->fmt) {
        case NV_TEX_L8:
            c[0] = c[1] = c[2] = p;
            c[3] = 255;
            break;
        case NV_TEX_I8:
        case NV_TEX_I8_RECT:
            c[0] = c[1] = c[2] = c[3] = p;
            break;
        case NV_TEX_INDEX8:
            p    = nv15_px_rd(nv, tx->pal + 4 * p, 4);
            c[0] = (p >> NV_PX_R8_SHIFT) & 0xff;
            c[1] = (p >> NV_PX_G8_SHIFT) & 0xff;
            c[2] = p & 0xff;
            c[3] = p >> NV_PX_A8_SHIFT;
            break;
        case NV_TEX_A1R5G5B5:
        case NV_TEX_A1R5G5B5_RECT:
            c[0] = (((p >> NV_PX1555_R_SHIFT) & 31) << 3) | ((p >> 12) & 7);
            c[1] = (((p >> NV_PX1555_G_SHIFT) & 31) << 3) | ((p >> 7) & 7);
            c[2] = ((p & 31) << 3) | ((p >> 2) & 7);
            c[3] = (p & NV_A1R5G5B5_ALPHA) ? 255 : 0;
            break;
        case NV_TEX_A4R4G4B4:
            c[0] = ((p >> NV_PX4444_R_SHIFT) & 15) * 17;
            c[1] = ((p >> NV_PX4444_G_SHIFT) & 15) * 17;
            c[2] = (p & 15) * 17;
            c[3] = ((p >> NV_PX4444_A_SHIFT) & 15) * 17;
            break;
        case NV_TEX_R5G6B5:
        case NV_TEX_R5G6B5_RECT:
            c[0] = ((p >> NV_PX565_R_SHIFT) << 3) | ((p >> 13) & 7);
            c[1] = (((p >> NV_PX565_G_SHIFT) & 63) << 2) | ((p >> 9) & 3);
            c[2] = ((p & 31) << 3) | ((p >> 2) & 7);
            c[3] = 255;
            break;
        default:
            c[0] = (p >> NV_PX_R8_SHIFT) & 0xff;
            c[1] = (p >> NV_PX_G8_SHIFT) & 0xff;
            c[2] = p & 0xff;
            c[3] = (tx->fmt == NV_TEX_X8R8G8B8) ? 255 : (p >> NV_PX_A8_SHIFT);
            break;
    }
}

/* Texel i, j of level d after wrap, rgba8. */
static void
nv15_tex_texel(nv15_t *nv, const nv_tex_t *tx, int d, int i, int j, uint8_t *c)
{
    int      lw = (d < tx->lw) ? tx->lw - d : 0, lh = (d < tx->lh) ? tx->lh - d : 0;
    uint32_t off;

    if (tx->dxt) {
        i = nv15_tex_wrap2(i, lw, tx->wrap_s);
        j = nv15_tex_wrap2(j, lh, tx->wrap_t);
        nv15_tex_dxt(nv, tx, tx->base + tx->lofs[d], ((1 << lw) + 3) / 4, i, j, c);
        return;
    }
    if (tx->rect) {
        i   = nv15_tex_wrap(i, tx->w, tx->wrap_s);
        j   = nv15_tex_wrap(j, tx->h, tx->wrap_t);
        off = (uint32_t) j * tx->pitch + (uint32_t) (i * tx->bpp);
    } else {
        i   = nv15_tex_wrap2(i, lw, tx->wrap_s);
        j   = nv15_tex_wrap2(j, lh, tx->wrap_t);
        off = tx->lofs[d] + nv15_tex_swizzle(i, j, lw, lh) * tx->bpp;
    }
    nv15_tex_decode(nv, tx, nv15_px_rd(nv, tx->base + off, tx->bpp), c);
}

/* 2x2 texels at i0, j0 of level d for LINEAR; each row/column swizzled once. */
static void
nv15_tex_quad(nv15_t *nv, const nv_tex_t *tx, int d, int i0, int j0, uint8_t t[4][4])
{
    int      lw = (d < tx->lw) ? tx->lw - d : 0, lh = (d < tx->lh) ? tx->lh - d : 0;
    int      i[2], j[2];
    uint32_t sx[2], sy[2];

    if (tx->rect) {
        for (int k = 0; k < 4; k++)
            nv15_tex_texel(nv, tx, d, i0 + (k & 1), j0 + (k >> 1), t[k]);
        return;
    }
    for (int k = 0; k < 2; k++) {
        i[k] = nv15_tex_wrap2(i0 + k, lw, tx->wrap_s);
        j[k] = nv15_tex_wrap2(j0 + k, lh, tx->wrap_t);
    }
    if (tx->dxt) {
        for (int k = 0; k < 4; k++)
            nv15_tex_dxt(nv, tx, tx->base + tx->lofs[d], ((1 << lw) + 3) / 4, i[k & 1], j[k >> 1], t[k]);
        return;
    }
    for (int k = 0; k < 2; k++) {
        sx[k] = nv15_tex_swizzle((uint32_t) i[k], 0, lw, lh);
        sy[k] = nv15_tex_swizzle(0, (uint32_t) j[k], lw, lh);
    }
    for (int k = 0; k < 4; k++)
        nv15_tex_decode(nv, tx, nv15_px_rd(nv, tx->base + tx->lofs[d] + (sx[k & 1] | sy[k >> 1]) * tx->bpp, tx->bpp), t[k]);
}

/* floor(v / 256). */
static int64_t
nv15_fl256(int64_t v)
{
    return (v >= 0) ? v / 256 : -((-v + 255) / 256);
}

/* floor(x) as an integer for |x| below 2^62, by truncation corrected where x is below its truncation. */
static int64_t
nv15_floor_i64(double x)
{
    int64_t t = (int64_t) x;

    return t - (x < (double) t);
}

/* u, v -> level 0 texels in 1/256, rounded. RECT is already in texels. */
static void
nv15_tex_uv(const nv_tex_t *tx, double u, double v, int64_t *U, int64_t *V)
{
    const double lim = NV_TEX_UV_LIMIT;

    if (!tx->rect) {
        u *= tx->w;
        v *= tx->h;
    }
    u  = (u < -lim) ? -lim : (u > lim) ? lim : u;
    v  = (v < -lim) ? -lim : (v > lim) ? lim : v;
    *U = nv15_floor_i64(u * NV_TEX_FRAC_ONE + 0.5);
    *V = nv15_floor_i64(v * NV_TEX_FRAC_ONE + 0.5);
}

/* LOD in 1/256 levels from coordinate steps: rho = max of 4, piecewise log2 */
static int
nv15_tex_lod(int64_t dux, int64_t dvx, int64_t duy, int64_t dvy)
{
    int64_t r = 0, a[4] = { dux, dvx, duy, dvy };
    int     k = 0;

    for (int i = 0; i < 4; i++) {
        int64_t m = (a[i] < 0) ? -a[i] : a[i];
        r         = (m > r) ? m : r;
    }
    if (!r)
        return NV_LOD_NONE;
    r = (r > NV_LOD_RHO_MAX) ? NV_LOD_RHO_MAX : r;
    while ((r >> (k + 1)) != 0)
        k++;
    /* k is the top set bit of rho in 1/256 texels, log2 of the step in texels is k - 8 */
    return NV_TEX_FRAC_ONE * (k - NV_TEX_FRAC_BITS) + (int) (((r << NV_TEX_FRAC_BITS) >> k) - NV_TEX_FRAC_ONE);
}

/* floor(v / 2^n). */
static int64_t
nv15_shr_floor(int64_t v, int n)
{
    return (v >= 0) ? (v >> n) : -((-v + ((int64_t) 1 << n) - 1) >> n);
}

/* Sample level d at U, V: NEAREST, or LINEAR 2x2 with 8-bit weights. NOTES: texture filtering */
static void
nv15_tex_level(nv15_t *nv, const nv_tex_t *tx, int d, int lin, int64_t U, int64_t V, uint8_t *c)
{
    int64_t i0, j0, fu, fv;
    uint8_t t[4][4];

    if (d) {
        U = nv15_shr_floor(U, (d < tx->lw) ? d : tx->lw);
        V = nv15_shr_floor(V, (d < tx->lh) ? d : tx->lh);
    }
    if (!lin) {
        nv15_tex_texel(nv, tx, d, (int) nv15_fl256(U), (int) nv15_fl256(V), c);
        return;
    }
    U -= NV_TEX_FRAC_ONE / 2; /* sample point moves half a texel down and left */
    V -= NV_TEX_FRAC_ONE / 2;
    i0 = nv15_fl256(U);
    j0 = nv15_fl256(V);
    fu = U - i0 * NV_TEX_FRAC_ONE;
    fv = V - j0 * NV_TEX_FRAC_ONE;
    nv15_tex_quad(nv, tx, d, (int) i0, (int) j0, t);
    for (int k = 0; k < 4; k++)
        c[k] = (uint8_t) ((t[0][k] * (NV_TEX_FRAC_ONE - fu) * (NV_TEX_FRAC_ONE - fv) + t[1][k] * fu * (NV_TEX_FRAC_ONE - fv)
                           + t[2][k] * (NV_TEX_FRAC_ONE - fu) * fv + t[3][k] * fu * fv + NV_TEX_BILINEAR_ROUND)
                          >> (2 * NV_TEX_FRAC_BITS));
}

/* Filtered texel at U, V, lod: bias, min LOD clamp, MIPMAP_NEAREST/LINEAR. NOTES: texture filtering */
static void
nv15_tex_sample(nv15_t *nv, const nv_tex_t *tx, int64_t U, int64_t V, int lod, uint8_t *c)
{
    uint8_t c1[4];
    int     d, f;

    lod += NV_TEX_FRAC_ONE * tx->bias;
    if (!tx->lod || lod <= 0) {
        nv15_tex_level(nv, tx, 0, tx->mag == NV_FILTER_LINEAR, U, V, c);
        return;
    }
    if (tx->min <= NV_FILTER_LINEAR) {
        nv15_tex_level(nv, tx, 0, tx->min == NV_FILTER_LINEAR, U, V, c);
        return;
    }
    lod = (lod < NV_TEX_FRAC_ONE * tx->minlod) ? NV_TEX_FRAC_ONE * tx->minlod : lod;
    lod = (lod > NV_TEX_FRAC_ONE * tx->maxlev) ? NV_TEX_FRAC_ONE * tx->maxlev : lod;
    if (tx->min <= NV_FILTER_LINEAR_MIPMAP_NEAREST) {
        nv15_tex_level(nv, tx, (lod + NV_TEX_FRAC_ONE / 2 - 1) >> NV_TEX_FRAC_BITS, tx->min == NV_FILTER_LINEAR_MIPMAP_NEAREST,
                       U, V, c);
        return;
    }
    d = lod >> NV_TEX_FRAC_BITS;
    f = lod & (NV_TEX_FRAC_ONE - 1);
    nv15_tex_level(nv, tx, d, tx->min == NV_FILTER_LINEAR_MIPMAP_LINEAR, U, V, c);
    if (!f)
        return;
    nv15_tex_level(nv, tx, d + 1, tx->min == NV_FILTER_LINEAR_MIPMAP_LINEAR, U, V, c1);
    for (int k = 0; k < 4; k++)
        c[k] = (uint8_t) ((c[k] * (NV_TEX_FRAC_ONE - f) + c1[k] * f + NV_TEX_FRAC_ONE / 2) >> NV_TEX_FRAC_BITS);
}

/* ---- rasteriser: edge functions, 28.4 fixed point, top-left rule ---- */

static int64_t
nv15_edge(const int32_t *a, const int32_t *b, int64_t px, int64_t py)
{
    return (int64_t) (b[0] - a[0]) * (py - a[1]) - (int64_t) (b[1] - a[1]) * (px - a[0]);
}

/* Top-left rule: top edge runs +x, left edges -y. */
static int
nv15_topleft(const int32_t *a, const int32_t *b)
{
    int32_t dx = b[0] - a[0], dy = b[1] - a[1];

    return (dy == 0 && dx > 0) || dy < 0;
}

/* Float -> 28.4 fixed point, rounded. */
static int32_t
nv15_fix4(float f)
{
    return (int32_t) floorf(f * NV_FIX4_ONE + 0.5f);
}

/* Unit k coordinate at edge weights w0-w2 from per-vertex s/w t/w q/w. Returns 0 where q is 0. */
static int
nv15_3d_tex_w(const nv_tex_t *tx, const double tw[3][2][3], int k, int64_t w0, int64_t w1, int64_t w2, int64_t *U, int64_t *V)
{
    double  s  = w0 * tw[0][k][0] + w1 * tw[1][k][0] + w2 * tw[2][k][0];
    double  t  = w0 * tw[0][k][1] + w1 * tw[1][k][1] + w2 * tw[2][k][1];
    double  q  = w0 * tw[0][k][2] + w1 * tw[1][k][2] + w2 * tw[2][k][2];

    if (q == 0.0)
        return 0;
    nv15_tex_uv(tx, s / q, t / q, U, V);
    return 1;
}

static void nv15_3d_project(nv_3d_t *g, nv_vtx_t *o);

/* NV15_FRAMELOG=K: every K-th flip logs per-draw triangle and cull/depth stats of the next frame. */
static int nv15_fl_every = -1;
static int nv15_fl_on;
static uint32_t nv15_fl_flips, nv15_fl_lines;
static struct {
    float    zmin, zmax, wmin, wmax;
    uint32_t kept, front, back, culled, wdrop, clip0;
} nv15_fl;

/* Frame log: reset counters for a frame. */
static void
nv15_fl_reset(const nv_3d_t *g)
{
    memset(&nv15_fl, 0, sizeof(nv15_fl));
    nv15_fl.zmin = nv15_fl.wmin = NV_FLT_BIG;
    nv15_fl.zmax = nv15_fl.wmax = -NV_FLT_BIG;
    nv15_fl.clip0 = g->clipped;
}

/* NV15_PIXPROBE=x0,y0,x1,y1, with nv15_pixprobe.on in the VM dir: log each triangle's first pixel in the box.
   Forces the interpreter. */
static int nv15_pixprobe_on, nv15_pixprobe_box[4] = { -1, -1, -1, -1 };
static uint32_t nv15_pixprobe_lines, nv15_pixprobe_flips;

/* Pixel probe: reread NV15_PIXPROBE and the .on file at a flip. */
static void
nv15_pixprobe_flip(void)
{
    static int parsed;
    char       path[1024];
    FILE      *f;

    if (!parsed) {
        const char *e = getenv("NV15_PIXPROBE");

        parsed = 1;
        if (e)
            sscanf(e, "%d,%d,%d,%d", &nv15_pixprobe_box[0], &nv15_pixprobe_box[1], &nv15_pixprobe_box[2],
                   &nv15_pixprobe_box[3]);
    }
    if (nv15_pixprobe_box[2] < 0)
        return;
    path_append_filename(path, usr_path, "nv15_pixprobe.on");
    f = plat_fopen(path, "rb");
    if (f)
        fclose(f);
    if (!!f != nv15_pixprobe_on)
        nv15_logline("3D pixprobe %s at flip %u\n", f ? "on" : "off", nv15_pixprobe_flips);
    nv15_pixprobe_on = !!f;
    if (nv15_pixprobe_on)
        nv15_logline("3D pixprobe flip %u\n", nv15_pixprobe_flips);
    nv15_pixprobe_flips++;
}

/* TEST_DEBUG: Frame log: per-flip arm and summary. */
static void
nv15_fl_flip(const nv_3d_t *g)
{
    nv15_pixprobe_flip();
    if (nv15_fl_every < 0)
        nv15_fl_every = getenv("NV15_FRAMELOG") ? atoi(getenv("NV15_FRAMELOG")) : 0;
    if (nv15_fl_every <= 0)
        return;
    nv15_fl_flips++;
    nv15_fl_on    = !(nv15_fl_flips % (uint32_t) nv15_fl_every);
    nv15_fl_lines = 0;
    if (nv15_fl_on) {
        nv15_logline("3D frame log: flip %u, draws so far %u\n", nv15_fl_flips, g->draws);
        nv15_fl_reset(g);
    }
}

/* TEST_DEBUG: Log the first dropped triangles */
static void
nv15_3d_drop(nv_3d_t *g, const char *why, const nv_vtx_t *const *v, uint32_t a, uint32_t b)
{
    static uint32_t dropped;

    if (__atomic_fetch_add(&dropped, 1, __ATOMIC_RELAXED) >= NV_DROP_LOG_MAX)
        return;
    nv15_logline("3D triangle dropped, %s %08x %08x: (%.1f %.1f %.1f w %g) (%.1f %.1f %.1f w %g) (%.1f %.1f %.1f w %g)\n",
                 why, a, b, v[0]->x, v[0]->y, v[0]->z, v[0]->w, v[1]->x, v[1]->y, v[1]->z, v[1]->w, v[2]->x, v[2]->y,
                 v[2]->z, v[2]->w);
    (void) g;
}

/* Set-up triangle, self-contained so rows can be drawn later. */
typedef struct {
    nv_vtx_t v[3], pv;
    int32_t  p[3][2]; /* window x, y in 1/16 pixel, positive area */
    uint32_t zv[3];
    int      wbuf;     /* W-buffer: depth is 1 / the interpolated 1 / w, clamped to wz */
    float    wz[2];
    int64_t  area;
    nv_rt_t  rt;
    int      flat;
    nv_tex_t tx[2];
    double   tw[3][2][3]; /* per vertex and unit: s / w, t / w, q / w */
    int      x0, x1, y0, y1; /* pixel bounds */
    int      tl[3];          /* edge i is a top or left edge */
    int64_t  dx[3];          /* edge weight step per pixel in x */
    int64_t  dy[3];          /* edge weight step per pixel in y */
    void (*jfn)(void *row);  /* span JIT block for this draw state, NULL = interpreter */
} nv_tri_t;

/* Span block args: run x..x+n-1 of row y, edge weights at x. Block adds written pixels. */
typedef struct {
    nv15_t         *nv;
    nv_3d_t        *g;
    const nv_tri_t *t;
    uint8_t        *vram;
    uint32_t        vmask;
    int32_t         x, y, n;
    int64_t         w[3];
    uint32_t        pixels;
    /* Filled by nv15_jit_row_setup: colour/depth offsets, dirty marks, per-channel interpolation q, r and steps.
       Channels 0-3 colour, 4-7 secondary, 8 depth. */
    uint32_t        ca, za;
    uint8_t        *changed;
    int32_t         cf;
    int64_t         area;
    int64_t         q[NV_JIT_CHANNELS], r[NV_JIT_CHANNELS], dq[NV_JIT_CHANNELS], dr[NV_JIT_CHANNELS];
    int32_t         rc[NV_RC_REGS][4]; /* combiner registers, as nv15_3d_combine numbers them */
    int32_t         st[3][4];  /* general stage AB, CD, sum before write */
    int32_t         aref;      /* alpha test reference */
} nv_jit_row_t;

/* Span JIT, recompiler option: off, on, verify. Verify redraws each row with the interpreter and compares. */
#define NV_JIT_OFF    0
#define NV_JIT_ON     1
#define NV_JIT_VERIFY 2
static int      nv15_jit_mode;
static uint64_t nv15_jit_vrows, nv15_jit_vbad_rows, nv15_jit_vbad_bytes;

/* Fog factor at edge weights w0-w2; 255 = fog off. */
static uint8_t
nv15_3d_fog_px(nv_3d_t *g, const nv_tri_t *t, int64_t w0, int64_t w1, int64_t w2)
{
    return !C3D(g, NV_C3D_FOG_ENABLE) ? NV_FOG_NONE
         : (uint8_t) ((w0 * t->v[0].fog + w1 * t->v[1].fog + w2 * t->v[2].fog) * 255.0f / (float) t->area + 0.5f);
}

/* LOD cache: unit coordinate one pixel right, reused by the next pixel of the span. Valid for triangle t. */
static _Thread_local struct {
    const nv_tri_t *t;
    int64_t         w[3], U, V;
    int             ok;
} nv15_tex_next[2];

/* Unit k texel at edge weights w0-w2 into c. LOD from the pixel right and below; 0 if unit off or q is 0. */
static int
nv15_3d_tex_px(nv15_t *nv, const nv_tri_t *t, int k, int64_t w0, int64_t w1, int64_t w2, int64_t *U0, int64_t *V0, int *lodp,
               uint8_t *c)
{
    const nv_tex_t *tx = &t->tx[k];
    int64_t         U[3], V[3];
    int             lod = 0, ok;

    if (!tx->on)
        return 0;
    if (nv15_tex_next[k].t == t && nv15_tex_next[k].w[0] == w0 && nv15_tex_next[k].w[1] == w1
        && nv15_tex_next[k].w[2] == w2) {
        ok   = nv15_tex_next[k].ok;
        U[0] = nv15_tex_next[k].U, V[0] = nv15_tex_next[k].V;
    } else
        ok = nv15_3d_tex_w(tx, t->tw, k, w0, w1, w2, &U[0], &V[0]);
    if (!ok)
        return 0;
    if (tx->lod) {
        nv15_tex_next[k].t    = t;
        nv15_tex_next[k].w[0] = w0 + t->dx[0];
        nv15_tex_next[k].w[1] = w1 + t->dx[1];
        nv15_tex_next[k].w[2] = w2 + t->dx[2];
        nv15_tex_next[k].ok   = nv15_3d_tex_w(tx, t->tw, k, nv15_tex_next[k].w[0], nv15_tex_next[k].w[1],
                                              nv15_tex_next[k].w[2], &nv15_tex_next[k].U, &nv15_tex_next[k].V);
        U[1] = nv15_tex_next[k].U, V[1] = nv15_tex_next[k].V;
        if (!nv15_tex_next[k].ok)
            U[1] = U[0], V[1] = V[0];
        if (!nv15_3d_tex_w(tx, t->tw, k, w0 + t->dy[0], w1 + t->dy[1], w2 + t->dy[2], &U[2], &V[2]))
            U[2] = U[0], V[2] = V[0];
        lod = nv15_tex_lod(U[1] - U[0], V[1] - V[0], U[2] - U[0], V[2] - V[0]);
    }
    nv15_tex_sample(nv, tx, U[0], V[0], lod, c);
    *U0 = U[0], *V0 = V[0], *lodp = lod;
    return 1;
}

/* TEST_DEBUG: Pixel probe: log one triangle's first pixel in the box. */
static void
nv15_pixprobe_log(nv15_t *nv, nv_3d_t *g, const nv_tri_t *t, int x, int y, int64_t w0, int64_t w1, int64_t w2,
                  const uint8_t *col, const uint8_t *col2, uint8_t tex[2][4])
{
    static uint32_t ldraw = ~0u;
    static int32_t  lp[6];
    uint32_t        px = 0;
    int             same;

    if (x < nv15_pixprobe_box[0] || x > nv15_pixprobe_box[2] || y < nv15_pixprobe_box[1] || y > nv15_pixprobe_box[3]
        || nv15_pixprobe_lines >= NV_PIXPROBE_LINES_MAX)
        return;
    same = ldraw == g->draws && lp[0] == t->p[0][0] && lp[1] == t->p[0][1] && lp[2] == t->p[1][0]
        && lp[3] == t->p[1][1] && lp[4] == t->p[2][0] && lp[5] == t->p[2][1];
    if (same)
        return;
    ldraw = g->draws;
    lp[0] = t->p[0][0], lp[1] = t->p[0][1], lp[2] = t->p[1][0], lp[3] = t->p[1][1], lp[4] = t->p[2][0], lp[5] = t->p[2][1];
    nv15_pixprobe_lines++;
    if (t->rt.cbpp > 0)
        px = nv15_px_rd(nv, nv15_rt_addr(&t->rt, 0, x, y), t->rt.cbpp);
    nv15_logline("3D pp draw %u px %d,%d cbase %08x -> %08x col %02x%02x%02x%02x col2 %02x%02x%02x%02x "
                 "rc %08x %08x %08x %08x / %08x %08x %08x %08x fin %08x %08x | blend %u %x %x %x | 3e8 %08x\n",
                 g->draws, x, y, (uint32_t) t->rt.cbase, px, col[0], col[1], col[2], col[3], col2[0], col2[1],
                 col2[2], col2[3], C3D(g, NV_C3D_RC_IN_ALPHA(0)), C3D(g, NV_C3D_RC_IN_ALPHA(1)), C3D(g, NV_C3D_RC_IN_RGB(0)), C3D(g, NV_C3D_RC_IN_RGB(1)), C3D(g, NV_C3D_RC_OUT_ALPHA(0)),
                 C3D(g, NV_C3D_RC_OUT_ALPHA(1)), C3D(g, NV_C3D_RC_OUT_RGB(0)), C3D(g, NV_C3D_RC_OUT_RGB(1)), C3D(g, NV_C3D_RC_FINAL0), C3D(g, NV_C3D_RC_FINAL1), C3D(g, NV_C3D_BLEND_FUNC_ENABLE),
                 C3D(g, NV_C3D_BLEND_FUNC_SRC), C3D(g, NV_C3D_BLEND_FUNC_DST), C3D(g, NV_C3D_BLEND_EQUATION), C3D(g, NV_C3D_VIEW_MATRIX_ENABLE));
    for (int k = 0; k < NV_C3D_TEX_UNITS; k++) {
        const nv_tex_t *tx = &t->tx[k];
        double          s  = w0 * t->tw[0][k][0] + w1 * t->tw[1][k][0] + w2 * t->tw[2][k][0];
        double          tt = w0 * t->tw[0][k][1] + w1 * t->tw[1][k][1] + w2 * t->tw[2][k][1];
        double          q  = w0 * t->tw[0][k][2] + w1 * t->tw[1][k][2] + w2 * t->tw[2][k][2];

        nv15_logline("3D pp draw %u unit %d on %d | off %08x fmt %08x en %08x flt %08x pal %08x npot %08x %08x | "
                     "fmt %x %dx%d dxt %d ws %d wt %d min %d mag %d maxlev %d | s/q %g t/q %g q %g -> %02x%02x%02x%02x | "
                     "texgen %x %x %x %x texmat %x\n",
                     g->draws, k, tx->on, C3D(g, NV_C3D_TEX_OFFSET(k)), C3D(g, NV_C3D_TEX_FORMAT(k)), C3D(g, NV_C3D_TEX_ENABLE(k)),
                     C3D(g, NV_C3D_TEX_FILTER(k)), C3D(g, NV_C3D_TEX_PALETTE(k)), C3D(g, NV_C3D_TEX_NPOT_SIZE(k)), C3D(g, NV_C3D_TEX_NPOT_PITCH(k)),
                     tx->fmt, tx->w, tx->h, tx->dxt, tx->wrap_s, tx->wrap_t, tx->min, tx->mag, tx->maxlev,
                     (q != 0.0) ? s / q : 0.0, (q != 0.0) ? tt / q : 0.0, q / (double) t->area, tex[k][0], tex[k][1],
                     tex[k][2], tex[k][3], C3D(g, NV_C3D_TEX_GEN_MODE(k, 0)), C3D(g, NV_C3D_TEX_GEN_MODE(k, 1)), C3D(g, NV_C3D_TEX_GEN_MODE(k, 2)),
                     C3D(g, NV_C3D_TEX_GEN_MODE(k, 3)), C3D(g, NV_C3D_TEX_MATRIX_ENABLE(k)));
        if (tx->on && (C3D(g, NV_C3D_TEX_MATRIX_ENABLE(k)) || C3D(g, NV_C3D_TEX_GEN_MODE(k, 0)) || C3D(g, NV_C3D_TEX_GEN_MODE(k, 3)))) {
            char buf[1024];
            int  n = 0;

            for (int i = 0; i < 16; i++)
                n += snprintf(buf + n, sizeof(buf) - n, " %g", nv15_f(C3D(g, NV_C3D_TEX_MATRIX(k, i))));
            n += snprintf(buf + n, sizeof(buf) - n, " | gen");
            for (int i = 0; i < 16; i++)
                n += snprintf(buf + n, sizeof(buf) - n, " %g", nv15_f(C3D(g, NV_C3D_TEX_GEN_COEFF(k, i))));
            nv15_logline("3D pp draw %u unit %d texmat%s\n", g->draws, k, buf);
        }
    }
    for (int i = 0; i < 3; i++)
        nv15_logline("3D pp draw %u v%d xyzw %.2f %.2f %.4f %g col %02x%02x%02x%02x tc0 %g %g %g %g tc1 %g %g %g %g\n",
                     g->draws, i, t->v[i].x, t->v[i].y, t->v[i].z, t->v[i].w, t->v[i].col[0], t->v[i].col[1],
                     t->v[i].col[2], t->v[i].col[3], t->v[i].tc[0][0], t->v[i].tc[0][1], t->v[i].tc[0][2],
                     t->v[i].tc[0][3], t->v[i].tc[1][0], t->v[i].tc[1][1], t->v[i].tc[1][2], t->v[i].tc[1][3]);
}

/* TEST_DEBUG: One covered pixel: texture, combiners, fog, fragment ops */
static void
nv15_3d_pixel(nv15_t *nv, nv_3d_t *g, const nv_tri_t *t, int x, int y, int64_t w0, int64_t w1, int64_t w2)
{
    uint8_t col[4], col2[4], tex[2][4] = { { 0 } }, fog;
    int64_t z;

    for (int i = 0; i < 4; i++) {
        if (t->flat) {
            col[i]  = t->pv.col[i];
            col2[i] = t->pv.col2[i];
        } else {
            col[i]  = (uint8_t) ((w0 * t->v[0].col[i] + w1 * t->v[1].col[i] + w2 * t->v[2].col[i] + t->area / 2) / t->area);
            col2[i] = (uint8_t) ((w0 * t->v[0].col2[i] + w1 * t->v[1].col2[i] + w2 * t->v[2].col2[i] + t->area / 2) / t->area);
        }
    }
    for (int k = 0; k < 2; k++) {
        int64_t U[1], V[1];
        int     lod;

        if (!nv15_3d_tex_px(nv, t, k, w0, w1, w2, &U[0], &V[0], &lod, tex[k]))
            continue;
    }
    if (t->wbuf) {
        double iw = ((double) w0 / t->v[0].w + (double) w1 / t->v[1].w + (double) w2 / t->v[2].w) / (double) t->area;
        double wd = (iw > 0.0) ? 1.0 / iw : t->wz[1];

        wd = (wd < t->wz[0]) ? t->wz[0] : (wd > t->wz[1]) ? t->wz[1] : wd;
        z  = (int64_t) (wd + 0.5);
    } else
        z = (w0 * t->zv[0] + w1 * t->zv[1] + w2 * t->zv[2] + t->area / 2) / t->area;
    fog = nv15_3d_fog_px(g, t, w0, w1, w2);
    nv15_3d_fragment(nv, g, &t->rt, x, y, col, col2, (const uint8_t (*)[4]) tex, fog, (uint32_t) z);
    if (nv15_pixprobe_on && !nv15_in_worker)
        nv15_pixprobe_log(nv, g, t, x, y, w0, w1, w2, col, col2, tex);
}

/* floor and ceiling of n / d for d > 0 */
static int64_t
nv15_div_floor(int64_t n, int64_t d)
{
    return (n >= 0) ? n / d : -((-n + d - 1) / d);
}

static int64_t
nv15_div_ceil(int64_t n, int64_t d)
{
    return -nv15_div_floor(-n, d);
}

/* Draw covered pixels x0..x1 of row y through nv15_3d_pixel, edge weights stepped by e->dx. */
static void nv15_3d_span_interp(nv15_t *nv, nv_3d_t *g, const nv_tri_t *t, int y, int x0, int x1, int64_t w0,
                                int64_t w1, int64_t w2);

/* JIT interpolation channel j: q, r of (N + area / 2) / area at run start, with steps. */
static void
nv15_jit_dda(nv_jit_row_t *r, int j, int64_t c0, int64_t c1, int64_t c2)
{
    const nv_tri_t *t = r->t;
    int64_t         n = r->w[0] * c0 + r->w[1] * c1 + r->w[2] * c2 + t->area / 2;
    int64_t         d = t->dx[0] * c0 + t->dx[1] * c1 + t->dx[2] * c2;

    r->q[j]  = n / t->area;
    r->r[j]  = n - r->q[j] * t->area;
    r->dq[j] = nv15_div_floor(d, t->area);
    r->dr[j] = d - r->dq[j] * t->area;
}

/* JIT: fill nv_span_t for a run. */
static void
nv15_jit_row_setup(nv_jit_row_t *r)
{
    const nv_tri_t *t  = r->t;
    const nv_rt_t  *rt = &t->rt;

    r->ca      = (uint32_t) rt->cbase + (uint32_t) r->y * rt->cpitch + (uint32_t) (r->x * rt->cbpp);
    r->za      = (rt->zbase >= 0) ? (uint32_t) rt->zbase + (uint32_t) r->y * rt->zpitch + (uint32_t) (r->x * rt->zbpp) : 0;
    r->changed = r->nv->svga.changedvram;
    r->cf      = changeframecount;
    r->area    = t->area;
    for (int i = 0; i < 4; i++) {
        if (t->flat) {
            r->q[i]     = t->pv.col[i];
            r->q[NV_JIT_CH_SECONDARY + i] = t->pv.col2[i];
            r->r[i] = r->dq[i] = r->dr[i] = 0;
            r->r[NV_JIT_CH_SECONDARY + i] = r->dq[NV_JIT_CH_SECONDARY + i] = r->dr[NV_JIT_CH_SECONDARY + i] = 0;
        } else {
            nv15_jit_dda(r, i, t->v[0].col[i], t->v[1].col[i], t->v[2].col[i]);
            nv15_jit_dda(r, NV_JIT_CH_SECONDARY + i, t->v[0].col2[i], t->v[1].col2[i], t->v[2].col2[i]);
        }
    }
    nv15_jit_dda(r, NV_JIT_CH_DEPTH, t->zv[0], t->zv[1], t->zv[2]);
    memset(r->rc, 0, sizeof(r->rc));
    for (int k = 0; k < 2; k++) {
        uint32_t kc = C3D(r->g, NV_C3D_RC_COLOR(k));

        r->rc[NV_RC_REG_COLOR0 + k][0] = (kc >> NV_PX_R8_SHIFT) & 0xff;
        r->rc[NV_RC_REG_COLOR0 + k][1] = (kc >> NV_PX_G8_SHIFT) & 0xff;
        r->rc[NV_RC_REG_COLOR0 + k][2] = kc & 0xff;
        r->rc[NV_RC_REG_COLOR0 + k][3] = kc >> NV_PX_A8_SHIFT;
    }
    r->rc[NV_RC_REG_FOG][0] = C3D(r->g, NV_C3D_FOG_COLOR) & 0xff;
    r->rc[NV_RC_REG_FOG][1] = (C3D(r->g, NV_C3D_FOG_COLOR) >> NV_FOGCOL_G_SHIFT) & 0xff;
    r->rc[NV_RC_REG_FOG][2] = (C3D(r->g, NV_C3D_FOG_COLOR) >> NV_FOGCOL_B_SHIFT) & 0xff;
    r->rc[NV_RC_REG_FOG][3] = NV_FOG_NONE;
    r->aref     = C3D(r->g, NV_C3D_ALPHA_FUNC_REF) & 0xff;
}

/* JIT: texels of enabled units at the current pixel into regs 8, 9. */
static void
nv15_jit_tex(nv_jit_row_t *r)
{
    for (int k = 0; k < NV_C3D_TEX_UNITS; k++)
        if (r->t->tx[k].on) {
            uint8_t c[4] = { 0 };
            int64_t U, V;
            int     lod;

            nv15_3d_tex_px(r->nv, r->t, k, r->w[0], r->w[1], r->w[2], &U, &V, &lod, c);
            for (int i = 0; i < 4; i++)
                r->rc[NV_RC_REG_TEX0 + k][i] = c[i];
        }
}

/* JIT: fog factor into reg 3 alpha. */
static void
nv15_jit_fog(nv_jit_row_t *r)
{
    r->rc[NV_RC_REG_FOG][3] = nv15_3d_fog_px(r->g, r->t, r->w[0], r->w[1], r->w[2]);
}
static void nv15_jit_verify_row(nv15_t *nv, nv_3d_t *g, const nv_tri_t *t, int y, int x0, int x1, int64_t w0, int64_t w1,
                                int64_t w2);

/* Draw run x0..x1 of row y: span block, else interpreter. */
static void
nv15_3d_span(nv15_t *nv, nv_3d_t *g, const nv_tri_t *t, int y, int x0, int x1)
{
    int64_t py = (int64_t) y * NV_FIX4_UNIT + NV_FIX4_HALF, px = (int64_t) x0 * NV_FIX4_UNIT + NV_FIX4_HALF;
    int64_t w0 = nv15_edge(t->p[1], t->p[2], px, py);
    int64_t w1 = nv15_edge(t->p[2], t->p[0], px, py);
    int64_t w2 = nv15_edge(t->p[0], t->p[1], px, py);

    nv15_tex_next[0].t = nv15_tex_next[1].t = NULL;
    if (t->jfn && !t->wbuf) {
        if (nv15_jit_mode == NV_JIT_VERIFY)
            nv15_jit_verify_row(nv, g, t, y, x0, x1, w0, w1, w2);
        else {
            nv_jit_row_t r = { nv, g, t, nv->svga.vram, nv->vram_size - 1, x0, y, x1 - x0 + 1, { w0, w1, w2 }, 0 };

            nv15_jit_row_setup(&r);
            t->jfn(&r);
            g->pixels += r.pixels;
        }
        return;
    }
    nv15_3d_span_interp(nv, g, t, y, x0, x1, w0, w1, w2);
}

/* Interpreter run: the reference span blocks must match. */
static void
nv15_3d_span_interp(nv15_t *nv, nv_3d_t *g, const nv_tri_t *t, int y, int x0, int x1, int64_t w0, int64_t w1,
                    int64_t w2)
{
    for (int x = x0; x <= x1; x++) {
        nv15_3d_pixel(nv, g, t, x, y, w0, w1, w2);
        w0 += t->dx[0];
        w1 += t->dx[1];
        w2 += t->dx[2];
    }
}

/* Covered run of row y by the top-left rule. Returns 0 for an empty row. */
static int
nv15_3d_row_run(const nv_tri_t *t, int y, int *xa, int *xb)
{
    static const int e[3][2] = { { 1, 2 }, { 2, 0 }, { 0, 1 } };
    int64_t          py = (int64_t) y * NV_FIX4_UNIT + NV_FIX4_HALF, px = (int64_t) t->x0 * NV_FIX4_UNIT + NV_FIX4_HALF;
    int64_t          lo = 0, hi = t->x1 - t->x0;

    for (int i = 0; i < 3 && lo <= hi; i++) {
        int64_t base = nv15_edge(t->p[e[i][0]], t->p[e[i][1]], px, py), d = t->dx[i], thr = !t->tl[i];

        if (d == 0) {
            if (base < thr)
                return 0;
        } else if (d > 0) {
            int64_t k = nv15_div_ceil(thr - base, d);
            lo = (k > lo) ? k : lo;
        } else {
            int64_t k = nv15_div_floor(base - thr, -d);
            hi = (k < hi) ? k : hi;
        }
    }
    if (lo > hi)
        return 0;
    *xa = t->x0 + (int) lo;
    *xb = t->x0 + (int) hi;
    return 1;
}

/* NV15_ROWCHECK: check each row run against per-pixel edge tests, log mismatches. */
static int nv15_rowcheck = -1;

/* TEST_DEBUG: NV15_ROWCHECK compare for one row. */
static void
nv15_3d_row_check(const nv_tri_t *t, int y, int ok, int xa, int xb)
{
    static uint32_t bad;
    int64_t         py = (int64_t) y * NV_FIX4_UNIT + NV_FIX4_HALF;

    for (int x = t->x0; x <= t->x1; x++) {
        int64_t px = (int64_t) x * NV_FIX4_UNIT + NV_FIX4_HALF;
        int64_t w0 = nv15_edge(t->p[1], t->p[2], px, py);
        int64_t w1 = nv15_edge(t->p[2], t->p[0], px, py);
        int64_t w2 = nv15_edge(t->p[0], t->p[1], px, py);
        int     in = !(w0 < 0 || (w0 == 0 && !t->tl[0])) && !(w1 < 0 || (w1 == 0 && !t->tl[1]))
                 && !(w2 < 0 || (w2 == 0 && !t->tl[2]));
        int     run = ok && x >= xa && x <= xb;

        if (in != run && bad++ < NV_ROWCHECK_LOG_MAX)
            nv15_logline("3D row check: y %d x %d covered %d run %d %d-%d, p %d,%d %d,%d %d,%d\n", y, x, in, ok, xa,
                         xb, t->p[0][0], t->p[0][1], t->p[1][0], t->p[1][1], t->p[2][0], t->p[2][1]);
    }
}

/* Draw the covered run of row y; returns fragments generated. */
static int
nv15_3d_row(nv15_t *nv, nv_3d_t *g, const nv_tri_t *t, int y)
{
    int xa = 0, xb = -1, ok = nv15_3d_row_run(t, y, &xa, &xb);

    if (nv15_rowcheck && !nv15_in_worker)
        nv15_3d_row_check(t, y, ok, xa, xb);
    if (!ok)
        return 0;
    nv15_3d_span(nv, g, t, y, xa, xb);
    return xb - xa + 1;
}

/* Per-draw-state setup part: render target, texture units, shading, row bounds. Valid while dmac_epoch == epoch. */
typedef struct {
    int      ok; /* colour surface drawable */
    nv_rt_t  rt;
    nv_tex_t tx[2];
    int      flat;
    int      y0, y1;
    uint64_t epoch;
} nv_pre_t;

/* Setup part from draw state: RT 204/208, clip 2E0, texture units. */
static void
nv15_3d_setup_pre(nv15_t *nv, nv_3d_t *g, nv_pre_t *o)
{
    nv_rt_t *rt = &o->rt;
    uint32_t vv = C3D(g, NV_C3D_RT_VERT), cv = C3D(g, NV_C3D_VIEWPORT_CLIP_VERT(0));

    rt->fmt    = C3D(g, NV_C3D_RT_FORMAT);
    rt->cpitch = NV_SZ_W(C3D(g, NV_C3D_RT_PITCH));
    rt->zpitch = NV_SZ_H(C3D(g, NV_C3D_RT_PITCH));
    rt->cbpp   = nv15_3d_cbpp(rt->fmt);
    /* NV1x depth follows the colour size: a 16 bpp colour target always has Z16, as Detonator's D16 with R5G6B5
       sends RT_FORMAT 103 without the Z16 bit 10. */
    rt->zbpp   = ((rt->fmt & NV_RT_FMT_Z16) || rt->cbpp == 2) ? 2 : 4;
    rt->cbase  = nv15_2d_base(nv, g->dma_color, C3D(g, NV_C3D_COLOR_OFFSET));
    rt->zbase  = nv15_2d_base(nv, g->dma_zeta, C3D(g, NV_C3D_ZETA_OFFSET));
    rt->swz    = ((rt->fmt >> NV_RT_TYPE_SHIFT) & NV_RT_TYPE_MASK) == NV_RT_TYPE_SWIZZLED;
    rt->lw     = (rt->fmt >> NV_RT_LW_SHIFT) & 0xff;
    rt->lh     = rt->fmt >> NV_RT_LH_SHIFT;
    o->ok      = rt->cbase >= 0
                 && (((rt->fmt >> NV_RT_TYPE_SHIFT) & NV_RT_TYPE_MASK) == NV_RT_TYPE_LINEAR
                     || (rt->swz && rt->lw <= NV_RT_MAX_LOG2 && rt->lh <= NV_RT_MAX_LOG2));
    o->flat    = (C3D(g, NV_C3D_SHADE_MODEL) == NV_GL_FLAT);
    o->epoch   = nv->dmac_epoch;
    for (int k = 0; k < 2; k++) {
        uint32_t    m;
        const char *why;

        if (!nv15_3d_tex_state(nv, g, k, &o->tx[k], &m, &why))
            o->tx[k].on = 0; /* reported at BEGIN, reads 0 */
    }
    o->y0 = vv & NV_RT_ORIGIN_MASK, o->y1 = o->y0 + (int) NV_SZ_H(vv) - 1;
    if ((cv & NV_CLIP_LO_ENABLE) && o->y0 < (int) NV_CLIP_LO(cv))
        o->y0 = NV_CLIP_LO(cv);
    if ((cv & NV_CLIP_HI_ENABLE) && o->y1 > (int) NV_CLIP_HI(cv))
        o->y1 = NV_CLIP_HI(cv);
    o->y0 = (o->y0 < 0) ? 0 : o->y0;
    o->y1 = (o->y1 > NV_RT_MAX_COORD) ? NV_RT_MAX_COORD : o->y1;
    if (rt->swz && o->y1 >= (1 << rt->lh))
        o->y1 = (1 << rt->lh) - 1;
}

/* Triangle setup: window pos in 1/16 px, positive area, depth, RT, textures, bounds. Returns 0 if nothing drawn.
   Worker-safe: reads only g's shadow */
static int
nv15_3d_setup_tri(nv_3d_t *g, const nv_pre_t *pre, const nv_vtx_t *v0, const nv_vtx_t *v1, const nv_vtx_t *v2,
                  const nv_vtx_t *pv, nv_tri_t *t)
{
    const nv_vtx_t *v[3] = { v0, v1, v2 };
    int32_t         p[3][2];
    uint32_t        zv[3];
    int64_t         area;
    nv_rt_t         rt;
    int             x0, x1, y0, y1, flat = pre->flat, fl = nv15_fl_on && !nv15_in_worker;
    uint32_t        h = C3D(g, NV_C3D_RT_HORIZ), vv = C3D(g, NV_C3D_RT_VERT), ch = C3D(g, NV_C3D_VIEWPORT_CLIP_HORIZ(0)), cv = C3D(g, NV_C3D_VIEWPORT_CLIP_VERT(0));
    float           zn = nv15_f(C3D(g, NV_C3D_DEPTH_RANGE_NEAR)), zf = nv15_f(C3D(g, NV_C3D_DEPTH_RANGE_FAR));
    float           zmax;
    const nv_tex_t *tx = pre->tx;
    double          tw[3][2][3]; /* per vertex and unit: s / w, t / w, q / w */

    for (int i = 0; i < 3; i++)
        if (!(v[i]->w > 0.0f)) {
            if (fl)
                nv15_fl.wdrop++;
            nv15_3d_drop(g, "vertex at w <= 0", v, 0, 0);
            return 0;
        }
    rt = pre->rt;
    if (!pre->ok) {
        nv15_3d_drop(g, "colour surface", v, rt.fmt, (uint32_t) rt.cbase);
        return 0; /* reported at BEGIN */
    }
    zmax = (rt.zbpp == 2) ? NV_Z16_MAX : NV_Z24_MAX;
    /* 290 bit 16, W-buffer: depth is the vertex w in depth-buffer units. NOTES: transform */
    t->wbuf  = (C3D(g, NV_C3D_WBUFFER_CTL) >> NV_WBUFFER_BIT) & 1;
    t->wz[0] = (zn < 0.0f) ? 0.0f : (zn > zmax) ? zmax : zn;
    t->wz[1] = (zf < t->wz[0]) ? t->wz[0] : (zf > zmax) ? zmax : zf;
    for (int i = 0; i < 3; i++) {
        float z = t->wbuf ? v[i]->w : v[i]->z;
        if (fl) {
            nv15_fl.zmin = (z < nv15_fl.zmin) ? z : nv15_fl.zmin;
            nv15_fl.zmax = (z > nv15_fl.zmax) ? z : nv15_fl.zmax;
            nv15_fl.wmin = (v[i]->w < nv15_fl.wmin) ? v[i]->w : nv15_fl.wmin;
            nv15_fl.wmax = (v[i]->w > nv15_fl.wmax) ? v[i]->w : nv15_fl.wmax;
        }
        p[i][0] = nv15_fix4(v[i]->x);
        p[i][1] = nv15_fix4(v[i]->y);
        z       = (z < zn) ? zn : (z > zf) ? zf : z;
        z       = (z < 0.0f) ? 0.0f : (z > zmax) ? zmax : z;
        zv[i]   = (uint32_t) (z + 0.5f);
    }
    area = nv15_edge(p[0], p[1], p[2][0], p[2][1]);
    if (area == 0) {
        nv15_3d_drop(g, "zero area", v, 0, 0);
        return 0;
    }
    /* cull by on-screen winding, y down: CCW = negative area */
    if (fl) {
        if ((C3D(g, NV_C3D_FRONT_FACE) == NV_GL_CW) ? (area > 0) : (area < 0))
            nv15_fl.front++;
        else
            nv15_fl.back++;
    }
    if (C3D(g, NV_C3D_CULL_FACE_ENABLE)) {
        uint32_t mode  = C3D(g, NV_C3D_CULL_FACE);
        int      front = (C3D(g, NV_C3D_FRONT_FACE) == NV_GL_CW) ? (area > 0) : (area < 0);

        if (mode == NV_GL_FRONT_AND_BACK || (mode == NV_GL_FRONT && front) || (mode == NV_GL_BACK && !front)) {
            if (fl)
                nv15_fl.culled++;
            nv15_3d_drop(g, "culled", v, mode, C3D(g, NV_C3D_FRONT_FACE));
            return 0;
        }
    }
    if (area < 0) {
        const nv_vtx_t *t = v[1];
        int32_t         tp[2] = { p[1][0], p[1][1] };
        uint32_t        tz = zv[1];
        v[1] = v[2], v[2] = t;
        p[1][0] = p[2][0], p[1][1] = p[2][1], p[2][0] = tp[0], p[2][1] = tp[1];
        zv[1] = zv[2], zv[2] = tz;
        area  = -area;
    }
    for (int k = 0; k < NV_C3D_TEX_UNITS; k++) {
        for (int i = 0; i < 3 && tx[k].on; i++)
            for (int c = 0; c < 3; c++)
                tw[i][k][c] = (double) v[i]->tc[k][(c == 2) ? 3 : c] / (double) v[i]->w;
    }
    g->tris++;
    x0 = h & NV_RT_ORIGIN_MASK, x1 = x0 + (int) NV_SZ_H(h) - 1;
    y0 = vv & NV_RT_ORIGIN_MASK, y1 = y0 + (int) NV_SZ_H(vv) - 1;
    if ((ch & NV_CLIP_LO_ENABLE) && x0 < (int) NV_CLIP_LO(ch))
        x0 = NV_CLIP_LO(ch);
    if ((ch & NV_CLIP_HI_ENABLE) && x1 > (int) NV_CLIP_HI(ch))
        x1 = NV_CLIP_HI(ch);
    if ((cv & NV_CLIP_LO_ENABLE) && y0 < (int) NV_CLIP_LO(cv))
        y0 = NV_CLIP_LO(cv);
    if ((cv & NV_CLIP_HI_ENABLE) && y1 > (int) NV_CLIP_HI(cv))
        y1 = NV_CLIP_HI(cv);
    {
        int32_t mnx = p[0][0], mxx = p[0][0], mny = p[0][1], mxy = p[0][1];
        for (int i = 1; i < 3; i++) {
            mnx = (p[i][0] < mnx) ? p[i][0] : mnx;
            mxx = (p[i][0] > mxx) ? p[i][0] : mxx;
            mny = (p[i][1] < mny) ? p[i][1] : mny;
            mxy = (p[i][1] > mxy) ? p[i][1] : mxy;
        }
        x0 = (x0 > (mnx >> NV_FIX4_SHIFT) - 1) ? x0 : (mnx >> NV_FIX4_SHIFT) - 1;
        x1 = (x1 < (mxx >> NV_FIX4_SHIFT) + 1) ? x1 : (mxx >> NV_FIX4_SHIFT) + 1;
        y0 = (y0 > (mny >> NV_FIX4_SHIFT) - 1) ? y0 : (mny >> NV_FIX4_SHIFT) - 1;
        y1 = (y1 < (mxy >> NV_FIX4_SHIFT) + 1) ? y1 : (mxy >> NV_FIX4_SHIFT) + 1;
    }
    x0 = (x0 < 0) ? 0 : x0;
    y0 = (y0 < 0) ? 0 : y0;
    x1 = (x1 > NV_RT_MAX_COORD) ? NV_RT_MAX_COORD : x1;
    y1 = (y1 > NV_RT_MAX_COORD) ? NV_RT_MAX_COORD : y1;
    {
        static uint32_t shown;
        if (__atomic_fetch_add(&shown, 1, __ATOMIC_RELAXED) < NV_BOUNDS_LOG_MAX)
            nv15_logline("3D triangle bounds x %d-%d y %d-%d: RT %08x %08x clip %08x %08x translate %g %g %g, "
                         "pixels x %d-%d y %d-%d, z %u %u %u, fmt %08x\n", x0, x1, y0, y1, h, vv, ch, cv,
                         nv15_f(C3D(g, NV_C3D_VIEWPORT_TRANSLATE(0))), nv15_f(C3D(g, NV_C3D_VIEWPORT_TRANSLATE(1))), nv15_f(C3D(g, NV_C3D_VIEWPORT_TRANSLATE(2))), p[0][0] >> NV_FIX4_SHIFT,
                         p[1][0] >> NV_FIX4_SHIFT, p[0][1] >> NV_FIX4_SHIFT, p[2][1] >> NV_FIX4_SHIFT, zv[0], zv[1], zv[2], rt.fmt);
    }
    t->v[0] = *v[0], t->v[1] = *v[1], t->v[2] = *v[2], t->pv = *pv;
    memcpy(t->p, p, sizeof(p));
    memcpy(t->zv, zv, sizeof(zv));
    memcpy(t->tx, tx, sizeof(t->tx));
    memcpy(t->tw, tw, sizeof(tw));
    t->area = area, t->rt = rt, t->flat = flat;
    t->x0 = x0, t->x1 = x1, t->y0 = y0, t->y1 = y1;
    t->tl[0] = nv15_topleft(p[1], p[2]);
    t->tl[1] = nv15_topleft(p[2], p[0]);
    t->tl[2] = nv15_topleft(p[0], p[1]);
    t->dx[0] = -(int64_t) (p[2][1] - p[1][1]) * NV_FIX4_UNIT;
    t->dx[1] = -(int64_t) (p[0][1] - p[2][1]) * NV_FIX4_UNIT;
    t->dx[2] = -(int64_t) (p[1][1] - p[0][1]) * NV_FIX4_UNIT;
    t->dy[0] = (int64_t) (p[2][0] - p[1][0]) * NV_FIX4_UNIT;
    t->dy[1] = (int64_t) (p[0][0] - p[2][0]) * NV_FIX4_UNIT;
    t->dy[2] = (int64_t) (p[1][0] - p[0][0]) * NV_FIX4_UNIT;
    t->jfn   = NULL;
    return x0 <= x1 && y0 <= y1;
}

/* nv15_3d_setup_tri with a fresh setup part. */
static int
nv15_3d_setup(nv15_t *nv, nv_3d_t *g, const nv_vtx_t *v0, const nv_vtx_t *v1, const nv_vtx_t *v2, const nv_vtx_t *pv,
              nv_tri_t *t)
{
    nv_pre_t pre;

    nv15_3d_setup_pre(nv, g, &pre);
    return nv15_3d_setup_tri(g, &pre, v0, v1, v2, pv, t);
}

/* ---- draw-state key: the state that selects a span JIT block ---- */
typedef struct {
    uint32_t rc_in[4], rc_out[4], rc_final[2]; /* 260-26C, 278-284, 288 28C */
    uint32_t tex[2];                           /* per unit: on, rect, fmt, dxt, min, mag, lod, wrap s and t */
    uint32_t atest, afunc, ztest, zfunc, zwrite, blend, bsrc, bdst, beq, mask, fog;
    uint32_t cfmt, zbpp, flat;
} nv_dkey_t;

/* Draw-state key from the method shadow. */
static void
nv15_3d_dkey(nv_3d_t *g, const nv_tri_t *t, nv_dkey_t *k)
{
    memset(k, 0, sizeof(*k));
    for (int i = 0; i < 4; i++) {
        k->rc_in[i]  = C3D(g, NV_C3D_RC_WORD(i));
        k->rc_out[i] = C3D(g, NV_C3D_RC_OUT_WORD(i));
    }
    k->rc_final[0] = C3D(g, NV_C3D_RC_FINAL0);
    k->rc_final[1] = C3D(g, NV_C3D_RC_FINAL1);
    for (int u = 0; u < NV_C3D_TEX_UNITS; u++) {
        const nv_tex_t *tx = &t->tx[u];

        if (tx->on)
            k->tex[u] = NV_DKEY_TEX_ON | ((uint32_t) tx->rect << NV_DKEY_TEX_RECT_SHIFT)
                      | ((uint32_t) (tx->fmt & 0x1f) << NV_DKEY_TEX_FMT_SHIFT)
                      | ((uint32_t) (tx->dxt & 0x1f) << NV_DKEY_TEX_DXT_SHIFT)
                      | ((uint32_t) (tx->min & 7) << NV_DKEY_TEX_MIN_SHIFT)
                      | ((uint32_t) (tx->mag & 7) << NV_DKEY_TEX_MAG_SHIFT)
                      | ((uint32_t) (tx->lod & 1) << NV_DKEY_TEX_LOD_SHIFT)
                      | ((uint32_t) (tx->wrap_s & 15) << NV_DKEY_TEX_WRAP_S_SHIFT)
                      | ((uint32_t) (tx->wrap_t & 15) << NV_DKEY_TEX_WRAP_T_SHIFT);
    }
    k->atest  = C3D(g, NV_C3D_ALPHA_FUNC_ENABLE);
    k->afunc  = k->atest ? C3D(g, NV_C3D_ALPHA_FUNC_FUNC) : 0;
    k->ztest  = C3D(g, NV_C3D_DEPTH_TEST_ENABLE) && t->rt.zbase >= 0;
    k->zfunc  = k->ztest ? C3D(g, NV_C3D_DEPTH_FUNC) : 0;
    k->zwrite = k->ztest ? !!C3D(g, NV_C3D_DEPTH_WRITE_ENABLE) : 0;
    k->blend  = !!C3D(g, NV_C3D_BLEND_FUNC_ENABLE);
    if (k->blend) {
        k->bsrc = C3D(g, NV_C3D_BLEND_FUNC_SRC);
        k->bdst = C3D(g, NV_C3D_BLEND_FUNC_DST);
        k->beq  = C3D(g, NV_C3D_BLEND_EQUATION);
    }
    k->mask = C3D(g, NV_C3D_COLOR_MASK);
    k->fog  = !!C3D(g, NV_C3D_FOG_ENABLE);
    k->cfmt = t->rt.fmt & NV_RT_FMT_MASK;
    k->zbpp = k->ztest ? (uint32_t) t->rt.zbpp : 0;
    k->flat = (uint32_t) t->flat;
}

/* Draw-state census by pixels: top keys logged every 2^20 triangles and at close. */
#define NV_CENSUS_SLOTS 1024
typedef struct {
    nv_dkey_t k;
    uint64_t  px, tris;
    int       used;
} nv_census_t;
static nv_census_t nv15_census_tab[NV_CENSUS_SLOTS];
static uint64_t    nv15_census_tris, nv15_census_px, nv15_census_lost;

/* Draw-state key hash. */
static uint32_t
nv15_dkey_hash(const nv_dkey_t *k)
{
    const uint8_t *b = (const uint8_t *) k;
    uint32_t       h = NV_FNV_OFFSET;

    for (size_t i = 0; i < sizeof(*k); i++)
        h = (h ^ b[i]) * NV_FNV_PRIME;
    return h;
}

/* TEST_DEBUG: Census: log the busiest draw-state keys. */
static void
nv15_census_dump(const char *why)
{
    int order[NV_CENSUS_SLOTS], n = 0;

    for (int i = 0; i < NV_CENSUS_SLOTS; i++)
        if (nv15_census_tab[i].used)
            order[n++] = i;
    for (int a = 0; a < n; a++)
        for (int b = a + 1; b < n; b++)
            if (nv15_census_tab[order[b]].px > nv15_census_tab[order[a]].px) {
                int x = order[a];
                order[a] = order[b], order[b] = x;
            }
    nv15_logline("3D census %s: %d states, %llu triangles, %llu pixels, %llu triangles in no slot\n", why, n,
                 (unsigned long long) nv15_census_tris, (unsigned long long) nv15_census_px,
                 (unsigned long long) nv15_census_lost);
    for (int a = 0; a < n && a < NV_CENSUS_TOP; a++) {
        const nv_census_t *c = &nv15_census_tab[order[a]];
        const nv_dkey_t   *k = &c->k;

        nv15_logline("3D census %2d: %5.1f%% px %llu tris %llu | rc %08x %08x %08x %08x / %08x %08x %08x %08x | fin %08x %08x"
                     " | tex %08x %08x | at %x %x z %x %x %x/%u bl %x %x %x %x mask %08x fog %u cfmt %u flat %u\n",
                     a, nv15_census_px ? 100.0 * (double) c->px / (double) nv15_census_px : 0.0,
                     (unsigned long long) c->px, (unsigned long long) c->tris, k->rc_in[0], k->rc_in[1], k->rc_in[2],
                     k->rc_in[3], k->rc_out[0], k->rc_out[1], k->rc_out[2], k->rc_out[3], k->rc_final[0],
                     k->rc_final[1], k->tex[0], k->tex[1], k->atest, k->afunc, k->ztest, k->zfunc, k->zwrite, k->zbpp,
                     k->blend, k->bsrc, k->bdst, k->beq, k->mask, k->fog, k->cfmt, k->flat);
    }
}

/* Census: add a triangle's pixels to its key. */
static void
nv15_census_add(const nv_dkey_t *kp, uint32_t h, uint64_t px)
{
    nv_dkey_t k = *kp;

    nv15_census_tris++;
    nv15_census_px += px;
    for (int p = 0; p < NV_CENSUS_PROBES; p++) {
        nv_census_t *c = &nv15_census_tab[(h + p) & (NV_CENSUS_SLOTS - 1)];

        if (!c->used) {
            c->used = 1;
            c->k    = k;
        } else if (memcmp(&c->k, &k, sizeof(k)))
            continue;
        c->px += px;
        c->tris++;
        if (!(nv15_census_tris & ((1u << NV_CENSUS_DUMP_LOG2) - 1)))
            nv15_census_dump("so far");
        return;
    }
    nv15_census_lost++;
}

/* Call census of draw-call scene state, written to nv15_census.txt in the VM dir. NOTES: measurement */
#define NV_CC_SLOTS 4096
#define NV_CC_WORDS 58
#define NV_CC_DROPS 256
#define NV_CC_PROBES 32
#define NV_CC_WRITE_INTERVAL_S 2
#define NV_CC_TEXFMT_KEEP 0xff000fffu /* wrap 31:24 and the low 12 bits; sizes and mip flag out of the key */
#define NV_JIT_PROBES 8      /* hash slots tried for a block */
#define NV_JIT_DUMP_BLOCKS 8 /* first blocks written to nv15_jit_HASH.bin */
typedef struct {
    uint32_t w[NV_CC_WORDS];
    uint64_t calls, vtx, tris, px;
    int      used;
} nv_cc_t;
typedef struct {
    uint32_t m, v;
    uint64_t n;
} nv_cc_drop_t;
static nv_cc_t      nv15_cc_tab[NV_CC_SLOTS];
static nv_cc_drop_t nv15_cc_drops[NV_CC_DROPS];
static int          nv15_cc_ndrops;
static uint64_t     nv15_cc_calls, nv15_cc_lost, nv15_cc_droplost;
static time_t       nv15_cc_written;
static const char  *nv15_cc_names[NV_CC_WORDS] = {
    "prim", "inline", "rt_fmt", "ztest", "zfunc", "zwrite", "atest", "afunc", "blend", "bsrc", "bdst", "beq",
    "mask", "cull", "cull_mode", "front", "light", "light_en", "xform_3e8", "fog", "fog_mode", "fog_src",
    "rc_ia0", "rc_ia1", "rc_ic0", "rc_ic1", "rc_k0", "rc_k1", "rc_oa0", "rc_oa1", "rc_oc0", "rc_oc1", "rc_f0",
    "rc_f1", "tex_en0", "tex_en1", "tex_fmt0", "tex_fmt1", "tex_flt0", "tex_flt1", "tg_s0", "tg_t0", "tg_r0",
    "tg_q0", "tg_s1", "tg_t1", "tg_r1", "tg_q1", "texmat0", "texmat1", "vf0", "vf1", "vf2", "vf3", "vf4", "vf5",
    "vf6", "vf7"
};

/* Call census key from the method shadow. */
static void
nv15_cc_key(const nv_3d_t *g, uint32_t *w)
{
    /* one word each, in the order of nv15_cc_names after prim and inline */
    static const uint16_t m[] = { NV_C3D_RT_FORMAT, NV_C3D_DEPTH_TEST_ENABLE, NV_C3D_DEPTH_FUNC, NV_C3D_DEPTH_WRITE_ENABLE,
                                  NV_C3D_ALPHA_FUNC_ENABLE, NV_C3D_ALPHA_FUNC_FUNC, NV_C3D_BLEND_FUNC_ENABLE,
                                  NV_C3D_BLEND_FUNC_SRC, NV_C3D_BLEND_FUNC_DST, NV_C3D_BLEND_EQUATION, NV_C3D_COLOR_MASK,
                                  NV_C3D_CULL_FACE_ENABLE, NV_C3D_CULL_FACE, NV_C3D_FRONT_FACE, NV_C3D_LIGHTING_ENABLE,
                                  NV_C3D_ENABLED_LIGHTS, NV_C3D_VIEW_MATRIX_ENABLE, NV_C3D_FOG_ENABLE, NV_C3D_FOG_MODE,
                                  NV_C3D_FOG_COORD };
    int                   n = 0;

    w[n++] = g->prim;
    w[n++] = g->inl_on;
    for (unsigned i = 0; i < sizeof(m) / sizeof(m[0]); i++)
        w[n++] = C3D(g, m[i]);
    for (int i = 0; i < NV_C3D_RC_WORDS; i++) /* all twelve combiner words */
        w[n++] = C3D(g, NV_C3D_RC_WORD(i));
    for (int k = 0; k < NV_C3D_TEX_UNITS; k++)
        w[n++] = C3D(g, NV_C3D_TEX_ENABLE(k));
    for (int k = 0; k < NV_C3D_TEX_UNITS; k++)
        w[n++] = C3D(g, NV_C3D_TEX_FORMAT(k)) & NV_CC_TEXFMT_KEEP;
    for (int k = 0; k < NV_C3D_TEX_UNITS; k++)
        w[n++] = C3D(g, NV_C3D_TEX_FILTER(k));
    for (int i = 0; i < NV_C3D_TEX_GEN_SLOTS; i++)
        w[n++] = C3D(g, NV_C3D_TEX_GEN_MODE_ALL(i));
    for (int k = 0; k < NV_C3D_TEX_UNITS; k++)
        w[n++] = C3D(g, NV_C3D_TEX_MATRIX_ENABLE(k));
    for (int i = 0; i < NV_C3D_VTXBUF_SLOTS; i++)
        w[n++] = C3D(g, NV_C3D_VTXBUF_FMT(i));
}

/* Call census: count one unmodelled state met at BEGIN. */
static void
nv15_cc_drop(uint32_t m, uint32_t v)
{
    if (nv15_opt & NV_OPT_CENSUS_OFF)
        return;
    for (int i = 0; i < nv15_cc_ndrops; i++)
        if (nv15_cc_drops[i].m == m && nv15_cc_drops[i].v == v) {
            nv15_cc_drops[i].n++;
            return;
        }
    if (nv15_cc_ndrops == NV_CC_DROPS) {
        nv15_cc_droplost++;
        return;
    }
    nv15_cc_drops[nv15_cc_ndrops].m   = m;
    nv15_cc_drops[nv15_cc_ndrops].v   = v;
    nv15_cc_drops[nv15_cc_ndrops++].n = 1;
}

/* Call census: write nv15_census.txt whole, through a temporary file. */
static void
nv15_cc_write(void)
{
    char  path[1024], tmp[1024];
    FILE *f;

    path_append_filename(path, usr_path, "nv15_census.txt");
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = plat_fopen(tmp, "w");
    if (!f)
        return;
    fprintf(f, "# nv15 census v2\ncalls %llu lost %llu\npx_tris %llu px %llu px_lost %llu\ndrop_lost %llu\nwords",
            (unsigned long long) nv15_cc_calls, (unsigned long long) nv15_cc_lost,
            (unsigned long long) nv15_census_tris, (unsigned long long) nv15_census_px,
            (unsigned long long) nv15_census_lost, (unsigned long long) nv15_cc_droplost);
    for (int i = 0; i < NV_CC_WORDS; i++)
        fprintf(f, " %s", nv15_cc_names[i]);
    fprintf(f, "\n");
    for (int i = 0; i < NV_CC_SLOTS; i++) {
        const nv_cc_t *c = &nv15_cc_tab[i];

        if (!c->used)
            continue;
        fprintf(f, "call %llu %llu %llu %llu", (unsigned long long) c->calls, (unsigned long long) c->vtx,
                (unsigned long long) c->tris, (unsigned long long) c->px);
        for (int j = 0; j < NV_CC_WORDS; j++)
            fprintf(f, " %x", c->w[j]);
        fprintf(f, "\n");
    }
    for (int i = 0; i < nv15_cc_ndrops; i++)
        fprintf(f, "drop %04x %08x %llu\n", nv15_cc_drops[i].m, nv15_cc_drops[i].v,
                (unsigned long long) nv15_cc_drops[i].n);
    for (int i = 0; i < NV_CENSUS_SLOTS; i++) {
        const nv_census_t *c = &nv15_census_tab[i];
        const nv_dkey_t   *k = &c->k;

        if (!c->used)
            continue;
        fprintf(f, "px %llu %llu rc %08x %08x %08x %08x %08x %08x %08x %08x fin %08x %08x tex %08x %08x at %x %x"
                   " z %x %x %x %u bl %x %x %x %x mask %08x fog %u cfmt %u flat %u\n",
                (unsigned long long) c->px, (unsigned long long) c->tris, k->rc_in[0], k->rc_in[1], k->rc_in[2],
                k->rc_in[3], k->rc_out[0], k->rc_out[1], k->rc_out[2], k->rc_out[3], k->rc_final[0], k->rc_final[1],
                k->tex[0], k->tex[1], k->atest, k->afunc, k->ztest, k->zfunc, k->zwrite, k->zbpp, k->blend, k->bsrc,
                k->bdst, k->beq, k->mask, k->fog, k->cfmt, k->flat);
    }
    fclose(f);
    remove(path);
    rename(tmp, path);
}

/* Call census: count a finished draw call; returns its slot + 1, 0 when uncounted. */
static int
nv15_cc_add(const nv_3d_t *g)
{
    uint32_t w[NV_CC_WORDS], h = NV_FNV_OFFSET;
    time_t   now;
    int      slot = 0;

    if (nv15_opt & NV_OPT_CENSUS_OFF)
        return 0;
    nv15_cc_key(g, w);
    for (int i = 0; i < NV_CC_WORDS; i++)
        h = (h ^ w[i]) * NV_FNV_PRIME;
    nv15_cc_calls++;
    for (int p = 0; p < NV_CC_PROBES; p++) {
        nv_cc_t *c = &nv15_cc_tab[(h + p) & (NV_CC_SLOTS - 1)];

        if (!c->used) {
            c->used = 1;
            memcpy(c->w, w, sizeof(w));
        } else if (memcmp(c->w, w, sizeof(w)))
            continue;
        c->calls++;
        c->vtx += g->nvtx;
        c->tris += g->tris;
        c->px += g->pixels;
        slot = (int) ((h + p) & (NV_CC_SLOTS - 1)) + 1;
        goto counted;
    }
    nv15_cc_lost++;
counted:
    now = time(NULL);
    if (now - nv15_cc_written >= NV_CC_WRITE_INTERVAL_S) {
        nv15_cc_written = now;
        nv15_cc_write();
    }
    return slot;
}

/* ---- span JIT: block cache, LRU; refused keys cached as NULL ---- */
#if defined(__x86_64__) || defined(_M_X64)
#    include <86box/vid_nv15_jit_x86_64.h>
#    define NV_JIT_HAVE_BACKEND 1
#else
#    define NV_JIT_HAVE_BACKEND 0
#    define NV_JIT_BLOCK_SIZE   16384
#endif
#define NV_JIT_BLOCKS 512
#define NV_JIT_VMAX   4096

typedef struct {
    nv_dkey_t k;
    uint32_t  h;
    int       valid;
    uint64_t  used;
    uint64_t  seq; /* last render batch using it */
    void (*fn)(void *row);
} nv_jit_block_t;

static nv_jit_block_t *nv15_jit_blocks;
static uint8_t        *nv15_jit_arena;
static uint64_t        nv15_jit_gen, nv15_jit_lookups, nv15_jit_compiles, nv15_jit_rejects, nv15_jit_evictions;

/* Span JIT: read the recompiler option, set up the cache. */
static void
nv15_jit_init(int mode)
{
    nv15_jit_mode = NV_JIT_OFF;
    if (mode == NV_JIT_OFF || !NV_JIT_HAVE_BACKEND || nv15_jit_blocks)
        return;
    nv15_jit_arena = (uint8_t *) plat_mmap((size_t) NV_JIT_BLOCKS * NV_JIT_BLOCK_SIZE, 1, NULL);
    if (!nv15_jit_arena) {
        nv15_logline("3D span JIT: no executable memory, off\n");
        return;
    }
    nv15_jit_blocks = (nv_jit_block_t *) calloc(NV_JIT_BLOCKS, sizeof(nv_jit_block_t));
    nv15_jit_mode   = mode;
    nv15_logline("3D span JIT: %s, %d blocks of %d bytes\n", (mode == NV_JIT_VERIFY) ? "verify" : "on", NV_JIT_BLOCKS,
                 NV_JIT_BLOCK_SIZE);
}

/* Span JIT: free blocks, log stats. */
static void
nv15_jit_close(void)
{
    if (!nv15_jit_blocks)
        return;
    nv15_logline("3D span JIT: %llu lookups, %llu compiled, %llu refused, %llu evicted; verify %llu rows, %llu rows and "
                 "%llu bytes differed\n",
                 (unsigned long long) nv15_jit_lookups, (unsigned long long) nv15_jit_compiles,
                 (unsigned long long) nv15_jit_rejects, (unsigned long long) nv15_jit_evictions,
                 (unsigned long long) nv15_jit_vrows, (unsigned long long) nv15_jit_vbad_rows,
                 (unsigned long long) nv15_jit_vbad_bytes);
    plat_munmap(nv15_jit_arena, (size_t) NV_JIT_BLOCKS * NV_JIT_BLOCK_SIZE);
    free(nv15_jit_blocks);
    nv15_jit_blocks = NULL;
    nv15_jit_arena  = NULL;
    nv15_jit_mode   = NV_JIT_OFF;
}

/* Block for key k, hash h; compiles on miss. NULL if the emitter refuses. */
static void (*nv15_jit_get(const nv_dkey_t *k, uint32_t h))(void *row)
{
    nv_jit_block_t *b, *victim = NULL;
    int             slot = -1;

    if (nv15_jit_mode == NV_JIT_OFF)
        return NULL;
    nv15_jit_lookups++;
    for (int p = 0; p < NV_JIT_PROBES; p++) {
        int i = (int) ((h + (uint32_t) p) & (NV_JIT_BLOCKS - 1));

        b = &nv15_jit_blocks[i];
        if (b->valid && b->h == h && !memcmp(&b->k, k, sizeof(*k))) {
            b->used = ++nv15_jit_gen;
            b->seq  = nv15_rb_fill_seq;
            return b->fn;
        }
        if (!b->valid) {
            if (slot < 0)
                slot = i;
        } else if (!(nv15_rb_on && b->seq > nv15_rb_done_seq) && (!victim || b->used < victim->used))
            victim = b;
    }
    /* all candidates in use by unfinished batches: run interpreted */
    if (slot < 0 && !victim)
        return NULL;
    if (slot < 0) {
        slot = (int) (victim - nv15_jit_blocks);
        nv15_jit_evictions++;
    }
    b        = &nv15_jit_blocks[slot];
    b->k     = *k;
    b->h     = h;
    b->valid = 1;
    b->used  = ++nv15_jit_gen;
    b->seq   = nv15_rb_fill_seq;
    b->fn    = NULL;
#if NV_JIT_HAVE_BACKEND
    {
        uint8_t *code = nv15_jit_arena + (size_t) slot * NV_JIT_BLOCK_SIZE;
        int      len  = nv15_jit_x64_emit(code, NV_JIT_BLOCK_SIZE, k);

        if (len > 0) {
            b->fn = (void (*)(void *)) (void *) code;
            /* first 8 blocks to nv15_jit_HASH.bin: objdump -D -b binary -m i386:x86-64 */
            if (nv15_jit_compiles < NV_JIT_DUMP_BLOCKS) {
                char  name[64], path[1024];
                FILE *f;

                snprintf(name, sizeof(name), "nv15_jit_%08x.bin", h);
                path_append_filename(path, usr_path, name);
                if ((f = plat_fopen(path, "wb"))) {
                    fwrite(code, 1, (size_t) len, f);
                    fclose(f);
                }
                nv15_logline("3D span JIT: compiled %08x, %d bytes, rc %08x %08x %08x %08x / %08x %08x %08x %08x fin "
                             "%08x %08x tex %08x %08x at %x %x z %x %x %x/%u blend %x %x fog %u cfmt %u flat %u\n", h, len,
                             k->rc_in[0], k->rc_in[1], k->rc_in[2], k->rc_in[3], k->rc_out[0], k->rc_out[1],
                             k->rc_out[2], k->rc_out[3], k->rc_final[0], k->rc_final[1], k->tex[0], k->tex[1],
                             k->atest, k->afunc, k->ztest, k->zfunc, k->zwrite, k->zbpp, k->bsrc, k->bdst, k->fog,
                             k->cfmt, k->flat);
            }
            nv15_jit_compiles++;
        } else
            nv15_jit_rejects++;
    }
#endif
    return b->fn;
}

/* TEST_DEBUG: Verify: block draws, bytes saved and restored, interpreter redraws, compare. Interpreter result kept. */
static void
nv15_jit_verify_row(nv15_t *nv, nv_3d_t *g, const nv_tri_t *t, int y, int x0, int x1, int64_t w0, int64_t w1,
                    int64_t w2)
{
    static uint8_t orig[2][NV_JIT_VMAX * 4], jit[2][NV_JIT_VMAX * 4];
    static uint32_t shown;
    const nv_rt_t *rt = &t->rt;
    int            n  = x1 - x0 + 1;
    uint32_t       a[2], len[2];
    uint32_t       px0 = g->pixels, jpx;
    nv_jit_row_t   r = { nv, g, t, nv->svga.vram, nv->vram_size - 1, x0, y, n, { w0, w1, w2 }, 0 };
    uint64_t       bad = 0;

    nv15_jit_row_setup(&r);
    a[0]   = (uint32_t) rt->cbase + (uint32_t) y * rt->cpitch + (uint32_t) (x0 * rt->cbpp);
    len[0] = (uint32_t) (n * rt->cbpp);
    a[1]   = (rt->zbase >= 0) ? (uint32_t) rt->zbase + (uint32_t) y * rt->zpitch + (uint32_t) (x0 * rt->zbpp) : 0;
    len[1] = (rt->zbase >= 0) ? (uint32_t) (n * rt->zbpp) : 0;
    if (n > NV_JIT_VMAX || a[0] + len[0] > nv->vram_size || a[1] + len[1] > nv->vram_size) {
        nv15_3d_span_interp(nv, g, t, y, x0, x1, w0, w1, w2);
        return;
    }
    for (int k = 0; k < 2; k++)
        memcpy(orig[k], &nv->svga.vram[a[k]], len[k]);
    t->jfn(&r);
    jpx = r.pixels;
    for (int k = 0; k < 2; k++) {
        memcpy(jit[k], &nv->svga.vram[a[k]], len[k]);
        memcpy(&nv->svga.vram[a[k]], orig[k], len[k]);
    }
    nv15_3d_span_interp(nv, g, t, y, x0, x1, w0, w1, w2);
    for (int k = 0; k < 2; k++)
        for (uint32_t i = 0; i < len[k]; i++)
            if (jit[k][i] != nv->svga.vram[a[k] + i]) {
                if (shown++ < NV_PROBE_VERIFY_LOG_MAX)
                    nv15_logline("3D span JIT verify: draw %u row %d x %d-%d %s byte %u block %02x interpreter %02x\n",
                                 g->draws, y, x0, x1, k ? "depth" : "colour", i, jit[k][i], nv->svga.vram[a[k] + i]);
                bad++;
            }
    if (jpx != g->pixels - px0 && shown++ < NV_PROBE_VERIFY_LOG_MAX)
        nv15_logline("3D span JIT verify: draw %u row %d x %d-%d block wrote %u pixels, interpreter %u\n", g->draws, y,
                     x0, x1, jpx, g->pixels - px0);
    nv15_jit_vrows++;
    if (bad || jpx != g->pixels - px0)
        nv15_jit_vbad_rows++;
    nv15_jit_vbad_bytes += bad;
    if (!(nv15_jit_vrows & ((1u << 20) - 1)))
        nv15_logline("3D span JIT verify: %llu rows, %llu rows and %llu bytes differed; %llu compiled, %llu refused\n",
                     (unsigned long long) nv15_jit_vrows, (unsigned long long) nv15_jit_vbad_rows,
                     (unsigned long long) nv15_jit_vbad_bytes, (unsigned long long) nv15_jit_compiles,
                     (unsigned long long) nv15_jit_rejects);
}

/* ---- render workers: worker w draws rows y mod n, byte-identical to serial. NOTES: render workers ---- */
#define NV_RB_MAX_WORKERS 16
#define NV_RB_MAX_CMDS    4096
#define NV_RB_SLOTS       6
#define NV_RB_RANGES      8
#define NV_RB_MAX_VIN     (3 * NV_RB_MAX_CMDS + 16)

typedef struct {
    uint32_t m[0x800];
} nv_rb_state_t;

typedef struct {
    nv_tri_t t;
    uint32_t st;  /* index into the batch's states */
    uint32_t rec; /* index into the batch's draw records */
} nv_rb_cmd_t;

/* NV15_OPT 2048: triangle for a worker to clip and set up. */
typedef struct {
    nv_vtx_t v[4];
    uint32_t vi[4]; /* ix set: vertices are batch records transformed by workers */
    uint32_t st, rec;
    int      ix;
    uint32_t chk, chkn, mh, ph; /* NV15_GEOCHECK: emulation-thread setup for comparison */
} nv_rb_geo_t;

/* NV15_OPT 4096: vertex inputs for worker transform. 131072: raw bytes when vf != ~0. */
#define NV_RB_RAW_MAX 64
typedef struct {
    union {
        struct {
            float   pos[4], nor[3], tc[2][4], fog;
            uint8_t col[4], col2[4];
        };
        uint8_t raw[NV_RB_RAW_MAX];
    };
    uint32_t st;
    uint32_t vf;
} nv_rb_vin_t;

/* NV15_OPT 131072: vertex format: slot formats, offsets, current attribs, FOG_COORD. Interned apart. */
typedef struct {
    uint32_t fmt[8];
    uint8_t  off[8];
    uint8_t  cur_col[4], cur_col2[4];
    float    cur_tc[2][4], cur_nor[3], fog0;
} nv_rb_vfmt_t;

/* Bytes a slot of this type and field count reads. */
static uint32_t
nv15_3d_slot_span(uint32_t type, uint32_t fields)
{
    uint32_t f = (fields < 4) ? fields : 4;

    return (type == NV_VTXFMT_TYPE_FLOAT) ? 4 * f : (type == NV_VTXFMT_TYPE_U8) ? f : (f < 4) ? 3 : 4;
}

/* Slot fields from buf: V32_FLOAT, U8_UNORM, or B8G8R8A8_UNORM blue first. */
static void
nv15_3d_slot_decode(uint32_t type, uint32_t fields, const uint8_t *buf, float *out)
{
    uint32_t f = (fields < 4) ? fields : 4;

    for (uint32_t i = 0; i < f; i++) {
        uint32_t w;

        if (type == NV_VTXFMT_TYPE_FLOAT) {
            memcpy(&w, buf + 4 * i, 4);
            out[i] = nv15_f(w);
        } else
            out[i] = buf[(type == NV_VTXFMT_TYPE_U8) ? i : (i < 3) ? 2 - i : 3] / 255.0f;
    }
}

/* Decode raw record v with format vf, as nv15_3d_vtxbuf_vertex does. */
static void
nv15_rb_vin_decode(const nv_rb_vfmt_t *vf, const nv_rb_vin_t *v, nv_rb_vin_t *o)
{
#define NV_VF_FIELDS(s) ((vf->fmt[s] >> 4) & 15)
#define NV_VF_DEC(s, out) nv15_3d_slot_decode(vf->fmt[s] & 15, NV_VF_FIELDS(s), v->raw + vf->off[s], out)
    float c[4] = { 0, 0, 0, 1 }, n4[4];

    o->pos[0] = o->pos[1] = o->pos[2] = 0.0f;
    o->pos[3] = 1.0f;
    if (NV_VF_FIELDS(0)) {
        NV_VF_DEC(0, o->pos);
        if (NV_VF_FIELDS(0) == 4 && !(vf->fmt[0] & NV_VTXFMT_HOMOGENEOUS))
            o->pos[3] = 1.0f;
    }
    if (NV_VF_FIELDS(1)) {
        NV_VF_DEC(1, c);
        for (int i = 0; i < 4; i++)
            o->col[i] = nv15_unorm8(c[i]);
    } else
        memcpy(o->col, vf->cur_col, 4);
    if (NV_VF_FIELDS(2)) {
        float c2[4] = { 0, 0, 0, 1 };

        NV_VF_DEC(2, c2);
        for (int i = 0; i < 4; i++)
            o->col2[i] = nv15_unorm8(c2[i]);
    } else
        memcpy(o->col2, vf->cur_col2, 4);
    memcpy(o->tc, vf->cur_tc, sizeof(o->tc));
    for (int k = 0; k < 2; k++)
        if (NV_VF_FIELDS(3 + k)) {
            float a[4] = { 0, 0, 0, 1 };

            NV_VF_DEC(3 + k, a);
            memcpy(o->tc[k], a, sizeof(a));
        }
    memcpy(n4, vf->cur_nor, sizeof(vf->cur_nor));
    n4[3] = 0.0f;
    if (NV_VF_FIELDS(5))
        NV_VF_DEC(5, n4);
    memcpy(o->nor, n4, sizeof(o->nor));
    o->fog = vf->fog0;
    if (NV_VF_FIELDS(7)) {
        float fg[4] = { vf->fog0, 0, 0, 0 };

        NV_VF_DEC(7, fg);
        o->fog = fg[0];
    } else if (NV_VF_FIELDS(2) == 4)
        o->fog = o->col2[3] / 255.0f;
    o->st = v->st;
    o->vf = ~0u;
#undef NV_VF_DEC
#undef NV_VF_FIELDS
}

/* Record i as fetched inputs: itself, or decoded into tmp. */
static const nv_rb_vin_t *
nv15_rb_vin_get(const nv_rb_vin_t *vin, const nv_rb_vfmt_t *vfs, uint32_t i, nv_rb_vin_t *tmp)
{
    if (vin[i].vf == ~0u)
        return &vin[i];
    nv15_rb_vin_decode(&vfs[vin[i].vf], &vin[i], tmp);
    return tmp;
}

/* Per batch state: setup part, draw-state key, span block. */
typedef struct {
    nv_pre_t  pre;
    nv_dkey_t k;
    uint32_t  h;
    void (*jfn)(void *row);
    int      serial; /* textures can read the RT: triangle path */
} nv_rb_spre_t;

/* A worker's set-up triangles for one batch, in order. */
typedef struct {
    nv_rb_cmd_t        *out;
    uint32_t            n, cap;
    const nv_rb_spre_t *sp;
    uint32_t            st, rec;
} nv_rb_gout_t;

/* NV15_GEOCHECK=1: compare worker setup with emulation-thread setup; log mismatches. */
static int      nv15_geocheck = -1;
static uint64_t nv15_gc_tris, nv15_gc_bad;

/* FNV-1a hash. */
static uint32_t
nv15_fnv(uint32_t h, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *) p;

    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * NV_FNV_PRIME;
    return h;
}

/* Hash of set-up triangles, span blocks excluded. */
static uint32_t
nv15_gc_hash(const nv_rb_cmd_t *c, uint32_t n)
{
    uint32_t h = NV_FNV_OFFSET;

    for (uint32_t i = 0; i < n; i++) {
        nv_tri_t t = c[i].t;

        t.jfn = NULL;
        h     = nv15_fnv(h, &t, sizeof(t));
    }
    return h;
}

/* Draw record in a batch. ended: END inside the batch; the reap sends its nv15.3d.draw event. */
typedef struct {
    uint32_t a, pixels;
    uint32_t draw; /* draw number; g->draws while open */
    int      ended;
    int      cc; /* call census slot + 1, 0 none; the reap adds the draw's late pixels to it */
} nv_rb_rec_t;

static const char *const nv15_rbw_name[NV_RBW_N] = { "next batch after pusher end", "next batch after target change",
                                                     "next batch after texture hazard", "next batch after target hazard",
                                                     "next batch after full batch",
                                                     "next batch after geometry switch",
                                                     "next batch after 2D switch", "non-3D method", "notify", "flip",
                                                     "VRAM access", "draw end", "serial draw",
                                                     "serial draw to swizzled target",
                                                     "serial draw sampling its target", "log", "device",
                                                     "front end before non-3D method",
                                                     "front end before register access",
                                                     "front end before VRAM access", "front end before render state" };

typedef struct nv_rb_worker_t {
    int       id;
    thread_t *thread;
    event_t  *wake;
    nv_3d_t   g;                  /* shadow of the state being drawn, its pixel count */
    uint32_t *pix[NV_RB_SLOTS];   /* written pixels per draw record of each slot */
    uint32_t *tri[NV_RB_SLOTS];   /* triangles set up per draw record of each slot */
    uint32_t  npix[NV_RB_SLOTS];
    uint32_t  clip[NV_RB_SLOTS];  /* triangles clipped in each slot */
    nv_rb_gout_t gout[NV_RB_SLOTS];
    uint64_t  fin;                /* the last batch it finished */
    uint32_t  woke;
    uint64_t  idle[4];            /* ns waiting: batch, barrier batch, vertex and triangle stage barriers */
} nv_rb_worker_t;

/* NV15_OPT 262144: queued solid rect. Row y belongs to worker y mod n, as for triangles. */
#define NV_RB_MAX_RECTS 256
typedef struct {
    int64_t  base;
    uint32_t pitch, c, lo, hi;
    int      bpp, x0, x1, y0, y1;
} nv_rb_rect_t;

/* Batch VRAM extents, hi exclusive */
typedef struct {
    int      wr_valid;
    uint32_t c_lo, c_hi, z_lo, z_hi; /* bytes it writes, colour and depth apart */
    int      rd_valid;
    uint32_t t_lo, t_hi; /* bytes its textures and palettes can read */
    int      nt;         /* NV15_OPT 16: as nt sorted ranges */
    uint32_t tl[NV_RB_RANGES + 1], th[NV_RB_RANGES + 1];
} nv_rb_ext_t;

/* Submitted batch in slot seq mod NV_RB_SLOTS until reaped */
typedef struct {
    nv_rb_cmd_t   *cmds;
    uint32_t       ncmd;
    nv_rb_geo_t   *geo; /* NV15_OPT 2048: triangles to set up, in place of cmds */
    uint32_t       ngeo;
    nv_rb_vin_t   *vin; /* NV15_OPT 4096: vertex records, workers transform into vout */
    nv_vtx_t      *vout;
    uint32_t       nvin;
    nv_rb_vfmt_t  *vf; /* NV15_OPT 131072: vertex formats of its raw records */
    uint32_t       capvf;
    nv_rb_rect_t  *rect; /* NV15_OPT 262144: solid rects only */
    uint32_t       nrect;
    nv_rb_state_t *st;
    nv_rb_spre_t  *spre;
    uint32_t       capst;
    nv_rb_rec_t   *rec;
    uint32_t       nrec, caprec;
    uint64_t       seq;
    int            open;    /* the draw open at submit has triangles in it */
    int            barrier; /* started only once every earlier batch is done */
    int            rt_valid;
    nv_rt_t        rt;
    nv_rb_ext_t    x;
    int            ndone; /* workers done with it */
    int            gdone; /* workers done setting up its triangles */
    int            vdone; /* workers done transforming its vertex records */
    int            pdone, rdone; /* compute backend: workers at the batch, workers past its triangle dispatch */
    int            gpu;          /* compute backend drew its triangles */
    int            gpu_async;    /* its dispatch is in flight; the completion thread finishes the batch */
    uint64_t       tr_sub;       /* NV15_TRACE: ns at its dispatch submit */
    uint32_t       tr_n;         /* NV15_TRACE: triangles in its dispatch */
    uint32_t      *gpu_pix;      /* pixel counts the dispatch adds to at completion */
    uint32_t       gpu_lo[2], gpu_len[2]; /* colour and depth extents it writes, marked changed at completion */
    uint8_t       *gv_buf[2];    /* triangle verify: kernel bytes of colour and depth extents, for the merge */
    uint32_t       gv_lo[2], gv_len[2];
} nv_rb_slot_t;

typedef struct {
    int            n, run, verify, depth;
    uint64_t       v_flushes, v_bytes, v_bad; /* verify: batches checked, bytes compared, bytes that differed */
    uint8_t       *v_save[2], *v_mt[2];
    uint32_t       v_lo[2], v_len[2];
    uint64_t       submits, waits[NV_RBW_N], stalls[NV_RBW_N]; /* waits that found workers still drawing */
    nv15_t        *nv;
    /* the batch being filled */
    nv_rb_cmd_t   *cmds;
    uint32_t       ncmd;
    nv_rb_geo_t   *geo;
    uint32_t       ngeo;
    nv_rb_vin_t   *vin;
    uint32_t       nvin;
    nv_rb_vfmt_t  *vf;
    uint32_t       nvf, capvf;
    uint64_t       vf_gen; /* nv15_vf_gen of format nvf - 1, 0 if not current */
    /* NV15_OPT 262144: rect batch being filled, extents, barrier */
    nv_rb_rect_t  *rect;
    uint32_t       nrect;
    nv_rb_ext_t    rx;
    int            rbar;
    uint32_t       hold[4], hmask; /* open primitive's held vertex records, see nv15_rb_ix */
    nv_rb_state_t *st;
    nv_rb_spre_t  *spre;
    uint32_t       nst, capst;
    nv_rb_spre_t   cpre; /* current state's, made at mgen and DMA epoch */
    uint32_t       cpre_gen;
    int            cpre_valid;
    nv_rb_rec_t   *rec;
    uint32_t       nrec, caprec;
    int            cur_rec; /* open draw record, -1 if none in batch */
    int            rt_valid;
    nv_rt_t        rt;
    nv_rb_ext_t    x;
    int            barrier;
    /* NV15_OPT 16384: hazard check cache for the current state */
    int            hz_ok, hz_hit;
    uint32_t       hz_gen;
    uint64_t       hz_epoch, hz_posted;
    /* NV15_OPT 32768: union of submitted batch writes, and writes or samples */
    int            qu_valid;
    uint32_t       qu_wlo, qu_whi, qu_alo, qu_ahi;
    /* batch seqs: posted, done_all, reaped; open_seq has the open draw */
    nv_rb_slot_t   q[NV_RB_SLOTS];
    uint64_t       posted, done_all, reaped, open_seq;
    struct {
        uint32_t draw, px, tris;
        int      used;
    } pend[NV_RB_PEND_SLOTS]; /* pixels/triangles reaped for ended draws, by draw number */
    event_t       *done; /* batch done on every worker */
    /* compute backend completion: worker 0 queues the seqs of batches whose dispatch is in flight, in order */
    thread_t      *gpu_thread;
    event_t       *gpu_ev;
    uint64_t       gq[NV_RB_SLOTS];
    uint32_t       gq_head, gq_tail;
    int            gpu_pend, gpu_run;
    int            flip_pending; /* NV15_OPT 1024: flip to flip_val waits for batch flip_seq */
    uint32_t       flip_val;
    uint64_t       flip_seq;
    nv_rb_worker_t w[NV_RB_MAX_WORKERS];
    uint64_t       t0;           /* ns at last stats line or pool start */
    uint64_t       idle_last[4]; /* workers' idle counts at that time */
} nv_rb_t;

static nv_rb_t *nv15_rb;
static uint32_t nv15_rbm_cnt[256][2]; /* non-3D method flushes by class, below 0x100 or not */
static int      nv15_rb_dirty = 1; /* method shadow changed since last interned copy */
static uint64_t nv15_vf_gen   = 1; /* bumps on per-vertex methods and snapshot load */
static uint32_t nv15_rb_mgen;      /* changes of shadow the pixel stage reads */
static uint32_t nv15_rb_gq;        /* triangles of this draw sent for worker setup */
static _Thread_local nv_rb_gout_t *nv15_gout; /* worker setting up triangles: output list */
static void nv15_3d_tri(nv15_t *nv, nv_3d_t *g, const nv_vtx_t *v0, const nv_vtx_t *v1, const nv_vtx_t *v2,
                        const nv_vtx_t *pv);
static void nv15_3d_xform(nv_3d_t *g, const float *pos, const float *nor, const uint8_t *col, const uint8_t *col2,
                          const float tc[2][4], float vfog, nv_vtx_t *o);

/* Real-time ns for worker idle counts. */
static uint64_t
nv15_ns(void)
{
    struct timespec ts;

    timespec_get(&ts, TIME_UTC);
    return (uint64_t) ts.tv_sec * 1000000000u + (uint64_t) ts.tv_nsec;
}

/* Host time the emulation thread spends in the stub, by cause. NOTES: measurement */
#define NV_PERF_TEXT_MAX 4096 /* bytes of the perf RMM space text, RMM's largest dev.read */
static struct {
    uint64_t t0;
    uint64_t wait_ns[NV_RBW_N], wait_n[NV_RBW_N], stall_n[NV_RBW_N];
    uint64_t reap_ns, pusher_ns, pusher_n;
    uint64_t ring_yield_n; /* pusher stops on a full batch ring, NV15_OPT 1048576 */
    uint64_t idle0[4]; /* the workers' idle totals at the reset */
} nv15_perf;

/* NV15_TRACE=1: timeline of the stub's threads, written as nv15.trace.json in the VM dir. NOTES: measurement */
#define NV_TR_MAX        (1u << 19)
#define NV_TR_PUSHER_MIN 5000 /* ns: shorter pusher runs are left out */
enum { NV_TRL_EMU, NV_TRL_GPU, NV_TRL_DEV, NV_TRL_WORKER0 };
enum { NV_TRK_NONE, NV_TRK_PUSHER, NV_TRK_WAIT, NV_TRK_MERGE, NV_TRK_SERIAL, NV_TRK_SUBMIT, NV_TRK_FLIP,
       NV_TRK_DISPATCH, NV_TRK_DEVICE, NV_TRK_BATCH };
typedef struct {
    uint64_t t0, t1;
    uint32_t arg, arg2;
    uint8_t  lane, cause, kind; /* kind last, with release: 0 while the event is being written */
} nv_tr_ev_t;
static nv_tr_ev_t *nv15_tr;
static uint32_t    nv15_tr_n;
static int         nv15_tr_on = -1;

static int
nv15_tr_enabled(void)
{
    if (nv15_tr_on < 0) {
        nv15_tr_on = getenv("NV15_TRACE") && atoi(getenv("NV15_TRACE"));
        if (nv15_tr_on && !(nv15_tr = (nv_tr_ev_t *) calloc(NV_TR_MAX, sizeof(nv_tr_ev_t))))
            nv15_tr_on = 0;
    }
    return nv15_tr_on;
}

/* One event; t1 == t0 is an instant. Any thread. */
static void
nv15_tr_add(int lane, int kind, int cause, uint64_t t0, uint64_t t1, uint32_t arg, uint32_t arg2)
{
    uint32_t    i;
    nv_tr_ev_t *e;

    if (nv15_tr_on <= 0)
        return;
    i = __atomic_fetch_add(&nv15_tr_n, 1, __ATOMIC_RELAXED);
    if (i >= NV_TR_MAX)
        return;
    e = &nv15_tr[i];
    __atomic_store_n(&e->kind, NV_TRK_NONE, __ATOMIC_RELAXED);
    e->t0 = t0, e->t1 = t1, e->arg = arg, e->arg2 = arg2;
    e->lane = (uint8_t) lane, e->cause = (uint8_t) cause;
    __atomic_store_n(&e->kind, (uint8_t) kind, __ATOMIC_RELEASE);
}

static void
nv15_tr_reset(void)
{
    if (nv15_tr_enabled())
        __atomic_store_n(&nv15_tr_n, 0, __ATOMIC_RELEASE);
}

/* Barrier: wait for every worker on counter c; wait counted in idle count i. */
static void
nv15_rb_barrier(nv_rb_t *rb, nv_rb_worker_t *w, int *c, int i)
{
    if (__atomic_add_fetch(c, 1, __ATOMIC_ACQ_REL) == rb->n) {
        for (int j = 0; j < rb->n; j++)
            if (j != w->id)
                thread_set_event(rb->w[j].wake);
    } else {
        uint64_t t = nv15_ns();

        while (__atomic_load_n(c, __ATOMIC_ACQUIRE) < rb->n) {
            thread_wait_event(w->wake, -1);
            thread_reset_event(w->wake);
        }
        __atomic_add_fetch(&w->idle[i], nv15_ns() - t, __ATOMIC_RELAXED);
    }
}

/* Mark batch s done on every worker and wake the others. NOTES: render workers */
static void
nv15_rb_fin(nv_rb_t *rb, nv_rb_slot_t *q, uint64_t s, int self)
{
    if (__atomic_add_fetch(&q->ndone, 1, __ATOMIC_ACQ_REL) != rb->n + q->gpu_async)
        return;
    __atomic_store_n(&rb->done_all, s, __ATOMIC_RELEASE);
    /* workers held at a barrier batch or behind a dispatch wait here */
    for (int i = 0; i < rb->n; i++)
        if (i != self)
            thread_set_event(rb->w[i].wake);
    thread_set_event(rb->done);
}

/* Before worker w writes rows of batch s on the CPU, wait for every earlier batch while a dispatch is in flight. */
static void
nv15_rb_gpu_behind(nv_rb_t *rb, nv_rb_worker_t *w, uint64_t s)
{
    uint64_t t;

    if (!__atomic_load_n(&rb->gpu_pend, __ATOMIC_ACQUIRE) || __atomic_load_n(&rb->done_all, __ATOMIC_ACQUIRE) + 1 >= s)
        return;
    t = nv15_ns();
    while (__atomic_load_n(&rb->done_all, __ATOMIC_ACQUIRE) + 1 < s) {
        thread_wait_event(w->wake, NV_RB_WAKE_MS);
        thread_reset_event(w->wake);
    }
    __atomic_add_fetch(&w->idle[1], nv15_ns() - t, __ATOMIC_RELAXED);
}

/* Row stage: worker w draws its rows, y mod n, of commands c[0..n). */
static void
nv15_rb_draw_cmds(nv_rb_t *rb, nv_rb_worker_t *w, const nv_rb_slot_t *q, const nv_rb_cmd_t *c, uint32_t n,
                  uint32_t *pix)
{
    uint32_t cur = ~0u;

    for (uint32_t i = 0; i < n; i++, c++) {
        int y = c->t.y0 + ((w->id - c->t.y0 % rb->n) + rb->n) % rb->n;

        if (y > c->t.y1)
            continue;
        if (c->st != cur) {
            memcpy(w->g.m, q->st[c->st].m, sizeof(w->g.m));
            cur = c->st;
        }
        w->g.pixels = 0;
        for (; y <= c->t.y1; y += rb->n)
            nv15_3d_row(rb->nv, &w->g, &c->t, y);
        pix[c->rec] += w->g.pixels;
    }
}

/* Vulkan compute backend, NULL when off */
static nv15_gpu_t *nv15_gpu;
/* With the compute backend a rect batch orders against the batches around it. NOTES: render workers */
static int nv15_rb_gpu_fence;

/* The batch's rects as the compute backend takes them. Returns 0 when one cannot go: a negative base or a base or
   pitch that is not a multiple of the pixel size. */
static int
nv15_rb_gpu_rects(const nv_rb_slot_t *q)
{
    nv15_gpu_rect_t g[NV_RB_MAX_RECTS];

    for (uint32_t i = 0; i < q->nrect; i++) {
        const nv_rb_rect_t *r = &q->rect[i];

        if (r->base < 0 || r->base > 0xffffffffLL || (r->base % r->bpp) || (r->pitch % (uint32_t) r->bpp))
            return 0;
        g[i].base  = (uint32_t) r->base;
        g[i].pitch = r->pitch;
        g[i].pat   = (r->bpp == 1) ? r->c * 0x01010101u : (r->bpp == 2) ? (r->c | (r->c << 16)) : r->c;
        g[i].x0b   = (uint32_t) r->x0 * (uint32_t) r->bpp;
        g[i].x1b   = (uint32_t) r->x1 * (uint32_t) r->bpp;
        g[i].y0    = (uint32_t) r->y0;
        g[i].y1    = (uint32_t) r->y1;
        g[i].pad   = 0;
    }
    return nv15_gpu_rects(nv15_gpu, g, q->nrect);
}

/* Worker w fills its rows of the batch's solid rects. NOTES: render workers */
static void
nv15_rb_draw_rects(nv_rb_t *rb, nv_rb_worker_t *w, const nv_rb_slot_t *q)
{
    int id = w->id, n_w = rb->n;

    if (nv15_gpu) {
        if (id || nv15_rb_gpu_rects(q))
            return;
        n_w = 1;
    }
    for (uint32_t i = 0; i < q->nrect; i++) {
        const nv_rb_rect_t *r = &q->rect[i];
        uint32_t            n = (uint32_t) (r->x1 - r->x0);

        for (int y = r->y0 + ((id - r->y0 % n_w) + n_w) % n_w; y < r->y1; y += n_w) {
            uint8_t *v = &rb->nv->svga.vram[(uint32_t) r->base + (uint32_t) y * r->pitch + (uint32_t) r->x0 * r->bpp];

            if (r->bpp == 1)
                memset(v, (int) r->c, n);
            else if (r->bpp == 2)
                for (uint32_t k = 0; k < n; k++)
                    ((uint16_t *) v)[k] = (uint16_t) r->c;
            else
                for (uint32_t k = 0; k < n; k++)
                    ((uint32_t *) v)[k] = r->c;
        }
    }
}

/* NV15_GPU_TEX=0 keeps textured triangles on the render workers */
static int nv15_gpu_tex = -1;
static int nv15_gpu_vmode; /* NV15_GPU_* the backend was brought up in */

/* Pixel-stage registers of draw state m for the triangle kernel */
static void
nv15_rb_gpu_state(const uint32_t *m, nv15_gpu_state_t *o)
{
#define NV_M(r) m[(r) >> 2]
    memset(o, 0, sizeof(*o));
    for (int k = 0; k < 2; k++) {
        o->ia[k] = NV_M(NV_C3D_RC_WORD(k));
        o->ic[k] = NV_M(NV_C3D_RC_IN_RGB(k));
        o->kc[k] = NV_M(NV_C3D_RC_COLOR(k));
        o->oa[k] = NV_M(NV_C3D_RC_OUT_ALPHA(k));
        o->oc[k] = NV_M(NV_C3D_RC_OUT_RGB(k));
    }
    o->f0     = NV_M(NV_C3D_RC_FINAL0);
    o->f1     = NV_M(NV_C3D_RC_FINAL1);
    o->fogc   = NV_M(NV_C3D_FOG_COLOR);
    o->fogon  = NV_M(NV_C3D_FOG_ENABLE) != 0;
    o->atest  = NV_M(NV_C3D_ALPHA_FUNC_ENABLE);
    o->afunc  = NV_M(NV_C3D_ALPHA_FUNC_FUNC);
    o->aref   = NV_M(NV_C3D_ALPHA_FUNC_REF);
    o->ztest  = NV_M(NV_C3D_DEPTH_TEST_ENABLE);
    o->zfunc  = NV_M(NV_C3D_DEPTH_FUNC);
    o->zwrite = NV_M(NV_C3D_DEPTH_WRITE_ENABLE);
    o->blend  = NV_M(NV_C3D_BLEND_FUNC_ENABLE);
    o->bsf    = NV_M(NV_C3D_BLEND_FUNC_SRC);
    o->bdf    = NV_M(NV_C3D_BLEND_FUNC_DST);
    o->bkc    = NV_M(NV_C3D_BLEND_COLOR);
    o->beq    = NV_M(NV_C3D_BLEND_EQUATION);
    o->mask   = NV_M(NV_C3D_COLOR_MASK);
#undef NV_M
}

static uint32_t
nv15_rgba32(const uint8_t *c)
{
    return c[0] | ((uint32_t) c[1] << 8) | ((uint32_t) c[2] << 16) | ((uint32_t) c[3] << 24);
}

/* Set-up triangle t as the kernel reads it. Returns 0 when the kernel cannot take it: a surface not aligned to its
   pixel size, or past 4 GB. */
static int
nv15_rb_gpu_tri(const nv_tri_t *t, uint32_t st, uint32_t rec, nv15_gpu_tri_t *o)
{
    const nv_rt_t *rt = &t->rt;

    if (rt->cbase < 0 || rt->cbase > 0xffffffffLL || (rt->cbase % rt->cbpp)
        || (!rt->swz && (rt->cpitch % (uint32_t) rt->cbpp)))
        return 0;
    if (rt->zbase >= 0
        && (rt->zbase > 0xffffffffLL || (rt->zbase % rt->zbpp) || (!rt->swz && (rt->zpitch % (uint32_t) rt->zbpp))))
        return 0;
    o->area  = t->area;
    o->flags = 0;
    for (int i = 0; i < 3; i++) {
        o->dx[i]   = t->dx[i];
        o->dy[i]   = t->dy[i];
        o->p[2 * i]     = t->p[i][0];
        o->p[2 * i + 1] = t->p[i][1];
        o->zv[i]   = t->zv[i];
        o->col[i]  = nv15_rgba32(t->v[i].col);
        o->col2[i] = nv15_rgba32(t->v[i].col2);
        o->fog[i]  = t->v[i].fog;
        o->w[i]    = t->v[i].w;
        for (int k = 0; k < 2; k++)
            for (int c = 0; c < 3; c++)
                memcpy(&o->tw[6 * i + 3 * k + c], &t->tw[i][k][c], 8);
    }
    for (int k = 0; k < 2; k++) {
        int fuv = 1;

        for (int i = 0; i < 3; i++)
            for (int c = 0; c < 3; c++) {
                double d = t->tw[i][k][c], a = fabs(d);
                float  h = (float) d;
                int    j = 6 * i + 3 * k + c;

                o->twf[2 * j]     = h;
                o->twf[2 * j + 1] = (float) (d - (double) h);
                if (!(d == 0.0 || (a >= 0x1p-50 && a <= 0x1p50)))
                    fuv = 0;
            }
        o->flags |= fuv ? (NV15_GPU_TRI_FUV0 << k) : 0;
    }
    o->x0    = t->x0, o->x1 = t->x1, o->y0 = t->y0, o->y1 = t->y1;
    o->flags |= (t->flat ? NV15_GPU_TRI_FLAT : 0) | (t->wbuf ? NV15_GPU_TRI_WBUF : 0)
             | (t->tl[0] ? NV15_GPU_TRI_TL0 : 0) | (t->tl[1] ? NV15_GPU_TRI_TL0 << 1 : 0)
             | (t->tl[2] ? NV15_GPU_TRI_TL0 << 2 : 0) | ((rt->zbase < 0) ? NV15_GPU_TRI_NOZ : 0);
    o->st     = st;
    o->rec    = rec;
    o->pcol   = nv15_rgba32(t->pv.col);
    o->pcol2  = nv15_rgba32(t->pv.col2);
    o->wz[0]  = t->wz[0];
    o->wz[1]  = t->wz[1];
    o->cbase  = (uint32_t) rt->cbase;
    o->zbase  = (rt->zbase >= 0) ? (uint32_t) rt->zbase : 0;
    o->fmt    = rt->fmt;
    o->cpitch = rt->cpitch;
    o->zpitch = rt->zpitch;
    o->cbpp   = (uint32_t) rt->cbpp;
    o->zbpp   = (uint32_t) rt->zbpp;
    o->swz    = (uint32_t) rt->swz;
    o->lw     = (uint32_t) rt->lw;
    o->lh     = (uint32_t) rt->lh;
    for (int k = 0; k < NV_C3D_TEX_UNITS; k++) {
        const nv_tex_t *x = &t->tx[k];
        nv15_gpu_tex_t *y = &o->tx[k];

        y->on = x->on, y->rect = x->rect, y->fmt = x->fmt, y->bpp = x->bpp, y->lw = x->lw, y->lh = x->lh;
        y->w = x->w, y->h = x->h, y->wrap_s = x->wrap_s, y->wrap_t = x->wrap_t, y->min = x->min, y->mag = x->mag;
        y->lod = x->lod, y->maxlev = x->maxlev, y->minlod = x->minlod, y->bias = x->bias, y->dxt = x->dxt;
        y->pitch = x->pitch, y->base = x->base, y->pal = x->pal;
        memcpy(y->lofs, x->lofs, sizeof(y->lofs));
    }
    return 1;
}

/* Queue batch q's triangles on the compute backend; 0 when the workers draw them. NOTES: render workers */
static int
nv15_rb_gpu_tris(nv_rb_t *rb, nv_rb_slot_t *q, int k_s, uint32_t *pix)
{
    static uint32_t  *smap;
    static uint32_t   scap;
    nv15_gpu_tri_t   *tb = nv15_gpu_tri_buf(nv15_gpu, k_s);
    nv15_gpu_state_t *sb = nv15_gpu_state_buf(nv15_gpu, k_s);
    uint32_t          n = 0, ns = 0, used[NV15_GPU_MAX_STATES];
    int               x0 = NV_RT_MAX_COORD + 1, y0 = NV_RT_MAX_COORD + 1, x1 = -1, y1 = -1, ok = 1, verify;
    const uint32_t   *cnt;
    uint8_t          *save[2] = { NULL, NULL };
    uint32_t          lo[2], len[2];
    nv15_t           *nv = rb->nv;

    if (!tb || !sb || nv15_pixprobe_on || !q->x.wr_valid || q->nrec > NV15_GPU_MAX_RECS)
        return 0;
    if (nv15_gpu_tex < 0)
        nv15_gpu_tex = !getenv("NV15_GPU_TEX") || atoi(getenv("NV15_GPU_TEX"));
    for (int j = 0; ok && j < (q->ngeo ? rb->n : 1); j++) {
        const nv_rb_cmd_t *c  = q->ngeo ? rb->w[j].gout[k_s].out : q->cmds;
        uint32_t           nc = q->ngeo ? rb->w[j].gout[k_s].n : q->ncmd;

        for (uint32_t i = 0; ok && i < nc; i++, c++) {
            const nv_tri_t *t = &c->t;

            if (n == NV15_GPU_MAX_TRIS || (!nv15_gpu_tex && (t->tx[0].on || t->tx[1].on))) {
                ok = 0;
                break;
            }
            if (c->st >= scap) {
                uint32_t  nc2 = (c->st + 1 > 2 * scap) ? c->st + 1 : 2 * scap;
                uint32_t *m   = (uint32_t *) realloc(smap, sizeof(uint32_t) * nc2);

                if (!m) {
                    ok = 0;
                    break;
                }
                memset(m + scap, 0xff, sizeof(uint32_t) * (nc2 - scap));
                smap = m, scap = nc2;
            }
            if (smap[c->st] == ~0u) {
                if (ns == NV15_GPU_MAX_STATES) {
                    ok = 0;
                    break;
                }
                nv15_rb_gpu_state(q->st[c->st].m, &sb[ns]);
                used[ns]    = c->st;
                smap[c->st] = ns++;
            }
            if (!nv15_rb_gpu_tri(t, smap[c->st], c->rec, &tb[n])) {
                ok = 0;
                break;
            }
            n++;
            x0 = (t->x0 < x0) ? t->x0 : x0, x1 = (t->x1 > x1) ? t->x1 : x1;
            y0 = (t->y0 < y0) ? t->y0 : y0, y1 = (t->y1 > y1) ? t->y1 : y1;
        }
    }
    for (uint32_t i = 0; i < ns; i++)
        smap[used[i]] = ~0u;
    if (!ok || !n)
        return 0;
    verify = nv15_gpu_vmode == NV15_GPU_VERIFY;
    lo[0] = q->x.c_lo, len[0] = q->x.c_hi - q->x.c_lo;
    lo[1] = q->x.z_lo, len[1] = (q->x.z_hi > q->x.z_lo) ? q->x.z_hi - q->x.z_lo : 0;
    for (int k = 0; k < 2; k++)
        if (lo[k] + (uint64_t) len[k] > nv->vram_size)
            return 0;
    if (!verify) {
        /* in flight: the completion thread adds the pixels, marks the pages and finishes the batch */
        if (!nv15_gpu_tris_submit(nv15_gpu, k_s, n, q->nrec, x0, y0, x1, y1))
            return 0;
        q->gpu_pix = pix;
        for (int k = 0; k < 2; k++)
            q->gpu_lo[k] = lo[k], q->gpu_len[k] = len[k];
        q->tr_sub    = (nv15_tr_on > 0) ? nv15_ns() : 0;
        q->tr_n      = n;
        q->gpu_async = 1;
        __atomic_add_fetch(&rb->gpu_pend, 1, __ATOMIC_ACQ_REL);
        rb->gq[rb->gq_head % NV_RB_SLOTS] = q->seq;
        __atomic_store_n(&rb->gq_head, rb->gq_head + 1, __ATOMIC_RELEASE);
        thread_set_event(rb->gpu_ev);
        return 1;
    }
    for (int k = 0; k < 2; k++)
        if (len[k] && (save[k] = (uint8_t *) malloc(len[k])))
            memcpy(save[k], &nv->svga.vram[lo[k]], len[k]);
    if (!nv15_gpu_tris(nv15_gpu, k_s, n, q->nrec, x0, y0, x1, y1, &cnt)) {
        free(save[0]);
        free(save[1]);
        return 0;
    }
    /* verify: the kernel's bytes go to the merge, VRAM back as it was, depth then colour if they overlap */
    for (int k = 0; k < 2; k++) {
        q->gv_lo[k]  = lo[k];
        q->gv_len[k] = 0;
        if (save[k] && (q->gv_buf[k] = (uint8_t *) malloc(len[k]))) {
            memcpy(q->gv_buf[k], &nv->svga.vram[lo[k]], len[k]);
            q->gv_len[k] = len[k];
        }
    }
    for (int k = 1; k >= 0; k--)
        if (save[k]) {
            memcpy(&nv->svga.vram[lo[k]], save[k], len[k]);
            free(save[k]);
        }
    return 0;
}

/* Completion thread: in queue order, waits for each in-flight dispatch, adds its pixels, marks its pages changed
   and finishes the batch. At close it drains what is queued. */
static void
nv15_rb_gpu_reaper(void *priv)
{
    nv_rb_t *rb = (nv_rb_t *) priv;

    for (;;) {
        uint32_t t = rb->gq_tail;

        if (t == __atomic_load_n(&rb->gq_head, __ATOMIC_ACQUIRE)) {
            if (!__atomic_load_n(&rb->gpu_run, __ATOMIC_ACQUIRE))
                break;
            thread_wait_event(rb->gpu_ev, -1);
            thread_reset_event(rb->gpu_ev);
            continue;
        }
        {
            uint64_t        s   = rb->gq[t % NV_RB_SLOTS];
            nv_rb_slot_t   *q   = &rb->q[s % NV_RB_SLOTS];
            const uint32_t *cnt = nv15_gpu_tris_wait(nv15_gpu, (int) (s % NV_RB_SLOTS));

            if (q->tr_sub) {
                uint64_t td = nv15_ns(), dev = nv15_gpu_device_ns(nv15_gpu, (int) (s % NV_RB_SLOTS));

                nv15_tr_add(NV_TRL_GPU, NV_TRK_DISPATCH, 0, q->tr_sub, td, (uint32_t) s, q->tr_n);
                if (dev && dev <= td)
                    nv15_tr_add(NV_TRL_DEV, NV_TRK_DEVICE, 0, td - dev, td, (uint32_t) s, q->tr_n);
            }
            for (uint32_t r = 0; r < q->nrec; r++)
                q->gpu_pix[r] += cnt[r];
            for (int k = 0; k < 2; k++)
                if (q->gpu_len[k])
                    for (uint32_t pg = q->gpu_lo[k] >> NV_VRAM_PAGE_SHIFT; pg <= (q->gpu_lo[k] + q->gpu_len[k] - 1) >> NV_VRAM_PAGE_SHIFT; pg++)
                        rb->nv->svga.changedvram[pg] = changeframecount;
            rb->gq_tail = t + 1;
            /* gpu_pend falls only after done_all may have reached s, so a worker that finds it 0 cannot finish a
               later batch before done_all reaches s */
            nv15_rb_fin(rb, q, s, -1);
            __atomic_sub_fetch(&rb->gpu_pend, 1, __ATOMIC_ACQ_REL);
        }
    }
}

/* TEST_DEBUG: Triangle verify at the merge: the workers' bytes against the kernel's. */
static void
nv15_rb_gpu_check(nv15_t *nv, nv_rb_slot_t *q)
{
    static uint64_t shown;
    uint64_t        bad = 0, bytes = 0;

    for (int k = 0; k < 2; k++) {
        if (!q->gv_buf[k])
            continue;
        for (uint32_t b = 0; b < q->gv_len[k]; b++)
            if (q->gv_buf[k][b] != nv->svga.vram[q->gv_lo[k] + b]) {
                if (shown++ < NV_PROBE_VERIFY_LOG_MAX)
                    nv15_logline("NV15 GPU: triangle verify: %s byte %08x kernel %02x workers %02x, batch %llu of %u "
                                 "triangles\n",
                                 k ? "depth" : "colour", q->gv_lo[k] + b, q->gv_buf[k][b],
                                 nv->svga.vram[q->gv_lo[k] + b], (unsigned long long) q->seq, q->ncmd + q->ngeo);
                bad++;
            }
        bytes += q->gv_len[k];
        free(q->gv_buf[k]);
        q->gv_buf[k] = NULL;
        q->gv_len[k] = 0;
    }
    nv15_gpu_tri_verified(nv15_gpu, bytes, bad);
}

/* TEST_DEBUG: Render worker thread: per batch, vertex, triangle, then row stage. */
static void
nv15_rb_worker(void *priv)
{
    nv_rb_worker_t *w  = (nv_rb_worker_t *) priv;
    nv_rb_t        *rb = nv15_rb;

    nv15_in_worker = 1;
    for (;;) {
        uint64_t s = w->fin + 1;

        if (!__atomic_load_n(&rb->run, __ATOMIC_ACQUIRE))
            break;
        if (s <= __atomic_load_n(&rb->posted, __ATOMIC_ACQUIRE)) {
            nv_rb_slot_t *q = &rb->q[s % NV_RB_SLOTS];

            if (!q->barrier || __atomic_load_n(&rb->done_all, __ATOMIC_ACQUIRE) + 1 >= s) {
                int       k_s = (int) (s % NV_RB_SLOTS);
                uint32_t *pix = w->pix[k_s];
                uint64_t  tb  = (nv15_tr_on > 0) ? nv15_ns() : 0;

                w->woke++;
                nv15_dxt_gen = s;
                if (q->nrect)
                    nv15_rb_draw_rects(rb, w, q);
                else if (q->ngeo) {
                    /* Triangle stage: this worker's share, then a barrier. */
                    nv_rb_gout_t *o = &w->gout[k_s];
                    uint32_t      a = (uint32_t) ((uint64_t) q->ngeo * w->id / rb->n);
                    uint32_t      b = (uint32_t) ((uint64_t) q->ngeo * (w->id + 1) / rb->n);
                    uint32_t      cur = ~0u, c0 = w->g.clipped, n0;

                    if (q->nvin) {
                        /* Vertex stage: this worker's share, then a barrier. */
                        uint32_t va = (uint32_t) ((uint64_t) q->nvin * w->id / rb->n);
                        uint32_t vb = (uint32_t) ((uint64_t) q->nvin * (w->id + 1) / rb->n);

                        for (uint32_t i = va; i < vb; i++) {
                            nv_rb_vin_t        tmp;
                            const nv_rb_vin_t *v = nv15_rb_vin_get(q->vin, q->vf, i, &tmp);

                            if (v->st != cur) {
                                memcpy(w->g.m, q->st[v->st].m, sizeof(w->g.m));
                                cur = v->st;
                            }
                            nv15_3d_xform(&w->g, v->pos, v->nor, v->col, v->col2, (const float (*)[4]) v->tc, v->fog,
                                          &q->vout[i]);
                        }
                        nv15_rb_barrier(rb, w, &q->vdone, 2);
                        cur = ~0u;
                    }
                    o->n      = 0;
                    nv15_gout = o;
                    for (uint32_t i = a; i < b; i++) {
                        const nv_rb_geo_t *gc = &q->geo[i];
                        uint32_t           t0 = w->g.tris;

                        if (gc->st != cur) {
                            memcpy(w->g.m, q->st[gc->st].m, sizeof(w->g.m));
                            cur    = gc->st;
                            o->sp  = &q->spre[gc->st];
                        }
                        o->st  = gc->st;
                        o->rec = gc->rec;
                        n0     = o->n;
                        if (gc->ix)
                            nv15_3d_tri(rb->nv, &w->g, &q->vout[gc->vi[0]], &q->vout[gc->vi[1]], &q->vout[gc->vi[2]],
                                        &q->vout[gc->vi[3]]);
                        else
                            nv15_3d_tri(rb->nv, &w->g, &gc->v[0], &gc->v[1], &gc->v[2], &gc->v[3]);
                        w->tri[k_s][gc->rec] += w->g.tris - t0;
                        if (nv15_geocheck > 0 && gc->chkn != ~0u) {
                            uint32_t h = nv15_gc_hash(o->out + n0, o->n - n0);

                            __atomic_add_fetch(&nv15_gc_tris, 1, __ATOMIC_RELAXED);
                            if (h != gc->chk || o->n - n0 != gc->chkn) {
                                const nv_rb_spre_t *sq = &q->spre[gc->st];
                                int ms = nv15_fnv(NV_FNV_OFFSET, q->st[gc->st].m, sizeof(q->st[gc->st].m)) == gc->mh;
                                int ps = nv15_fnv(NV_FNV_OFFSET, &sq->pre, sizeof(sq->pre)) == gc->ph;

                                if (__atomic_add_fetch(&nv15_gc_bad, 1, __ATOMIC_RELAXED) <= NV_RB_GEOCHECK_LOG_MAX)
                                    nv15_logline("3D geometry check: batch %llu triangle %u of draw %u, state %u: "
                                                 "workers %u set-up triangles hash %08x, emulation thread %u hash "
                                                 "%08x; interned state %s, setup part %s\n",
                                                 (unsigned long long) s, i, q->rec[gc->rec].draw, gc->st,
                                                 o->n - n0, h, gc->chkn, gc->chk, ms ? "matches" : "differs",
                                                 ps ? "matches" : "differs");
                            }
                        }
                    }
                    nv15_gout     = NULL;
                    w->clip[k_s] = w->g.clipped - c0;
                    nv15_rb_barrier(rb, w, &q->gdone, 3);
                    if (nv15_gpu) {
                        /* every worker is past the batch before: worker 0 may draw every row */
                        if (!w->id)
                            q->gpu = nv15_rb_gpu_tris(rb, q, k_s, pix);
                        nv15_rb_barrier(rb, w, &q->rdone, 3);
                    }
                    if (!q->gpu) {
                        nv15_rb_gpu_behind(rb, w, s);
                        for (int j = 0; j < rb->n; j++)
                            nv15_rb_draw_cmds(rb, w, q, rb->w[j].gout[k_s].out, rb->w[j].gout[k_s].n, pix);
                    }
                } else {
                    if (nv15_gpu) {
                        nv15_rb_barrier(rb, w, &q->pdone, 3);
                        if (!w->id)
                            q->gpu = nv15_rb_gpu_tris(rb, q, k_s, pix);
                        nv15_rb_barrier(rb, w, &q->rdone, 3);
                    }
                    if (!q->gpu) {
                        nv15_rb_gpu_behind(rb, w, s);
                        nv15_rb_draw_cmds(rb, w, q, q->cmds, q->ncmd, pix);
                    }
                }
                if (tb)
                    nv15_tr_add(NV_TRL_WORKER0 + w->id, NV_TRK_BATCH, q->nrect ? 2 : q->ngeo ? 1 : 0, tb, nv15_ns(),
                                (uint32_t) s, q->nrect ? q->nrect : q->ncmd + q->ngeo);
                __atomic_store_n(&w->fin, s, __ATOMIC_RELEASE);
                nv15_rb_fin(rb, q, s, w->id);
                continue;
            }
        }
        {
            /* nothing posted, or barrier batch waiting on earlier ones */
            uint64_t t = nv15_ns();
            int      i = s <= __atomic_load_n(&rb->posted, __ATOMIC_ACQUIRE);

            thread_wait_event(w->wake, -1);
            thread_reset_event(w->wake);
            __atomic_add_fetch(&w->idle[i], nv15_ns() - t, __ATOMIC_RELAXED);
        }
    }
}

/* Read gap cache: reads in lo..hi miss every batch submitted up to posted. */
static struct {
    uint64_t posted;
    uint32_t lo, hi;
    int      valid;
} nv15_rbgap;

/* Start the worker pool: Render threads option, NV15_OPT. */
static void
nv15_rb_init(nv15_t *nv, int n, int verify)
{
    nv_rb_t *rb;

    if (n > NV_RB_MAX_WORKERS)
        n = NV_RB_MAX_WORKERS;
    if (n <= 1 || nv15_rb)
        return;
    rb          = (nv_rb_t *) calloc(1, sizeof(nv_rb_t));
    rb->n       = n;
    rb->run     = 1;
    rb->verify  = verify;
    nv15_geocheck = getenv("NV15_GEOCHECK") && atoi(getenv("NV15_GEOCHECK"));
    if (nv15_geocheck)
        nv15_logline("3D geometry check: on\n");
    rb->depth   = !(nv15_opt & NV_OPT_DEEP_BATCHES) ? 1 : (nv15_opt & NV_OPT_SIX_BATCHES) ? NV_RB_SLOTS : 3;
    rb->nv      = nv;
    rb->cur_rec = -1;
    rb->cmds    = (nv_rb_cmd_t *) malloc(sizeof(nv_rb_cmd_t) * NV_RB_MAX_CMDS);
    rb->geo     = (nv_rb_geo_t *) malloc(sizeof(nv_rb_geo_t) * NV_RB_MAX_CMDS);
    for (int k = 0; k < NV_RB_SLOTS; k++) {
        rb->q[k].cmds = (nv_rb_cmd_t *) malloc(sizeof(nv_rb_cmd_t) * NV_RB_MAX_CMDS);
        rb->q[k].geo  = (nv_rb_geo_t *) malloc(sizeof(nv_rb_geo_t) * NV_RB_MAX_CMDS);
        rb->q[k].vin  = (nv_rb_vin_t *) malloc(sizeof(nv_rb_vin_t) * NV_RB_MAX_VIN);
        rb->q[k].vout = (nv_vtx_t *) malloc(sizeof(nv_vtx_t) * NV_RB_MAX_VIN);
    }
    rb->vin = (nv_rb_vin_t *) malloc(sizeof(nv_rb_vin_t) * NV_RB_MAX_VIN);
    rb->posted = rb->done_all = rb->reaped = nv15_rb_fill_seq - 1;
    nv15_rbgap.valid = 0;
    rb->done   = thread_create_event();
    rb->t0     = nv15_ns();
    if (nv15_gpu) {
        rb->gpu_run    = 1;
        rb->gpu_ev     = thread_create_event();
        rb->gpu_thread = thread_create_named(nv15_rb_gpu_reaper, rb, "nv15_gpu_done");
    }
    nv15_rb    = rb;
    nv15_rb_on = 1;
    for (int i = 0; i < n; i++) {
        nv_rb_worker_t *w = &rb->w[i];

        w->id     = i;
        w->fin    = rb->posted;
        w->wake   = thread_create_event();
        w->thread = thread_create_named(nv15_rb_worker, w, "nv15_rast");
    }
}

/* The workers' idle totals by cause, summed over workers. */
static void
nv15_perf_idle(uint64_t tot[4])
{
    nv_rb_t *rb = nv15_rb;

    for (int c = 0; c < 4; c++)
        tot[c] = 0;
    for (int i = 0; rb && i < rb->n; i++)
        for (int c = 0; c < 4; c++)
            tot[c] += __atomic_load_n(&rb->w[i].idle[c], __ATOMIC_RELAXED);
}

/* Zero the timing; the workers' idle totals are kept as the new base. */
static void
nv15_perf_reset(void)
{
    memset(&nv15_perf, 0, sizeof(nv15_perf));
    __atomic_store_n(&nv15_a3d_busy_ns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&nv15_a3d_n, 0, __ATOMIC_RELAXED);
    nv15_perf_idle(nv15_perf.idle0);
    nv15_perf.t0 = nv15_ns();
    nv15_gpu_perf_reset(nv15_gpu);
    nv15_tr_reset();
}

/* The timing since the last reset as key=value lines, cause names with _ for spaces. Returns the length. */
static int
nv15_perf_text(char *buf, int size)
{
    static const char *const iname[4] = { "no_batch", "barrier_batch", "vertex_barrier", "triangle_barrier" };
    uint64_t                 idle[4];
    int                      n = 0;

    if (!nv15_perf.t0)
        nv15_perf_reset();
    nv15_perf_idle(idle);
    n += snprintf(buf + n, size - n, "nv15.perf=1\nhost_ns=%llu\nnv15_opt=%d\nworkers=%d\npusher_ns=%llu\n"
                                     "pusher_n=%llu\nreap_ns=%llu\nring_yield_n=%llu\n",
                  (unsigned long long) (nv15_ns() - nv15_perf.t0), nv15_opt, nv15_rb ? nv15_rb->n : 0,
                  (unsigned long long) nv15_perf.pusher_ns, (unsigned long long) nv15_perf.pusher_n,
                  (unsigned long long) nv15_perf.reap_ns, (unsigned long long) nv15_perf.ring_yield_n);
    for (int c = 0; c < NV_RBW_N && n < size; c++) {
        char key[64];
        int  k;

        if (!nv15_perf.wait_n[c])
            continue;
        for (k = 0; nv15_rbw_name[c][k] && k < (int) sizeof(key) - 1; k++)
            key[k] = (nv15_rbw_name[c][k] == ' ') ? '_' : nv15_rbw_name[c][k];
        key[k] = 0;
        n += snprintf(buf + n, size - n, "wait.%s.ns=%llu\nwait.%s.n=%llu\nwait.%s.stalled=%llu\n", key,
                      (unsigned long long) nv15_perf.wait_ns[c], key, (unsigned long long) nv15_perf.wait_n[c], key,
                      (unsigned long long) nv15_perf.stall_n[c]);
    }
    if (nv15_a3d_on && n < size)
        n += snprintf(buf + n, size - n, "a3d_busy_ns=%llu\na3d_n=%llu\n",
                      (unsigned long long) __atomic_load_n(&nv15_a3d_busy_ns, __ATOMIC_RELAXED),
                      (unsigned long long) __atomic_load_n(&nv15_a3d_n, __ATOMIC_RELAXED));
    for (int c = 0; c < 4 && n < size; c++)
        n += snprintf(buf + n, size - n, "worker_idle.%s.ns=%llu\n", iname[c],
                      (unsigned long long) (idle[c] - nv15_perf.idle0[c]));
    if (n < size)
        n += nv15_gpu_perf_text(nv15_gpu, buf + n, size - n);
    return (n < size) ? n : size - 1;
}

/* NV15_TRACE: write nv15.trace.json, ts and dur in us from the perf reset. */
static void
nv15_tr_write(void)
{
    static const char *const kname[] = { "", "pusher", "wait", "merge", "serial draw", "submit", "flip",
                                         "dispatch", "device", "batch" };
    static const char *const bname[] = { "triangles", "geometry", "rects" };
    char                     path[1024], tmp[1024];
    FILE                    *f;
    uint32_t                 n = __atomic_load_n(&nv15_tr_n, __ATOMIC_ACQUIRE), lost = 0;
    uint64_t                 t0 = nv15_perf.t0;
    int                      first = 1;

    if (nv15_tr_on <= 0)
        return;
    if (n > NV_TR_MAX)
        lost = n - NV_TR_MAX, n = NV_TR_MAX;
    path_append_filename(path, usr_path, "nv15.trace.json");
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (!(f = plat_fopen(tmp, "w")))
        return;
    fprintf(f, "{\"displayTimeUnit\":\"ms\",\"otherData\":{\"nv15_opt\":%d,\"events\":%u,\"lost\":%u},"
               "\"traceEvents\":[\n", nv15_opt, n, lost);
#define NV_TR_SEP (first ? (first = 0, "") : ",\n")
    fprintf(f, "%s{\"ph\":\"M\",\"pid\":1,\"tid\":%d,\"name\":\"thread_name\",\"args\":{\"name\":\"emulation thread\"}}",
            NV_TR_SEP, NV_TRL_EMU);
    fprintf(f, "%s{\"ph\":\"M\",\"pid\":1,\"tid\":%d,\"name\":\"thread_name\",\"args\":{\"name\":\"GPU dispatch, "
               "submit to done\"}}", NV_TR_SEP, NV_TRL_GPU);
    fprintf(f, "%s{\"ph\":\"M\",\"pid\":1,\"tid\":%d,\"name\":\"thread_name\",\"args\":{\"name\":\"GPU device time, "
               "ending at completion\"}}", NV_TR_SEP, NV_TRL_DEV);
    for (int i = 0; nv15_rb && i < nv15_rb->n; i++)
        fprintf(f, "%s{\"ph\":\"M\",\"pid\":1,\"tid\":%d,\"name\":\"thread_name\",\"args\":{\"name\":\"render worker "
                   "%d\"}}", NV_TR_SEP, NV_TRL_WORKER0 + i, i);
    for (uint32_t i = 0; i < n; i++) {
        const nv_tr_ev_t *e = &nv15_tr[i];
        int               k = __atomic_load_n(&e->kind, __ATOMIC_ACQUIRE);
        double            ts, dur;
        const char       *name;

        if (k == NV_TRK_NONE || k > NV_TRK_BATCH || e->t0 < t0 || e->t1 < e->t0)
            continue;
        ts  = (double) (e->t0 - t0) / 1e3;
        dur = (double) (e->t1 - e->t0) / 1e3;
        name = (k == NV_TRK_WAIT || k == NV_TRK_SUBMIT || k == NV_TRK_SERIAL) && e->cause < NV_RBW_N
               ? nv15_rbw_name[e->cause] : (k == NV_TRK_BATCH && e->cause < 3) ? bname[e->cause] : kname[k];
        if (k == NV_TRK_SUBMIT || k == NV_TRK_FLIP)
            fprintf(f, "%s{\"ph\":\"i\",\"s\":\"t\",\"pid\":1,\"tid\":%d,\"ts\":%.3f,\"cat\":\"%s\",\"name\":\"%s %s\","
                       "\"args\":{\"seq\":%u,\"n\":%u}}", NV_TR_SEP, e->lane, ts, kname[k], kname[k],
                    (k == NV_TRK_SUBMIT) ? name : "", e->arg, e->arg2);
        else
            fprintf(f, "%s{\"ph\":\"X\",\"pid\":1,\"tid\":%d,\"ts\":%.3f,\"dur\":%.3f,\"cat\":\"%s\",\"name\":\"%s%s\","
                       "\"args\":{\"seq\":%u,\"n\":%u}}", NV_TR_SEP, e->lane, ts, dur, kname[k],
                    (k == NV_TRK_WAIT) ? "wait: " : (k == NV_TRK_SERIAL) ? "CPU raster: " : "", name, e->arg, e->arg2);
    }
#undef NV_TR_SEP
    fprintf(f, "\n]}\n");
    fclose(f);
    rename(tmp, path);
}

/* TEST_DEBUG: Periodic worker stats log line. */
static void
nv15_rb_stats(void)
{
    nv_rb_t *rb = nv15_rb;
    char     buf[1024];
    int      n = 0;

    for (int c = 0; c < NV_RBW_N; c++)
        if (rb->waits[c])
            n += snprintf(buf + n, sizeof(buf) - n, "%s%s %llu, %llu stalled", n ? "; " : "", nv15_rbw_name[c],
                          (unsigned long long) rb->waits[c], (unsigned long long) rb->stalls[c]);
    nv15_logline("3D render workers: %llu batches, depth %d; waits by cause: %s\n", (unsigned long long) rb->submits,
                 rb->depth, n ? buf : "none");
    {
        /* emulation thread time since the perf reset: blocked by cause, merging, in the pusher */
        uint64_t host = nv15_perf.t0 ? nv15_ns() - nv15_perf.t0 : 0, blocked = 0;

        n = 0;
        for (int c = 0; c < NV_RBW_N; c++)
            if (nv15_perf.wait_n[c]) {
                blocked += nv15_perf.wait_ns[c];
                n += snprintf(buf + n, sizeof(buf) - n, "; %s %.1f ms", nv15_rbw_name[c],
                              (double) nv15_perf.wait_ns[c] / 1e6);
            }
        if (host)
            nv15_logline("3D perf: emulation thread over %.1f s: blocked %.1f%%, merging %.1f%%, in the pusher %.1f%%%s\n",
                         (double) host / 1e9, 100.0 * (double) blocked / (double) host,
                         100.0 * (double) nv15_perf.reap_ns / (double) host,
                         100.0 * (double) nv15_perf.pusher_ns / (double) host, buf);
    }
    nv15_gpu_stats(nv15_gpu);
    if (nv15_geocheck > 0)
        nv15_logline("3D geometry check: %llu triangles checked, %llu differed\n",
                     (unsigned long long) __atomic_load_n(&nv15_gc_tris, __ATOMIC_RELAXED),
                     (unsigned long long) __atomic_load_n(&nv15_gc_bad, __ATOMIC_RELAXED));
    {
        /* worker time shares since the last line: idle by cause, rest working */
        static const char *const iname[4] = { "no batch", "barrier batch", "vertex barrier", "triangle barrier" };
        uint64_t                 now = nv15_ns(), wall = now - rb->t0, tot[4] = { 0 };

        for (int i = 0; i < rb->n; i++)
            for (int c = 0; c < 4; c++)
                tot[c] += __atomic_load_n(&rb->w[i].idle[c], __ATOMIC_RELAXED);
        for (int c = 0; c < 4; c++) {
            uint64_t t = tot[c];

            tot[c] -= rb->idle_last[c];
            rb->idle_last[c] = t;
        }
        rb->t0 = now;
        if (wall) {
            double all = (double) wall * rb->n, busy = all;

            n = 0;
            for (int c = 0; c < 4; c++) {
                busy -= (double) tot[c];
                n += snprintf(buf + n, sizeof(buf) - n, "; %s %.1f%%", iname[c], 100.0 * (double) tot[c] / all);
            }
            nv15_logline("3D render workers: %d workers over %.1f s: working %.1f%%%s\n", rb->n, (double) wall / 1e9,
                         100.0 * busy / all, buf);
        }
    }
    /* top 8 non-3D method flushes by class and range */
    {
        uint8_t used[512] = { 0 };

        n = 0;
        for (int k = 0; k < 8; k++) {
            int best = -1;

            for (int e = 0; e < 512; e++)
                if (!used[e] && nv15_rbm_cnt[e >> 1][e & 1]
                    && (best < 0 || nv15_rbm_cnt[e >> 1][e & 1] > nv15_rbm_cnt[best >> 1][best & 1]))
                    best = e;
            if (best < 0)
                break;
            used[best] = 1;
            n += snprintf(buf + n, sizeof(buf) - n, "%sclass %03x %s %u", n ? "; " : "", best >> 1,
                          (best & 1) ? "object methods" : "class methods", nv15_rbm_cnt[best >> 1][best & 1]);
        }
    }
    if (n)
        nv15_logline("3D render workers: non-3D method flushes by class: %s\n", buf);
}

/* Stop the worker pool. */
static void
nv15_rb_close(void)
{
    nv_rb_t *rb = nv15_rb;

    if (!rb)
        return;
    nv15_rb_stats();
    __atomic_store_n(&rb->run, 0, __ATOMIC_RELEASE);
    for (int i = 0; i < rb->n; i++)
        thread_set_event(rb->w[i].wake);
    for (int i = 0; i < rb->n; i++) {
        thread_wait(rb->w[i].thread);
        thread_destroy_event(rb->w[i].wake);
        for (int k = 0; k < NV_RB_SLOTS; k++) {
            free(rb->w[i].pix[k]);
            free(rb->w[i].tri[k]);
            free(rb->w[i].gout[k].out);
        }
    }
    if (rb->gpu_thread) {
        __atomic_store_n(&rb->gpu_run, 0, __ATOMIC_RELEASE);
        thread_set_event(rb->gpu_ev);
        thread_wait(rb->gpu_thread);
        thread_destroy_event(rb->gpu_ev);
    }
    thread_destroy_event(rb->done);
    free(rb->cmds);
    free(rb->geo);
    free(rb->vin);
    free(rb->vf);
    free(rb->st);
    free(rb->spre);
    free(rb->rec);
    free(rb->rect);
    for (int k = 0; k < NV_RB_SLOTS; k++) {
        free(rb->q[k].rect);
        free(rb->q[k].cmds);
        free(rb->q[k].geo);
        free(rb->q[k].vin);
        free(rb->q[k].vout);
        free(rb->q[k].vf);
        free(rb->q[k].st);
        free(rb->q[k].spre);
        free(rb->q[k].rec);
    }
    free(rb);
    nv15_rb    = NULL;
    nv15_rb_on = 0;
}

/* Waits until every worker has finished batch seq. */
static void
nv15_rb_wait_done(nv_rb_t *rb, uint64_t seq, int cause)
{
    /* gpu_pace charges waits of the emulation thread; the pusher times its own */
    uint64_t t0 = (nv15_pace_on && is_cpu_thread && !nv15_pace_in_pusher) ? plat_get_ns() : 0;

    for (int s = 1; __atomic_load_n(&rb->done_all, __ATOMIC_ACQUIRE) < seq; s++) {
        thread_wait_event(rb->done, NV_RB_DONE_WAIT_MS);
        thread_reset_event(rb->done);
        /* batch not done in 10 s: report once with worker states */
        if (s == NV_RB_STUCK_SLICES)
            for (int i = 0; i < rb->n; i++)
                nv15_logline("3D render workers: batch %llu not done after 10 s, worker %d finished %llu, woke %u, "
                             "cause %s\n", (unsigned long long) seq, i,
                             (unsigned long long) __atomic_load_n(&rb->w[i].fin, __ATOMIC_ACQUIRE), rb->w[i].woke,
                             nv15_rbw_name[cause]);
    }
    if (t0)
        nv15_pace_wait_ns += plat_get_ns() - t0;
}

/* TEST_DEBUG: Merge finished batch q: pixel counts, draw events. Render verify compares a serial redraw. */
static void
nv15_rb_merge(nv15_t *nv, nv_rb_slot_t *q)
{
    nv_rb_t *rb  = nv15_rb;
    int      k_s = (int) (q->seq % NV_RB_SLOTS);

    if (rb->verify) {
        /* Render verify: save worker bytes, restore, redraw serially, compare. Serial result kept. */
        static nv_3d_t vg;
        uint32_t       cur = ~0u;
        uint64_t       bad = 0;
        uint32_t      *lo = rb->v_lo, *len = rb->v_len;

        for (int k = 0; k < 2; k++)
            if (len[k]) {
                memcpy(rb->v_mt[k], &nv->svga.vram[lo[k]], len[k]);
                memcpy(&nv->svga.vram[lo[k]], rb->v_save[k], len[k]);
            }
        nv15_in_worker = 1;
        for (int j = 0; j < (q->ngeo ? rb->n : 1); j++) {
            const nv_rb_cmd_t *c = q->ngeo ? rb->w[j].gout[k_s].out : q->cmds;
            uint32_t           n = q->ngeo ? rb->w[j].gout[k_s].n : q->ncmd;

            for (uint32_t i = 0; i < n; i++, c++) {
                if (c->st != cur) {
                    memcpy(vg.m, q->st[c->st].m, sizeof(vg.m));
                    cur = c->st;
                }
                for (int y = c->t.y0; y <= c->t.y1; y++)
                    nv15_3d_row(nv, &vg, &c->t, y);
            }
        }
        nv15_in_worker = 0;
        for (int k = 0; k < 2; k++) {
            for (uint32_t b = 0; b < len[k]; b++)
                if (rb->v_mt[k][b] != nv->svga.vram[lo[k] + b]) {
                    if (rb->v_bad + bad < NV_PROBE_VERIFY_LOG_MAX)
                        nv15_logline("3D render verify: %s byte %08x workers %02x serial %02x, batch of %u triangles\n",
                                     k ? "depth" : "colour", lo[k] + b, rb->v_mt[k][b], nv->svga.vram[lo[k] + b],
                                     q->ncmd + q->ngeo);
                    bad++;
                }
            rb->v_bytes += len[k];
            free(rb->v_save[k]);
            free(rb->v_mt[k]);
            rb->v_save[k] = rb->v_mt[k] = NULL;
            len[k]                      = 0;
        }
        rb->v_bad += bad;
        if (!(rb->v_flushes++ & (NV_RB_VERIFY_LOG_EVERY - 1)) || bad)
            nv15_logline("3D render verify: %llu batches, %llu bytes compared, %llu differed\n",
                         (unsigned long long) rb->v_flushes, (unsigned long long) rb->v_bytes,
                         (unsigned long long) rb->v_bad);
    }
    if (q->gv_buf[0] || q->gv_buf[1])
        nv15_rb_gpu_check(nv, q);
    for (uint32_t i = 0; i < q->nrect; i++)
        for (uint32_t pg = q->rect[i].lo >> NV_VRAM_PAGE_SHIFT; pg <= (q->rect[i].hi - 1) >> NV_VRAM_PAGE_SHIFT; pg++)
            nv->svga.changedvram[pg] = changeframecount;
    q->nrect = 0;
    if (q->ngeo)
        for (int i = 0; i < rb->n; i++)
            nv->c3d.clipped += rb->w[i].clip[k_s];
    for (uint32_t r = 0; r < q->nrec; r++) {
        const nv_rb_rec_t *rc = &q->rec[r];
        uint32_t           px = 0, tris = 0, e = rc->draw & (NV_RB_PEND_SLOTS - 1);

        for (int i = 0; i < rb->n; i++) {
            px += rb->w[i].pix[k_s][r];
            if (q->ngeo)
                tris += rb->w[i].tri[k_s][r];
        }
        if (rc->ended) {
            if (rb->pend[e].used && rb->pend[e].draw == rc->draw) {
                px += rb->pend[e].px;
                tris += rb->pend[e].tris;
                rb->pend[e].used = 0;
            }
            RMM_DEV_EVENT("nv15.3d.draw", (rc->a & 0xff000000) | ((rc->a + tris) & 0xffffff), rc->pixels + px);
            if (rc->cc)
                nv15_cc_tab[rc->cc - 1].px += px;
        } else if (rc->draw == nv->c3d.draws) {
            nv->c3d.pixels += px;
            nv->c3d.tris += tris;
        } else {
            if (!rb->pend[e].used || rb->pend[e].draw != rc->draw) {
                if (rb->pend[e].used)
                    nv15_logline("3D render workers: pixels owed to draw %u dropped for draw %u\n", rb->pend[e].draw,
                                 rc->draw);
                rb->pend[e].used = 1;
                rb->pend[e].draw = rc->draw;
                rb->pend[e].px   = 0;
                rb->pend[e].tris = 0;
            }
            rb->pend[e].px += px;
            rb->pend[e].tris += tris;
        }
    }
    q->ncmd = q->ngeo = q->nvin = q->nrec = 0;
    q->open           = 0;
}

/* Grow range lo..hi to include a..b. */
static void
nv15_rb_qu_add(uint32_t *lo, uint32_t *hi, uint32_t a, uint32_t b)
{
    if (b <= a)
        return;
    if (*hi <= *lo)
        *lo = a, *hi = b;
    else {
        if (a < *lo)
            *lo = a;
        if (b > *hi)
            *hi = b;
    }
}

/* Rebuild the union of submitted batch extents for nv15_rb_touch. */
static void
nv15_rb_qu_build(nv_rb_t *rb)
{
    uint32_t wl = 0, wh = 0, al = 0, ah = 0;

    for (uint64_t s = rb->reaped + 1; s <= rb->posted; s++) {
        const nv_rb_ext_t *x = &rb->q[s % NV_RB_SLOTS].x;

        if (x->wr_valid) {
            nv15_rb_qu_add(&wl, &wh, x->c_lo, x->c_hi);
            nv15_rb_qu_add(&wl, &wh, x->z_lo, x->z_hi);
        }
        if (x->rd_valid)
            nv15_rb_qu_add(&al, &ah, x->t_lo, x->t_hi);
    }
    nv15_rb_qu_add(&al, &ah, wl, wh);
    rb->qu_wlo = wl, rb->qu_whi = wh, rb->qu_alo = al, rb->qu_ahi = ah;
    rb->qu_valid = 1;
}

/* Merges every batch the workers have finished, up to batch upto. */
static void
nv15_rb_reap(nv15_t *nv, uint64_t upto)
{
    nv_rb_t *rb   = nv15_rb;
    uint64_t done = __atomic_load_n(&rb->done_all, __ATOMIC_ACQUIRE);

    if (upto > done)
        upto = done;
    if (rb->reaped < upto) {
        while (rb->reaped < upto) {
            rb->reaped++;
            nv15_rb_merge(nv, &rb->q[rb->reaped % NV_RB_SLOTS]);
            nv15_rb_done_seq = rb->reaped;
        }
        nv15_rb_qu_build(rb);
    }
    nv15_rb_busy = rb->posted > rb->reaped;
    /* the flip latch changes CRTC timing, so the 3D front end leaves it to the next vblank */
    if (rb->flip_pending && rb->reaped >= rb->flip_seq && !nv15_on_a3d) {
        rb->flip_pending = 0;
        nv15_crtc_flip(nv, rb->flip_val, 0);
    }
}

/* Vblank start: latch a flip whose batches are finished. */
static void
nv15_rb_vblank(nv15_t *nv)
{
    nv_rb_t *rb = nv15_rb;

    /* only the emulation thread sets flip_pending */
    if (!rb || !rb->flip_pending)
        return;
    nv15_a3d_drain(NV_RBW_A3D_OTHER);
    if (rb && rb->flip_pending && __atomic_load_n(&rb->done_all, __ATOMIC_ACQUIRE) >= rb->flip_seq)
        nv15_rb_reap(nv, rb->flip_seq);
}

/* Waits for the submitted batches up to batch seq and merges them. */
static void
nv15_rb_wait_upto(nv15_t *nv, uint64_t seq, int cause)
{
    nv_rb_t *rb = nv15_rb;

    nv15_a3d_drain(NV_RBW_A3D_OTHER);
    if (!rb || !nv15_rb_busy || seq <= rb->reaped)
        return;
    if (seq > rb->posted)
        seq = rb->posted;
    rb->waits[cause]++;
    if (__atomic_load_n(&rb->done_all, __ATOMIC_ACQUIRE) < seq) {
        rb->stalls[cause]++;
        nv15_perf.stall_n[cause]++;
    }
    {
        uint64_t t = nv15_ns(), t1;

        uint64_t t2;

        nv15_rb_wait_done(rb, seq, cause);
        t1 = nv15_ns();
        nv15_rb_reap(nv, seq);
        t2 = nv15_ns();
        nv15_perf.wait_ns[cause] += t1 - t;
        nv15_perf.wait_n[cause]++;
        nv15_perf.reap_ns += t2 - t1;
        nv15_tr_add(NV_TRL_EMU, NV_TRK_WAIT, cause, t, t1, (uint32_t) seq, 0);
        nv15_tr_add(NV_TRL_EMU, NV_TRK_MERGE, 0, t1, t2, (uint32_t) seq, 0);
    }
}

/* Waits for every submitted batch and merges them, so VRAM holds every submitted draw. */
static void
nv15_rb_wait(nv15_t *nv, int cause)
{
    if (nv15_rb)
        nv15_rb_wait_upto(nv, nv15_rb->posted, cause);
}

/* Submit the filled batch; waits only when depth batches are out. */
static void
nv15_rb_submit(nv15_t *nv, int cause)
{
    nv_rb_t       *rb = nv15_rb;
    nv_rb_slot_t  *q;
    nv_rb_cmd_t   *tc;
    nv_rb_geo_t   *tg;
    nv_rb_vin_t   *tv;
    nv_rb_state_t *ts;
    nv_rb_spre_t  *tp;
    nv_rb_rec_t   *tr;
    uint32_t       tn;
    int            k_s;

    if (!rb || (!rb->ncmd && !rb->ngeo && !rb->nrec && !rb->nrect))
        return;
    if (nv15_tr_on > 0) {
        uint64_t t = nv15_ns();

        nv15_tr_add(NV_TRL_EMU, NV_TRK_SUBMIT, cause, t, t, (uint32_t) nv15_rb_fill_seq,
                    rb->nrect ? rb->nrect : rb->ncmd + rb->ngeo);
    }
    if (rb->posted - rb->reaped >= (uint64_t) rb->depth)
        nv15_rb_wait_upto(nv, rb->posted - (uint64_t) rb->depth + 1, cause);
    nv15_rb_reap(nv, rb->posted);
    k_s = (int) (nv15_rb_fill_seq % NV_RB_SLOTS);
    q   = &rb->q[k_s];
    if (rb->nrect) {
        /* rect batch holds only rects; triangle state carries to the next batch */
        nv_rb_rect_t *tq = q->rect;

        q->rect = rb->rect, rb->rect = tq;
        q->nrect    = rb->nrect;
        q->ncmd     = q->ngeo = q->nvin = q->nrec = 0;
        q->gdone    = q->vdone = q->pdone = q->rdone = q->gpu = q->gpu_async = 0;
        q->x        = rb->rx;
        q->rt_valid = 0;
        q->open     = 0;
        q->barrier  = rb->rbar || nv15_gpu;
        nv15_rb_gpu_fence = nv15_gpu != NULL;
        q->seq      = nv15_rb_fill_seq++;
        q->ndone    = 0;
        rb->nrect   = 0;
        rb->rx.wr_valid = rb->rx.rd_valid = 0;
        rb->rbar        = 0;
        nv15_rb_held    = 0;
        __atomic_store_n(&rb->posted, q->seq, __ATOMIC_RELEASE);
        nv15_rb_busy = 1;
        nv15_rb_qu_build(rb);
        for (int i = 0; i < rb->n; i++)
            thread_set_event(rb->w[i].wake);
        if (!(++rb->submits & (NV_RB_STATS_EVERY - 1)))
            nv15_rb_stats();
        nv->dmac_epoch++;
        return;
    }
    tc = q->cmds, q->cmds = rb->cmds, rb->cmds = tc;
    tg = q->geo, q->geo = rb->geo, rb->geo = tg;
    tv = q->vin, q->vin = rb->vin, rb->vin = tv;
    {
        nv_rb_vfmt_t *tf = q->vf;

        q->vf = rb->vf, rb->vf = tf;
        tn = q->capvf, q->capvf = rb->capvf, rb->capvf = tn;
    }
    ts = q->st, q->st = rb->st, rb->st = ts;
    tp = q->spre, q->spre = rb->spre, rb->spre = tp;
    tn = q->capst, q->capst = rb->capst, rb->capst = tn;
    tr = q->rec, q->rec = rb->rec, rb->rec = tr;
    tn = q->caprec, q->caprec = rb->caprec, rb->caprec = tn;
    q->nrect    = 0;
    q->ncmd     = rb->ncmd;
    q->ngeo     = rb->ngeo;
    q->nvin     = rb->ngeo ? rb->nvin : 0;
    q->gdone    = q->vdone = q->pdone = q->rdone = q->gpu = q->gpu_async = 0;
    q->nrec     = rb->nrec;
    q->x        = rb->x;
    q->rt       = rb->rt;
    q->rt_valid = rb->rt_valid;
    q->open     = rb->cur_rec >= 0;
    q->barrier  = rb->barrier || nv15_rb_gpu_fence;
    nv15_rb_gpu_fence = 0;
    q->seq      = nv15_rb_fill_seq++;
    q->ndone    = 0;
    if (q->open)
        rb->open_seq = q->seq;
    rb->ncmd = rb->ngeo = rb->nvin = rb->nst = rb->nrec = rb->nvf = 0;
    rb->vf_gen   = 0;
    rb->cur_rec  = -1;
    if (rb->hmask) {
        /* held vertex records carry into this batch with state copies */
        uint32_t from[4], to[4], sfrom[4], sto[4];
        int      n = 0, ns = 0;

        for (int h = 0; h < 4; h++) {
            int i;

            if (!(rb->hmask & (1u << h)))
                continue;
            for (i = 0; i < n && from[i] != rb->hold[h]; i++)
                ;
            if (i == n) {
                nv_rb_vin_t        tmp; /* raw record goes decoded: its vertex format stays behind */
                const nv_rb_vin_t *v = nv15_rb_vin_get(q->vin, q->vf, rb->hold[h], &tmp); /* submitted batch's */
                int                j;

                for (j = 0; j < ns && sfrom[j] != v->st; j++)
                    ;
                if (j == ns) {
                    if (rb->nst == rb->capst) {
                        rb->capst = rb->capst ? rb->capst * 2 : NV_RB_CAPST_FIRST;
                        rb->st    = (nv_rb_state_t *) realloc(rb->st, sizeof(nv_rb_state_t) * rb->capst);
                        rb->spre  = (nv_rb_spre_t *) realloc(rb->spre, sizeof(nv_rb_spre_t) * rb->capst);
                    }
                    memcpy(rb->st[rb->nst].m, q->st[v->st].m, sizeof(rb->st[0].m));
                    rb->spre[rb->nst].pre.epoch = ~0ull;
                    sfrom[ns] = v->st;
                    sto[ns++] = rb->nst++;
                }
                rb->vin[rb->nvin]    = *v;
                rb->vin[rb->nvin].st = sto[j];
                from[n]              = rb->hold[h];
                to[n++]              = rb->nvin++;
            }
            rb->hold[h] = to[i];
        }
        nv15_rb_dirty = 1;
    }
    rb->rt_valid = rb->x.wr_valid = rb->x.rd_valid = 0;
    rb->barrier  = 0;
    rb->hz_ok    = 0;
    nv15_rb_held = 0;
    if (rb->verify) {
        uint32_t *lo = rb->v_lo, *len = rb->v_len;

        lo[0] = q->x.c_lo, len[0] = q->x.wr_valid ? q->x.c_hi - q->x.c_lo : 0;
        lo[1] = q->x.z_lo, len[1] = (q->x.wr_valid && q->x.z_hi > q->x.z_lo) ? q->x.z_hi - q->x.z_lo : 0;
        for (int k = 0; k < 2; k++) {
            if (lo[k] >= nv->vram_size || len[k] > nv->vram_size - lo[k])
                len[k] = 0;
            if (len[k]) {
                rb->v_save[k] = (uint8_t *) malloc(len[k]);
                rb->v_mt[k]   = (uint8_t *) malloc(len[k]);
                memcpy(rb->v_save[k], &nv->svga.vram[lo[k]], len[k]);
            }
        }
    }
    for (int i = 0; i < rb->n; i++) {
        nv_rb_worker_t *w = &rb->w[i];

        if (w->npix[k_s] < q->nrec) {
            w->pix[k_s]  = (uint32_t *) realloc(w->pix[k_s], sizeof(uint32_t) * q->caprec);
            w->tri[k_s]  = (uint32_t *) realloc(w->tri[k_s], sizeof(uint32_t) * q->caprec);
            w->npix[k_s] = q->caprec;
        }
        memset(w->pix[k_s], 0, sizeof(uint32_t) * q->nrec);
        memset(w->tri[k_s], 0, sizeof(uint32_t) * q->nrec);
        w->clip[k_s] = 0;
    }
    __atomic_store_n(&rb->posted, q->seq, __ATOMIC_RELEASE);
    nv15_rb_busy = 1;
    nv15_rb_qu_build(rb);
    for (int i = 0; i < rb->n; i++)
        thread_set_event(rb->w[i].wake);
    if (!(++rb->submits & (NV_RB_STATS_EVERY - 1)))
        nv15_rb_stats();
    nv->dmac_epoch++;
    if (rb->verify)
        nv15_rb_wait(nv, cause);
}

/* Pusher end: submit the filled batch. NV15_OPT 1 holds it while all slots are out. */
static void
nv15_rb_pusher_end(nv15_t *nv)
{
    nv_rb_t *rb = nv15_rb;

    if (!rb || (!rb->ncmd && !rb->ngeo && !rb->nrec && !rb->nrect))
        return;
    if ((nv15_opt & NV_OPT_HOLD_BATCH) && rb->posted - rb->reaped >= (uint64_t) rb->depth) {
        nv15_rb_reap(nv, rb->posted);
        if (rb->posted - rb->reaped >= (uint64_t) rb->depth) {
            nv15_rb_held = 1;
            return;
        }
    }
    nv15_rb_submit(nv, NV_RBW_NEXT_PUSH);
}

/* Submit and wait for every batch: VRAM holds every queued draw. */
static void
nv15_rb_flush(nv15_t *nv, int cause)
{
    nv15_a3d_drain(NV_RBW_A3D_OTHER);
    nv15_rb_submit(nv, cause);
    nv15_rb_wait(nv, cause);
}

/* Monitor thread: wait for submitted batches without merging. */
static void
nv15_rb_quiesce(void)
{
    nv_rb_t *rb = nv15_rb;

    nv15_a3d_drain(NV_RBW_A3D_OTHER);
    while (rb && __atomic_load_n(&rb->done_all, __ATOMIC_ACQUIRE) < __atomic_load_n(&rb->posted, __ATOMIC_ACQUIRE))
        plat_delay_ms(1);
}

/* VRAM lo..hi overlaps what batch x samples? NV15_OPT 16 uses sorted ranges. */
static int
nv15_rb_ext_reads(const nv_rb_ext_t *x, uint32_t lo, uint32_t hi)
{
    if (!x->rd_valid || lo >= hi || lo >= x->t_hi || hi <= x->t_lo)
        return 0;
    if (!(nv15_opt & NV_OPT_RANGES))
        return 1;
    for (int i = 0; i < x->nt && x->tl[i] < hi; i++)
        if (lo < x->th[i])
            return 1;
    return 0;
}

/* Add a..b to batch sample extents. NV15_OPT 16 keeps merged sorted ranges, max NV_RB_RANGES. */
static void
nv15_rb_read_add(nv_rb_ext_t *x, uint32_t a, uint32_t b)
{
    int i = 0;

    if (!x->rd_valid || a < x->t_lo)
        x->t_lo = a;
    if (!x->rd_valid || b > x->t_hi)
        x->t_hi = b;
    if (!x->rd_valid)
        x->nt = 0;
    x->rd_valid = 1;
    if (!(nv15_opt & NV_OPT_RANGES))
        return;
    while (i < x->nt && x->tl[i] < a)
        i++;
    memmove(&x->tl[i + 1], &x->tl[i], sizeof(uint32_t) * (x->nt - i));
    memmove(&x->th[i + 1], &x->th[i], sizeof(uint32_t) * (x->nt - i));
    x->tl[i] = a;
    x->th[i] = b;
    x->nt++;
    for (int k = 0; k + 1 < x->nt;)
        if (x->th[k] >= x->tl[k + 1]) {
            if (x->th[k + 1] > x->th[k])
                x->th[k] = x->th[k + 1];
            memmove(&x->tl[k + 1], &x->tl[k + 2], sizeof(uint32_t) * (x->nt - k - 2));
            memmove(&x->th[k + 1], &x->th[k + 2], sizeof(uint32_t) * (x->nt - k - 2));
            x->nt--;
        } else
            k++;
    if (x->nt > NV_RB_RANGES) {
        int k = 0;

        for (int j = 1; j + 1 < x->nt; j++)
            if (x->tl[j + 1] - x->th[j] < x->tl[k + 1] - x->th[k])
                k = j;
        x->th[k] = x->th[k + 1];
        memmove(&x->tl[k + 1], &x->tl[k + 2], sizeof(uint32_t) * (x->nt - k - 2));
        memmove(&x->th[k + 1], &x->th[k + 2], sizeof(uint32_t) * (x->nt - k - 2));
        x->nt--;
    }
}

/* Access off..end hits batch x: its writes, or for a write, its samples. */
static int
nv15_rb_ext_hits(const nv_rb_ext_t *x, uint32_t off, uint32_t end, int kind)
{
    return (x->wr_valid && ((off < x->c_hi && end > x->c_lo) || (off < x->z_hi && end > x->z_lo)))
        || (kind == RMM_DEV_W && nv15_rb_ext_reads(x, off, end));
}

/* Narrow the gap lo..hi around off..end by write range a..b, hi exclusive. */
static void
nv15_rbgap_cut(uint32_t a, uint32_t b, uint32_t off, uint32_t end, uint32_t *lo, uint32_t *hi)
{
    if (b <= a)
        return;
    if (b <= off && b > *lo)
        *lo = b;
    if (a >= end && a < *hi)
        *hi = a;
}

/* Host VRAM access: wait for the batches it overlaps. NOTES: render workers */
static void
nv15_rb_touch(nv15_t *nv, uint32_t off, int len, int kind)
{
    nv_rb_t *rb  = nv15_rb;
    uint32_t end = off + (uint32_t) len;
    uint64_t hit = 0;
    uint32_t glo = 0, ghi = 0xffffffff;

    /* workers write batch bytes through the same helpers */
    if (!rb || nv15_in_worker)
        return;
    nv15_a3d_drain(NV_RBW_A3D_VRAM);
    if (((rb->ncmd || rb->ngeo || rb->nrec) && nv15_rb_ext_hits(&rb->x, off, end, kind))
        || (rb->nrect && nv15_rb_ext_hits(&rb->rx, off, end, kind))) {
        if (nv15_rb_held) {
            nv15_rb_flush(nv, NV_RBW_VRAM);
            return;
        }
        nv15_rb_submit(nv, NV_RBW_VRAM);
    }
    if (!nv15_rb_busy)
        return;
    if ((nv15_opt & NV_OPT_VRAM_UNION_FIRST) && rb->qu_valid
        && ((kind == RMM_DEV_W) ? (off >= rb->qu_ahi || end <= rb->qu_alo) : (off >= rb->qu_whi || end <= rb->qu_wlo)))
        return;
    if (kind != RMM_DEV_W && nv15_rbgap.valid && nv15_rbgap.posted == rb->posted && off >= nv15_rbgap.lo
        && end <= nv15_rbgap.hi)
        return;
    for (uint64_t s = rb->reaped + 1; s <= rb->posted; s++) {
        const nv_rb_ext_t *x = &rb->q[s % NV_RB_SLOTS].x;

        if (nv15_rb_ext_hits(x, off, end, kind))
            hit = s;
        else if (kind != RMM_DEV_W && x->wr_valid) {
            nv15_rbgap_cut(x->c_lo, x->c_hi, off, end, &glo, &ghi);
            nv15_rbgap_cut(x->z_lo, x->z_hi, off, end, &glo, &ghi);
        }
    }
    if (hit)
        nv15_rb_wait_upto(nv, hit, NV_RBW_VRAM);
    else if (kind != RMM_DEV_W) {
        nv15_rbgap.posted = rb->posted;
        nv15_rbgap.lo     = glo;
        nv15_rbgap.hi     = ghi;
        nv15_rbgap.valid  = 1;
    }
}

/* Render work queued or in flight. */
static int
nv15_rb_pending(void)
{
    nv15_a3d_drain(NV_RBW_A3D_OTHER);
    return nv15_rb && (nv15_rb->ncmd || nv15_rb->ngeo || nv15_rb->nrec || nv15_rb->nrect || nv15_rb_busy);
}

/* No batch, open, filled or in flight, writes in PRAMIN, so PRAMIN reads need no batch wait. */
static int
nv15_rb_pramin_clear(nv15_t *nv)
{
    nv_rb_t *rb = nv15_rb;
    uint32_t p  = nv->vram_size - NV_PRAMIN_SIZE;

    if (!rb)
        return 1;
    if (rb->x.wr_valid && (rb->x.c_hi > p || rb->x.z_hi > p))
        return 0;
    if (rb->rx.wr_valid && (rb->rx.c_hi > p || rb->rx.z_hi > p))
        return 0;
    return !nv15_rb_busy || (rb->qu_valid && rb->qu_whi <= p);
}

/* VRAM bytes a texture unit can read, all levels, hi exclusive. */
static void
nv15_rb_tex_extent(const nv_tex_t *tx, uint32_t *lo, uint32_t *hi)
{
    uint32_t len;

    if (tx->rect)
        len = tx->pitch * (uint32_t) tx->h;
    else
        len = tx->lofs[tx->maxlev] + (tx->dxt ? (uint32_t) (((tx->w + 3) / 4) * ((tx->h + 3) / 4) * tx->dxt)
                                             : (uint32_t) (tx->w * tx->h * (tx->bpp ? tx->bpp : 1)));
    *lo = tx->base;
    *hi = tx->base + len;
}

/* Texture unit of t reads lo..hi, palette included? */
static int
nv15_rb_tex_reads(const nv_tex_t *tx, uint32_t lo, uint32_t hi)
{
    uint32_t a, b;

    if (!tx->on || lo >= hi)
        return 0;
    nv15_rb_tex_extent(tx, &a, &b);
    if (a < hi && b > lo)
        return 1;
    return tx->fmt == NV_TEX_INDEX8 && tx->pal < hi && tx->pal + NV_TEX_PALETTE_BYTES > lo;
}

/* Texture unit reads bytes batch rb writes. */
static int
nv15_rb_tex_hits(const nv_rb_t *rb, const nv_tex_t *tx)
{
    if (!rb->x.wr_valid)
        return 0;
    return nv15_rb_tex_reads(tx, rb->x.c_lo, rb->x.c_hi) || nv15_rb_tex_reads(tx, rb->x.z_lo, rb->x.z_hi);
}

/* Grow lo..hi to include a..b; valid 0 = start fresh. */
static void
nv15_rb_extend(uint32_t *lo, uint32_t *hi, int valid, uint32_t a, uint32_t b)
{
    if (!valid || a < *lo)
        *lo = a;
    if (!valid || b > *hi)
        *hi = b;
}

/* Rows lo..hi at base + y * pitch overlap a rect on another base or pitch? */
static int
nv15_rb_rect_hits(const nv_rb_rect_t *r, uint32_t n, uint32_t lo, uint32_t hi, int64_t base, uint32_t pitch)
{
    for (uint32_t i = 0; i < n; i++)
        if (lo < r[i].hi && hi > r[i].lo && (r[i].base != base || r[i].pitch != pitch))
            return 1;
    return 0;
}

/* Triangle must wait for an unfinished batch: reads its writes, writes its samples, or writes via another RT. */
static int
nv15_rb_out_hits(const nv_rb_t *rb, const nv_tex_t *tx, const nv_rt_t *rt, uint32_t wc_lo, uint32_t wc_hi,
                 uint32_t wz_lo, uint32_t wz_hi)
{
    uint64_t s = __atomic_load_n(&rb->done_all, __ATOMIC_ACQUIRE);

    for (s = ((s > rb->reaped) ? s : rb->reaped) + 1; s <= rb->posted; s++) {
        const nv_rb_slot_t *q = &rb->q[s % NV_RB_SLOTS];
        const nv_rb_ext_t  *x = &q->x;

        /* a swizzled target never shares a rect's row layout */
        if (q->nrect
            && (nv15_rb_rect_hits(q->rect, q->nrect, wc_lo, wc_hi, rt->cbase, rt->swz ? ~0u : rt->cpitch)
                || (wz_lo < wz_hi
                    && nv15_rb_rect_hits(q->rect, q->nrect, wz_lo, wz_hi, rt->zbase, rt->swz ? ~0u : rt->zpitch))))
            return 1;
        if (x->wr_valid
            && (nv15_rb_tex_reads(&tx[0], x->c_lo, x->c_hi) || nv15_rb_tex_reads(&tx[0], x->z_lo, x->z_hi)
                || nv15_rb_tex_reads(&tx[1], x->c_lo, x->c_hi) || nv15_rb_tex_reads(&tx[1], x->z_lo, x->z_hi)))
            return 1;
        if (nv15_rb_ext_reads(x, wc_lo, wc_hi) || nv15_rb_ext_reads(x, wz_lo, wz_hi))
            return 1;
        if (x->wr_valid && q->rt_valid && memcmp(&q->rt, rt, sizeof(nv_rt_t))
            && ((wc_lo < x->c_hi && wc_hi > x->c_lo) || (wc_lo < x->z_hi && wc_hi > x->z_lo)
                || (wz_lo < wz_hi && ((wz_lo < x->c_hi && wz_hi > x->c_lo) || (wz_lo < x->z_hi && wz_hi > x->z_lo)))))
            return 1;
    }
    return 0;
}

/* NV15_OPT 1024: a draw into the still-scanned-out buffer while a flip waits drains to the flip. */
static void
nv15_rb_flip_guard(nv15_t *nv, uint32_t lo, uint32_t hi)
{
    nv_rb_t *rb = nv15_rb;
    uint32_t f, n;

    if (!rb || !rb->flip_pending || lo >= hi)
        return;
    f = nv15_store_get(nv, NV_PCRTC_START, 0);
    n = ((uint32_t) nv->svga.rowoffset << 3) * (uint32_t) nv->svga.dispend;
    if (lo < f + n && hi > f)
        nv15_rb_wait_upto(nv, rb->flip_seq, NV_RBW_FLIP);
}

/* Bytes set-up triangle t reads or writes in its target: colour rows, and depth rows when depth is tested. A
   swizzled target is its whole 2^lw by 2^lh surface. w[2] == w[3] when depth is untouched. */
static void
nv15_rb_tri_ext(const nv_3d_t *g, const nv_tri_t *t, uint32_t w[4])
{
    const nv_rt_t *rt = &t->rt;
    int            z  = C3D(g, NV_C3D_DEPTH_TEST_ENABLE) && rt->zbase >= 0;

    if (rt->swz) {
        uint32_t px = 1u << (rt->lw + rt->lh);

        w[0] = (uint32_t) rt->cbase, w[1] = (uint32_t) rt->cbase + px * (uint32_t) rt->cbpp;
        w[2] = z ? (uint32_t) rt->zbase : 0, w[3] = z ? (uint32_t) rt->zbase + px * (uint32_t) rt->zbpp : 0;
    } else {
        w[0] = (uint32_t) rt->cbase + (uint32_t) t->y0 * rt->cpitch;
        w[1] = (uint32_t) rt->cbase + (uint32_t) (t->y1 + 1) * rt->cpitch;
        w[2] = z ? (uint32_t) rt->zbase + (uint32_t) t->y0 * rt->zpitch : 0;
        w[3] = z ? (uint32_t) rt->zbase + (uint32_t) (t->y1 + 1) * rt->zpitch : 0;
    }
}

/* A draw of t with target bytes w must follow batch extents x: x writes what t samples or touches, or x samples
   what t writes. */
static int
nv15_rb_serial_hits(const nv_rb_ext_t *x, const nv_tri_t *t, const uint32_t w[4])
{
    if (x->wr_valid)
        for (int k = 0; k < NV_C3D_TEX_UNITS; k++)
            if (nv15_rb_tex_reads(&t->tx[k], x->c_lo, x->c_hi) || nv15_rb_tex_reads(&t->tx[k], x->z_lo, x->z_hi))
                return 1;
    return nv15_rb_ext_hits(x, w[0], w[1], RMM_DEV_W) || (w[2] < w[3] && nv15_rb_ext_hits(x, w[2], w[3], RMM_DEV_W));
}

/* Wait for the batches triangle t must follow before it is drawn on the emulation thread. */
static void
nv15_rb_serial_guard(nv15_t *nv, const nv_3d_t *g, const nv_tri_t *t, int cause)
{
    nv_rb_t *rb  = nv15_rb;
    uint64_t hit = 0;
    uint32_t w[4];

    if (!rb)
        return;
    if (!(nv15_opt & NV_OPT_SERIAL_SCOPED)) {
        nv15_rb_flush(nv, cause);
        return;
    }
    nv15_rb_tri_ext(g, t, w);
    nv15_rb_flip_guard(nv, w[0], w[1]);
    if ((rb->ncmd || rb->ngeo || rb->nrec) && nv15_rb_serial_hits(&rb->x, t, w))
        nv15_rb_submit(nv, cause);
    else if (rb->nrect && nv15_rb_serial_hits(&rb->rx, t, w))
        nv15_rb_submit(nv, cause);
    if (!nv15_rb_busy)
        return;
    for (uint64_t s = rb->reaped + 1; s <= rb->posted; s++)
        if (nv15_rb_serial_hits(&rb->q[s % NV_RB_SLOTS].x, t, w))
            hit = s;
    if (hit)
        nv15_rb_wait_upto(nv, hit, cause);
}

/* NV15_OPT 262144: queue a solid rect, returns 1; 0 = flushed, caller fills it.
   Barrier batch when it writes what an unfinished batch samples, or via another base/pitch. */
static int
nv15_rb_rect(nv15_t *nv, nv_2d_t *g, uint32_t op, int64_t base, int bpp, int x0, int x1, int y0, int y1, uint32_t c)
{
    nv_rb_t      *rb = nv15_rb;
    nv_rb_rect_t *r;
    uint64_t      lo, hi, s;
    uint32_t      lim, m = (bpp == 4) ? 0xffffffff : ((1u << (bpp * 8)) - 1);
    int           sys;

    if (!(nv15_opt & NV_OPT_DEEP_BATCHES) || !rb || rb->verify || op == 1 || NV15_DEV_WATCHING)
        goto serial;
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 <= x0 || y1 <= y0)
        return 1;
    if (g->pitch_dst < (uint32_t) (x1 - x0) * (uint32_t) bpp && y1 - y0 > 1)
        goto serial;
    lo = (uint64_t) base + (uint64_t) y0 * g->pitch_dst + (uint64_t) x0 * bpp;
    hi = (uint64_t) base + (uint64_t) (y1 - 1) * g->pitch_dst + (uint64_t) x1 * bpp;
    if (hi > nv->vram_size - NV_PRAMIN_SIZE)
        goto serial;
    if (nv15_dma_last(nv, g->dma_dst, &lim, &sys) && hi - 1 > lim)
        goto serial;
    nv15_rb_flip_guard(nv, (uint32_t) lo, (uint32_t) hi);
    if (rb->ncmd || rb->ngeo || rb->nrec)
        nv15_rb_submit(nv, NV_RBW_NEXT_2D);
    if (rb->nrect
        && (rb->nrect == NV_RB_MAX_RECTS
            || nv15_rb_rect_hits(rb->rect, rb->nrect, (uint32_t) lo, (uint32_t) hi, base, g->pitch_dst)))
        nv15_rb_submit(nv, NV_RBW_NEXT_2D);
    if (!rb->rbar && nv15_rb_busy) {
        s = __atomic_load_n(&rb->done_all, __ATOMIC_ACQUIRE);
        for (s = ((s > rb->reaped) ? s : rb->reaped) + 1; s <= rb->posted && !rb->rbar; s++) {
            const nv_rb_slot_t *q = &rb->q[s % NV_RB_SLOTS];
            const nv_rb_ext_t  *x = &q->x;

            if (q->nrect)
                rb->rbar = nv15_rb_rect_hits(q->rect, q->nrect, (uint32_t) lo, (uint32_t) hi, base, g->pitch_dst);
            else if (nv15_rb_ext_reads(x, (uint32_t) lo, (uint32_t) hi))
                rb->rbar = 1;
            else if (x->wr_valid) {
                int hc = lo < x->c_hi && hi > x->c_lo;
                int hz = x->z_hi > x->z_lo && lo < x->z_hi && hi > x->z_lo;

                rb->rbar = (hc && (!q->rt_valid || q->rt.cbase != base || q->rt.cpitch != g->pitch_dst))
                        || (hz && (!q->rt_valid || q->rt.zbase != base || q->rt.zpitch != g->pitch_dst));
            }
        }
    }
    if (!rb->rect)
        rb->rect = (nv_rb_rect_t *) malloc(sizeof(nv_rb_rect_t) * NV_RB_MAX_RECTS);
    if (!rb->nrect || base == rb->rect[0].base)
        nv15_rb_extend(&rb->rx.c_lo, &rb->rx.c_hi, rb->nrect && rb->rx.wr_valid, (uint32_t) lo, (uint32_t) hi);
    else
        nv15_rb_extend(&rb->rx.z_lo, &rb->rx.z_hi, rb->rx.z_hi > rb->rx.z_lo, (uint32_t) lo, (uint32_t) hi);
    if (!rb->nrect)
        rb->rx.z_lo = rb->rx.z_hi = 0;
    rb->rx.wr_valid = 1;
    rb->rx.rd_valid = 0;
    r        = &rb->rect[rb->nrect++];
    r->base  = base;
    r->pitch = g->pitch_dst;
    r->bpp   = bpp;
    r->c     = c & m;
    r->x0 = x0, r->x1 = x1, r->y0 = y0, r->y1 = y1;
    r->lo = (uint32_t) lo, r->hi = (uint32_t) hi;
    return 1;
serial:
    nv15_rb_flush(nv, NV_RBW_METHOD);
    return 0;
}

/* Intern the method shadow as the batch's newest state; sp = setup part if given. */
static void
nv15_rb_intern(nv_rb_t *rb, const nv_3d_t *g, const nv_rb_spre_t *sp)
{
    if (rb->nst == rb->capst) {
        rb->capst = rb->capst ? rb->capst * 2 : NV_RB_CAPST_FIRST;
        rb->st    = (nv_rb_state_t *) realloc(rb->st, sizeof(nv_rb_state_t) * rb->capst);
        rb->spre  = (nv_rb_spre_t *) realloc(rb->spre, sizeof(nv_rb_spre_t) * rb->capst);
    }
    memcpy(rb->st[rb->nst].m, g->m, sizeof(g->m));
    if (sp)
        rb->spre[rb->nst] = *sp;
    else
        rb->spre[rb->nst].pre.epoch = ~0ull;
    rb->nst++;
    nv15_rb_dirty = 0;
}

/* Give the open draw a record in the filled batch. */
static void
nv15_rb_open_rec(nv_rb_t *rb, const nv_3d_t *g)
{
    if (rb->cur_rec >= 0)
        return;
    if (rb->nrec == rb->caprec) {
        rb->caprec = rb->caprec ? rb->caprec * 2 : 64;
        rb->rec    = (nv_rb_rec_t *) realloc(rb->rec, sizeof(nv_rb_rec_t) * rb->caprec);
    }
    memset(&rb->rec[rb->nrec], 0, sizeof(nv_rb_rec_t));
    rb->rec[rb->nrec].draw = g->draws;
    rb->cur_rec            = (int) rb->nrec++;
}

/* TEST_DEBUG: Queue set-up triangle t; flush first on a hazard. */
static void
nv15_rb_enqueue(nv15_t *nv, nv_3d_t *g, const nv_tri_t *t)
{
    nv_rb_t     *rb = nv15_rb;
    nv_rb_cmd_t *c;
    uint64_t     frags = 0;
    int          zw    = C3D(g, NV_C3D_DEPTH_TEST_ENABLE) && C3D(g, NV_C3D_DEPTH_WRITE_ENABLE) && t->rt.zbase >= 0;

    uint32_t     w[4], wc_lo, wc_hi, wz_lo, wz_hi;

    /* write extents: the rows it covers, or the whole surface when the target is swizzled */
    nv15_rb_tri_ext(g, t, w);
    wc_lo = w[0], wc_hi = w[1];
    wz_lo = zw ? w[2] : 0, wz_hi = zw ? w[3] : 0;

    /* self-sampling triangle: drawn serially */
    for (int k = 0; k < NV_C3D_TEX_UNITS; k++)
        if (nv15_rb_tex_reads(&t->tx[k], wc_lo, wc_hi) || nv15_rb_tex_reads(&t->tx[k], wz_lo, wz_hi)) {
            static uint32_t shown;

            if (shown++ < NV_PROBE_WARN_MAX)
                nv15_logline("3D render workers: draw %u samples its own target, unit %d base %08x, drawn serially\n",
                             g->draws, k, t->tx[k].base);
            uint64_t ts, f0 = nv->gpu_frags;

            nv15_rb_serial_guard(nv, g, t, NV_RBW_SERIAL_SELF);
            ts = nv15_ns();
            for (int y = t->y0; y <= t->y1; y++)
                nv->gpu_frags += (uint64_t) nv15_3d_row(nv, g, t, y);
            nv15_tr_add(NV_TRL_EMU, NV_TRK_SERIAL, NV_RBW_SERIAL_SELF, ts, nv15_ns(), g->draws,
                        (uint32_t) (nv->gpu_frags - f0));
            return;
        }
    /* flush on RT change or batch hazard; a batch holds set-up or to-set-up triangles */
    if (rb->nrect)
        nv15_rb_submit(nv, NV_RBW_NEXT_2D);
    if (rb->ngeo)
        nv15_rb_submit(nv, NV_RBW_NEXT_GEO);
    nv15_rb_flip_guard(nv, wc_lo, wc_hi);
    if (rb->ncmd) {
        int war   = nv15_rb_ext_reads(&rb->x, wc_lo, wc_hi) || nv15_rb_ext_reads(&rb->x, wz_lo, wz_hi);
        int cause = (rb->rt_valid && memcmp(&rb->rt, &t->rt, sizeof(nv_rt_t))) ? NV_RBW_NEXT_RT
                  : (nv15_rb_tex_hits(rb, &t->tx[0]) || nv15_rb_tex_hits(rb, &t->tx[1])) ? NV_RBW_NEXT_TEX
                  : war ? NV_RBW_NEXT_WAR : -1;

        if (cause >= 0) {
            static uint32_t shown;

            if (war && shown++ < NV_PROBE_WARN_MAX)
                nv15_logline("3D render workers: draw %u writes %08x-%08x that the batch samples at %08x-%08x, flushed\n",
                             g->draws, wc_lo, wc_hi, rb->x.t_lo, rb->x.t_hi);
            nv15_rb_submit(nv, cause);
            rb->barrier = 1;
        }
    }
    if (!rb->barrier && nv15_rb_busy && nv15_rb_out_hits(rb, t->tx, &t->rt, wc_lo, wc_hi, wz_lo, wz_hi))
        rb->barrier = 1;
    if (!rb->nst || nv15_rb_dirty)
        nv15_rb_intern(rb, g, NULL);
    nv15_rb_open_rec(rb, g);
    /* covered runs feed fill_mpix; skipped with NV15_OPT 512 and fill_mpix 0 */
    if (nv->fill_mpix || !(nv15_opt & NV_OPT_CENSUS_OFF))
        for (int y = t->y0; y <= t->y1; y++) {
            int xa, xb;

            if (nv15_3d_row_run(t, y, &xa, &xb))
                frags += (uint64_t) (xb - xa + 1);
        }
    nv->gpu_frags += frags;
    c      = &rb->cmds[rb->ncmd++];
    c->t   = *t;
    c->st  = rb->nst - 1;
    c->rec = (uint32_t) rb->cur_rec;
    rb->rt       = t->rt;
    rb->rt_valid = 1;
    for (int k = 0; k < 2; k++) {
        uint32_t a, b;

        if (!t->tx[k].on)
            continue;
        nv15_rb_tex_extent(&t->tx[k], &a, &b);
        nv15_rb_read_add(&rb->x, a, b);
        if (t->tx[k].fmt == NV_TEX_INDEX8)
            nv15_rb_read_add(&rb->x, t->tx[k].pal, t->tx[k].pal + NV_TEX_PALETTE_BYTES);
    }
    nv15_rb_extend(&rb->x.c_lo, &rb->x.c_hi, rb->x.wr_valid, wc_lo, wc_hi);
    if (zw)
        nv15_rb_extend(&rb->x.z_lo, &rb->x.z_hi, rb->x.wr_valid && rb->x.z_hi > rb->x.z_lo, wz_lo, wz_hi);
    if (!rb->x.wr_valid && !zw)
        rb->x.z_lo = rb->x.z_hi = 0;
    rb->x.wr_valid = 1;
    if (rb->ncmd == NV_RB_MAX_CMDS)
        nv15_rb_submit(nv, NV_RBW_NEXT_FULL);
}

/* Rasterise a triangle: worker batch, else this thread. */
static void
nv15_3d_raster(nv15_t *nv, nv_3d_t *g, const nv_vtx_t *v0, const nv_vtx_t *v1, const nv_vtx_t *v2, const nv_vtx_t *pv)
{
    nv_tri_t t;

    if (nv15_rowcheck < 0)
        nv15_rowcheck = getenv("NV15_ROWCHECK") && atoi(getenv("NV15_ROWCHECK"));
    nv_dkey_t k;
    uint32_t  h;
    uint64_t  f0 = nv->gpu_frags;

    if (nv15_gout) {
        /* worker triangle stage: append with the state's span block */
        nv_rb_gout_t *o = nv15_gout;

        if (o->n == o->cap) {
            o->cap = o->cap ? o->cap * 2 : NV_RB_CAPCMD_FIRST;
            o->out = (nv_rb_cmd_t *) realloc(o->out, sizeof(nv_rb_cmd_t) * o->cap);
        }
        if (nv15_geocheck > 0)
            memset(&o->out[o->n].t, 0, sizeof(nv_tri_t));
        if (!nv15_3d_setup_tri(g, &o->sp->pre, v0, v1, v2, pv, &o->out[o->n].t))
            return;
        o->out[o->n].t.jfn = o->sp->jfn;
        o->out[o->n].st    = o->st;
        o->out[o->n].rec   = o->rec;
        o->n++;
        return;
    }
    if (!nv15_3d_setup(nv, g, v0, v1, v2, pv, &t))
        return;
    if (nv15_fl_on)
        nv15_fl.kept++;
    nv15_3d_dkey(g, &t, &k);
    h     = nv15_dkey_hash(&k);
    /* The span JIT addresses linear targets only. */
    t.jfn = (nv15_pixprobe_on || t.rt.swz) ? NULL : nv15_jit_get(&k, h);
    if (nv15_rb && !NV15_DEV_WATCHING && !nv15_rowcheck && !nv15_pixprobe_on) {
        nv15_rb_enqueue(nv, g, &t);
    } else {
        int      sc = NV_RBW_SERIAL;
        uint64_t ts, f0 = nv->gpu_frags;

        nv15_rb_flush(nv, sc);
        ts = nv15_ns();
        for (int y = t.y0; y <= t.y1; y++)
            nv->gpu_frags += (uint64_t) nv15_3d_row(nv, g, &t, y);
        nv15_tr_add(NV_TRL_EMU, NV_TRK_SERIAL, sc, ts, nv15_ns(), g->draws, (uint32_t) (nv->gpu_frags - f0));
        nv->dmac_epoch++;
    }
    /* draw-state census probe, off with NV15_OPT 512 */
    if (!(nv15_opt & NV_OPT_CENSUS_OFF))
        nv15_census_add(&k, h, nv->gpu_frags - f0);
}

/* Colour and depth bytes state sp can write, inside RT window and clip. *zw 0 = no depth. */
static void
nv15_rb_geo_ext(const nv_3d_t *g, const nv_rb_spre_t *sp, int *zw, uint32_t *w)
{
    const nv_rt_t *rt = &sp->pre.rt;

    *zw  = C3D(g, NV_C3D_DEPTH_TEST_ENABLE) && C3D(g, NV_C3D_DEPTH_WRITE_ENABLE) && rt->zbase >= 0;
    w[0] = (uint32_t) rt->cbase + (uint32_t) sp->pre.y0 * rt->cpitch;
    w[1] = (uint32_t) rt->cbase + (uint32_t) (sp->pre.y1 + 1) * rt->cpitch;
    w[2] = *zw ? (uint32_t) rt->zbase + (uint32_t) sp->pre.y0 * rt->zpitch : 0;
    w[3] = *zw ? (uint32_t) rt->zbase + (uint32_t) (sp->pre.y1 + 1) * rt->zpitch : 0;
}

/* NV15_OPT 2048: setup part if workers may set up this state's triangles, else NULL.
   NULL when setup is read before draw end: RMM watch, ROWCHECK, frame log, fill_mpix, census; RT undrawable or
   sampled. */
static nv_rb_spre_t *
nv15_rb_geo_ok(nv15_t *nv, nv_3d_t *g)
{
    nv_rb_t      *rb = nv15_rb;
    nv_rb_spre_t *sp;

    if (nv15_rowcheck < 0)
        nv15_rowcheck = getenv("NV15_ROWCHECK") && atoi(getenv("NV15_ROWCHECK"));
    if (!(nv15_opt & NV_OPT_WORKER_SETUP) || !(nv15_opt & NV_OPT_CENSUS_OFF) || !rb || NV15_DEV_WATCHING || nv15_rowcheck || nv15_pixprobe_on || nv15_fl_on
        || nv->fill_mpix || ((C3D(g, NV_C3D_RT_FORMAT) >> NV_RT_TYPE_SHIFT) & NV_RT_TYPE_MASK) != NV_RT_TYPE_LINEAR)
        return NULL;
    sp = &rb->cpre;
    if (!rb->cpre_valid || rb->cpre_gen != nv15_rb_mgen || sp->pre.epoch != nv->dmac_epoch) {
        nv_tri_t tt;
        uint32_t w[4];
        int      zw;

        nv15_3d_setup_pre(nv, g, &sp->pre);
        tt.rt   = sp->pre.rt;
        tt.flat = sp->pre.flat;
        memcpy(tt.tx, sp->pre.tx, sizeof(tt.tx));
        nv15_3d_dkey(g, &tt, &sp->k);
        sp->h = nv15_dkey_hash(&sp->k);
        nv15_rb_geo_ext(g, sp, &zw, w);
        sp->serial = 0;
        for (int i = 0; i < NV_C3D_TEX_UNITS; i++)
            if (nv15_rb_tex_reads(&sp->pre.tx[i], w[0], w[1]) || nv15_rb_tex_reads(&sp->pre.tx[i], w[2], w[3]))
                sp->serial = 1;
        rb->cpre_gen   = nv15_rb_mgen;
        rb->cpre_valid = 1;
    }
    if (!sp->pre.ok || sp->serial || sp->pre.y0 > sp->pre.y1)
        return NULL;
    return sp;
}

/* Append a triangle to the filled batch, submitting on a hazard; caller fills vertices, then nv15_rb_geo_done.
   NV15_OPT 16384 skips repeat checks for the same state. */
static nv_rb_geo_t *
nv15_rb_geo_add(nv15_t *nv, nv_3d_t *g, nv_rb_spre_t *sp)
{
    nv_rb_t       *rb = nv15_rb;
    const nv_rt_t *rt = &sp->pre.rt;
    nv_rb_geo_t   *gc;
    uint32_t       w[4];
    int            zw;

    if (rb->nrect)
        nv15_rb_submit(nv, NV_RBW_NEXT_2D);
    if (rb->ncmd)
        nv15_rb_submit(nv, NV_RBW_NEXT_GEO);
    rb->hz_hit = (nv15_opt & NV_OPT_HAZARD_PER_STATE) && rb->hz_ok && rb->ngeo && rb->hz_gen == nv15_rb_mgen
              && rb->hz_epoch == sp->pre.epoch && rb->hz_posted == rb->posted;
    if (rb->hz_hit)
        goto checked;
    nv15_rb_geo_ext(g, sp, &zw, w);
    nv15_rb_flip_guard(nv, w[0], w[1]);
    if (rb->ngeo) {
        int war   = nv15_rb_ext_reads(&rb->x, w[0], w[1]) || nv15_rb_ext_reads(&rb->x, w[2], w[3]);
        int cause = (rb->rt_valid && memcmp(&rb->rt, rt, sizeof(nv_rt_t))) ? NV_RBW_NEXT_RT
                  : (nv15_rb_tex_hits(rb, &sp->pre.tx[0]) || nv15_rb_tex_hits(rb, &sp->pre.tx[1])) ? NV_RBW_NEXT_TEX
                  : war ? NV_RBW_NEXT_WAR : -1;

        if (cause >= 0) {
            nv15_rb_submit(nv, cause);
            rb->barrier = 1;
        }
    }
    if (!rb->barrier && nv15_rb_busy && nv15_rb_out_hits(rb, sp->pre.tx, rt, w[0], w[1], w[2], w[3]))
        rb->barrier = 1;
checked:
    if (!rb->nst || nv15_rb_dirty || rb->spre[rb->nst - 1].pre.epoch != sp->pre.epoch) {
        sp->jfn = nv15_jit_get(&sp->k, sp->h);
        nv15_rb_intern(rb, g, sp);
    }
    nv15_rb_open_rec(rb, g);
    gc      = &rb->geo[rb->ngeo++];
    gc->st  = rb->nst - 1;
    gc->rec  = (uint32_t) rb->cur_rec;
    gc->ix   = 0;
    gc->chkn = ~0u;
    return gc;
}

/* Add the appended triangle to batch extents; submit a full batch. */
static void
nv15_rb_geo_done(nv15_t *nv, nv_3d_t *g, const nv_rb_spre_t *sp)
{
    nv_rb_t *rb = nv15_rb;
    uint32_t w[4];
    int      zw;

    nv15_rb_gq++;
    if (rb->hz_hit)
        goto added;
    nv15_rb_geo_ext(g, sp, &zw, w);
    rb->rt       = sp->pre.rt;
    rb->rt_valid = 1;
    for (int k = 0; k < 2; k++) {
        uint32_t a, b;

        if (!sp->pre.tx[k].on)
            continue;
        nv15_rb_tex_extent(&sp->pre.tx[k], &a, &b);
        nv15_rb_read_add(&rb->x, a, b);
        if (sp->pre.tx[k].fmt == NV_TEX_INDEX8)
            nv15_rb_read_add(&rb->x, sp->pre.tx[k].pal, sp->pre.tx[k].pal + NV_TEX_PALETTE_BYTES);
    }
    nv15_rb_extend(&rb->x.c_lo, &rb->x.c_hi, rb->x.wr_valid, w[0], w[1]);
    if (zw)
        nv15_rb_extend(&rb->x.z_lo, &rb->x.z_hi, rb->x.wr_valid && rb->x.z_hi > rb->x.z_lo, w[2], w[3]);
    if (!rb->x.wr_valid && !zw)
        rb->x.z_lo = rb->x.z_hi = 0;
    rb->x.wr_valid  = 1;
    rb->hz_ok       = 1;
    rb->hz_gen      = nv15_rb_mgen;
    rb->hz_epoch    = sp->pre.epoch;
    rb->hz_posted   = rb->posted;
added:
    if (rb->ngeo == NV_RB_MAX_CMDS || rb->nvin + 8 > NV_RB_MAX_VIN)
        nv15_rb_submit(nv, NV_RBW_NEXT_FULL);
}

/* NV15_OPT 2048: queue v0 v1 v2, provoking pv, for worker setup. Returns 0 to do it here. */
static int
nv15_rb_geo(nv15_t *nv, nv_3d_t *g, const nv_vtx_t *v0, const nv_vtx_t *v1, const nv_vtx_t *v2, const nv_vtx_t *pv)
{
    nv_rb_spre_t *sp = nv15_rb_geo_ok(nv, g);
    nv_rb_geo_t  *gc;

    if (!sp)
        return 0;
    gc       = nv15_rb_geo_add(nv, g, sp);
    gc->v[0] = *v0, gc->v[1] = *v1, gc->v[2] = *v2, gc->v[3] = *pv;
    if (nv15_geocheck > 0) {
        static nv_rb_gout_t scr;
        uint32_t            tris = g->tris, clipped = g->clipped;

        scr.n          = 0;
        scr.sp         = sp;
        scr.st         = gc->st;
        scr.rec        = gc->rec;
        nv15_gout      = &scr;
        nv15_in_worker = 1;
        nv15_3d_tri(nv, g, v0, v1, v2, pv);
        nv15_in_worker = 0;
        nv15_gout      = NULL;
        g->tris        = tris;
        g->clipped     = clipped;
        gc->chk        = nv15_gc_hash(scr.out, scr.n);
        gc->chkn       = scr.n;
        gc->mh         = nv15_fnv(NV_FNV_OFFSET, g->m, sizeof(g->m));
        gc->ph         = nv15_fnv(NV_FNV_OFFSET, &sp->pre, sizeof(sp->pre));
    }
    nv15_rb_geo_done(nv, g, sp);
    return 1;
}

/* ---- NV15_OPT 4096: vertex transform on workers, assembly over record indices. NOTES: worker transform ---- */
static int nv15_rb_ix; /* open primitive keeps vertex records */
static void nv15_3d_vertex(nv15_t *nv, nv_3d_t *g, const nv_vtx_t *x);

/* Transform record i of the filled batch here, in its own state. */
static void
nv15_rb_vin_xform(nv_rb_t *rb, nv_3d_t *g, uint32_t i, nv_vtx_t *o)
{
    static nv_3d_t     t;
    nv_rb_vin_t        tmp;
    const nv_rb_vin_t *v = nv15_rb_vin_get(rb->vin, rb->vf, i, &tmp);

    memcpy(t.m, rb->st[v->st].m, sizeof(t.m));
    t.draws = g->draws;
    nv15_3d_xform(&t, v->pos, v->nor, v->col, v->col2, (const float (*)[4]) v->tc, v->fog, o);
}

/* Leave record mode: transform held records into g->v here. */
static void
nv15_rb_ix_leave(nv_rb_t *rb, nv_3d_t *g)
{
    for (int h = 0; h < 3; h++)
        if (rb->hmask & (1u << h))
            nv15_rb_vin_xform(rb, g, rb->hold[h], &g->v[h]);
    rb->hmask  = 0;
    nv15_rb_ix = 0;
}

/* Triangle of hold slots a b c, provoking p. */
static void
nv15_rb_tri_ix(nv15_t *nv, nv_3d_t *g, int a, int b, int c, int p)
{
    nv_rb_t      *rb = nv15_rb;
    nv_rb_spre_t *sp = nv15_rb_geo_ok(nv, g);
    nv_rb_geo_t  *gc;
    int           sl[4] = { a, b, c, p };

    if (!sp) {
        nv_vtx_t v[4];

        for (int k = 0; k < 4; k++)
            nv15_rb_vin_xform(rb, g, rb->hold[sl[k]], &v[k]);
        nv15_3d_tri(nv, g, &v[0], &v[1], &v[2], &v[3]);
        return;
    }
    gc = nv15_rb_geo_add(nv, g, sp);
    for (int k = 0; k < 4; k++)
        gc->vi[k] = rb->hold[sl[k]];
    gc->ix = 1;
    nv15_rb_geo_done(nv, g, sp);
}

/* Hold slot d takes slot s's vertex. */
static void
nv15_rb_hold_set(nv_rb_t *rb, int d, int s)
{
    rb->hold[d] = rb->hold[s];
    rb->hmask |= 1u << d;
}

/* Primitive assembly over hold slots, as nv15_3d_vertex; slot 3 = newest. */
static void
nv15_3d_vertex_ix(nv15_t *nv, nv_3d_t *g)
{
    nv_rb_t *rb = nv15_rb;
    uint32_t n  = g->nvtx++;

    switch (g->prim) {
        case NV_PRIM_TRIANGLES:
            if (n % 3 == 2)
                nv15_rb_tri_ix(nv, g, 0, 1, 3, 3);
            else
                nv15_rb_hold_set(rb, (int) (n % 3), 3);
            break;
        case NV_PRIM_TRIANGLE_STRIP:
            if (n >= 2) {
                if (n & 1)
                    nv15_rb_tri_ix(nv, g, 1, 0, 3, 3);
                else
                    nv15_rb_tri_ix(nv, g, 0, 1, 3, 3);
                nv15_rb_hold_set(rb, 0, 1);
                nv15_rb_hold_set(rb, 1, 3);
            } else
                nv15_rb_hold_set(rb, (int) n, 3);
            break;
        case NV_PRIM_TRIANGLE_FAN:
        case NV_PRIM_POLYGON:
            if (n >= 2) {
                nv15_rb_tri_ix(nv, g, 0, 1, 3, (g->prim == NV_PRIM_TRIANGLE_FAN) ? 3 : 0);
                nv15_rb_hold_set(rb, 1, 3);
            } else
                nv15_rb_hold_set(rb, (int) n, 3);
            break;
        case NV_PRIM_QUADS:
            if (n % 4 == 3) {
                nv15_rb_tri_ix(nv, g, 0, 1, 2, 3);
                nv15_rb_tri_ix(nv, g, 0, 2, 3, 3);
            } else
                nv15_rb_hold_set(rb, (int) (n % 4), 3);
            break;
        case NV_PRIM_QUAD_STRIP:
            if (n >= 3 && (n & 1)) {
                nv15_rb_tri_ix(nv, g, 0, 1, 3, 3);
                nv15_rb_tri_ix(nv, g, 0, 3, 2, 3);
                nv15_rb_hold_set(rb, 0, 2);
                nv15_rb_hold_set(rb, 1, 3);
            } else
                nv15_rb_hold_set(rb, (int) ((n < 3) ? n : 2), 3);
            break;
        default:
            break;
    }
}

/* Vertex in: record for workers in record mode, else transform and assemble here. */
static int nv15_3d_started; /* nv15_3d_emit_start ran for this vertex */

/* First vertex of a primitive: does it keep vertex records? */
static void
nv15_3d_emit_start(nv15_t *nv, nv_3d_t *g)
{
    if (!g->nvtx && !nv15_3d_started) {
        nv15_rb_ix = (nv15_opt & NV_OPT_WORKER_XFORM) && g->prim >= NV_PRIM_TRIANGLES && g->prim <= NV_PRIM_POLYGON && nv15_rb_geo_ok(nv, g) != NULL;
        if (nv15_rb)
            nv15_rb->hmask = 0;
        nv15_3d_started = 1;
    }
}

/* Emit an assembled vertex: transform, then primitive assembly. */
static void
nv15_3d_emit(nv15_t *nv, nv_3d_t *g, const float *pos, const float *nor, const uint8_t *col, const uint8_t *col2,
             const float tc[2][4], float vfog)
{
    nv_rb_t *rb = nv15_rb;

    nv15_3d_emit_start(nv, g);
    nv15_3d_started = 0;
    if (nv15_rb_ix) {
        nv_rb_vin_t *v;

        if (rb->nvin == NV_RB_MAX_VIN)
            nv15_rb_submit(nv, NV_RBW_NEXT_FULL);
        if (rb->nvin == NV_RB_MAX_VIN) {
            /* batch of only held records: a submit cannot empty it */
            nv15_rb_ix_leave(rb, g);
        } else {
            if (!rb->nst || nv15_rb_dirty)
                nv15_rb_intern(rb, g, NULL);
            v = &rb->vin[rb->nvin];
            memcpy(v->pos, pos, sizeof(v->pos));
            memcpy(v->nor, nor, sizeof(v->nor));
            memcpy(v->col, col, 4);
            memcpy(v->col2, col2, 4);
            memcpy(v->tc, tc, sizeof(v->tc));
            v->fog      = vfog;
            v->st       = rb->nst - 1;
            v->vf       = ~0u;
            rb->hold[3] = rb->nvin++;
            rb->hmask |= 8;
            nv15_3d_vertex_ix(nv, g);
            return;
        }
    }
    {
        nv_vtx_t o;

        nv15_3d_xform(g, pos, nor, col, col2, tc, vfog, &o);
        nv15_3d_vertex(nv, g, &o);
    }
}

/* Clip plane i distance: 0 w >= NV_CLIP_W; 1 near, c2 + (tz - zn) c3 >= 0; 2 far, (zf - tz) c3 - c2 >= 0. */
#define NV_CLIP_W 1e-6f
static float
nv15_3d_plane(nv_3d_t *g, int i, const float *c)
{
    float tz = nv15_f(C3D(g, NV_C3D_VIEWPORT_TRANSLATE(2))), zn = nv15_f(C3D(g, NV_C3D_DEPTH_RANGE_NEAR)), zf = nv15_f(C3D(g, NV_C3D_DEPTH_RANGE_FAR));

    switch (i) {
        case 0:
            return c[3] - NV_CLIP_W;
        case 1:
            return c[2] + (tz - zn) * c[3];
        default:
            return (zf - tz) * c[3] - c[2];
    }
}

/* Lerp a..b by t in clip space, then reproject. */
static void
nv15_3d_lerp(nv_3d_t *g, const nv_vtx_t *a, const nv_vtx_t *b, float t, nv_vtx_t *o)
{
    for (int i = 0; i < 4; i++) {
        o->c[i]    = a->c[i] + t * (b->c[i] - a->c[i]);
        o->col[i]  = (uint8_t) (a->col[i] + t * (b->col[i] - a->col[i]) + 0.5f);
        o->col2[i] = (uint8_t) (a->col2[i] + t * (b->col2[i] - a->col2[i]) + 0.5f);
        for (int k = 0; k < 2; k++)
            o->tc[k][i] = a->tc[k][i] + t * (b->tc[k][i] - a->tc[k][i]);
    }
    o->fog  = a->fog + t * (b->fog - a->fog);
    o->proj = 1;
    nv15_3d_project(g, o);
}

/* Clip against w > 0, near, far: Sutherland-Hodgman, drawn as a fan. x, y left to raster bounds. NOTES: clipping */
static void
nv15_3d_tri(nv15_t *nv, nv_3d_t *g, const nv_vtx_t *v0, const nv_vtx_t *v1, const nv_vtx_t *v2, const nv_vtx_t *pv)
{
    nv_vtx_t buf[2][9];
    int      n = 3, out = 0, cur = 0;

    if (!nv15_in_worker && nv15_rb_geo(nv, g, v0, v1, v2, pv))
        return;
    if (v0->proj && v1->proj && v2->proj)
        for (int p = 0; p < 3; p++)
            if (nv15_3d_plane(g, p, v0->c) < 0.0f || nv15_3d_plane(g, p, v1->c) < 0.0f
                || nv15_3d_plane(g, p, v2->c) < 0.0f)
                out = 1;
    if (!out) {
        nv15_3d_raster(nv, g, v0, v1, v2, pv);
        return;
    }
    buf[0][0] = *v0, buf[0][1] = *v1, buf[0][2] = *v2;
    for (int p = 0; p < 3 && n >= 3; p++) {
        const nv_vtx_t *in = buf[cur];
        nv_vtx_t       *o  = buf[cur ^ 1];
        int             m  = 0;

        for (int i = 0; i < n; i++) {
            const nv_vtx_t *a = &in[i], *b = &in[(i + 1) % n];
            float           da = nv15_3d_plane(g, p, a->c), db = nv15_3d_plane(g, p, b->c);

            if (da >= 0.0f)
                o[m++] = *a;
            if ((da >= 0.0f) != (db >= 0.0f))
                nv15_3d_lerp(g, a, b, da / (da - db), &o[m++]);
        }
        n = m;
        cur ^= 1;
    }
    g->clipped++;
    for (int i = 1; i + 1 < n; i++)
        nv15_3d_raster(nv, g, &buf[cur][0], &buf[cur][i], &buf[cur][i + 1], pv);
}

/* ---- vertices: transform, lighting, fog, texgen, primitive assembly ---- */

/* 2^(-2^-j), j = 1..16, in 1/2^30: fixed-point exp2 factors. */
static const uint32_t nv15_exp2_frac[16] = {
    759250125u, 902905651u, 984625594u, 1028218693u, 1050733751u, 1062175491u, 1067942999u, 1070838486u,
    1072289173u, 1073015252u, 1073378477u, 1073560135u, 1073650976u, 1073696399u, 1073719111u, 1073730468u
};

/* -log2 of x Q16 below 1, in 1/65536, by 16 truncating squarings; 0 marks an entry not yet filled, since every value is at least 1 */
static uint32_t nv15_log2_tab[65536];
/* 2^-f for f in 1/65536 below 1, in 1/2^30; 0 marks an entry not yet filled. */
static uint32_t nv15_exp2_tab[65536];

static uint32_t
nv15_log2_q16(uint32_t x)
{
    uint64_t m = x;
    uint32_t n = 0, f = 0;

    while (m < 65536) {
        m <<= 1;
        n++;
    }
    for (int i = 0; i < 16; i++) {
        m = (m * m) >> 16;
        f <<= 1;
        if (m >= 131072) {
            m >>= 1;
            f |= 1;
        }
    }
    return (n << 16) - f;
}

static uint32_t
nv15_exp2_q16(uint32_t t)
{
    uint64_t r = 1u << 30;

    for (int j = 0; j < 16; j++)
        if (t & (1u << (15 - j)))
            r = (r * nv15_exp2_frac[j]) >> 30;
    return (uint32_t) r;
}

/* x^s fixed point: x Q16 0..1, s in 1/256, via log2 then exp2 tables filled on first use. */
static uint32_t
nv15_pow_q16(uint32_t x, uint32_t s)
{
    uint32_t l, t, r;

    if (!s)
        return 65536;
    if (!x)
        return 0;
    if (x >= 65536)
        return 65536;
    l = nv15_log2_tab[x];
    if (!l)
        nv15_log2_tab[x] = l = nv15_log2_q16(x);
    t = (uint32_t) (((uint64_t) s * l) >> 8);
    if ((t >> 16) >= 17)
        return 0;
    r = nv15_exp2_tab[t & 0xffffu];
    if (!r)
        nv15_exp2_tab[t & 0xffffu] = r = nv15_exp2_q16(t & 0xffffu);
    return r >> (14 + (t >> 16));
}

/* Float 0..1 -> Q16. */
static uint32_t
nv15_q16(float x)
{
    return !(x > 0.0f) ? 0 : (x >= 1.0f) ? 65536 : (uint32_t) (x * 65536.0f);
}

/* Mesa get_shine tables: nv10_shininess_param row 1, nv10_spot_params row 0. */
static const float nv15_shine_k1[16] = { 0.01f, 1.00f, -2.29f, -2.77f, -2.96f, -3.06f, -3.12f, -3.18f,
                                         -3.24f, -3.29f, -3.36f, -3.43f, -3.51f, -3.75f, -4.33f, -5.11f };
static const float nv15_spot_k1[16]  = { 0.02f, -3.80e-05f, -1.77f, -2.41f, -2.71f, -2.88f, -2.98f, -3.06f,
                                         -3.11f, -3.17f, -3.23f, -3.28f, -3.37f, -3.47f, -3.83f, -5.11f };

/* Coefficient k -> exponent in 1/256 by inverting the table */
static uint32_t nv15_unshine_calc(const float *p, float k);

/* Per-thread cache of the last nv15_unshine_calc per table. */
static uint32_t
nv15_unshine(const float *p, float k)
{
    static _Thread_local struct {
        const float *p;
        float        k;
        uint32_t     r;
    } memo[2];
    int i = (p == nv15_spot_k1);

    if (memo[i].p != p || memcmp(&memo[i].k, &k, sizeof(k))) {
        memo[i].r = nv15_unshine_calc(p, k);
        memo[i].k = k;
        memo[i].p = p;
    }
    return memo[i].r;
}

/* Uncached nv15_unshine. */
static uint32_t
nv15_unshine_calc(const float *p, float k)
{
    const float *y = p + 1;
    double       f = -1.0, q, x;

    if ((k - y[0]) * (y[1] - y[0]) <= 0.0f)
        return 0;
    for (int i = 0; i < 14; i++) {
        float lo = (y[i] < y[i + 1]) ? y[i] : y[i + 1], hi = (y[i] < y[i + 1]) ? y[i + 1] : y[i];
        if (k >= lo && k <= hi && y[i] != y[i + 1]) {
            f = i + ((double) k - y[i]) / ((double) y[i + 1] - y[i]);
            break;
        }
    }
    if (f < 0.0)
        return 1024 * 256;
    q = f / 14.0 * (1.0 - 1.0 / (1.0 + p[0] * 1024.0));
    x = (1.0 / (1.0 - q) - 1.0) / p[0];
    return (uint32_t) (x * 256.0 + 0.5);
}

/* Fixed-function lighting per vertex, eye space. GL glLight/glMaterial, D3D SetLight/SetMaterial:
   directional, point, spot, specular, COLOR_MATERIAL. NOTES: lighting */
static void
nv15_3d_light(nv_3d_t *g, const float *pos, const float *nor, const uint8_t *vcol, uint8_t *col, uint8_t *col2)
{
    uint32_t cm = C3D(g, NV_C3D_COLOR_MATERIAL) & NV_CM_MASK;
    float    vc[4], ka[3], kd[3], ksp[3];
    float    pe[4], ne[3], c[3], csp[3] = { 0.0f, 0.0f, 0.0f }, V[3] = { 0.0f, 0.0f, 1.0f };
    uint32_t en = C3D(g, NV_C3D_ENABLED_LIGHTS), shin = nv15_unshine(nv15_shine_k1, nv15_f(C3D(g, NV_C3D_MATERIAL_SHININESS(1))));
    int      local = (C3D(g, NV_C3D_LIGHT_MODEL) >> NV_LIGHT_MODEL_LOCAL_VIEWER_BIT) & 1;

    for (int r = 0; r < 4; r++)
        pe[r] = nv15_f(C3D(g, NV_C3D_MODELVIEW(r, 0))) * pos[0] + nv15_f(C3D(g, NV_C3D_MODELVIEW(r, 1))) * pos[1]
              + nv15_f(C3D(g, NV_C3D_MODELVIEW(r, 2))) * pos[2] + nv15_f(C3D(g, NV_C3D_MODELVIEW(r, 3))) * pos[3];
    if (pe[3] != 0.0f && pe[3] != 1.0f)
        for (int r = 0; r < 3; r++)
            pe[r] /= pe[3];
    if (local) {
        float len = sqrtf(pe[0] * pe[0] + pe[1] * pe[1] + pe[2] * pe[2]);
        if (len > 0.0f)
            for (int r = 0; r < 3; r++)
                V[r] = -pe[r] / len;
    }
    for (int r = 0; r < 3; r++)
        ne[r] = nv15_f(C3D(g, NV_C3D_INVERSE_MODELVIEW(r, 0))) * nor[0] + nv15_f(C3D(g, NV_C3D_INVERSE_MODELVIEW(r, 1))) * nor[1]
              + nv15_f(C3D(g, NV_C3D_INVERSE_MODELVIEW(r, 2))) * nor[2];
    if (C3D(g, NV_C3D_NORMALIZE_ENABLE)) {
        float len = sqrtf(ne[0] * ne[0] + ne[1] * ne[1] + ne[2] * ne[2]);
        if (len > 0.0f)
            for (int r = 0; r < 3; r++)
                ne[r] /= len;
    }
    for (int i = 0; i < 4; i++)
        vc[i] = vcol[i] / 255.0f;
    for (int i = 0; i < 3; i++) {
        ka[i]  = (cm & NV_CM_AMBIENT) ? vc[i] : 1.0f;
        kd[i]  = (cm & NV_CM_DIFFUSE) ? vc[i] : 1.0f;
        ksp[i] = (cm & NV_CM_SPECULAR) ? vc[i] : 1.0f;
        c[i]   = ka[i] * nv15_f(C3D(g, NV_C3D_LIGHT_MODEL_AMBIENT(i)));
        if (cm & NV_CM_EMISSION)
            c[i] += vc[i];
        else if (cm)
            c[i] += nv15_f(C3D(g, NV_C3D_MATERIAL_FACTOR_R + 4 * i));
    }
    for (int l = 0; l < NV_C3D_LIGHTS; l++) {
        uint32_t b = NV_C3D_LIGHT(l), mode = (en >> (2 * l)) & NV_LIGHT_MODE_MASK;
        float    L[3], H[3], att = 1.0f, spot = 1.0f, d, dh, sp;

        if (!mode)
            continue;
        if (mode == NV_LIGHT_MODE_INFINITE)
            for (int r = 0; r < 3; r++)
                L[r] = nv15_f(C3D(g, b + NV_LIGHT_DIRECTION + 4 * r));
        else {
            for (int r = 0; r < 3; r++)
                L[r] = nv15_f(C3D(g, b + NV_LIGHT_POSITION + 4 * r)) - pe[r];
            d = sqrtf(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]);
            if (d > 0.0f)
                for (int r = 0; r < 3; r++)
                    L[r] /= d;
            att = nv15_f(C3D(g, b + NV_LIGHT_ATTEN_CONST)) + nv15_f(C3D(g, b + NV_LIGHT_ATTEN_LINEAR)) * d
              + nv15_f(C3D(g, b + NV_LIGHT_ATTEN_QUAD)) * d * d;
            att = (att > 0.0f) ? 1.0f / att : 0.0f;
        }
        if (mode == NV_LIGHT_MODE_SPOT) {
            uint32_t e = nv15_unshine(nv15_spot_k1, nv15_f(C3D(g, b + NV_LIGHT_SPOT_EXPONENT)));
            float    x = nv15_f(C3D(g, b + NV_LIGHT_SPOT_RAMP)) * L[0] + nv15_f(C3D(g, b + NV_LIGHT_SPOT_RAMP + 4)) * L[1]
                         + nv15_f(C3D(g, b + NV_LIGHT_SPOT_RAMP + 8)) * L[2] + nv15_f(C3D(g, b + NV_LIGHT_SPOT_RAMP_OFS));

            spot = nv15_pow_q16(nv15_q16(x), e) / 65536.0f;
        }
        if (mode == NV_LIGHT_MODE_INFINITE && !local)
            for (int r = 0; r < 3; r++)
                H[r] = nv15_f(C3D(g, b + NV_LIGHT_HALF_VECTOR + 4 * r));
        else {
            float len;
            for (int r = 0; r < 3; r++)
                H[r] = L[r] + V[r];
            len = sqrtf(H[0] * H[0] + H[1] * H[1] + H[2] * H[2]);
            if (len > 0.0f)
                for (int r = 0; r < 3; r++)
                    H[r] /= len;
        }
        d  = ne[0] * L[0] + ne[1] * L[1] + ne[2] * L[2];
        dh = ne[0] * H[0] + ne[1] * H[1] + ne[2] * H[2];
        sp = (d > 0.0f) ? nv15_pow_q16(nv15_q16(dh), shin) / 65536.0f : 0.0f;
        if (d < 0.0f)
            d = 0.0f;
        for (int i = 0; i < 3; i++) {
            c[i] += att * spot * (ka[i] * nv15_f(C3D(g, b + NV_LIGHT_AMBIENT + 4 * i))
                                  + d * kd[i] * nv15_f(C3D(g, b + NV_LIGHT_DIFFUSE + 4 * i)));
            csp[i] += att * spot * sp * ksp[i] * nv15_f(C3D(g, b + NV_LIGHT_SPECULAR + 4 * i));
        }
    }
    memset(col2, 0, 4);
    for (int i = 0; i < 3; i++) {
        if (C3D(g, NV_C3D_SEPARATE_SPECULAR_ENABLE))
            col2[i] = nv15_unorm8(csp[i]);
        else
            c[i] += csp[i];
        col[i] = nv15_unorm8(c[i]);
    }
    col[3] = (cm & NV_CM_DIFFUSE) ? vcol[3] : nv15_unorm8(nv15_f(C3D(g, NV_C3D_MATERIAL_FACTOR_A)));
}

/* Window x y z from clip: c / w + VIEWPORT_TRANSLATE, 2048 bias. Untouched where w <= 0. */
static void
nv15_3d_project(nv_3d_t *g, nv_vtx_t *o)
{
    o->w = o->c[3];
    if (o->c[3] > 0.0f) {
        o->x = o->c[0] / o->c[3] + nv15_f(C3D(g, NV_C3D_VIEWPORT_TRANSLATE(0))) + NV_WINDOW_BIAS;
        o->y = o->c[1] / o->c[3] + nv15_f(C3D(g, NV_C3D_VIEWPORT_TRANSLATE(1))) + NV_WINDOW_BIAS;
        o->z = o->c[2] / o->c[3] + nv15_f(C3D(g, NV_C3D_VIEWPORT_TRANSLATE(2)));
    }
}

/* Vertex fog factor, 0 fogged .. 1 clear. GL glFog LINEAR/EXP/EXP2, D3D vertex fog. NOTES: fog */
static float
nv15_3d_fog(nv_3d_t *g, const float *pos, float vfog)
{
    uint32_t mode = C3D(g, NV_C3D_FOG_MODE), src = C3D(g, NV_C3D_FOG_COORD);
    int      xyzrhw = C3D(g, NV_C3D_VIEW_MATRIX_ENABLE) & 1;
    float    k0 = nv15_f(C3D(g, xyzrhw ? NV_C3D_LIGHT_MODEL_AMBIENT(0) : NV_C3D_FOG_COEFF(0))), k1 = nv15_f(C3D(g, NV_C3D_FOG_COEFF(1))), k2 = nv15_f(C3D(g, NV_C3D_FOG_COEFF(2)));
    float    e[4], c = vfog, f, u;

    if (src && xyzrhw)
        c = (pos[3] != 0.0f) ? 1.0f / pos[3] : 0.0f;
    else if (src) {
        for (int r = 0; r < 4; r++)
            e[r] = nv15_f(C3D(g, NV_C3D_MODELVIEW(r, 0))) * pos[0] + nv15_f(C3D(g, NV_C3D_MODELVIEW(r, 1))) * pos[1]
                 + nv15_f(C3D(g, NV_C3D_MODELVIEW(r, 2))) * pos[2] + nv15_f(C3D(g, NV_C3D_MODELVIEW(r, 3))) * pos[3];
        if (e[3] != 0.0f)
            for (int r = 0; r < 3; r++)
                e[r] /= e[3];
        c = (src == NV_FOG_SRC_RADIAL) ? sqrtf(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]) : (src == NV_FOG_SRC_EYE_Z) ? e[2] : fabsf(e[2]);
    }
    switch (mode) {
        case NV_FOG_EXP:
        case NV_FOG_EXP_ABS:
            u = k0 - NV_FOG_EXP_BIAS + k1 * ((mode == NV_FOG_EXP_ABS) ? fabsf(c) : c);
            f = exp2f(NV_FOG_EXP_SCALE * u);
            break;
        case NV_FOG_EXP2:
        case NV_FOG_EXP2_ABS:
            u = k0 - NV_FOG_EXP_BIAS + k1 * c;
            f = exp2f(NV_FOG_EXP2_SCALE * u * u);
            break;
        default:
            /* LINEAR ignores k2: Detonator pass-through sends 1 1 1 */
            (void) k2;
            f = k0 + k1 * c - 1.0f;
            break;
    }
    return (f < 0.0f) ? 0.0f : (f > 1.0f) ? 1.0f : f;
}

/* TEX_GEN and texture matrix per unit: GL glTexGen, D3D TEXCOORDINDEX/TEXTURETRANSFORM. NOTES: texgen */
static void
nv15_3d_texgen(nv_3d_t *g, const float *pos, const float *nor, const float tc[2][4], float out[2][4])
{
    float pe[4], ne[3], u[3], r[3], nu, m = 0.0f;
    int   eye = 0;

    memcpy(out, tc, 2 * 4 * sizeof(float));
    for (int k = 0; k < NV_C3D_TEX_UNITS; k++)
        for (int j = 0; j < 4; j++)
            eye |= C3D(g, NV_C3D_TEX_GEN_MODE(k, j)) != 0;
    if (eye) {
        for (int i = 0; i < 4; i++)
            pe[i] = nv15_f(C3D(g, NV_C3D_MODELVIEW(i, 0))) * pos[0] + nv15_f(C3D(g, NV_C3D_MODELVIEW(i, 1))) * pos[1]
                  + nv15_f(C3D(g, NV_C3D_MODELVIEW(i, 2))) * pos[2] + nv15_f(C3D(g, NV_C3D_MODELVIEW(i, 3))) * pos[3];
        for (int i = 0; i < 3; i++)
            ne[i] = nv15_f(C3D(g, NV_C3D_INVERSE_MODELVIEW(i, 0))) * nor[0] + nv15_f(C3D(g, NV_C3D_INVERSE_MODELVIEW(i, 1))) * nor[1]
                  + nv15_f(C3D(g, NV_C3D_INVERSE_MODELVIEW(i, 2))) * nor[2];
        if (C3D(g, NV_C3D_NORMALIZE_ENABLE)) {
            float len = sqrtf(ne[0] * ne[0] + ne[1] * ne[1] + ne[2] * ne[2]);
            if (len > 0.0f)
                for (int i = 0; i < 3; i++)
                    ne[i] /= len;
        }
        {
            float w = (pe[3] != 0.0f) ? pe[3] : 1.0f, len;

            for (int i = 0; i < 3; i++)
                u[i] = pe[i] / w;
            len = sqrtf(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
            if (len > 0.0f)
                for (int i = 0; i < 3; i++)
                    u[i] /= len;
        }
        nu = ne[0] * u[0] + ne[1] * u[1] + ne[2] * u[2];
        for (int i = 0; i < 3; i++)
            r[i] = u[i] - 2.0f * ne[i] * nu;
        m = 2.0f * sqrtf(r[0] * r[0] + r[1] * r[1] + (r[2] + 1.0f) * (r[2] + 1.0f));
    }
    for (int k = 0; k < 2; k++) {
        float t[4];

        for (int j = 0; j < 4; j++) {
            uint32_t    mode = C3D(g, NV_C3D_TEX_GEN_MODE(k, j)), cb = NV_C3D_TEX_GEN_COEFF(k, 4 * j);
            const float *src = (mode == NV_GL_OBJECT_LINEAR) ? pos : pe;

            switch (mode) {
                case NV_GL_EYE_LINEAR:
                case NV_GL_OBJECT_LINEAR:
                    out[k][j] = nv15_f(C3D(g, cb)) * src[0] + nv15_f(C3D(g, cb + 4)) * src[1]
                              + nv15_f(C3D(g, cb + 8)) * src[2] + nv15_f(C3D(g, cb + 12)) * src[3];
                    break;
                case NV_GL_SPHERE_MAP:
                    out[k][j] = (j < 2 && m > 0.0f) ? r[j] / m + 0.5f : (j == 3) ? 1.0f : 0.0f;
                    break;
                case NV_GL_NORMAL_MAP:
                    out[k][j] = (j < 3) ? ne[j] : 1.0f;
                    break;
                case NV_GL_REFLECTION_MAP:
                    out[k][j] = (j < 3) ? r[j] : 1.0f;
                    break;
                default:
                    break;
            }
        }
        if (!C3D(g, NV_C3D_TEX_MATRIX_ENABLE(k)))
            continue;
        for (int i = 0; i < 4; i++) {
            uint32_t b = NV_C3D_TEX_MATRIX(k, 4 * i);

            t[i] = nv15_f(C3D(g, b)) * out[k][0] + nv15_f(C3D(g, b + 4)) * out[k][1] + nv15_f(C3D(g, b + 8)) * out[k][2]
                 + nv15_f(C3D(g, b + 12)) * out[k][3];
        }
        memcpy(out[k], t, sizeof(t));
    }
}

/* Transform: clip = PROJECTION * pos unless 3E8 bit 0, D3D XYZRHW. NOTES: transform */
static void
nv15_3d_xform(nv_3d_t *g, const float *pos, const float *nor, const uint8_t *col, const uint8_t *col2,
              const float tc[2][4], float vfog, nv_vtx_t *o)
{
    float c[4];

    o->fog = C3D(g, NV_C3D_FOG_ENABLE) ? nv15_3d_fog(g, pos, vfog) : 1.0f;

    for (int r = 0; r < 4; r++)
        c[r] = !(C3D(g, NV_C3D_VIEW_MATRIX_ENABLE) & 1) ? nv15_f(C3D(g, NV_C3D_PROJECTION(r, 0))) * pos[0] + nv15_f(C3D(g, NV_C3D_PROJECTION(r, 1))) * pos[1]
                                         + nv15_f(C3D(g, NV_C3D_PROJECTION(r, 2))) * pos[2] + nv15_f(C3D(g, NV_C3D_PROJECTION(r, 3))) * pos[3]
                                   : pos[r];
    if (C3D(g, NV_C3D_VIEW_MATRIX_ENABLE) & 1) {
        /* D3D pretransformed XYZRHW to window position, depth and rhw. NOTES: transform */
        float rw = c[3] * nv15_f(C3D(g, NV_C3D_XFORM_RHW_SCALE));

        o->w = (rw > 0.0f) ? 1.0f / rw : 0.0f;
        o->x = c[0] * nv15_f(C3D(g, NV_C3D_XFORM_X_SCALE)) + 0.5f;
        o->y = c[1] * nv15_f(C3D(g, NV_C3D_XFORM_Y_SCALE)) + 0.5f;
        o->z = c[2] * nv15_f(C3D(g, NV_C3D_XFORM_Z_SCALE)) + nv15_f(C3D(g, NV_C3D_XFORM_Z_OFFSET));
        o->proj = 0;
    } else {
        memcpy(o->c, c, sizeof(o->c));
        o->proj = 1;
        nv15_3d_project(g, o);
    }
    if (C3D(g, NV_C3D_LIGHTING_ENABLE))
        nv15_3d_light(g, pos, nor, col, o->col, o->col2);
    else {
        memcpy(o->col, col, 4);
        memcpy(o->col2, col2, 4);
    }
    nv15_3d_texgen(g, pos, nor, tc, o->tc);
}

/* Primitive assembly, BEGIN_END modes: triangles, strip, fan, polygon, quads, quad strip. */
static void
nv15_3d_vertex(nv15_t *nv, nv_3d_t *g, const nv_vtx_t *x)
{
    uint32_t n = g->nvtx++;

    switch (g->prim) {
        case NV_PRIM_TRIANGLES: /* triangles */
            if (n % 3 == 2)
                nv15_3d_tri(nv, g, &g->v[0], &g->v[1], x, x);
            else
                g->v[n % 3] = *x;
            break;
        case NV_PRIM_TRIANGLE_STRIP: /* triangle strip: odd triangles swap their first two to keep the winding */
            if (n >= 2) {
                if (n & 1)
                    nv15_3d_tri(nv, g, &g->v[1], &g->v[0], x, x);
                else
                    nv15_3d_tri(nv, g, &g->v[0], &g->v[1], x, x);
                g->v[0] = g->v[1];
                g->v[1] = *x;
            } else
                g->v[n] = *x;
            break;
        case NV_PRIM_TRIANGLE_FAN:  /* fan, provoked by its last vertex */
        case NV_PRIM_POLYGON: /* polygon, provoked by its first */
            if (n >= 2) {
                nv15_3d_tri(nv, g, &g->v[0], &g->v[1], x, (g->prim == NV_PRIM_TRIANGLE_FAN) ? x : &g->v[0]);
                g->v[1] = *x;
            } else
                g->v[n] = *x;
            break;
        case NV_PRIM_QUADS: /* quads: 0 1 2 and 0 2 3, provoked by the fourth */
            if (n % 4 == 3) {
                nv15_3d_tri(nv, g, &g->v[0], &g->v[1], &g->v[2], x);
                nv15_3d_tri(nv, g, &g->v[0], &g->v[2], x, x);
            } else
                g->v[n % 4] = *x;
            break;
        case NV_PRIM_QUAD_STRIP: /* quad strip: quad i is 2i, 2i+1, 2i+3, 2i+2, provoked by 2i+3 */
            if (n >= 3 && (n & 1)) {
                nv15_3d_tri(nv, g, &g->v[0], &g->v[1], x, x);
                nv15_3d_tri(nv, g, &g->v[0], x, &g->v[2], x);
                g->v[0] = g->v[2];
                g->v[1] = *x;
            } else
                g->v[(n < 3) ? n : 2] = *x;
            break;
        default:
            break;
    }
}

/* Inline-vertex bytes of one slot, dword-padded. */
static uint32_t
nv15_3d_slot_bytes(uint32_t fmt)
{
    uint32_t fields = (fmt >> NV_VTXFMT_FIELDS_SHIFT) & NV_VTXFMT_FIELDS_MASK;

    return ((fmt & NV_VTXFMT_TYPE_MASK) == NV_VTXFMT_TYPE_FLOAT) ? fields * 4 : (fields + 3) & ~3u;
}

/* size bytes at off of the vertex source: inline vertex or DMA_VTXBUF. */
static int
nv15_3d_rd(nv15_t *nv, nv_3d_t *g, uint32_t off, int size, uint32_t *val)
{
    uint8_t b;

    if (g->inl_on) {
        if (off + size > sizeof(g->inl))
            return 0;
        *val = 0;
        memcpy(val, (const uint8_t *) g->inl + off, size);
        return 1;
    }
    if (size == 4)
        return nv15_dma_rd32(nv, g->dma_vtxbuf, off, val);
    if (!nv15_dma_rd8(nv, g->dma_vtxbuf, off, &b))
        return 0;
    *val = b;
    return 1;
}

/* NV15_OPT 256: cached translation of DMA object inst: the vertex buffer page, or the whole linear object. */
static struct {
    uint64_t epoch;
    uint32_t inst, lo, hi, a_lo;
    int      sys, valid;
} nv15_vbpage;

/* NV15_OPT 256: fill the vertex buffer page translation. */
static void
nv15_vbpage_fill(nv15_t *nv, uint32_t inst, uint32_t off)
{
    const nv_dmac_t *e = nv15_dma_obj(nv, inst);
    uint32_t         o = off + (e->w0 >> 20), a;
    uint64_t         lo, hi, end = (uint64_t) e->limit + 1;
    int              sys;

    nv15_vbpage.valid = 0;
    if (off > e->limit || !nv15_dma_addr(nv, inst, off, &a, &sys))
        return;
    if (e->w0 & NV_DMA_LINEAR)
        lo = 0, hi = end;
    else {
        lo = off - (o & NV_DMA_PAGE_MASK);
        hi = lo + NV_DMA_PAGE_SIZE;
        if (hi > end)
            hi = end;
    }
    if (hi > 0xffffffffull)
        hi = 0xffffffffull;
    nv15_vbpage.epoch = nv->dmac_epoch;
    nv15_vbpage.inst  = inst;
    nv15_vbpage.lo    = (uint32_t) lo;
    nv15_vbpage.hi    = (uint32_t) hi;
    nv15_vbpage.a_lo  = a - (off - (uint32_t) lo);
    nv15_vbpage.sys   = sys;
    nv15_vbpage.valid = 1;
}

/* NV15_OPT 4: a DMA_VTXBUF slot in one block read when contiguous. Returns 0 for per-field reads. */
static int
nv15_3d_fetch_block(nv15_t *nv, nv_3d_t *g, uint32_t type, uint32_t fields, uint32_t off, float *out)
{
    uint32_t n = nv15_3d_slot_span(type, fields);
    uint32_t a0, a1, m = nv->vram_size - 1;
    int      s0, s1;
    uint8_t  buf[16];

    if (NV15_DEV_WATCHING || off + n - 1 < off)
        return 0;
    if (nv15_opt & NV_OPT_VTX_PAGE_CACHE) {
        if (!nv15_vbpage.valid || nv15_vbpage.epoch != nv->dmac_epoch || nv15_vbpage.inst != g->dma_vtxbuf
            || off < nv15_vbpage.lo || off + n > nv15_vbpage.hi)
            nv15_vbpage_fill(nv, g->dma_vtxbuf, off);
        if (!nv15_vbpage.valid || off < nv15_vbpage.lo || off + n > nv15_vbpage.hi)
            return 0;
        a0 = nv15_vbpage.a_lo + (off - nv15_vbpage.lo);
        s0 = nv15_vbpage.sys;
    } else if (off + n - 1 > nv15_dma_obj(nv, g->dma_vtxbuf)->limit
               || !nv15_dma_addr(nv, g->dma_vtxbuf, off, &a0, &s0) || !nv15_dma_addr(nv, g->dma_vtxbuf, off + n - 1, &a1, &s1)
               || s0 != s1 || a1 - a0 != n - 1)
        return 0;
    if (s0)
        dma_bm_read(a0, buf, n, (type == 2) ? 4 : 1);
    else {
        if ((type == 2 && (a0 & 3)) || (a0 & m) + n > nv->vram_size)
            return 0;
        if (nv15_rb_busy || nv15_rb_held)
            nv15_rb_touch(nv, a0 & m, (int) n, RMM_DEV_R);
        memcpy(buf, &nv->svga.vram[a0 & m], n);
    }
    nv15_3d_slot_decode(type, fields, buf, out);
    return 1;
}

/* Attribute of vertex idx from vertex-buffer slot s into out[4]; 0 if the slot is off. */
static int
nv15_3d_fetch(nv15_t *nv, nv_3d_t *g, int s, uint32_t idx, float *out)
{
    uint32_t fmt = C3D(g, NV_C3D_VTXBUF_FMT(s)), base = C3D(g, NV_C3D_VTXBUF_OFFSET(s));
    uint32_t type = fmt & 15, fields = (fmt >> 4) & 15, stride = (fmt >> 8) & 0xff;
    uint32_t off = base + idx * stride, w;

    if (!fields)
        return 0;
    if (g->inl_on) {
        /* inline vertex: slots 7..1 dword-padded, position last */
        static const int order[8] = { 7, 6, 5, 4, 3, 2, 1, 0 };

        off = 0;
        for (int k = 0; order[k] != s; k++)
            off += nv15_3d_slot_bytes(C3D(g, NV_C3D_VTXBUF_FMT(order[k])));
    }
    if ((nv15_opt & NV_OPT_VTX_BLOCK_READ) && !g->inl_on && (type == 0 || type == 2 || type == 4) && nv15_3d_fetch_block(nv, g, type, fields, off, out))
        return (int) fields;
    for (uint32_t i = 0; i < fields && i < 4; i++) {
        switch (type) {
            case 2: /* V32_FLOAT */
                if (!nv15_3d_rd(nv, g, off + 4 * i, 4, &w))
                    return 0;
                out[i] = nv15_f(w);
                break;
            case 4: /* U8_UNORM, components in order */
                if (!nv15_3d_rd(nv, g, off + i, 1, &w))
                    return 0;
                out[i] = (w & 0xff) / 255.0f;
                break;
            case 0: /* B8G8R8A8_UNORM: blue in the first byte */
                if (!nv15_3d_rd(nv, g, off + ((i < 3) ? 2 - i : 3), 1, &w))
                    return 0;
                out[i] = (w & 0xff) / 255.0f;
                break;
            default:
                return 0; /* other types reported at BEGIN */
        }
    }
    return (int) fields;
}

/* NV15_OPT 131072: vertex format and byte span from the current slots; ok 0 if not one read. */
static struct {
    uint64_t     gen;
    int          ok, flt;
    int          fres; /* the address mod 4 that aligns every float slot; 4 when none does */
    uint32_t     base, stride, len;
    nv_rb_vfmt_t v;
} nv15_vfc;

/* NV15_OPT 131072: vertex format of the current slots. */
static int
nv15_vfc_get(const nv_3d_t *g)
{
    uint64_t lo = ~0ull, hi = 0;
    uint32_t stride = 0;
    int      any = 0;

    if (nv15_vfc.gen == nv15_vf_gen)
        return nv15_vfc.ok;
    nv15_vfc.gen = nv15_vf_gen;
    nv15_vfc.ok  = 0;
    nv15_vfc.flt = 0;
    for (int s = 0; s < NV_C3D_VTXBUF_SLOTS; s++) {
        uint32_t fmt = C3D(g, NV_C3D_VTXBUF_FMT(s)), base = C3D(g, NV_C3D_VTXBUF_OFFSET(s));
        uint32_t type = fmt & 15, fields = (fmt >> 4) & 15;

        nv15_vfc.v.fmt[s] = fmt;
        nv15_vfc.v.off[s] = 0;
        if (!fields)
            continue;
        if (type != 0 && type != 2 && type != 4)
            return 0;
        if (any && ((fmt >> 8) & 0xff) != stride)
            return 0;
        stride = (fmt >> 8) & 0xff;
        any    = 1;
        nv15_vfc.flt |= type == 2;
        if (base < lo)
            lo = base;
        if ((uint64_t) base + nv15_3d_slot_span(type, fields) > hi)
            hi = (uint64_t) base + nv15_3d_slot_span(type, fields);
    }
    if (!any || hi - lo > NV_RB_RAW_MAX)
        return 0;
    nv15_vfc.fres = -1;
    for (int s = 0; s < NV_C3D_VTXBUF_SLOTS; s++)
        if ((nv15_vfc.v.fmt[s] >> 4) & 15) {
            nv15_vfc.v.off[s] = (uint8_t) (C3D(g, NV_C3D_VTXBUF_OFFSET(s)) - (uint32_t) lo);
            if ((nv15_vfc.v.fmt[s] & 15) == 2) {
                int r = (4 - (nv15_vfc.v.off[s] & 3)) & 3;

                nv15_vfc.fres = (nv15_vfc.fres < 0 || nv15_vfc.fres == r) ? r : 4;
            }
        }
    memcpy(nv15_vfc.v.cur_col, g->cur_col, 4);
    memcpy(nv15_vfc.v.cur_col2, g->cur_col2, 4);
    memcpy(nv15_vfc.v.cur_tc, g->cur_tc, sizeof(g->cur_tc));
    memcpy(nv15_vfc.v.cur_nor, g->cur_nor, sizeof(g->cur_nor));
    nv15_vfc.v.fog0  = nv15_f(C3D(g, NV_C3D_VTX_FOG_1F));
    nv15_vfc.base    = (uint32_t) lo;
    nv15_vfc.stride  = stride;
    nv15_vfc.len     = (uint32_t) (hi - lo);
    nv15_vfc.ok      = 1;
    return 1;
}

/* NV15_OPT 131072: vertex idx copied raw into a record. Returns 0 to use nv15_3d_fetch. */
static int
nv15_3d_vin_raw(nv15_t *nv, nv_3d_t *g, uint32_t idx)
{
    nv_rb_t     *rb = nv15_rb;
    nv_rb_vin_t *v;
    uint64_t     off64;
    uint32_t     off, n, a0, m = nv->vram_size - 1;

    if (rb->nvin == NV_RB_MAX_VIN || !nv15_vfc_get(g))
        return 0;
    off64 = (uint64_t) nv15_vfc.base + (uint64_t) idx * nv15_vfc.stride;
    n     = nv15_vfc.len;
    if (off64 + n > 0xffffffffull)
        return 0;
    off = (uint32_t) off64;
    if (!nv15_vbpage.valid || nv15_vbpage.epoch != nv->dmac_epoch || nv15_vbpage.inst != g->dma_vtxbuf
        || off < nv15_vbpage.lo || off + n > nv15_vbpage.hi)
        nv15_vbpage_fill(nv, g->dma_vtxbuf, off);
    if (!nv15_vbpage.valid || off < nv15_vbpage.lo || off + n > nv15_vbpage.hi)
        return 0;
    a0 = nv15_vbpage.a_lo + (off - nv15_vbpage.lo);
    v  = &rb->vin[rb->nvin];
    if (nv15_vbpage.sys)
        dma_bm_read(a0, v->raw, n, (n & 3) ? 1 : 4);
    else {
        if ((a0 & m) + n > nv->vram_size)
            return 0;
        if (nv15_vfc.flt && (int) (a0 & 3) != nv15_vfc.fres)
            return 0;
        if (nv15_rb_busy || nv15_rb_held)
            nv15_rb_touch(nv, a0 & m, (int) n, RMM_DEV_R);
        memcpy(v->raw, &nv->svga.vram[a0 & m], n);
    }
    if (!rb->nst || nv15_rb_dirty)
        nv15_rb_intern(rb, g, NULL);
    if (rb->vf_gen != nv15_vf_gen) {
        if (rb->nvf == rb->capvf) {
            rb->capvf = rb->capvf ? rb->capvf * 2 : 16;
            rb->vf    = (nv_rb_vfmt_t *) realloc(rb->vf, sizeof(nv_rb_vfmt_t) * rb->capvf);
        }
        rb->vf[rb->nvf++] = nv15_vfc.v;
        rb->vf_gen        = nv15_vf_gen;
    }
    v->st       = rb->nst - 1;
    v->vf       = rb->nvf - 1;
    rb->hold[3] = rb->nvin++;
    rb->hmask |= 8;
    nv15_3d_vertex_ix(nv, g);
    return 1;
}

/* Vertex idx from DMA_VTXBUF slots: VTXBUF_BATCH, ELEMENT_U16/U32. glDrawArrays/Elements, D3D DrawIndexedPrimitive. */
static void
nv15_3d_vtxbuf_vertex(nv15_t *nv, nv_3d_t *g, uint32_t idx)
{
    float    pos[4] = { 0, 0, 0, 1 }, c[4] = { 0, 0, 0, 1 }, c2[4] = { 0, 0, 0, 1 }, tc[2][4], nor[4], fog[4];
    uint8_t  col[4], col2[4];
    int      n;

    g->vb_draw |= !g->inl_on;
    /* raw copy except under RMM watch */
    if ((nv15_opt & (NV_OPT_VTX_COPY_READ | NV_OPT_WORKER_XFORM | NV_OPT_VTX_PAGE_CACHE)) == (NV_OPT_VTX_COPY_READ | NV_OPT_WORKER_XFORM | NV_OPT_VTX_PAGE_CACHE) && !g->inl_on && !NV15_DEV_WATCHING) {
        nv15_3d_emit_start(nv, g);
        if (nv15_rb_ix && nv15_3d_vin_raw(nv, g, idx)) {
            nv15_3d_started = 0;
            return;
        }
    }
    n = nv15_3d_fetch(nv, g, 0, idx, pos);
    if (n == 4 && !(C3D(g, NV_C3D_VTXBUF_FMT(0)) & NV_VTXFMT_HOMOGENEOUS))
        pos[3] = 1.0f;
    if (nv15_3d_fetch(nv, g, 1, idx, c))
        for (int i = 0; i < 4; i++)
            col[i] = nv15_unorm8(c[i]);
    else
        memcpy(col, g->cur_col, 4);
    if (nv15_3d_fetch(nv, g, 2, idx, c2))
        for (int i = 0; i < 4; i++)
            col2[i] = nv15_unorm8(c2[i]);
    else
        memcpy(col2, g->cur_col2, 4);
    memcpy(tc, g->cur_tc, sizeof(tc));
    for (int k = 0; k < 2; k++) {
        float a[4] = { 0, 0, 0, 1 };

        if (nv15_3d_fetch(nv, g, 3 + k, idx, a))
            memcpy(tc[k], a, sizeof(a));
    }
    memcpy(nor, g->cur_nor, sizeof(g->cur_nor));
    nv15_3d_fetch(nv, g, 5, idx, nor);
    /* Vertex fog attribute: slot 7, else specular alpha, D3D fog, else FOG_COORD. */
    fog[0] = nv15_f(C3D(g, NV_C3D_VTX_FOG_1F));
    if (!nv15_3d_fetch(nv, g, 7, idx, fog) && ((C3D(g, NV_C3D_VTXBUF_FMT(2)) >> 4) & 15) == 4)
        fog[0] = col2[3] / 255.0f;
    nv15_3d_emit(nv, g, pos, nor, col, col2, (const float (*)[4]) tc, fog[0]);
}

/* BEGIN: raise nv15.3d.unmodelled for every enabled unmodelled state. */
static void
nv15_3d_check(nv15_t *nv, nv_3d_t *g)
{
    static const uint16_t enables[] = { NV_C3D_POINT_SMOOTH_ENABLE, NV_C3D_LINE_SMOOTH_ENABLE, NV_C3D_POLYGON_SMOOTH_ENABLE,
                                        NV_C3D_STENCIL_ENABLE, NV_C3D_POLYGON_OFFSET_POINT_ENABLE,
                                        NV_C3D_POLYGON_OFFSET_LINE_ENABLE, NV_C3D_POLYGON_OFFSET_FILL_ENABLE,
                                        NV_C3D_SKIN_ENABLE };
    uint32_t              fmt = C3D(g, NV_C3D_RT_FORMAT);

    for (unsigned i = 0; i < sizeof(enables) / sizeof(enables[0]); i++)
        if (C3D(g, enables[i])) {
            nv15_mthd_note(nv, g->chid, 0, NV_NOTE_CLS_C3D_STATE, enables[i], C3D(g, enables[i]), "3D state not modelled");
            nv15_cc_drop(enables[i], C3D(g, enables[i]));
            RMM_DEV_EVENT("nv15.3d.unmodelled", enables[i], C3D(g, enables[i]));
        }
    for (uint32_t m = NV_C3D_TEX_GEN_FIRST; m <= NV_C3D_TEX_GEN_LAST; m += 4) {
        uint32_t mode = C3D(g, m);
        if (mode && mode != NV_GL_EYE_LINEAR && mode != NV_GL_OBJECT_LINEAR && mode != NV_GL_SPHERE_MAP
            && mode != NV_GL_NORMAL_MAP && mode != NV_GL_REFLECTION_MAP) {
            nv15_mthd_note(nv, g->chid, 0, NV_NOTE_CLS_C3D_STATE, m, mode, "TEX_GEN mode not modelled");
            nv15_cc_drop(m, mode);
            RMM_DEV_EVENT("nv15.3d.unmodelled", m, mode);
        }
    }
    for (int s = 0; s < NV_C3D_VTXBUF_SLOTS; s++) {
        uint32_t vf = C3D(g, NV_C3D_VTXBUF_FMT(s)), ty = vf & NV_VTXFMT_TYPE_MASK;
        if (((vf >> NV_VTXFMT_FIELDS_SHIFT) & NV_VTXFMT_FIELDS_MASK) && ty != NV_VTXFMT_TYPE_B8G8R8A8
            && ty != NV_VTXFMT_TYPE_FLOAT && ty != NV_VTXFMT_TYPE_U8) {
            nv15_mthd_note(nv, g->chid, 0, NV_NOTE_CLS_C3D_STATE, NV_C3D_VTXBUF_FMT(s), vf, "vertex buffer attribute type not modelled");
            nv15_cc_drop(NV_C3D_VTXBUF_FMT(s), vf);
            RMM_DEV_EVENT("nv15.3d.unmodelled", NV_C3D_VTXBUF_FMT(s), vf);
        }
    }
    for (int t = 0; t < 2; t++) {
        nv_tex_t    tx;
        uint32_t    m   = 0;
        const char *why = NULL;

        if (!nv15_3d_tex_state(nv, g, t, &tx, &m, &why)) {
            nv15_mthd_note(nv, g->chid, 0, NV_NOTE_CLS_C3D_STATE, m, C3D(g, m), why);
            nv15_cc_drop(m, C3D(g, m));
            RMM_DEV_EVENT("nv15.3d.unmodelled", m, C3D(g, m));
        }
    }
    if (g->prim < NV_PRIM_TRIANGLES) {
        nv15_mthd_note(nv, g->chid, 0, NV_NOTE_CLS_C3D_STATE, NV_C3D_BEGIN_END_ALT, g->prim, "points and lines not modelled");
        nv15_cc_drop(NV_C3D_BEGIN_END_ALT, g->prim);
        RMM_DEV_EVENT("nv15.3d.unmodelled", NV_C3D_BEGIN_END_ALT, g->prim);
    }
    if ((((fmt >> NV_RT_TYPE_SHIFT) & NV_RT_TYPE_MASK) != NV_RT_TYPE_LINEAR
         && (((fmt >> NV_RT_TYPE_SHIFT) & NV_RT_TYPE_MASK) != NV_RT_TYPE_SWIZZLED
             || ((fmt >> NV_RT_LW_SHIFT) & 0xff) > NV_RT_MAX_LOG2 || (fmt >> NV_RT_LH_SHIFT) > NV_RT_MAX_LOG2))
        || nv15_2d_base(nv, g->dma_color, C3D(g, NV_C3D_COLOR_OFFSET)) < 0) {
        nv15_mthd_note(nv, g->chid, 0, NV_NOTE_CLS_C3D_STATE, NV_C3D_RT_FORMAT, fmt,
                       "render target not linear or swizzled up to 2048 in VRAM, nothing drawn");
        nv15_cc_drop(NV_C3D_RT_FORMAT, fmt);
        RMM_DEV_EVENT("nv15.3d.unmodelled", NV_C3D_RT_FORMAT, fmt);
    }
    if ((fmt & NV_RT_FMT_MASK) == NV_RT_FMT_R5G6B5 && C3D(g, NV_C3D_DITHER_ENABLE)) {
        nv15_mthd_note(nv, g->chid, 0, NV_NOTE_CLS_C3D_STATE, NV_C3D_DITHER_ENABLE, 1, "dither on a 16 bpp target not modelled");
        nv15_cc_drop(NV_C3D_DITHER_ENABLE, 1);
        RMM_DEV_EVENT("nv15.3d.unmodelled", NV_C3D_DITHER_ENABLE, 1);
    }
    if (C3D(g, NV_C3D_CULL_FACE_ENABLE)) {
        uint32_t mode = C3D(g, NV_C3D_CULL_FACE), ff = C3D(g, NV_C3D_FRONT_FACE);
        if (mode != NV_GL_FRONT && mode != NV_GL_BACK && mode != NV_GL_FRONT_AND_BACK) {
            nv15_mthd_note(nv, g->chid, 0, NV_NOTE_CLS_C3D_STATE, NV_C3D_CULL_FACE, mode, "cull face mode not GL FRONT, BACK or FRONT_AND_BACK");
            nv15_cc_drop(NV_C3D_CULL_FACE, mode);
            RMM_DEV_EVENT("nv15.3d.unmodelled", NV_C3D_CULL_FACE, mode);
        }
        if (ff != NV_GL_CW && ff != NV_GL_CCW) {
            nv15_mthd_note(nv, g->chid, 0, NV_NOTE_CLS_C3D_STATE, NV_C3D_FRONT_FACE, ff, "front face not GL CW or CCW");
            nv15_cc_drop(NV_C3D_FRONT_FACE, ff);
            RMM_DEV_EVENT("nv15.3d.unmodelled", NV_C3D_FRONT_FACE, ff);
        }
    }
    for (uint32_t m = NV_C3D_POLYGON_MODE_FRONT; m <= NV_C3D_POLYGON_MODE_BACK; m += 4)
        if (C3D(g, m) != NV_GL_FILL && C3D(g, m)) {
            nv15_mthd_note(nv, g->chid, 0, NV_NOTE_CLS_C3D_STATE, m, C3D(g, m), "polygon mode not FILL, drawn filled");
            nv15_cc_drop(m, C3D(g, m));
            RMM_DEV_EVENT("nv15.3d.unmodelled", m, C3D(g, m));
        }
    /* clip mode and rects 1-7: Mesa writes 0; only rect 0 modelled */
    for (uint32_t m = NV_C3D_VIEWPORT_CLIP_MODE; m <= NV_C3D_VIEWPORT_CLIP_LAST; m += 4)
        if ((m == NV_C3D_VIEWPORT_CLIP_MODE
             || (m >= NV_C3D_VIEWPORT_CLIP_HORIZ(1) && m != NV_C3D_VIEWPORT_CLIP_VERT(0)))
            && C3D(g, m)) {
            nv15_mthd_note(nv, g->chid, 0, NV_NOTE_CLS_C3D_STATE, m, C3D(g, m), "viewport clip mode or rectangle 1-7 not modelled");
            nv15_cc_drop(m, C3D(g, m));
            RMM_DEV_EVENT("nv15.3d.unmodelled", m, C3D(g, m));
        }
    /* colour formats 4 and 5 = X8R8G8B8: Detonator 4, Mesa 5 */
    if ((fmt & NV_RT_FMT_MASK) != NV_RT_FMT_R5G6B5 && (fmt & NV_RT_FMT_MASK) != NV_RT_FMT_X8R8G8B8_D3D
        && (fmt & NV_RT_FMT_MASK) != NV_RT_FMT_X8R8G8B8_GL && (fmt & NV_RT_FMT_MASK) != NV_RT_FMT_A8R8G8B8
        && (fmt & NV_RT_FMT_MASK) != NV_RT_FMT_B8) {
        nv15_mthd_note(nv, g->chid, 0, NV_NOTE_CLS_C3D_STATE, NV_C3D_RT_FORMAT, fmt, "render target colour format not modelled");
        nv15_cc_drop(NV_C3D_RT_FORMAT, fmt);
        RMM_DEV_EVENT("nv15.3d.unmodelled", NV_C3D_RT_FORMAT, fmt);
    }
    if (C3D(g, NV_C3D_BLEND_FUNC_ENABLE)) {
        uint32_t eq = C3D(g, NV_C3D_BLEND_EQUATION);
        if (eq != NV_GL_FUNC_ADD && eq != NV_GL_MIN && eq != NV_GL_MAX && eq != NV_GL_FUNC_SUBTRACT
            && eq != NV_GL_FUNC_REVERSE_SUBTRACT) {
            nv15_mthd_note(nv, g->chid, 0, NV_NOTE_CLS_C3D_STATE, NV_C3D_BLEND_EQUATION, eq, "blend equation not modelled");
            nv15_cc_drop(NV_C3D_BLEND_EQUATION, eq);
            RMM_DEV_EVENT("nv15.3d.unmodelled", NV_C3D_BLEND_EQUATION, eq);
        }
        for (uint32_t m = NV_C3D_BLEND_FUNC_SRC; m <= NV_C3D_BLEND_FUNC_DST; m += 4)
            if (!nv15_blend_factor_known(C3D(g, m))) {
                nv15_mthd_note(nv, g->chid, 0, NV_NOTE_CLS_C3D_STATE, m, C3D(g, m), "blend factor not modelled");
                nv15_cc_drop(m, C3D(g, m));
                RMM_DEV_EVENT("nv15.3d.unmodelled", m, C3D(g, m));
            }
    }
}

/* TEST_DEBUG: BEGIN_END 17FC: glBegin/glEnd, D3D DrawPrimitive start and end. */
static void
nv15_3d_begin_end(nv15_t *nv, nv_3d_t *g, uint32_t prim)
{
    int ccs;

    if (prim) {
        g->prim = prim;
        g->nvtx = g->tris = g->pixels = 0;
        g->vb_draw  = 0;
        nv15_rb_gq  = 0;
        nv15_3d_check(nv, g);
        return;
    }
    /* the draw log line needs whole pixel counts: drain while it logs */
    if (nv15_rb_pending() && g->draws < NV_PROBE_DRAW_LINES && nv15_logf)
        nv15_rb_flush(nv, NV_RBW_LOG);
    if (g->draws < NV_PROBE_DRAW_LINES)
        nv15_logline("3D draw %u ch%d: primitive %u, %u vertices, %u triangles, %u pixels, %u clipped so far\n",
                     g->draws, g->chid, g->prim, g->nvtx, g->tris, g->pixels, g->clipped);
    if (nv15_fl_on && nv15_fl_lines++ < NV_PROBE_FRAME_LINES_MAX) {
        nv15_logline("3D frame draw %u: prim %u tris %u | kept %u front %u back %u culled %u wdrop %u clipped %u | "
                     "z %.1f..%.1f w %g..%g | cull %u %03x %03x | depth %u %03x %u range %g %g tz %g | 290 %08x "
                     "inl %d slot0 %08x\n",
                     g->draws, g->prim, g->tris, nv15_fl.kept, nv15_fl.front, nv15_fl.back, nv15_fl.culled,
                     nv15_fl.wdrop, g->clipped - nv15_fl.clip0, nv15_fl.zmin, nv15_fl.zmax, nv15_fl.wmin,
                     nv15_fl.wmax, C3D(g, NV_C3D_CULL_FACE_ENABLE), C3D(g, NV_C3D_CULL_FACE), C3D(g, NV_C3D_FRONT_FACE), C3D(g, NV_C3D_DEPTH_TEST_ENABLE), C3D(g, NV_C3D_DEPTH_FUNC),
                     C3D(g, NV_C3D_DEPTH_WRITE_ENABLE), nv15_f(C3D(g, NV_C3D_DEPTH_RANGE_NEAR)), nv15_f(C3D(g, NV_C3D_DEPTH_RANGE_FAR)), nv15_f(C3D(g, NV_C3D_VIEWPORT_TRANSLATE(2))),
                     C3D(g, NV_C3D_WBUFFER_CTL), g->inl_on, C3D(g, NV_C3D_VTXBUF_FMT(0)));
        nv15_fl_reset(g);
    }
    /* Pixel counts across batches. NV15_OPT 64 ends the draw now; the reap completes the count. */
    if (nv15_rb && nv15_rb_busy && nv15_rb->open_seq > nv15_rb->reaped) {
        nv_rb_t *rb = nv15_rb;

        if (!(nv15_opt & NV_OPT_ASYNC_DRAW_END))
            nv15_rb_wait_upto(nv, rb->open_seq, NV_RBW_DRAWEND);
        else if (rb->cur_rec < 0) {
            if (rb->nrec == rb->caprec) {
                rb->caprec = rb->caprec ? rb->caprec * 2 : 64;
                rb->rec    = (nv_rb_rec_t *) realloc(rb->rec, sizeof(nv_rb_rec_t) * rb->caprec);
            }
            memset(&rb->rec[rb->nrec], 0, sizeof(nv_rb_rec_t));
            rb->rec[rb->nrec].draw = g->draws;
            rb->cur_rec            = (int) rb->nrec++;
        }
    }
    ccs = nv15_cc_add(g);
    if (nv15_rb && nv15_rb->cur_rec >= 0) {
        nv_rb_rec_t *r = &nv15_rb->rec[nv15_rb->cur_rec];

        r->a           = (g->prim << NV_DRAW_REC_PRIM_SHIFT) | (g->tris & NV_DRAW_REC_TRIS_MASK);
        r->pixels      = g->pixels;
        r->ended       = 1;
        r->cc          = ccs;
        nv15_rb->cur_rec = -1;
    } else
        RMM_DEV_EVENT("nv15.3d.draw", (g->prim << NV_DRAW_REC_PRIM_SHIFT) | (g->tris & NV_DRAW_REC_TRIS_MASK), g->pixels);
    {
        /* each new render target once, counted against the 2D log of the display mode */
        static uint32_t last_rt[5];
        uint32_t        rt[5] = { C3D(g, NV_C3D_RT_HORIZ), C3D(g, NV_C3D_RT_VERT), C3D(g, NV_C3D_RT_FORMAT),
                                  C3D(g, NV_C3D_RT_PITCH), C3D(g, NV_C3D_COLOR_OFFSET) };

        if (memcmp(rt, last_rt, sizeof rt) && nv15_2d_mode_logs++ < NV_2D_MODE_LOG_MAX) {
            memcpy(last_rt, rt, sizeof rt);
            nv15_logline("3D target RT %08x %08x format %08x pitch %08x colour offset %08x zeta offset %08x, draw %u "
                         "pixels %u\n", rt[0], rt[1], rt[2], rt[3], rt[4], C3D(g, NV_C3D_ZETA_OFFSET), g->draws,
                         g->pixels);
            {
                /* The state methods that changed since the previous target. */
                static uint32_t prev_m[NV_C3D_TARGET_DIFF_WORDS];
                int             n = 0;

                for (int i = 0; i < NV_C3D_TARGET_DIFF_WORDS && n < NV_C3D_TARGET_DIFF_MAX; i++)
                    if (g->m[i] != prev_m[i]) {
                        nv15_logline("3D target state %04x %08x was %08x\n", i * 4, g->m[i], prev_m[i]);
                        n++;
                    }
                memcpy(prev_m, g->m, sizeof prev_m);
            }
        }
    }
    if (g->draws && !(g->draws & 4095))
        nv15_logline("3D draw %u ch%d: %u triangles clipped so far\n", g->draws, g->chid, g->clipped);
    g->draws++;
    g->prim = 0;
    if (nv15_rb)
        nv15_rb->hmask = 0;
    nv15_rb_ix = 0;
}

/* 3D NOTIFY: flush, write notifier with the PTIMER time. */
static void
nv15_3d_notify(nv15_t *nv, nv_3d_t *g, uint32_t data)
{
    uint64_t t;

    if (!g->dma_notify)
        return;
    nv15_rb_flush(nv, NV_RBW_NOTIFY);
    t = nv15_ptimer_ns(nv);
    nv15_dma_wr32(nv, g->dma_notify, NV_NTF_TIME_LO, (uint32_t) t);
    nv15_dma_wr32(nv, g->dma_notify, NV_NTF_TIME_HI, (uint32_t) (t >> 32));
    nv15_dma_wr32(nv, g->dma_notify, NV_NTF_DATA, data);
    nv15_dma_wr32(nv, g->dma_notify, NV_NTF_STATUS, 0x00000000);
}

/* Celsius method. Returns 1 if taken: state stored, action methods run. */
static int
nv15_3d_method(nv15_t *nv, int chid, uint32_t cls, uint32_t mthd, uint32_t data)
{
    nv_3d_t *g = &nv->c3d;

    if (!NV_CLS_IS_CELSIUS(cls))
        return 0;
    if (!nv15_c3d_is_known(mthd))
        return 0;
    if (g->chid != chid && g->draws)
        nv15_mthd_note(nv, chid, 0, cls, 0, chid, "3D used from a second channel: one 3D context is modelled");
    g->chid = chid;
    if (g->notify_pending && mthd != NV_MTHD_NOTIFY) {
        nv15_3d_notify(nv, g, data);
        g->notify_pending = 0;
    }
    if (mthd >= NV_C3D_ELEMENT_U16 && mthd < NV_C3D_ELEMENT_U32) {
        if (g->prim) {
            nv15_3d_vtxbuf_vertex(nv, g, data & 0xffff);
            nv15_3d_vtxbuf_vertex(nv, g, data >> 16);
        }
        return 1;
    }
    if (mthd >= NV_C3D_ELEMENT_U32 && mthd < NV_C3D_BEGIN_END) {
        if (g->prim)
            nv15_3d_vtxbuf_vertex(nv, g, data);
        return 1;
    }
    if (mthd >= NV_C3D_VTXBUF_DATA) {
        /* VTXBUF_DATA 1800: inline vertex, D3D DrawPrimitiveUP; drawn on its last dword */
        uint32_t bytes = 0;

        for (int k = 0; k < NV_C3D_VTXBUF_SLOTS; k++)
            bytes += nv15_3d_slot_bytes(C3D(g, NV_C3D_VTXBUF_FMT(k)));
        if (g->inl_n < NV_C3D_INLINE_MAX_DWORDS)
            g->inl[g->inl_n++] = data;
        if (bytes && g->inl_n * 4 >= bytes) {
            if (g->prim) {
                g->inl_on = 1;
                nv15_3d_vtxbuf_vertex(nv, g, 0);
                g->inl_on = 0;
            }
            g->inl_n = 0;
        }
        return 1;
    }
    if (mthd == NV_C3D_BEGIN_END_INLINE) {
        g->inl_n = 0;
        nv15_3d_begin_end(nv, g, data);
        return 1;
    }
    if (mthd >= NV_C3D_BATCH) {
        if (g->prim)
            for (uint32_t i = 0; i <= (data >> NV_BATCH_COUNT_SHIFT); i++)
                nv15_3d_vtxbuf_vertex(nv, g, (data & NV_BATCH_FIRST_MASK) + i);
        return 1;
    }
    /* pixel stage never reads per-vertex methods 0C00-0DFF */
    if (C3D(g, mthd) != data && (mthd < NV_C3D_VERTEX_ATTR_FIRST || mthd >= NV_C3D_VERTEX_ATTR_END)) {
        nv15_rb_dirty = 1;
        nv15_rb_mgen++;
    }
    if (mthd >= NV_C3D_VERTEX_ATTR_FIRST && mthd < NV_C3D_VERTEX_ATTR_END)
        nv15_vf_gen++;
    C3D(g, mthd) = data;
    switch (mthd) {
        case NV_MTHD_NOTIFY: g->notify_pending = 1; break;
        case NV_MTHD_DMA_NOTIFY: g->dma_notify = nv15_ctxdma(nv, chid, data); break;
        case NV_C3D_DMA_TEXTURE(0): g->dma_tex[0] = nv15_ctxdma(nv, chid, data); break;
        case NV_C3D_DMA_TEXTURE(1): g->dma_tex[1] = nv15_ctxdma(nv, chid, data); break;
        case NV_C3D_DMA_VTXBUF: g->dma_vtxbuf = nv15_ctxdma(nv, chid, data); break;
        case NV_C3D_DMA_COLOR: g->dma_color = nv15_ctxdma(nv, chid, data); break;
        case NV_C3D_DMA_ZETA: g->dma_zeta = nv15_ctxdma(nv, chid, data); break;
        case NV_C3D_COL_4F(0): case NV_C3D_COL_4F(1): case NV_C3D_COL_4F(2): case NV_C3D_COL_4F(3):
            g->cur_col[(mthd - NV_C3D_COL_4F(0)) >> 2] = nv15_unorm8(nv15_f(data));
            break;
        case NV_C3D_COL_3F(0): case NV_C3D_COL_3F(1): case NV_C3D_COL_3F(2):
            g->cur_col[(mthd - NV_C3D_COL_3F(0)) >> 2] = nv15_unorm8(nv15_f(data));
            g->cur_col[3] = 255;
            break;
        case NV_C3D_COL_4B:
            for (int i = 0; i < 4; i++)
                g->cur_col[i] = (data >> (8 * i)) & 0xff;
            break;
        case NV_C3D_NOR_3F(0): case NV_C3D_NOR_3F(1): case NV_C3D_NOR_3F(2):
            g->cur_nor[(mthd - NV_C3D_NOR_3F(0)) >> 2] = nv15_f(data);
            break;
        case NV_C3D_COL2_3F(0): case NV_C3D_COL2_3F(1): case NV_C3D_COL2_3F(2):
            g->cur_col2[(mthd - NV_C3D_COL2_3F(0)) >> 2] = nv15_unorm8(nv15_f(data));
            break;
        case NV_C3D_TX0_2F: case NV_C3D_TX0_2F + 4: /* TX0_2F s t, and TX1_2F: r = 0, q = 1 */
        case NV_C3D_TX1_2F: case NV_C3D_TX1_2F + 4: {
            int k = (mthd >= NV_C3D_TX1_2F);
            g->cur_tc[k][(mthd - (k ? NV_C3D_TX1_2F : NV_C3D_TX0_2F)) >> 2] = nv15_f(data);
            g->cur_tc[k][2] = 0.0f;
            g->cur_tc[k][3] = 1.0f;
            break;
        }
        case NV_C3D_TX0_4F: case NV_C3D_TX0_4F + 4: case NV_C3D_TX0_4F + 8: case NV_C3D_TX0_4F + 12: /* TX0_4F s t r q, and TX1_4F */
        case NV_C3D_TX1_4F: case NV_C3D_TX1_4F + 4: case NV_C3D_TX1_4F + 8: case NV_C3D_TX1_4F + 12: {
            int k = (mthd >= NV_C3D_TX1_4F);
            g->cur_tc[k][(mthd - (k ? NV_C3D_TX1_4F : NV_C3D_TX0_4F)) >> 2] = nv15_f(data);
            break;
        }
        case NV_C3D_TX0_2I: case NV_C3D_TX1_2I: /* TX0_2I and TX1_2I: signed 16-bit s in 15:0, t in 31:16, r = 0, q = 1 */
        case NV_C3D_TX0_4I: case NV_C3D_TX1_4I: /* TX0_4I and TX1_4I, the s t word */
        case NV_C3D_TX0_4I + 4: case NV_C3D_TX1_4I + 4: { /* the r q word */
            int k = (mthd >= NV_C3D_TX1_2I), rq = (mthd == NV_C3D_TX0_4I + 4 || mthd == NV_C3D_TX1_4I + 4);
            g->cur_tc[k][rq ? 2 : 0] = (float) (int16_t) (data & 0xffff);
            g->cur_tc[k][rq ? 3 : 1] = (float) (int16_t) (data >> 16);
            if (mthd == NV_C3D_TX0_2I || mthd == NV_C3D_TX1_2I) {
                g->cur_tc[k][2] = 0.0f;
                g->cur_tc[k][3] = 1.0f;
            }
            break;
        }
        case NV_C3D_POS_3F(2): /* VERTEX_POS_3F z, then 4F w: the last component emits the vertex */
        case NV_C3D_POS_4F(3):
            if (g->prim) {
                uint32_t b      = (mthd == NV_C3D_POS_3F(2)) ? NV_C3D_POS_3F(0) : NV_C3D_POS_4F(0);
                float    pos[4] = { nv15_f(C3D(g, b)), nv15_f(C3D(g, b + 4)), nv15_f(C3D(g, b + 8)),
                                    (mthd == NV_C3D_POS_3F(2)) ? 1.0f : nv15_f(C3D(g, NV_C3D_POS_4F(3))) };
                nv15_3d_emit(nv, g, pos, g->cur_nor, g->cur_col, g->cur_col2, (const float (*)[4]) g->cur_tc,
                             nv15_f(C3D(g, NV_C3D_VTX_FOG_1F)));
            }
            break;
        case NV_C3D_BEGIN_END_ALT:
        case NV_C3D_BEGIN_END:
            nv15_3d_begin_end(nv, g, data);
            break;
        default:
            break;
    }
    return 1;
}

/* 3D front end, NV15_OPT 4194304: runs the Celsius and 2D engine methods the pusher queues. NOTES: 3D front end */
#define NV_A3D_RING 65536 /* queued methods */
#define NV_A3D_EVQ  256   /* RMM events from the front end waiting for the emulation thread */
#define NV_A3D_END  0xffffffffu /* method of the pusher end mark */
#define NV_A3D_SPIN_NS 200000 /* host ns the front end and a wait for it poll before sleeping on an event */

/* One poll of a spin loop. */
static void
nv15_a3d_pause(void)
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}

typedef struct {
    uint32_t mthd, data, inst;
    uint16_t chid, cls;
    uint8_t  subc;
} nv_a3d_ent_t;

typedef struct {
    const char *name;
    uint32_t    a, b;
} nv_a3d_ev_t;

typedef struct {
    nv15_t      *nv;
    thread_t    *thread;
    event_t     *wake, *idle;
    int          run, sleeping, want_room;
    uint64_t     head, tail;
    uint64_t     pace_ns;
    uint32_t     ev_head, ev_tail, ev_lost;
    nv_a3d_ev_t  ev[NV_A3D_EVQ];
    nv_a3d_ent_t q[NV_A3D_RING];
} nv_a3d_t;

static nv_a3d_t *nv15_a3d;
static uint64_t  nv15_a3d_pwait_ns; /* host ns the pusher waited for the front end, left out of its pace charge */

/* Methods queued and not yet run; 0 on the front end itself. */
static int
nv15_a3d_busy(void)
{
    return nv15_a3d && !nv15_on_a3d && __atomic_load_n(&nv15_a3d->tail, __ATOMIC_ACQUIRE) != nv15_a3d->head;
}

#ifdef USE_RMM
static void
nv15_a3d_event(const char *name, uint32_t a, uint32_t b)
{
    nv_a3d_t *q = nv15_a3d;
    uint32_t  h;

    if (!q)
        return;
    h = q->ev_head;
    if (h - __atomic_load_n(&q->ev_tail, __ATOMIC_ACQUIRE) >= NV_A3D_EVQ) {
        q->ev_lost++;
        return;
    }
    q->ev[h & (NV_A3D_EVQ - 1)].name = name;
    q->ev[h & (NV_A3D_EVQ - 1)].a    = a;
    q->ev[h & (NV_A3D_EVQ - 1)].b    = b;
    __atomic_store_n(&q->ev_head, h + 1, __ATOMIC_RELEASE);
}
#endif

/* Raise the front end's queued RMM events; emulation thread. */
static void
nv15_a3d_ev_flush(void)
{
#ifdef USE_RMM
    nv_a3d_t *q = nv15_a3d;
    uint32_t  t, h;

    if (!q || nv15_on_a3d)
        return;
    t = q->ev_tail;
    h = __atomic_load_n(&q->ev_head, __ATOMIC_ACQUIRE);
    for (; t != h; t++)
        if (rmm_dev_armed)
            rmm_dev_event(q->ev[t & (NV_A3D_EVQ - 1)].name, q->ev[t & (NV_A3D_EVQ - 1)].a,
                          q->ev[t & (NV_A3D_EVQ - 1)].b);
    __atomic_store_n(&q->ev_tail, t, __ATOMIC_RELEASE);
#endif
}

/* Wait until the front end has run every queued method; any thread but the front end. */
static void
nv15_a3d_drain(int cause)
{
    nv_a3d_t *q = nv15_a3d;
    uint64_t  t, t1;

    if (!q || nv15_on_a3d)
        return;
    if (__atomic_load_n(&q->tail, __ATOMIC_ACQUIRE) != q->head) {
        t = nv15_ns();
        if (__atomic_exchange_n(&q->sleeping, 0, __ATOMIC_SEQ_CST))
            thread_set_event(q->wake);
        while (__atomic_load_n(&q->tail, __ATOMIC_ACQUIRE) != q->head && nv15_ns() - t < NV_A3D_SPIN_NS)
            nv15_a3d_pause();
        for (;;) {
            thread_reset_event(q->idle);
            if (__atomic_load_n(&q->tail, __ATOMIC_ACQUIRE) == q->head)
                break;
            thread_set_event(q->wake);
            thread_wait_event(q->idle, 10);
        }
        t1 = nv15_ns();
        nv15_perf.wait_ns[cause] += t1 - t;
        nv15_perf.wait_n[cause]++;
        if (q->nv->in_pusher)
            nv15_a3d_pwait_ns += t1 - t;
        nv15_tr_add(NV_TRL_EMU, NV_TRK_WAIT, cause, t, t1, 0, 0);
    }
}

/* Queue one method, or the pusher end mark; waits while the ring is full. */
static void
nv15_a3d_put(int chid, int subc, uint32_t cls, uint32_t inst, uint32_t mthd, uint32_t data)
{
    nv_a3d_t     *q = nv15_a3d;
    uint64_t      h = q->head;
    nv_a3d_ent_t *e;

    if (h - __atomic_load_n(&q->tail, __ATOMIC_ACQUIRE) >= NV_A3D_RING) {
        uint64_t t = nv15_ns(), t1;

        __atomic_store_n(&q->want_room, 1, __ATOMIC_SEQ_CST);
        thread_set_event(q->wake);
        for (;;) {
            thread_reset_event(q->idle);
            if (h - __atomic_load_n(&q->tail, __ATOMIC_ACQUIRE) < NV_A3D_RING)
                break;
            thread_wait_event(q->idle, 10);
        }
        __atomic_store_n(&q->want_room, 0, __ATOMIC_RELAXED);
        t1 = nv15_ns();
        nv15_perf.wait_ns[NV_RBW_A3D_OTHER] += t1 - t;
        nv15_perf.wait_n[NV_RBW_A3D_OTHER]++;
        if (q->nv->in_pusher)
            nv15_a3d_pwait_ns += t1 - t;
    }
    e       = &q->q[h & (NV_A3D_RING - 1)];
    e->mthd = mthd;
    e->data = data;
    e->inst = inst;
    e->chid = (uint16_t) chid;
    e->cls  = (uint16_t) cls;
    e->subc = (uint8_t) subc;
    __atomic_store_n(&q->head, h + 1, __ATOMIC_SEQ_CST);
    /* only the first method after the front end went to sleep wakes it */
    if (__atomic_exchange_n(&q->sleeping, 0, __ATOMIC_SEQ_CST))
        thread_set_event(q->wake);
}

/* Does method mthd on subchannel subc go to the front end? */
static int
nv15_a3d_takes(nv15_t *nv, const nv_chan_t *ch, int subc, uint32_t mthd)
{
    uint32_t cls = ch->subc_class[subc];

    if (mthd < NV_MTHD_CLASS_FIRST || !ch->subc_engine[subc] || !cls || cls == NV_CLS_M2MF || NV15_DEV_WATCHING
        || (nv15_opt & NV_OPT_RING_YIELD) || mthd == NV_MTHD_NOTIFY || mthd == NV_MTHD_DMA_NOTIFY)
        return 0;
    if (!NV_CLS_IS_CELSIUS(cls))
        return 1;
    /* only the emulation thread sets and clears notify_pending */
    if (nv->c3d.notify_pending || (mthd >= NV_MTHD_DMA_NOTIFY && mthd <= NV_C3D_DMA_ZETA))
        return 0;
    return nv15_c3d_is_known(mthd);
}

/* One queued method, as nv15_method runs an engine method past its notify and M2MF cases. */
static void
nv15_a3d_run(nv15_t *nv, const nv_a3d_ent_t *e)
{
    uint32_t cls = e->cls, mthd = e->mthd;

    if (mthd == NV_A3D_END) {
        nv15_rb_pusher_end(nv);
        return;
    }
    nv->chan[e->chid].g2d.cur_inst = e->inst;
    if (NV_CLS_IS_CELSIUS(cls)) {
        nv15_3d_method(nv, e->chid, cls, mthd, e->data);
        return;
    }
    if (nv15_rb_pending()
        && !((nv15_opt & NV_OPT_RECT_RING)
             && (cls == NV_CLS_SURF2D_NV04 || cls == NV_CLS_SURF2D || cls == NV_CLS_CLIP || cls == NV_CLS_RECT))
        && !(nv15_opt & NV_OPT_METHOD_SCOPED)) {
        nv15_rbm_cnt[cls & 0xff][0]++;
        nv15_rb_flush(nv, NV_RBW_METHOD);
    }
    if (nv15_2d_method(nv, e->chid, cls, mthd, e->data))
        return;
    nv15_mthd_note(nv, e->chid, e->subc, cls, mthd, e->data, "not modelled");
    RMM_DEV_EVENT("nv15.fifo.unmodelled", (cls << 16) | mthd, e->data);
}

static void
nv15_a3d_thread(void *priv)
{
    nv_a3d_t *q = (nv_a3d_t *) priv;
    nv15_t   *nv = q->nv;

    nv15_on_a3d = 1;
    for (;;) {
        uint64_t h = __atomic_load_n(&q->head, __ATOMIC_ACQUIRE), t = q->tail, c = h - t, t0, t1;

        if (t == h) {
            thread_set_event(q->idle);
            if (!__atomic_load_n(&q->run, __ATOMIC_ACQUIRE))
                break;
            t0 = nv15_ns();
            while (__atomic_load_n(&q->head, __ATOMIC_ACQUIRE) == t && __atomic_load_n(&q->run, __ATOMIC_ACQUIRE)
                   && nv15_ns() - t0 < NV_A3D_SPIN_NS)
                nv15_a3d_pause();
            if (__atomic_load_n(&q->head, __ATOMIC_ACQUIRE) != t)
                continue;
            thread_reset_event(q->wake);
            __atomic_store_n(&q->sleeping, 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&q->head, __ATOMIC_SEQ_CST) == t && __atomic_load_n(&q->run, __ATOMIC_ACQUIRE))
                thread_wait_event(q->wake, -1);
            __atomic_store_n(&q->sleeping, 0, __ATOMIC_RELAXED);
            continue;
        }
        t0 = nv15_ns();
        for (; t != h; t++) {
            nv15_a3d_run(nv, &q->q[t & (NV_A3D_RING - 1)]);
            __atomic_store_n(&q->tail, t + 1, __ATOMIC_RELEASE);
            if (!((t + 1) & 1023) && __atomic_load_n(&q->want_room, __ATOMIC_SEQ_CST))
                thread_set_event(q->idle);
        }
        t1 = nv15_ns();
        __atomic_fetch_add(&q->pace_ns, t1 - t0, __ATOMIC_RELAXED);
        __atomic_fetch_add(&nv15_a3d_busy_ns, t1 - t0, __ATOMIC_RELAXED);
        __atomic_fetch_add(&nv15_a3d_n, c, __ATOMIC_RELAXED);
    }
}

static void
nv15_a3d_init(nv15_t *nv)
{
    nv_a3d_t *q = (nv_a3d_t *) calloc(1, sizeof(nv_a3d_t));

    if (!q)
        return;
    q->nv   = nv;
    q->run  = 1;
    q->wake = thread_create_event();
    q->idle = thread_create_event();
    memset(nv15_a3d_dmac, 0, sizeof(nv15_a3d_dmac));
    nv15_a3d    = q;
    nv15_a3d_on = 1;
    q->thread   = thread_create_named(nv15_a3d_thread, q, "nv15_3d_front");
}

static void
nv15_a3d_close(void)
{
    nv_a3d_t *q = nv15_a3d;

    if (!q)
        return;
    nv15_a3d_drain(NV_RBW_A3D_OTHER);
    __atomic_store_n(&q->run, 0, __ATOMIC_RELEASE);
    thread_set_event(q->wake);
    thread_wait(q->thread);
    thread_destroy_event(q->wake);
    thread_destroy_event(q->idle);
    nv15_a3d    = NULL;
    nv15_a3d_on = 0;
    free(q);
}

/* Software method, engine 0 or unbound subchannel: parks in CACHE1 at GET, PULL0 bit 8, CACHE_ERROR.
   Driver runs it; nv15_sw_resume continues. */
static void
nv15_sw_method(nv15_t *nv, int chid, int subc, uint32_t mthd, uint32_t data)
{
    uint32_t get = nv15_store_get(nv, NV_C1_GET, 0) & NV_C1_GET_MASK;
    uint32_t i   = get >> 2;

    nv15_store_set(nv, NV_C1_METHOD + i * NV_C1_ENTRY_STRIDE, ((uint32_t) subc << NV_C1_METHOD_SUBC_SHIFT) | mthd);
    nv15_store_set(nv, NV_C1_METHOD + i * NV_C1_ENTRY_STRIDE + 4, data);
    nv15_store_set(nv, NV_C1_GET, get);
    nv15_store_set(nv, NV_C1_PUT, (get + 4) & NV_C1_GET_MASK);
    nv15_store_set(nv, NV_C1_PULL0, NV_PULL0_ENABLE | NV_PULL0_STALL);
    nv15_logline("SW   ch%d s%d mthd %04x data %08x: CACHE_ERROR, software method\n", chid, subc, mthd, data);
    nv->sw_stall = 1;
    nv15_intr_raise(nv, NV_IS_PFIFO, NV_PFIFO_INTR_CACHE_ERROR);
}

static void nv15_pusher(nv15_t *nv, int chid);

/* Resume after the driver took the software method: CACHE_ERROR clear, PULL0 running. Unmoved GET counts as taken. */
static void
nv15_sw_resume(nv15_t *nv)
{
    int chid;

    if (!nv->sw_stall || (nv->intr[NV_IS_PFIFO] & NV_PFIFO_INTR_CACHE_ERROR)
        || !(nv15_store_get(nv, NV_C1_PULL0, 0) & NV_PULL0_ENABLE))
        return;
    nv->sw_stall = 0;
    nv15_store_set(nv, NV_C1_PUT, nv15_store_get(nv, NV_C1_GET, 0));
    nv15_store_set(nv, NV_C1_PULL0, nv15_store_get(nv, NV_C1_PULL0, 0) & ~NV_PULL0_STALL);
    chid = nv15_cur_chan(nv);
    if (nv15_store_get(nv, NV_PFIFO_MODE, 0) & (1u << chid))
        nv15_pusher(nv, chid);
}

/* 2D NOTIFY 0x104 / SET_DMA_NOTIFY 0x180: notifier 0 written at once; drivers wait for idle on it.
   Returns 1 if handled. */
static int
nv15_2d_notify(nv15_t *nv, nv_chan_t *ch, int chid, int subc, uint32_t mthd, uint32_t data)
{
    uint32_t inst = ch->subc_inst[subc];
    int      i, k = -1;

    if (mthd != NV_MTHD_NOTIFY && mthd != NV_MTHD_DMA_NOTIFY)
        return 0;
    for (i = 0; i < NV_NTF_OBJS; i++) {
        if (ch->ntf_inst[i] == inst)
            break;
        if (k < 0 && !ch->ntf_inst[i])
            k = i;
    }
    if (i == NV_NTF_OBJS) {
        i              = (k < 0) ? 0 : k;
        ch->ntf_inst[i] = inst;
        ch->ntf_dma[i]  = 0;
    }
    if (mthd == NV_MTHD_DMA_NOTIFY) {
        ch->ntf_dma[i] = nv15_ctxdma(nv, chid, data);
        return 1;
    }
    if (ch->ntf_dma[i]) {
        uint64_t t = nv15_ptimer_ns(nv);
        nv15_dma_wr32(nv, ch->ntf_dma[i], NV_NTF_TIME_LO, (uint32_t) t);
        nv15_dma_wr32(nv, ch->ntf_dma[i], NV_NTF_TIME_HI, (uint32_t) (t >> 32));
        nv15_dma_wr32(nv, ch->ntf_dma[i], NV_NTF_DATA, 0);
        nv15_dma_wr32(nv, ch->ntf_dma[i], NV_NTF_STATUS, 0x00000000); /* info16 0, status 0: done */
    } else
        nv15_logline("2D ch%d s%d NOTIFY with no notify DMA on object %05x\n", chid, subc, inst);
    return 1;
}

/* Method dispatch by subchannel: PFIFO, software, M2MF, 2D, 3D. */
static void
nv15_method(nv15_t *nv, int chid, int subc, uint32_t mthd, uint32_t data)
{
    nv_chan_t *ch = &nv->chan[chid];
    uint32_t   cls;

    if (!nv->in_pusher)
        nv->dmac_epoch++;
    if (nv15_a3d) {
        if (nv15_a3d_takes(nv, ch, subc, mthd)) {
            nv15_a3d_put(chid, subc, ch->subc_class[subc], ch->subc_inst[subc], mthd, data);
            return;
        }
        nv15_a3d_drain(NV_RBW_A3D_METHOD);
        nv15_a3d_ev_flush();
    }
    /* Non-3D methods flush render batches unless an NV15_OPT bit exempts them. NOTES: render workers */
    if (nv15_rb_pending()) {
        cls = ch->subc_class[subc];
        if ((mthd < NV_MTHD_CLASS_FIRST && !(nv15_opt & NV_OPT_FAST_LOW_METHODS))
            || (mthd >= NV_MTHD_CLASS_FIRST && !ch->subc_engine[subc] && !(nv15_opt & NV_OPT_FAST_SW_METHODS))
            || (mthd >= NV_MTHD_CLASS_FIRST && ch->subc_engine[subc] && !NV_CLS_IS_CELSIUS(cls)
                && !((nv15_opt & NV_OPT_RECT_RING) && mthd != NV_MTHD_NOTIFY && mthd != NV_MTHD_DMA_NOTIFY
                     && (cls == NV_CLS_SURF2D_NV04 || cls == NV_CLS_SURF2D || cls == NV_CLS_CLIP || cls == NV_CLS_RECT))
                && !((nv15_opt & NV_OPT_METHOD_SCOPED) && mthd != NV_MTHD_NOTIFY && mthd != NV_MTHD_DMA_NOTIFY
                     && cls != NV_CLS_M2MF))) {
            nv15_rbm_cnt[cls & 0xff][mthd < NV_MTHD_CLASS_FIRST]++;
            nv15_rb_flush(nv, NV_RBW_METHOD);
        }
    }
    if (mthd == NV_MTHD_BIND_OBJECT) {
        uint32_t ctx = nv15_ramht_find(nv, chid, data);
        if (!ctx) {
            ch->subc_class[subc] = 0;
            return;
        }
        ch->subc_inst[subc]   = (ctx & NV_RAMHT_CTX_INST_MASK) << NV_INST_SHIFT;
        ch->subc_engine[subc] = (ctx >> NV_RAMHT_CTX_ENGINE_SHIFT) & NV_RAMHT_CTX_ENGINE_MASK;
        ch->subc_class[subc]  = nv15_pri_rd(nv, ch->subc_inst[subc]) & NV_CLASS_MASK;
        nv15_logline("FIFO ch%d s%d bind %08x: class %03x engine %u inst %05x\n", chid, subc, data,
                     ch->subc_class[subc], ch->subc_engine[subc], ch->subc_inst[subc]);
        if (!ch->subc_engine[subc])
            nv15_sw_method(nv, chid, subc, NV_MTHD_BIND_OBJECT, data);
        return;
    }
    if (mthd < NV_MTHD_CLASS_FIRST) {
        if (mthd == NV_MTHD_SET_REF)
            ch->ref = data;
        else
            nv15_mthd_note(nv, chid, subc, 0, mthd, data, "PFIFO method, ignored");
        return;
    }
    if (!ch->subc_engine[subc]) {
        nv15_sw_method(nv, chid, subc, mthd, data);
        return;
    }
    cls = ch->subc_class[subc];
    if (cls == NV_CLS_M2MF) {
        nv_m2mf_t *m = nv15_m2mf_obj(ch, ch->subc_inst[subc]);
        switch (mthd) {
            case NV_MTHD_NOP: return;
            case NV_MTHD_NOTIFY: m->notify_pending = 1; return;
            case NV_MTHD_DMA_NOTIFY: m->dma_notify = nv15_ctxdma(nv, chid, data); return;
            case NV_M2MF_DMA_IN: m->dma_in = nv15_ctxdma(nv, chid, data); return;
            case NV_M2MF_DMA_OUT: m->dma_out = nv15_ctxdma(nv, chid, data); return;
            case NV_M2MF_OFFSET_IN: m->off_in = data; return;
            case NV_M2MF_OFFSET_OUT: m->off_out = data; return;
            case NV_M2MF_PITCH_IN: m->pitch_in = data; return;
            case NV_M2MF_PITCH_OUT: m->pitch_out = data; return;
            case NV_M2MF_LINE_LENGTH: m->line_len = data; return;
            case NV_M2MF_LINE_COUNT: m->line_count = data; return;
            case NV_M2MF_FORMAT: m->format = data; return;
            case NV_M2MF_BUFFER_NOTIFY: nv15_m2mf_copy(nv, m, data); return;
            default: break;
        }
    }
    if (!NV_CLS_IS_CELSIUS(cls) && nv15_2d_notify(nv, ch, chid, subc, mthd, data))
        return;
    ch->g2d.cur_inst = ch->subc_inst[subc];
    if (nv15_2d_method(nv, chid, cls, mthd, data))
        return;
    if (nv15_3d_method(nv, chid, cls, mthd, data))
        return;
    nv15_mthd_note(nv, chid, subc, cls, mthd, data, cls ? "not modelled" : "no object bound");
    RMM_DEV_EVENT("nv15.fifo.unmodelled", (cls << 16) | mthd, data);
}

#define NV_GPU_SLICE_NS 20000.0

/* NV15_OPT 1048576: pushbuffer words between full-ring checks, and emulated us until the pusher retries */
#define NV_RING_CHECK_EVERY 16
#define NV_RING_RETRY_US    100.0

/* A pusher run under gpu_pace yields after this much host time, so the guest and the rest of the machine run
   between slices of stub work */
#define NV_PACE_RUN_NS 1000000

/* Configured fill rate and pace, outside the struct: snapshot restore keeps them. */
static int nv15_fill_cfg;
static int nv15_pace_cfg;

/* Set fill rate live; owed fragments charged at the old rate first. */
static void
nv15_set_fill_mpix(nv15_t *nv, int v)
{
    v = (v < 0) ? 0 : v;
    if (nv->fill_mpix && nv->gpu_frags)
        nv->gpu_owed_ns += (double) nv->gpu_frags * 1000.0 / (double) nv->fill_mpix;
    nv->gpu_frags_total += nv->gpu_frags;
    nv->gpu_frags = 0;
    if (!v && !nv->gpu_pace)
        nv->gpu_owed_ns = 0.0;
    nv->fill_mpix = v;
    nv15_fill_cfg = v;
}

/* Set pace live, percent; 0 = off */
static void
nv15_set_gpu_pace(nv15_t *nv, int v)
{
    v = (v < 0) ? 0 : v;
    if (!v && !nv->fill_mpix)
        nv->gpu_owed_ns = 0.0;
    nv15_pace_wait_ns = 0;
    nv->gpu_pace      = v;
    nv15_pace_cfg     = v;
    nv15_pace_on      = v != 0;
}

/* Owe host ns, plus the waits outside the pusher, at gpu_pace */
static void
nv15_pace_add(nv15_t *nv, uint64_t host_ns)
{
    host_ns += nv15_pace_wait_ns;
    nv15_pace_wait_ns = 0;
    if (nv15_a3d) {
        host_ns -= (nv15_a3d_pwait_ns < host_ns) ? nv15_a3d_pwait_ns : host_ns;
        nv15_a3d_pwait_ns = 0;
        host_ns += __atomic_exchange_n(&nv15_a3d->pace_ns, 0, __ATOMIC_RELAXED);
    }
    nv->gpu_host_ns += host_ns;
    nv->gpu_owed_ns += (double) host_ns * (double) nv->gpu_pace / 100.0;
}

/* NV15_OPT 1048576: 1 and gpu_timer started when a submit would block on a full ring. NOTES: render workers */
static int
nv15_rb_ring_yield(nv15_t *nv)
{
    nv_rb_t *rb = nv15_rb;

    if (!(nv15_opt & NV_OPT_RING_YIELD) || !rb || (!rb->ncmd && !rb->ngeo && !rb->nrec && !rb->nrect)
        || rb->posted - rb->reaped < (uint64_t) rb->depth)
        return 0;
    nv15_rb_reap(nv, rb->posted);
    if (rb->posted - rb->reaped < (uint64_t) rb->depth)
        return 0;
    nv->gpu_busy = 1;
    timer_on_auto(&nv->gpu_timer, NV_RING_RETRY_US);
    nv15_perf.ring_yield_n++;
    return 1;
}

/* Returns 1 and starts gpu_timer once a slice is owed. */
static int
nv15_gpu_wait_owed(nv15_t *nv)
{
    if (nv->gpu_owed_ns < NV_GPU_SLICE_NS)
        return 0;
    nv->gpu_busy = 1;
    nv->gpu_waited_ns += (uint64_t) nv->gpu_owed_ns;
    timer_on_auto(&nv->gpu_timer, nv->gpu_owed_ns / 1000.0);
    nv->gpu_owed_ns = 0.0;
    return 1;
}

/* Charge fragments at fill_mpix. Returns 1 and starts gpu_timer once a slice is owed. */
static int
nv15_gpu_charge(nv15_t *nv)
{
    if (!nv->fill_mpix || !nv->gpu_frags)
        return 0;
    nv->gpu_owed_ns += (double) nv->gpu_frags * 1000.0 / (double) nv->fill_mpix;
    nv->gpu_frags_total += nv->gpu_frags;
    nv->gpu_frags = 0;
    return nv15_gpu_wait_owed(nv);
}

static void nv15_switch_to(nv15_t *nv, int chid);
static int  nv15_cur_chan(nv15_t *nv);

/* Owed time elapsed: resume DMA channels, current first. */
static void
nv15_gpu_fire(void *priv)
{
    nv15_t *nv  = (nv15_t *) priv;
    int     cur = nv15_cur_chan(nv);

    nv->gpu_busy = 0;
    for (int i = 0; i < 32 && !nv->gpu_busy && !nv->sw_stall; i++) {
        int chid = (i == 0) ? cur : (i == cur) ? 0 : i;

        if (!(nv15_store_get(nv, NV_PFIFO_MODE, 0) & (1u << chid)) || nv->chan[chid].get == nv->chan[chid].put)
            continue;
        nv15_switch_to(nv, chid);
        nv15_pusher(nv, chid);
    }
}

/* NV15_OPT 65536: n pushbuffer words from lo of DMA object inst, read at nv15_pb_gen ep */
typedef struct {
    uint32_t lo, n, inst;
    uint64_t ep;
    uint32_t buf[1024];
} nv_pbrun_t;

/* NV15_OPT 65536: pushbuffer word from a run read, refilled per 4 KB page. Returns 0 for nv15_dma_rd32.
   Per-word reads under RMM watch. */
static int
nv15_pb_word(nv15_t *nv, nv_pbrun_t *r, uint32_t inst, uint32_t get, uint32_t put, uint32_t *w)
{
    if (r->n && r->ep == nv15_pb_gen && r->inst == inst && get >= r->lo && get - r->lo < 4 * r->n) {
        *w = r->buf[(get - r->lo) >> 2];
        return 1;
    }
    r->n = 0;
    if (NV15_DEV_WATCHING || (get & 3))
        return 0;
    {
        const nv_dmac_t *e = nv15_dma_obj(nv, inst);
        uint32_t         a, m = nv->vram_size - 1, o = get + (e->w0 >> NV_DMA_ADJUST_SHIFT), n;
        uint64_t         end;
        int              sys;

        if (get > e->limit || !nv15_dma_addr(nv, inst, get, &a, &sys))
            return 0;
        end = (uint64_t) get + (NV_DMA_PAGE_SIZE - (o & NV_DMA_PAGE_MASK));
        if ((uint64_t) get + (NV_DMA_PAGE_SIZE - (a & NV_DMA_PAGE_MASK)) < end)
            end = (uint64_t) get + (NV_DMA_PAGE_SIZE - (a & NV_DMA_PAGE_MASK));
        if (put > get && put < end)
            end = put;
        if ((uint64_t) e->limit + 1 < end)
            end = (uint64_t) e->limit + 1;
        n = (uint32_t) (end - get) >> 2;
        if (!n)
            return 0;
        if (sys)
            dma_bm_read(a, (uint8_t *) r->buf, (int) (4 * n), 4);
        else {
            if ((a & 3) || (a & m) + 4 * n > nv->vram_size)
                return 0;
            /* batches from the 3D front end never draw into a pushbuffer */
            if ((nv15_rb_busy || nv15_rb_held) && !nv15_a3d_busy())
                nv15_rb_touch(nv, a & m, (int) (4 * n), RMM_DEV_R);
            memcpy(r->buf, &nv->svga.vram[a & m], 4 * n);
        }
        r->lo   = get;
        r->n    = n;
        r->inst = inst;
        r->ep   = nv15_pb_gen;
    }
    *w = r->buf[0];
    return 1;
}

/* ELEMENT_U16 and ELEMENT_U32 words of the 3D object; returns 0 for nv15_method. */
static int
nv15_3d_element_fast(nv15_t *nv, nv_chan_t *ch, int chid, int subc, uint32_t mthd, uint32_t w)
{
    nv_3d_t *g = &nv->c3d;

    if (mthd < NV_C3D_ELEMENT_U16 || mthd >= NV_C3D_BEGIN_END || !ch->subc_engine[subc]
        || !NV_CLS_IS_CELSIUS(ch->subc_class[subc]) || g->chid != chid || g->notify_pending)
        return 0;
    ch->g2d.cur_inst = ch->subc_inst[subc];
    if (!g->prim)
        return 1;
    if (mthd < NV_C3D_ELEMENT_U32) {
        nv15_3d_vtxbuf_vertex(nv, g, w & 0xffff);
        nv15_3d_vtxbuf_vertex(nv, g, w >> 16);
    } else
        nv15_3d_vtxbuf_vertex(nv, g, w);
    return 1;
}

/* Run channel chid's pushbuffer GET to PUT. Header count persists across PUT moves. */
static void
nv15_pusher(nv15_t *nv, int chid)
{
    nv_chan_t *ch    = &nv->chan[chid];
    uint32_t   guard = 0;
    uint32_t   w;
    nv_pbrun_t run;
    uint64_t   t0 = 0, tn;

    uint64_t   tp;

    if (nv->in_pusher || nv->sw_stall || nv->gpu_busy)
        return;
    nv->in_pusher = 1;
    tp            = nv15_ns();
    nv15_a3d_ev_flush();
    if (nv->gpu_pace) {
        t0                  = plat_get_ns();
        nv15_pace_in_pusher = 1;
    }
    nv->dmac_epoch++;
    run.n = 0;
    while (!nv->sw_stall && ch->get != ch->put && guard++ < NV_PUSHER_GUARD) {
        if (nv15_gpu_charge(nv))
            break;
        if ((guard & (NV_RING_CHECK_EVERY - 1)) == 1 && nv15_rb_ring_yield(nv))
            break;
        /* gpu_pace: yield once a run has taken NV_PACE_RUN_NS of host time */
        if (t0 && !(guard & (NV_PACE_CHECK_EVERY - 1)) && (tn = plat_get_ns()) - t0 >= NV_PACE_RUN_NS) {
            nv15_pace_add(nv, tn - t0);
            t0 = tn;
            if (nv15_gpu_wait_owed(nv))
                break;
        }
        if (!((nv15_opt & NV_OPT_PB_RUNS) && nv15_pb_word(nv, &run, ch->dma_inst, ch->get, ch->put, &w))
            && !nv15_dma_rd32(nv, ch->dma_inst, ch->get, &w)) {
            nv15_logline("FIFO ch%d pushbuffer fetch at %08x failed, channel stopped\n", chid, ch->get);
            ch->get = ch->put;
            break;
        }
        ch->get += 4;
        if (ch->dcount) {
            if (nv15_a3d || !nv15_3d_element_fast(nv, ch, chid, ch->subc, ch->mthd, w))
                nv15_method(nv, chid, ch->subc, ch->mthd, w);
            if (!ch->nonincr)
                ch->mthd += 4;
            ch->dcount--;
            continue;
        }
        if ((w & NV_PB_JUMP_MASK) == NV_PB_JUMP_BITS) {
            ch->get = w & NV_PB_JUMP_TARGET;
        } else if ((w & NV_PB_CALL_MASK) == NV_PB_CALL_BITS) {
            ch->ret = ch->get;
            ch->get = w & ~3u;
        } else if (w == NV_PB_RETURN) {
            ch->get = ch->ret;
        } else if ((w & NV_PB_HDR_MASK) == 0) {
            ch->dcount  = (w >> NV_PB_HDR_COUNT_SHIFT) & NV_PB_HDR_COUNT_MASK;
            ch->subc    = (w >> NV_PB_HDR_SUBC_SHIFT) & NV_PB_HDR_SUBC_MASK;
            ch->mthd    = w & NV_PB_HDR_METHOD_MASK;
            ch->nonincr = (w >> NV_PB_HDR_NONINCR_BIT) & 1;
        } else {
            uint32_t pa = 0;
            int      sys = 0;
            nv15_dma_addr(nv, ch->dma_inst, ch->get - 4, &pa, &sys);
            nv15_logline("FIFO ch%d bad command %08x at %08x, channel stopped: DMA %05x words %08x %08x %08x, "
                         "%s address %08x\n", chid, w, ch->get - 4, ch->dma_inst, nv15_pri_rd(nv, ch->dma_inst),
                         nv15_pri_rd(nv, ch->dma_inst + 4), nv15_pri_rd(nv, ch->dma_inst + 8), sys ? "bus" : "VRAM", pa);
            ch->get = ch->put;
            break;
        }
    }
    if (nv15_a3d_busy())
        nv15_a3d_put(0, 0, 0, 0, NV_A3D_END, 0);
    else
        nv15_rb_pusher_end(nv);
    if (t0) {
        nv15_pace_add(nv, plat_get_ns() - t0);
        nv15_pace_in_pusher = 0;
        nv15_gpu_wait_owed(nv);
    }
    tn = nv15_ns();
    nv15_perf.pusher_ns += tn - tp;
    nv15_perf.pusher_n++;
    if (tn - tp >= NV_TR_PUSHER_MIN)
        nv15_tr_add(NV_TRL_EMU, NV_TRK_PUSHER, 0, tp, tn, (uint32_t) guard, 0);
    nv->in_pusher = 0;
}

/* Channel CACHE1 holds. */
static int
nv15_cur_chan(nv15_t *nv)
{
    return nv15_store_get(nv, NV_C1_PUSH1, 0) & NV_C1_PUSH1_CHID_MASK;
}

/* RAMFC, NV10, 32 bytes per channel: PUT, GET, REF_CNT, DMA_INSTANCE >> 4 | DCOUNT << 16, DMA_STATE, DMA_FETCH,
   ENGINE, PULL1. */
static void
nv15_ramfc_save(nv15_t *nv, int chid)
{
    nv_chan_t *ch = &nv->chan[chid];
    uint32_t   fc = ((nv15_store_get(nv, NV_PFIFO_RAMFC, 0) & NV_RAMFC_BASE_MASK) << NV_RAMFC_BASE_SHIFT)
                  + chid * NV_RAMFC_STRIDE;

    nv15_pri_wr(nv, fc + NV_RAMFC_PUT, ch->put);
    nv15_pri_wr(nv, fc + NV_RAMFC_GET, ch->get);
    nv15_pri_wr(nv, fc + NV_RAMFC_REF_CNT, ch->ref);
    nv15_pri_wr(nv, fc + NV_RAMFC_DMA_INST_DCOUNT,
                ((ch->dma_inst >> NV_INST_SHIFT) & NV_RAMHT_CTX_INST_MASK) | (ch->dcount << NV_RAMFC_DCOUNT_SHIFT));
}

/* RAMFC -> CACHE1 for chid. */
static void
nv15_ramfc_load(nv15_t *nv, int chid)
{
    nv_chan_t *ch = &nv->chan[chid];
    uint32_t   fc = ((nv15_store_get(nv, NV_PFIFO_RAMFC, 0) & NV_RAMFC_BASE_MASK) << NV_RAMFC_BASE_SHIFT)
                  + chid * NV_RAMFC_STRIDE;
    uint32_t   w3 = nv15_pri_rd(nv, fc + NV_RAMFC_DMA_INST_DCOUNT);

    ch->put      = nv15_pri_rd(nv, fc + NV_RAMFC_PUT);
    ch->get      = nv15_pri_rd(nv, fc + NV_RAMFC_GET);
    ch->ref      = nv15_pri_rd(nv, fc + NV_RAMFC_REF_CNT);
    ch->dma_inst = (w3 & NV_RAMHT_CTX_INST_MASK) << NV_INST_SHIFT;
    ch->dcount   = w3 >> NV_RAMFC_DCOUNT_SHIFT;
}

/* Make chid the CACHE1 channel; old one saved to RAMFC. */
static void
nv15_switch_to(nv15_t *nv, int chid)
{
    int cur = nv15_cur_chan(nv);

    if (cur == chid && nv->chan_loaded)
        return;
    if (nv->chan_loaded)
        nv15_ramfc_save(nv, cur);
    nv15_ramfc_load(nv, chid);
    nv15_store_set(nv, NV_C1_PUSH1, (uint32_t) chid | NV_C1_PUSH1_DMA);
    nv->chan_loaded = 1;
}

/* CACHE1 registers of the loaded channel: channel setup and teardown. */
static int
nv15_cache1_reg(nv15_t *nv, uint32_t a, uint32_t **p)
{
    nv_chan_t *ch = &nv->chan[nv15_cur_chan(nv)];

    switch (a) {
        case NV_C1_DMA_PUT: *p = &ch->put; return 1;
        case NV_C1_DMA_GET: *p = &ch->get; return 1;
        case NV_C1_REF_CNT: *p = &ch->ref; return 1;
        default: return 0;
    }
}

/* USER area 800000 + chid * 10000: DMA PUT/GET/REF, or PIO methods. */
static uint32_t
nv15_user_read(nv15_t *nv, uint32_t a)
{
    int        chid = (a >> NV_USER_CHAN_SHIFT) & NV_USER_CHAN_MASK;
    uint32_t   r    = a & NV_USER_OFF_MASK;
    nv_chan_t *ch   = &nv->chan[chid];

    if (chid != nv15_cur_chan(nv) || !nv->chan_loaded)
        nv15_switch_to(nv, chid);
    switch (r) {
        case NV_USER_DMA_PUT: return ch->put;
        case NV_USER_DMA_GET: return ch->get;
        case NV_USER_REF_CNT: return ch->ref;
        default:   return 0;
    }
}

static void
nv15_user_write(nv15_t *nv, uint32_t a, uint32_t val)
{
    int      chid = (a >> NV_USER_CHAN_SHIFT) & NV_USER_CHAN_MASK;
    uint32_t r    = a & NV_USER_OFF_MASK;

    nv15_switch_to(nv, chid);
    if (nv15_store_get(nv, NV_PFIFO_MODE, 0) & (1u << chid)) {
        if (r == NV_USER_DMA_PUT) {
            nv->chan[chid].put = val;
            nv15_pusher(nv, chid);
        }
        return;
    }
    nv15_method(nv, chid, (r >> NV_PB_HDR_SUBC_SHIFT) & NV_PB_HDR_SUBC_MASK, r & NV_PB_HDR_METHOD_MASK, val);
    nv15_rb_flush(nv, NV_RBW_METHOD);
}

/* ---- BAR0 registers: PMC, PBUS, PFIFO, PTIMER, PFB, PCRTC, PRAMDAC, PRAMIN, USER ---- */
static uint32_t
nv15_reg_read(nv15_t *nv, uint32_t a)
{
    uint32_t v;

    if (a >= NV_PROM_BASE && a < NV_PROM_BASE + NV15_ROM_SIZE)
        return *(uint32_t *) &nv->bios_rom.rom[(a - NV_PROM_BASE) & nv->bios_rom.mask & ~3u];
    if (a >= NV_PRAMIN_BASE && a < NV_USER_BASE)
        return nv15_vram_l(nv, nv15_ramin_vram(nv, a - NV_PRAMIN_BASE));
    if (a >= NV_PBUS_PCI_BASE && a < NV_PBUS_PCI_END)
        return *(uint32_t *) &nv->pci_regs[a & 0xfc];
    if (a != NV_PTIMER_TIME_0 && a != NV_PTIMER_TIME_1 && a != NV_PMC_INTR_0)
        nv15_a3d_drain(NV_RBW_A3D_REG);
    if (a >= NV_USER_BASE)
        return nv15_user_read(nv, a);
    {
        uint32_t *p;
        if (nv15_cache1_reg(nv, a, &p))
            return *p;
    }

    if (nv15_isrc_stat(a) >= 0)
        return nv->intr[nv15_isrc_stat(a)];
    switch (a) {
        case NV_PMC_BOOT_0:
            return NV15_BOOT0;
        case NV_PMC_BOOT_1:
            return 0x00000000; /* little endian */
        case NV_PMC_INTR_0:
            return nv15_pmc_intr(nv);
        case NV_RUNOUT_STATUS:
            return NV_C1_STATUS_EMPTY;
        case NV_C1_DMA_INST:
            return nv->chan[nv15_cur_chan(nv)].dma_inst >> 4;
        case NV_C1_DMA_DCOUNT:
            return nv->chan[nv15_cur_chan(nv)].dcount;
        case NV_C1_STATUS:
            return (!nv->sw_stall && nv15_store_get(nv, NV_C1_PUT, 0) == nv15_store_get(nv, NV_C1_GET, 0)) ? NV_C1_STATUS_EMPTY : 0;
        case NV_C1_DMA_PUSH: {
            /* PFIFO idle: bit 8 empty, bit 4 busy. Only a software method keeps it busy. */
            nv_chan_t *ch = &nv->chan[nv15_cur_chan(nv)];
            uint32_t   v  = nv15_store_get(nv, a, 0) & ~(NV_C1_DMA_PUSH_EMPTY | NV_C1_DMA_PUSH_BUSY);
            return v | ((!nv->sw_stall && ch->get == ch->put) ? NV_C1_DMA_PUSH_EMPTY : NV_C1_DMA_PUSH_BUSY);
        }
        case NV_PTIMER_TIME_0:
            return (uint32_t) nv15_ptimer_ns(nv);
        case NV_PTIMER_TIME_1:
            return (uint32_t) (nv15_ptimer_ns(nv) >> 32);
        case NV_PFB_CSTATUS:
            return nv->vram_size; /* size in bits 31:24 */
        case NV_PEXTDEV_BOOT_0:
            return nv15_store_get(nv, a, NV15_STRAP);
        case NV_PCRTC_RASTER: {
            svga_t  *svga = &nv->svga;
            uint32_t line = (uint32_t) svga->vc;
            return line | ((svga->cgastat & NV_CGASTAT_VRETRACE) ? NV_PCRTC_RASTER_VBLANK : 0);
        }
        default:
            break;
    }
    v = nv15_store_get(nv, a, 0);
    return v;
}

/* TEST_DEBUG: Flip to start val: probe, latch, nv15.crtc.flip event. latches at
   the next line under START_ADDRESS_HSYNC */
static void
nv15_crtc_flip(nv15_t *nv, uint32_t val, int now)
{
    uint32_t a = NV_PCRTC_START;

    if (nv15_tr_on > 0) {
        uint64_t t = nv15_ns();

        nv15_tr_add(NV_TRL_EMU, NV_TRK_FLIP, 0, t, t, val, nv->c3d.draws);
    }
    {
        /* flip timing probe: beam position at start write */
        static uint32_t flips;

        if (flips++ < NV_PROBE_FLIP_FIRST || !(flips % NV_PROBE_FLIP_EVERY))
            nv15_logline("PCRTC flip %u: start %08x at line %d, vc %d, display end %d, vblank %d, total %d, "
                         "config %08x\n", flips, val, nv->svga.displine, nv->svga.vc, nv->svga.dispend,
                         nv->svga.vblankstart, nv->svga.vtotal, nv15_store_get(nv, NV_PCRTC_CONFIG, 0));
    }
    /* PCRTC_CONFIG START_ADDRESS_HSYNC: latch next line, else next frame */
    if (now && (nv15_store_get(nv, NV_PCRTC_CONFIG, 0) & NV_PCRTC_CONFIG_START_ADDRESS_HSYNC) && nv->svga.dispon) {
        uint32_t d = (val - nv15_store_get(nv, NV_PCRTC_START, 0)) & ~3u;
        nv->svga.memaddr_backup = (nv->svga.memaddr_backup + d) & nv->svga.vram_display_mask;
        nv->svga.memaddr        = (nv->svga.memaddr + d) & nv->svga.vram_display_mask;
    }
    nv15_store_set(nv, a, val);
    /* svga redraws only recently dirty lines, so a flip redraws them all */
    nv->svga.fullchange = changeframecount;
    svga_recalctimings(&nv->svga);
    /* flip event: new start and 3D draws so far */
    RMM_DEV_EVENT("nv15.crtc.flip", val, nv->c3d.draws);
    /* GPU load at this flip, low 32 bits of each; fill_tune.py unwraps them */
    RMM_DEV_EVENT("nv15.gpu.flip", nv->gpu_frags_total + nv->gpu_frags, nv->gpu_waited_ns / 1000);
    nv15_fl_flip(&nv->c3d);
}

static void
nv15_reg_write(nv15_t *nv, uint32_t a, uint32_t val)
{
    if (a >= NV_PROM_BASE && a < NV_PROM_BASE + NV_PROM_SIZE)
        return;
    if (a >= NV_PRAMIN_BASE && a < NV_USER_BASE) {
        nv15_vram_set_l(nv, nv15_ramin_vram(nv, a - NV_PRAMIN_BASE), val);
        return;
    }
    /* a PUT write runs the pusher, which queues 3D methods behind the queued ones */
    if (a < NV_USER_BASE || (a & NV_USER_OFF_MASK) != NV_USER_DMA_PUT)
        nv15_a3d_drain(NV_RBW_A3D_REG);
    if (a >= NV_PBUS_PCI_BASE && a < NV_PBUS_PCI_END) {
        for (int i = 0; i < 4; i++)
            nv15_pci_write_reg(nv, (a & 0xfc) + i, (val >> (i * 8)) & 0xff);
        return;
    }
    if (a >= NV_USER_BASE) {
        nv15_user_write(nv, a, val);
        return;
    }
    {
        uint32_t *p;
        if (nv15_cache1_reg(nv, a, &p)) {
            *p = val;
            return;
        }
    }
    if (nv15_isrc_stat(a) >= 0) {
        int i = nv15_isrc_stat(a);
        if (nv->intr[i] & val)
            RMM_DEV_EVENT("nv15.intr", (i << 24) | 0, nv->intr[i] & val);
        nv->intr[i] &= ~val;
        nv15_irq_update(nv);
        nv15_sw_resume(nv);
        return;
    }
    if (nv15_isrc_en(a) >= 0) {
        nv15_store_set(nv, a, val);
        nv15_irq_update(nv);
        return;
    }
    switch (a) {
        case NV_PMC_BOOT_0:
            return;
        case NV_C1_PULL0:
        case NV_PFIFO_CACHES:
            nv15_store_set(nv, a, val);
            nv15_sw_resume(nv);
            return;
        case NV_C1_PUSH1:
            /* driver loads CACHE1 by hand on cold boot: no RAMFC load may replace it */
            nv15_store_set(nv, a, val);
            nv->chan_loaded = 1;
            return;
        case NV_C1_DMA_INST:
            nv15_store_set(nv, a, val);
            nv->chan[nv15_cur_chan(nv)].dma_inst = (val & NV_RAMHT_CTX_INST_MASK) << NV_INST_SHIFT;
            return;
        case NV_C1_DMA_DCOUNT:
            nv15_store_set(nv, a, val);
            nv->chan[nv15_cur_chan(nv)].dcount = val & NV_PB_HDR_COUNT_MASK;
            return;
        case NV_C1_DMA_STATE:
            nv15_store_set(nv, a, val);
            if (!val)
                nv->chan[nv15_cur_chan(nv)].dcount = 0;
            return;
        case NV_PMC_BOOT_1:
            return; /* endian switch: stays little endian */
        case NV_PTIMER_TIME_0:
        case NV_PTIMER_TIME_1: {
            uint64_t now = nv15_ptimer_ns(nv);
            uint64_t want = (a == NV_PTIMER_TIME_0) ? ((now & 0xffffffff00000000ull) | val)
                                            : ((now & 0xffffffffull) | ((uint64_t) val << 32));
            nv->ptimer_offset += (int64_t) (want - now);
            nv15_alarm_arm(nv);
            return;
        }
        case NV_PTIMER_ALARM_0:
            nv15_store_set(nv, a, val);
            nv15_alarm_arm(nv);
            return;
        case NV_PCRTC_START:
            /* flip: drain render batches first; NV_OPT_FLIP_AFTER_REAP defers the latch to reap or vblank */
            if ((nv15_opt & NV_OPT_FLIP_AFTER_REAP) && nv15_rb) {
                nv_rb_t *rb = nv15_rb;

                if (rb->flip_pending)
                    nv15_rb_wait_upto(nv, rb->flip_seq, NV_RBW_FLIP);
                nv15_rb_submit(nv, NV_RBW_FLIP);
                if (nv15_rb_busy) {
                    rb->flip_pending = 1;
                    rb->flip_val     = val;
                    rb->flip_seq     = rb->posted;
                    return;
                }
            } else
                nv15_rb_flush(nv, NV_RBW_FLIP);
            nv15_crtc_flip(nv, val, 1);
            return;
        case NV_PRAMDAC_VPLL:
        case NV_PRAMDAC_GENERAL_CONTROL:
            nv15_store_set(nv, a, val);
            svga_recalctimings(&nv->svga);
            return;
        default:
            break;
    }
    nv15_store_set(nv, a, val);
}

/* BAR0 MMIO handlers. */
static uint32_t
nv15_mmio_read_l(uint32_t addr, void *priv)
{
    nv15_t  *nv = (nv15_t *) priv;
    uint32_t a  = (addr - nv->mmio_base) & (NV_BAR0_SIZE - 1) & ~3u;
    uint16_t port;
    uint32_t v;

    if (nv15_vga_alias(a, &port)) {
        v = nv15_in(port, nv) | (nv15_in(port + 1, nv) << 8) | (nv15_in(port + 2, nv) << 16) | (nv15_in(port + 3, nv) << 24);
        nv15_note(nv, a, v, 0, 0);
        RMM_DEV_ACCESS(nv->rmm_bar0, a, 4, RMM_DEV_R, v);
        return v;
    }
    v = nv15_reg_read(nv, a);
    RMM_DEV_ACCESS(nv->rmm_bar0, a, 4, RMM_DEV_R, v);
    if (a < NV_PROM_BASE || a >= NV_PROM_BASE + NV_PROM_SIZE)
        nv15_note(nv, a, v, 0, 0);
    return v;
}

static void
nv15_mmio_write_l(uint32_t addr, uint32_t val, void *priv)
{
    nv15_t  *nv = (nv15_t *) priv;
    uint32_t a  = (addr - nv->mmio_base) & (NV_BAR0_SIZE - 1) & ~3u;
    uint16_t port;

    nv15_note(nv, a, val, 1, 0);
    RMM_DEV_ACCESS(nv->rmm_bar0, a, 4, RMM_DEV_W, val);
    if (nv15_vga_alias(a, &port)) {
        for (int i = 0; i < 4; i++)
            nv15_out(port + i, (val >> (i * 8)) & 0xff, nv);
        return;
    }
    nv15_reg_write(nv, a, val);
}

static uint8_t
nv15_mmio_read_b(uint32_t addr, void *priv)
{
    nv15_t  *nv = (nv15_t *) priv;
    uint32_t a  = (addr - nv->mmio_base) & (NV_BAR0_SIZE - 1);
    uint16_t port;

    if (nv15_vga_alias(a, &port)) {
        uint8_t v = nv15_in(port, nv);
        nv15_note(nv, a, v, 0, 0);
        RMM_DEV_ACCESS(nv->rmm_bar0, a, 1, RMM_DEV_R, v);
        return v;
    }
    if (a >= NV_PROM_BASE && a < NV_PROM_BASE + NV_PROM_SIZE)
        return nv->bios_rom.rom[(a - NV_PROM_BASE) & nv->bios_rom.mask];
    return (nv15_mmio_read_l(addr & ~3u, priv) >> ((addr & 3) * 8)) & 0xff;
}

static uint16_t
nv15_mmio_read_w(uint32_t addr, void *priv)
{
    return nv15_mmio_read_b(addr, priv) | (nv15_mmio_read_b(addr + 1, priv) << 8);
}

static void
nv15_mmio_write_b(uint32_t addr, uint8_t val, void *priv)
{
    nv15_t  *nv = (nv15_t *) priv;
    uint32_t a  = (addr - nv->mmio_base) & (NV_BAR0_SIZE - 1);
    uint16_t port;
    uint32_t old;
    int      sh = (addr & 3) * 8;

    if (nv15_vga_alias(a, &port)) {
        nv15_note(nv, a, val, 1, 0);
        RMM_DEV_ACCESS(nv->rmm_bar0, a, 1, RMM_DEV_W, val);
        nv15_out(port, val, nv);
        return;
    }
    old = nv15_reg_read(nv, a & ~3u);
    nv15_mmio_write_l(addr & ~3u, (old & ~(0xffu << sh)) | ((uint32_t) val << sh), priv);
}

static void
nv15_mmio_write_w(uint32_t addr, uint16_t val, void *priv)
{
    nv15_mmio_write_b(addr, val & 0xff, priv);
    nv15_mmio_write_b(addr + 1, val >> 8, priv);
}

/* BAR1: flat VRAM in every VGA mode */
static uint8_t
nv15_lfb_readb(uint32_t addr, void *priv)
{
    nv15_t  *nv = (nv15_t *) priv;
    uint32_t a  = (addr - nv->lfb_base) & (nv->vram_size - 1);

    nv15_vram_hook(nv, a, 1, RMM_DEV_R, nv->svga.vram[a]);
    return nv->svga.vram[a];
}

/* BAR1 handlers: flat VRAM. */
static uint16_t
nv15_lfb_readw(uint32_t addr, void *priv)
{
    nv15_t  *nv = (nv15_t *) priv;
    uint32_t a  = (addr - nv->lfb_base) & (nv->vram_size - 2);

    nv15_vram_hook(nv, a, 2, RMM_DEV_R, *(uint16_t *) &nv->svga.vram[a]);
    return *(uint16_t *) &nv->svga.vram[a];
}

static uint32_t
nv15_lfb_readl(uint32_t addr, void *priv)
{
    nv15_t  *nv = (nv15_t *) priv;
    uint32_t a  = (addr - nv->lfb_base) & (nv->vram_size - 4);

    nv15_vram_hook(nv, a, 4, RMM_DEV_R, *(uint32_t *) &nv->svga.vram[a]);
    return *(uint32_t *) &nv->svga.vram[a];
}

static void
nv15_lfb_writeb(uint32_t addr, uint8_t val, void *priv)
{
    nv15_t  *nv = (nv15_t *) priv;
    uint32_t a  = (addr - nv->lfb_base) & (nv->vram_size - 1);

    nv15_vram_hook(nv, a, 1, RMM_DEV_W, val);
    nv->svga.vram[a]              = val;
    nv->svga.changedvram[a >> NV_VRAM_PAGE_SHIFT] = changeframecount;
}

static void
nv15_lfb_writew(uint32_t addr, uint16_t val, void *priv)
{
    nv15_t  *nv = (nv15_t *) priv;
    uint32_t a  = (addr - nv->lfb_base) & (nv->vram_size - 2);

    nv15_vram_hook(nv, a, 2, RMM_DEV_W, val);
    *(uint16_t *) &nv->svga.vram[a] = val;
    nv->svga.changedvram[a >> NV_VRAM_PAGE_SHIFT]   = changeframecount;
}

static void
nv15_lfb_writel(uint32_t addr, uint32_t val, void *priv)
{
    nv15_t  *nv = (nv15_t *) priv;
    uint32_t a  = (addr - nv->lfb_base) & (nv->vram_size - 4);

    nv15_vram_hook(nv, a, 4, RMM_DEV_W, val);
    *(uint32_t *) &nv->svga.vram[a] = val;
    nv->svga.changedvram[a >> NV_VRAM_PAGE_SHIFT]   = changeframecount;
}

/* Map VGA I/O, BAR0, BAR1 and ROM from PCI config. */
static void
nv15_update_mappings(nv15_t *nv)
{
    uint8_t cmd = nv->pci_regs[PCI_REG_COMMAND];

    io_removehandler(NV_VGA_IO_BASE, NV_VGA_IO_LEN, nv15_in, NULL, NULL, nv15_out, NULL, NULL, nv);
    if (cmd & PCI_COMMAND_IO)
        io_sethandler(NV_VGA_IO_BASE, NV_VGA_IO_LEN, nv15_in, NULL, NULL, nv15_out, NULL, NULL, nv);

    if (cmd & PCI_COMMAND_MEM) {
        mem_mapping_set_addr(&nv->svga.mapping, NV_VGA_MEM_BASE, NV_VGA_MEM_SIZE);
        if (nv->mmio_base)
            mem_mapping_set_addr(&nv->mmio_mapping, nv->mmio_base, NV_BAR0_SIZE);
        else
            mem_mapping_disable(&nv->mmio_mapping);
        if (nv->lfb_base)
            mem_mapping_set_addr(&nv->lfb_mapping, nv->lfb_base, nv->vram_size);
        else
            mem_mapping_disable(&nv->lfb_mapping);
    } else {
        mem_mapping_disable(&nv->svga.mapping);
        mem_mapping_disable(&nv->mmio_mapping);
        mem_mapping_disable(&nv->lfb_mapping);
    }
}

/* ---- PCI/AGP config space ---- */
static uint8_t
nv15_pci_read(UNUSED(int func), int addr, UNUSED(int len), void *priv)
{
    nv15_t *nv = (nv15_t *) priv;

    if (func)
        return 0xff;
    return nv->pci_regs[addr & 0xff];
}

static void
nv15_pci_write_reg(nv15_t *nv, int addr, uint8_t val)
{
    uint32_t rom;

    switch (addr) {
        case NV_PCI_VENDOR_ID ... NV_PCI_VENDOR_ID + 3: /* ids */
        case NV_PCI_REVISION ... NV_PCI_CLASS: /* revision, class */
        case NV_PCI_HEADER_TYPE:
        case NV_PCI_SUBSYSTEM ... NV_PCI_SUBSYSTEM + 3: /* subsystem, set from the ROM */
        case NV_PCI_CAP_PTR:
        case NV_PCI_INT_PIN:
        case NV_PCI_MIN_GNT:
        case NV_PCI_MAX_LAT:
        case NV_PCI_AGP_CAP ... NV_PCI_AGP_STATUS + 3: /* AGP capability header and status */
        case NV_PCI_PM_CAP ... NV_PCI_PM_CAP + 3:
            return;
        case PCI_REG_COMMAND:
            nv->pci_regs[addr] = val & NV_PCI_CMD_WRITABLE;
            nv15_update_mappings(nv);
            return;
        case NV_PCI_COMMAND_HI:
            nv->pci_regs[addr] = val & NV_PCI_CMD_HI_WRITABLE;
            return;
        case NV_PCI_STATUS_LO:
            return;
        case NV_PCI_STATUS_HI:
            nv->pci_regs[addr] &= ~(val & NV_PCI_STATUS_W1C); /* write one to clear */
            return;
        case NV_PCI_BAR0 ... NV_PCI_BAR0_BASE_BYTE - 1: /* BAR0: 16 MB memory */
            return;
        case 0x18 ... 0x2b: /* BARs 2-5 and the CardBus pointer: not implemented, read as zero */
        case 0x38 ... 0x3b:
            return;
        case NV_PCI_BAR0_BASE_BYTE:
            nv->pci_regs[addr] = val;
            nv->mmio_base      = (uint32_t) val << 24;
            nv15_update_mappings(nv);
            return;
        case NV_PCI_BAR1 ... NV_PCI_BAR1 + 3: /* BAR1: VRAM, prefetchable, sized to the VRAM */
            nv->pci_regs[addr] = val;
            nv->lfb_base       = (*(uint32_t *) &nv->pci_regs[NV_PCI_BAR1]) & ~(nv->vram_size - 1);
            *(uint32_t *) &nv->pci_regs[NV_PCI_BAR1] = nv->lfb_base | NV_PCI_BAR_PREFETCH;
            nv15_update_mappings(nv);
            return;
        case NV_PCI_ROM_BAR ... NV_PCI_ROM_BAR + 3:
            nv->pci_regs[addr] = val;
            nv->pci_regs[NV_PCI_ROM_BAR] &= NV_PCI_ROM_ENABLE;
            nv->pci_regs[NV_PCI_ROM_BAR + 1] = 0;
            rom                = (nv->pci_regs[NV_PCI_ROM_BAR + 2] << NV_PCI_ROM_BASE_SHIFT_B2)
                                 | (nv->pci_regs[NV_PCI_ROM_BAR + 3] << NV_PCI_ROM_BASE_SHIFT_B3);
            if ((nv->pci_regs[NV_PCI_ROM_BAR] & NV_PCI_ROM_ENABLE) && rom) {
                mem_mapping_set_addr(&nv->bios_rom.mapping, rom, NV15_ROM_SIZE);
                mem_mapping_enable(&nv->bios_rom.mapping);
            } else
                mem_mapping_disable(&nv->bios_rom.mapping);
            return;
        case NV_PCI_INT_LINE:
            nv->pci_regs[addr] = val;
            return;
        case NV_PCI_AGP_COMMAND ... NV_PCI_AGP_COMMAND + 3: /* AGP command */
            nv->pci_regs[addr] = val;
            return;
        case NV_PCI_ROM_SHADOW ... NV_PCI_ROM_SHADOW + 3: /* ROM shadow control, read back */
            nv->pci_regs[addr] = val;
            return;
        default:
            nv->pci_regs[addr] = val;
            return;
    }
}

static void
nv15_pci_write(int func, int addr, UNUSED(int len), uint8_t val, void *priv)
{
    if (func)
        return;
    nv15_pci_write_reg((nv15_t *) priv, addr & 0xff, val);
}

static void
nv15_pci_reset(nv15_t *nv)
{
    memset(nv->pci_regs, 0, sizeof(nv->pci_regs));
    nv->pci_regs[NV_PCI_VENDOR_ID]     = NV_PCI_VENDOR & 0xff;
    nv->pci_regs[NV_PCI_VENDOR_ID + 1] = NV_PCI_VENDOR >> 8;
    nv->pci_regs[NV_PCI_DEVICE_ID]     = NV15_PCI_DEVICE & 0xff;
    nv->pci_regs[NV_PCI_DEVICE_ID + 1] = NV15_PCI_DEVICE >> 8;
    nv->pci_regs[NV_PCI_STATUS_LO]     = NV_PCI_STATUS_LO_VALUE;
    nv->pci_regs[NV_PCI_STATUS_HI]     = NV_PCI_STATUS_DEVSEL_MED;
    nv->pci_regs[NV_PCI_REVISION]      = NV15_PCI_REV;
    nv->pci_regs[NV_PCI_SUBCLASS]      = NV_PCI_SUBCLASS_VGA;
    nv->pci_regs[NV_PCI_CLASS]         = NV_PCI_CLASS_DISPLAY;
    nv->pci_regs[NV_PCI_LATENCY]       = NV_PCI_LATENCY_VALUE;
    nv->pci_regs[NV_PCI_BAR0]          = 0x00; /* BAR0 memory, 32 bit */
    nv->pci_regs[NV_PCI_BAR1]          = NV_PCI_BAR_PREFETCH;
    nv->pci_regs[NV_PCI_CAP_PTR]       = NV_PCI_PM_CAP;
    nv->pci_regs[NV_PCI_INT_PIN]       = PCI_INTA;
    nv->pci_regs[NV_PCI_MIN_GNT]       = NV_PCI_MIN_GNT_VALUE;
    nv->pci_regs[NV_PCI_MAX_LAT]       = NV_PCI_MAX_LAT_VALUE;
    /* Power management capability at 60h, then AGP 2.0 at 44h. */
    nv->pci_regs[NV_PCI_PM_CAP]        = NV_PCI_CAP_ID_PM;
    nv->pci_regs[NV_PCI_PM_CAP + 1]    = NV_PCI_AGP_CAP;
    nv->pci_regs[NV_PCI_PM_CAP + 2]    = NV_PCI_PM_VERSION;
    nv->pci_regs[NV_PCI_PM_CAP + 3]    = 0x00;
    nv->pci_regs[NV_PCI_AGP_CAP]       = NV_PCI_CAP_ID_AGP;
    nv->pci_regs[NV_PCI_AGP_CAP + 1]   = 0x00;
    nv->pci_regs[NV_PCI_AGP_VERSION]   = NV_PCI_AGP_VERSION_2_0;
    nv->pci_regs[NV_PCI_AGP_VERSION + 1] = 0x00;
    nv->pci_regs[NV_PCI_AGP_STATUS]     = NV_PCI_AGP_RATES_FW;
    nv->pci_regs[NV_PCI_AGP_STATUS + 1] = NV_PCI_AGP_SBA;
    nv->pci_regs[NV_PCI_AGP_STATUS + 3] = NV_PCI_AGP_RQ_DEPTH;
    nv->mmio_base      = 0;
    nv->lfb_base       = 0;
}

/* Device reset: registers, channels, PTIMER, VGA decode. */
static void
nv15_reset(void *priv)
{
    nv15_t *nv = (nv15_t *) priv;

    nv15_rb_flush(nv, NV_RBW_DEVICE);
    nv15_pci_reset(nv);
    memset(nv->regs, 0, sizeof(nv->regs));
    nv->reg_count     = 0;
    nv->crtc_unlocked = 0;
    nv->ptimer_offset = 0;
    memset(nv->chan, 0, sizeof(nv->chan));
    nv->chan_loaded = 0;
    nv->in_pusher   = 0;
    memset(nv->intr, 0, sizeof(nv->intr));
    nv->sw_stall = 0;
    timer_disable(&nv->gpu_timer);
    nv->gpu_busy    = 0;
    nv->gpu_frags   = 0;
    nv->gpu_owed_ns = 0.0;
    nv15_pace_wait_ns   = 0;
    nv15_pace_in_pusher = 0;
    nv15_irq_update(nv);
    nv15_alarm_arm(nv);
    nv15_update_mappings(nv);
}

#ifdef USE_RMM
/* RMM device spaces: BAR0, VRAM, PRAMIN, CRTC */
static uint32_t
nv15_rmm_bar0_peek(void *priv, uint32_t off, UNUSED(int len))
{
    nv15_t  *nv = (nv15_t *) priv;
    uint16_t port;

    nv15_rb_quiesce();

    if (nv15_vga_alias(off, &port))
        return 0;
    if (off >= NV_USER_BASE) {
        const nv_chan_t *ch = &nv->chan[(off >> NV_USER_CHAN_SHIFT) & NV_USER_CHAN_MASK];
        switch (off & NV_USER_OFF_MASK) {
            case NV_USER_DMA_PUT: return ch->put;
            case NV_USER_DMA_GET: return ch->get;
            case NV_USER_REF_CNT: return ch->ref;
            default:   return 0;
        }
    }
    if (off >= NV_PRAMIN_BASE)
        return *(uint32_t *) &nv->svga.vram[nv15_ramin_vram(nv, (off - NV_PRAMIN_BASE) & ~3u)];
    return nv15_reg_read(nv, off);
}

/* RMM device space peek/poke: BAR0, VRAM, PRAMIN, CRTC. */
static void
nv15_rmm_bar0_poke(void *priv, uint32_t off, uint32_t val, UNUSED(int len))
{
    nv15_t  *nv = (nv15_t *) priv;
    uint16_t port;

    nv15_rb_quiesce();

    nv15_logline("Wrmm %06x %08x %s\n", off, val, nv15_block(off));
    if (nv15_vga_alias(off, &port)) {
        for (int i = 0; i < 4; i++)
            nv15_out(port + i, (val >> (i * 8)) & 0xff, nv);
        return;
    }
    nv15_reg_write(nv, off, val);
}

static uint32_t
nv15_rmm_vram_peek(void *priv, uint32_t off, UNUSED(int len))
{
    nv15_rb_quiesce();
    return ((nv15_t *) priv)->svga.vram[off];
}

static void
nv15_rmm_vram_poke(void *priv, uint32_t off, uint32_t val, UNUSED(int len))
{
    nv15_t *nv = (nv15_t *) priv;

    nv15_rb_quiesce();

    nv->svga.vram[off]              = val;
    nv->svga.changedvram[off >> NV_VRAM_PAGE_SHIFT] = changeframecount;
    nv->dmac_epoch++;
    nv15_pb_gen++;
}

static uint32_t
nv15_rmm_pramin_peek(void *priv, uint32_t off, UNUSED(int len))
{
    nv15_t *nv = (nv15_t *) priv;

    nv15_rb_quiesce();

    return *(uint32_t *) &nv->svga.vram[nv15_ramin_vram(nv, off & ~3u)];
}

static void
nv15_rmm_pramin_poke(void *priv, uint32_t off, uint32_t val, UNUSED(int len))
{
    nv15_t *nv = (nv15_t *) priv;

    nv15_rb_quiesce();

    *(uint32_t *) &nv->svga.vram[nv15_ramin_vram(nv, off & ~3u)] = val;
    nv->dmac_epoch++;
    nv15_pb_gen++;
}

static uint32_t
nv15_rmm_crtc_peek(void *priv, uint32_t off, UNUSED(int len))
{
    nv15_t *nv = (nv15_t *) priv;

    if (off == NV_CR_LOCK)
        return nv->crtc_unlocked ? NV_CR1F_READ_UNLOCKED : NV_CR1F_READ_LOCKED;
    return nv->svga.crtc[off];
}

static void
nv15_rmm_crtc_poke(void *priv, uint32_t off, uint32_t val, UNUSED(int len))
{
    nv15_t       *nv   = (nv15_t *) priv;
    const uint8_t idx  = nv->svga.crtcreg;
    const uint16_t base = (nv->svga.miscout & VGA_MISC_IO_SEL) ? VGA_CRTC_INDEX_PORT : VGA_MONO_CRTC_INDEX_PORT;

    nv15_out(base, off, nv);
    nv15_out(base + 1, val, nv);
    nv->svga.crtcreg = idx;
}

/* Perf RMM space: the timing text, rebuilt when a read starts at offset 0; any write resets the timing. */
static char nv15_perf_buf[NV_PERF_TEXT_MAX];

static uint32_t
nv15_rmm_perf_peek(UNUSED(void *priv), uint32_t off, UNUSED(int len))
{
    if (!off) {
        memset(nv15_perf_buf, 0, sizeof(nv15_perf_buf));
        nv15_perf_text(nv15_perf_buf, sizeof(nv15_perf_buf));
        nv15_tr_write();
    }
    return (uint8_t) nv15_perf_buf[off];
}

static void
nv15_rmm_perf_poke(UNUSED(void *priv), UNUSED(uint32_t off), UNUSED(uint32_t val), UNUSED(int len))
{
    nv15_perf_reset();
}

/* Register RMM device spaces. */
static void
nv15_rmm_register(nv15_t *nv)
{
    nv->rmm_bar0   = rmm_dev_space_add("nv15.bar0", NV_BAR0_SIZE, 4, nv15_rmm_bar0_peek, nv15_rmm_bar0_poke, nv,
                                       "BAR0 registers by offset; VGA port aliases read 0, use nv15.crtc; "
                                       "USER 800000 + chid*10000 reads PUT 40, GET 44, REF 48");
    nv->rmm_vram   = rmm_dev_space_add("nv15.vram", nv->vram_size, 1, nv15_rmm_vram_peek, nv15_rmm_vram_poke, nv,
                                       "VRAM, flat; watches see BAR1, PRAMIN and engine accesses");
    nv->rmm_pramin = rmm_dev_space_add("nv15.pramin", NV_PRAMIN_SIZE, 4, nv15_rmm_pramin_peek, nv15_rmm_pramin_poke, nv,
                                       "instance memory, the last 1 MB of VRAM, as BAR0 700000 maps it");
    nv->rmm_crtc   = rmm_dev_space_add("nv15.crtc", 256, 1, nv15_rmm_crtc_peek, nv15_rmm_crtc_poke, nv,
                                       "CRTC registers 00-FF; a write goes through the ports, CR1F locks apply");
    nv->rmm_perf   = rmm_dev_space_add("nv15.perf", NV_PERF_TEXT_MAX, 1, nv15_rmm_perf_peek, nv15_rmm_perf_poke, nv,
                                       "host timing since the last reset as key=value text, NUL padded: the "
                                       "emulation thread blocked by wait cause, merging and in the pusher, render "
                                       "worker idle time, GPU dispatch submit to done and device time; read from "
                                       "offset 0, write any byte to reset");
    rmm_dev_event_declare("nv15.fifo.unmodelled", "a method with no model: a = class << 16 | method, b = data");
    rmm_dev_event_declare("nv15.dma.limit", "a DMA object accessed past its limit: a = instance, b = offset");
    rmm_dev_event_declare("nv15.crtc.read", "a guest read of an extended CRTC register, CR40 and up, which the stub "
                                            "may not model: a = index, b = value");
    rmm_dev_event_declare("nv15.intr", "an interrupt bit set or cleared: a = source << 24 | 1 when raised, 0 when "
                                       "cleared, sources PBUS PFIFO PVIDEO PTIMER PGRAPH PCRTC from 0; b = bits");
    rmm_dev_event_declare("nv15.3d.unmodelled", "a draw with 3D state the model ignores: a = method, b = its data");
    rmm_dev_event_declare("nv15.3d.draw", "a 3D draw ended: a = primitive << 24 | triangles, b = pixels written");
    rmm_dev_event_declare("nv15.gpu.flip", "a flip, with the GPU load so far: a = 3D fragments counted, b = us of "
                                           "emulated time the fill_mpix charge waited; low 32 bits of each. "
                                           "Fragments count while fill_mpix is nonzero or NV15_OPT bit 512 is clear");
}

static void
nv15_rmm_unregister(nv15_t *nv)
{
    rmm_dev_space_remove(nv->rmm_bar0);
    rmm_dev_space_remove(nv->rmm_vram);
    rmm_dev_space_remove(nv->rmm_pramin);
    rmm_dev_space_remove(nv->rmm_crtc);
    rmm_dev_space_remove(nv->rmm_perf);
}
#endif

/* ---- device: init, close, options, snapshots ---- */
static void *
nv15_init(const device_t *info)
{
    nv15_t     *nv = calloc(1, sizeof(nv15_t));
    const char *lg = getenv("NV15_LOG");
    char        path[1024];
    int         mb;

    nv15_log_on = !(lg && !strcmp(lg, "0"));
    nv15_opt    = getenv("NV15_OPT") ? (int) strtol(getenv("NV15_OPT"), NULL, 0) : NV_OPT_ALL;
    if (getenv("NV15_LOG_MAX_MB") && atoi(getenv("NV15_LOG_MAX_MB")) > 0)
        nv15_log_max = (uint64_t) atoi(getenv("NV15_LOG_MAX_MB")) << 20;
    nv15_log_bytes = 0;
    if (nv15_log_on && !nv15_logf) {
        path_append_filename(path, usr_path, "nv15_mmio.log");
        nv15_logf = plat_fopen(path, "w");
        if (nv15_logf)
            setvbuf(nv15_logf, NULL, _IOLBF, 0);
    }

    mb = device_get_config_int("memory");
    if (mb != 16 && mb != 32 && mb != 64)
        mb = 64;
    nv->vram_size = (uint32_t) mb << 20;

    video_inform(VIDEO_FLAG_TYPE_SPECIAL, &timing_nv15_agp);
    svga_init(info, &nv->svga, nv, nv->vram_size, nv15_recalctimings, nv15_in, nv15_out, NULL, NULL);
    svga_scanout_async(&nv->svga);
    nv->svga.decode_mask = nv->vram_size - 1;
    nv->svga.vblank_start = nv15_vblank_start;
    timer_add(&nv->ptimer_alarm, nv15_alarm_fire, nv, 0);
    timer_add(&nv->gpu_timer, nv15_gpu_fire, nv, 0);
    nv->fill_mpix = nv15_fill_cfg = device_get_config_int("fill_mpix");
    nv15_set_gpu_pace(nv, device_get_config_int("gpu_pace"));
    nv15_rb_dirty = 1;
    nv15_rb_mgen++;
    nv15_jit_init(device_get_config_int("recompiler"));
    nv15_gpu_vmode = nv15_gpu_mode(device_get_config_int("gpu_raster"));
    nv15_gpu = nv15_gpu_init(nv15_gpu_vmode, &nv->svga.vram, nv->vram_size, nv15_logline);
    /* the backend takes the rect batches of NV15_OPT 262144, which rides on bit 2 */
    if (nv15_gpu)
        nv15_opt |= NV_OPT_DEEP_BATCHES | NV_OPT_RECT_RING;
    nv15_rb_init(nv, (nv15_jit_mode == NV_JIT_VERIFY) ? 1 : device_get_config_int("render_threads"),
                 device_get_config_int("render_verify"));
    if ((nv15_opt & NV_OPT_ASYNC_3D) && nv15_rb && nv15_jit_mode != NV_JIT_VERIFY)
        nv15_a3d_init(nv);
    nv15_perf_reset();
    if (nv15_opt)
        nv15_logline("NV15_OPT %#x\n", nv15_opt);

    rom_init(&nv->bios_rom, NV15_ROM_PATH, NV_VGA_BIOS_BASE, NV15_ROM_SIZE, NV15_ROM_SIZE - 1, 0, MEM_MAPPING_EXTERNAL);
    mem_mapping_disable(&nv->bios_rom.mapping);

    mem_mapping_add(&nv->mmio_mapping, 0, 0,
                    nv15_mmio_read_b, nv15_mmio_read_w, nv15_mmio_read_l,
                    nv15_mmio_write_b, nv15_mmio_write_w, nv15_mmio_write_l,
                    NULL, MEM_MAPPING_EXTERNAL, nv);
    mem_mapping_add(&nv->lfb_mapping, 0, 0,
                    nv15_lfb_readb, nv15_lfb_readw, nv15_lfb_readl,
                    nv15_lfb_writeb, nv15_lfb_writew, nv15_lfb_writel,
                    NULL, MEM_MAPPING_EXTERNAL, nv);
    mem_mapping_disable(&nv->mmio_mapping);
    mem_mapping_disable(&nv->lfb_mapping);

    nv->i2c[0] = i2c_gpio_init("ddc_nv15");
    nv->ddc    = ddc_init(i2c_gpio_get_bus(nv->i2c[0]));
    nv->i2c[1] = i2c_gpio_init("i2c_nv15_tv");
    nv->i2c[2] = i2c_gpio_init("i2c_nv15_2");

    nv->rmm_bar0 = nv->rmm_vram = nv->rmm_pramin = nv->rmm_crtc = nv->rmm_perf = -1;
#ifdef USE_RMM
    nv15_rmm_register(nv);
#endif

    nv15_reset(nv);
    /* legacy VGA decode on until the BIOS assigns resources, as at power on */
    nv->pci_regs[PCI_REG_COMMAND] = PCI_COMMAND_IO | PCI_COMMAND_MEM;
    nv15_update_mappings(nv);

    pci_add_card(PCI_ADD_AGP, nv15_pci_read, nv15_pci_write, nv, &nv->pci_slot);

    nv15_logline("NV15 stub: boot0 %08x, %u MB VRAM, PCI %04x:%04x rev %02x\n",
                 NV15_BOOT0, mb, NV_PCI_VENDOR, NV15_PCI_DEVICE, NV15_PCI_REV);
    return nv;
}

/* qsort by register address. */
static int
nv15_cmp(const void *a, const void *b)
{
    const nv_reg_t *x = (const nv_reg_t *) a;
    const nv_reg_t *y = (const nv_reg_t *) b;

    return (x->addr > y->addr) - (x->addr < y->addr);
}

/* Write nv15_census.txt: every register touched, with counts. */
static void
nv15_census(nv15_t *nv)
{
    char      path[1024];
    FILE     *f;
    nv_reg_t *list;
    uint32_t  n = 0;

    path_append_filename(path, usr_path, "nv15_census.txt");
    f = plat_fopen(path, "w");
    if (!f)
        return;
    list = malloc(sizeof(nv_reg_t) * (nv->reg_count + 1));
    for (uint32_t i = 0; i < NV_REGS_SIZE && list; i++)
        if (nv->regs[i].flags & NV_REG_USED)
            list[n++] = nv->regs[i];
    if (list)
        qsort(list, n, sizeof(nv_reg_t), nv15_cmp);
    fprintf(f, "# block addr reads writes last_written\n");
    for (uint32_t i = 0; i < n; i++)
        fprintf(f, "%-7s %06x %8u %8u %s%08x\n", nv15_block(list[i].addr), list[i].addr, list[i].reads, list[i].writes,
                (list[i].flags & NV_REG_WRIT) ? "" : "-", (list[i].flags & NV_REG_WRIT) ? list[i].val : 0);
    free(list);
    fclose(f);
}

static void
nv15_close(void *priv)
{
    nv15_t *nv = (nv15_t *) priv;

    nv15_rb_flush(nv, NV_RBW_DEVICE);
    nv15_a3d_close();
    nv15_rb_close();
    nv15_gpu_close(nv15_gpu, &nv->svga.vram, nv->vram_size);
    nv15_gpu = NULL;
    nv15_jit_close();
    nv15_census_dump("at close");
    if (!(nv15_opt & NV_OPT_CENSUS_OFF))
        nv15_cc_write();
    nv15_census(nv);
#ifdef USE_RMM
    nv15_rmm_unregister(nv);
#endif
    ddc_close(nv->ddc);
    i2c_gpio_close(nv->i2c[0]);
    i2c_gpio_close(nv->i2c[1]);
    i2c_gpio_close(nv->i2c[2]);
    if (nv15_logf) {
        fclose(nv15_logf);
        nv15_logf = NULL;
    }
    svga_close(&nv->svga);
    free(nv);
}

static int
nv15_available(void)
{
    return rom_present(NV15_ROM_PATH);
}

static void
nv15_speed_changed(void *priv)
{
    nv15_t *nv = (nv15_t *) priv;

    svga_recalctimings(&nv->svga);
}

static void
nv15_force_redraw(void *priv)
{
    nv15_t *nv = (nv15_t *) priv;

    nv->svga.fullchange = changeframecount;
}

static const device_config_t nv15_config[] = {
    // clang-format off
    {
        .name           = "memory",
        .description    = "Memory size",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = 64,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "16 MB", .value = 16 },
            { .description = "32 MB", .value = 32 },
            { .description = "64 MB", .value = 64 },
            { .description = ""                   }
        },
        .bios           = { { 0 } }
    },
    {
        .name           = "fill_mpix",
        .description    = "Charged fill rate, Mpixel/s, 0 = none",
        .type           = CONFIG_SPINNER,
        .default_string = NULL,
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { .min = 0, .max = 2000, .step = 1 },
        .selection      = { { 0 } },
        .bios           = { { 0 } },
        .live           = 1
    },
    {
        .name           = "gpu_pace",
        .description    = "Host-paced GPU time, percent of host time, 0 = none",
        .type           = CONFIG_SPINNER,
        .default_string = NULL,
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { .min = 0, .max = 1000, .step = 10 },
        .selection      = { { 0 } },
        .bios           = { { 0 } },
        .live           = 1
    },
    {
        .name           = "gpu_raster",
        .description    = "Vulkan compute backend",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = 1,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "Off, render workers", .value = 0 },
            { .description = "On",                  .value = 1 },
            { .description = ""                              }
        },
        .bios           = { { 0 } }
    },
    {
        .name           = "recompiler",
        .description    = "Span recompiler",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = 1,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "Off",    .value = 0 },
            { .description = "On",     .value = 1 },
            { .description = "Verify", .value = 2 },
            { .description = ""                   }
        },
        .bios           = { { 0 } }
    },
    {
        .name           = "render_verify",
        .description    = "Render verify: draw every batch twice and compare",
        .type           = CONFIG_BINARY,
        .default_string = NULL,
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "render_threads",
        .description    = "Render threads",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = 6,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "1", .value = 1 },
            { .description = "2", .value = 2 },
            { .description = "3", .value = 3 },
            { .description = "4", .value = 4 },
            { .description = "6", .value = 6 },
            { .description = "8", .value = 8 },
            { .description = "10", .value = 10 },
            { .description = "12", .value = 12 },
            { .description = "16", .value = 16 },
            { .description = ""              }
        },
        .bios           = { { 0 } }
    },
    { .name = "", .description = "", .type = CONFIG_END }
    // clang-format on
};

/* Live option change: fill rate, pace. */
static void
nv15_config_changed(void *priv, const char *name)
{
    if (!strcmp(name, "fill_mpix"))
        nv15_set_fill_mpix((nv15_t *) priv, device_get_config_int("fill_mpix"));
    else if (!strcmp(name, "gpu_pace"))
        nv15_set_gpu_pace((nv15_t *) priv, device_get_config_int("gpu_pace"));
}

const device_t nv15_agp_device = {
    .name          = "NVIDIA GeForce2 Ultra",
    .internal_name = "nv15_agp",
    .flags         = DEVICE_AGP,
    .local         = 0,
    .init          = nv15_init,
    .close         = nv15_close,
    .reset         = nv15_reset,
    .available     = nv15_available,
    .speed_changed = nv15_speed_changed,
    .force_redraw  = nv15_force_redraw,
    .config        = nv15_config,
    .config_changed = nv15_config_changed
};

#ifdef USE_RMM
#    include <86box/rmm_snap.h>

/* Monitor snapshots: device struct, holding register file, SVGA core, VRAM. */
void
nv15_rmm_snap(rmm_snap_t *s, void *priv)
{
    nv15_t *nv   = (nv15_t *) priv;
    svga_t *svga = &nv->svga;

    svga_scanout_drain(svga);
    nv15_a3d_drain(NV_RBW_DEVICE);
    nv15_rb_quiesce();
    /* restore replaces batch merge targets and held batch draws */
    if (rmm_snap_restoring(s) && nv15_rb) {
        for (int k = 0; k < NV_RB_SLOTS; k++) {
            nv15_rb->q[k].nrec = nv15_rb->q[k].ngeo = nv15_rb->q[k].nvin = nv15_rb->q[k].nrect = 0;
            nv15_rb->q[k].open = 0;
        }
        nv15_rb->open_seq = 0;
        memset(nv15_rb->pend, 0, sizeof(nv15_rb->pend));
        nv15_rb->flip_pending = 0;
        nv15_rb->ncmd = nv15_rb->ngeo = nv15_rb->nvin = nv15_rb->nst = nv15_rb->nrec = nv15_rb->nrect = 0;
        nv15_rb->rx.wr_valid = nv15_rb->rx.rd_valid = nv15_rb->rbar = 0;
        nv15_rb->cpre_valid = 0;
        nv15_rb->hmask      = 0;
        nv15_rb_ix          = 0;
        nv15_rb->cur_rec  = -1;
        nv15_rb->rt_valid = nv15_rb->x.wr_valid = nv15_rb->x.rd_valid = 0;
        nv15_rb->hz_ok    = 0;
        nv15_rb->qu_valid = 0;
        nv15_rb->vf_gen   = 0;
        nv15_rb_held      = 0;
        nv15_rb_dirty     = 1;
        nv15_rb_mgen++;
        nv15_vf_gen++;
    } else {
        /* save: draw a held batch into VRAM first; held vertex records saved as vertices */
        if (nv15_rb_held)
            nv15_rb_flush(nv, NV_RBW_DEVICE);
        if (nv15_rb_ix)
            nv15_rb_ix_leave(nv15_rb, &nv->c3d);
    }
    rmm_snap_raw(s, nv, sizeof(nv15_t));
    rmm_snap_data(s);
    rmm_snap_raw(s, svga->vram, nv->vram_size);
    if (rmm_snap_restoring(s)) {
        memset(nv15_a3d_dmac, 0, sizeof(nv15_a3d_dmac));
        nv->dmac_epoch++;
        nv15_pb_gen++;
        /* the restored epoch may repeat one these caches saw */
        memset(nv15_dmal, 0, sizeof(nv15_dmal));
        nv15_vbpage.valid = 0;
        nv15_rbgap.valid  = 0;
        memset(svga->changedvram, changeframecount, (nv->vram_size >> NV_VRAM_PAGE_SHIFT) + 1);
        svga->fullchange = changeframecount;
        nv15_update_mappings(nv);
        if (nv->gpu_busy)
            timer_on_auto(&nv->gpu_timer, 1.0);
        if (nv->fill_mpix != nv15_fill_cfg)
            nv15_set_fill_mpix(nv, nv15_fill_cfg);
        if (nv->gpu_pace != nv15_pace_cfg)
            nv15_set_gpu_pace(nv, nv15_pace_cfg);
    }
}
#endif
