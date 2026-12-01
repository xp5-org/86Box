/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Wire protocol (v2) for the external ISA bridge (isa_bridge.c).
 *
 *          Shared verbatim by 86Box and whatever sits on the other end
 *          (a Verilator testbench, or a plain C behavioural model), so it
 *          is plain C99 with fixed-width fields and no 86Box includes.
 *
 *          LOCKSTEP, NOT WALL CLOCK. Every request carries the guest's
 *          virtual time (picoseconds since the bridge connected, derived
 *          from 86Box's TSC). The device must advance its own model to
 *          exactly that time, and never past it, before applying the
 *          request. Guest-visible timing (DRQ/IRQ edges, status bits) is
 *          then independent of host load and pacing jitter.
 *
 *          TRANSPORT. One mmap'd file (normally under /dev/shm). One
 *          request is outstanding at a time: 86Box fills req_*, publishes
 *          by bumping req_seq, and spins until resp_seq == req_seq. The
 *          device only ever answers the current req_seq.
 *
 *          SELF-DESCRIBING. The device fills in `desc` before it sets
 *          `magic`: which I/O ranges and memory windows it wants, and how
 *          many IRQ and DMA lines it uses. 86Box maps exactly that. A
 *          range is either relocatable (offset is relative to the base
 *          the user picked under Configure) or ISAB_RANGE_FIXED (offset is
 *          the absolute ISA address, e.g. the VGA ports at 3C0h). For
 *          every IOR/IOW/MEMR/MEMW, req_region is the index of the range
 *          that was hit and req_addr the offset inside that range.
 */
#ifndef EMU_ISA_BRIDGE_PROTO_H
#define EMU_ISA_BRIDGE_PROTO_H

#include <stdint.h>

#define ISAB_MAGIC   0x42415349u /* "ISAB" little-endian */
#define ISAB_VERSION 2u

/* Request types (req_type). */
enum {
    ISAB_NOP     = 0,
    ISAB_SYNC    = 1, /* Advance to req_vtime_ps; report pins. */
    ISAB_IOR     = 2, /* I/O read in io[req_region]. */
    ISAB_IOW     = 3, /* I/O write. */
    ISAB_MEMR    = 4, /* Memory read in mem[req_region]. */
    ISAB_MEMW    = 5, /* Memory write. */
    ISAB_DACK_RD = 6, /* DMA memory->device: req_data = byte/word from
                         memory, req_flags bit0 = terminal count. */
    ISAB_DACK_WR = 7, /* DMA device->memory: device answers resp_data. */
    ISAB_RESET   = 8, /* ISA RESET DRV / PCI RST#. */
    ISAB_CFGR    = 9, /* PCI only: read of a config byte/word/dword the device
                         owns (offset >= pci.cfg_fwd), req_addr = offset. */
    ISAB_CFGW    = 10, /* PCI only: write of the same. */
    ISAB_MDONE   = 11, /* PCI only: 86Box finished the device's bus-master
                         request (pci_ext.m_op). req_flags bit0 = failed. */
    ISAB_DACK_RD_N = 12 /* ISA, ISAB_CAP_DMA_BURST only: req_data DMA cycles
                         memory->device back to back, their bytes or words
                         at ISAB_DMA_BUF_OFF, req_width each; req_flags bit0 =
                         the last one carried terminal count. */
};

/* DMA request lines reported in resp_drq. Bit n = the card's nth DMA
   channel as configured on the 86Box side (0 = 8-bit, 1 = 16-bit). */
#define ISAB_DRQ_8   0x01u
#define ISAB_DRQ_16  0x02u

/* req_flags */
#define ISAB_FLAG_TC 0x01u

/* isab_desc_t.caps */
#define ISAB_CAP_DMA_BURST 0x1u /* the device fills resp_dma_burst and takes
                                   ISAB_DACK_RD_N */
#define ISAB_CAP_EVENTS    0x2u /* ISA: the device reports its pins through the
                                   event ring, see isab_events_t */

/* ---- Device events, ISAB_CAP_EVENTS ----------------------------------
   For a device that runs on its own clock next to the guest instead of only
   when asked. The device simulates ahead of the guest by at most a window it
   picks, writes every change of its IRQ and DRQ pins to the ring with the
   virtual time it happened at, and publishes dev_time_ps, the time it has
   simulated to with every change before it already in the ring.

   86Box applies each event at exactly its virtual time and never runs the
   guest past dev_time_ps: when it gets there it waits for the device. It
   publishes the guest's time in host_time_ps whenever it looks, so the device
   knows how far ahead it is. In this mode the pin state in a response is not
   applied, since the device answers at its own time, which may be later than
   the guest's. An access the guest makes therefore lands at the device's
   time, at most the window late; the device reports how late. Pin edges are
   never late.

   An event with a DRQ bit and burst > 0 asks for that many DMA cycles on that
   channel; 86Box runs them as one ISAB_DACK_RD_N at the event's time, or one
   cycle per ISAB_DACK_RD without ISAB_CAP_DMA_BURST. The device sends a new
   event when it wants more with DRQ still high. */
#define ISAB_EV_OFF   512u
#define ISAB_EV_SLOTS 28u

typedef struct isab_event_t {
    uint64_t vtime_ps;
    uint8_t  irq;   /* bit0 = the card's IRQ line level */
    uint8_t  drq;   /* ISAB_DRQ_* */
    uint16_t burst; /* DMA cycles wanted now, 0 = none */
    uint32_t reserved;
} isab_event_t;

typedef struct isab_events_t {
    uint64_t     dev_time_ps;  /* device: simulated to here, written after the events */
    uint64_t     host_time_ps; /* 86Box: the guest's time when it last looked */
    uint32_t     head;         /* device: events written, slot = head % ISAB_EV_SLOTS */
    uint32_t     tail;         /* 86Box: events applied */
    uint32_t     reserved[2];
    isab_event_t ev[ISAB_EV_SLOTS];
} isab_events_t;

/* DMA burst buffer of ISAB_DACK_RD_N, in the control page. ISA only: it is the
   space a PCI device uses as its bus-master buffer. */
#define ISAB_DMA_BUF_OFF   2048u
#define ISAB_DMA_BUF_BYTES 2048u

/* Access widths an I/O range accepts (bit mask, in bytes). */
#define ISAB_W1 0x1u
#define ISAB_W2 0x2u
#define ISAB_W4 0x4u

/* Range flags. */
#define ISAB_RANGE_FIXED 0x1u /* offset is an absolute ISA address */

/* Bus the device is a card for (isab_desc_t.bus). The front end for that
   bus decides what the ranges below mean; 86Box refuses a descriptor for
   a bus it has no front end for. Only ISA exists so far. */
#define ISAB_BUS_ISA 0u
#define ISAB_BUS_PCI 1u /* reserved */
#define ISAB_BUS_AGP 2u /* reserved */

/* Memory kinds. */
#define ISAB_MEM_WINDOW 0u /* every access is forwarded as MEMR/MEMW */

#define ISAB_MAX_IO  8
#define ISAB_MAX_MEM 8

typedef struct isab_io_t {
    uint32_t offset; /* from the user's I/O base, or absolute if FIXED */
    uint32_t length; /* ports */
    uint32_t widths; /* ISAB_W* */
    uint32_t flags;  /* ISAB_RANGE_* */
} isab_io_t;

typedef struct isab_mem_t {
    uint32_t kind;   /* ISAB_MEM_* */
    uint32_t offset; /* from the user's memory base, or absolute if FIXED */
    uint32_t length; /* bytes */
    uint32_t flags;  /* ISAB_RANGE_* */
} isab_mem_t;

typedef struct isab_desc_t {
    uint32_t   n_io;
    uint32_t   n_mem;
    uint32_t   n_irq;      /* 0 or 1: the card has an IRQ line */
    uint32_t   n_dma;      /* 0..2: bit0 = 8-bit channel, bit1 = 16-bit */
    uint32_t   caps;       /* ISAB_CAP_*, 0 in every older server */
    uint32_t   file_bytes; /* size of the whole file */
    uint32_t   bus;        /* ISAB_BUS_*; 0 (ISA) in every older server */
    uint32_t   reserved;
    isab_io_t  io[ISAB_MAX_IO];
    isab_mem_t mem[ISAB_MAX_MEM];
} isab_desc_t;

typedef struct isab_shm_t {
    /* Written once by the device when it creates the file. `magic` last. */
    uint32_t magic;
    uint32_t version;
    uint32_t server_pid;
    uint32_t reserved0;

    /* Request, written by 86Box. req_seq last. */
    uint32_t req_seq;
    uint32_t req_type;
    uint32_t req_addr;   /* offset inside the hit range */
    uint32_t req_data;
    uint32_t req_width;  /* 1, 2 or 4 bytes */
    uint32_t req_flags;
    uint32_t req_region; /* index into desc.io[] / desc.mem[] */
    uint32_t reserved1;
    uint64_t req_vtime_ps;

    /* Response, written by the device. resp_seq last. */
    uint32_t resp_seq;
    uint32_t resp_data;
    uint32_t resp_irq;     /* bit0 = the card's IRQ line level */
    uint32_t resp_drq;     /* ISAB_DRQ_* */
    uint32_t resp_drq_dir; /* same bits: 1 = device->memory (DACK_WR) */
    uint32_t resp_dma_burst; /* ISAB_CAP_DMA_BURST: DMA cycles memory->device
                                the device takes on its raised DRQ before it
                                drops it, so one ISAB_DACK_RD_N may carry them;
                                0 or 1 = one ISAB_DACK_RD per cycle */
    uint64_t resp_vtime_ps; /* time the model has reached */
    uint64_t resp_next_ps;  /* 0, or when the device wants a SYNC next */

    isab_desc_t desc;
} isab_shm_t;

#define ISAB_CTRL_BYTES 4096

/* ---- PCI extension ---------------------------------------------------
   Lives at fixed offsets in the control page so the ISA layout above does
   not move: an ISA-only server never touches it, and 86Box only looks at it
   when desc.bus == ISAB_BUS_PCI (the device must then set file_bytes to at
   least ISAB_CTRL_BYTES).

   BARS. For a PCI device, desc.io[]/desc.mem[] are unused. Each BAR is a
   range of its own; an access to BAR n arrives as IOR/IOW (io BAR) or
   MEMR/MEMW (memory BAR) with req_region = n and req_addr = offset in the
   BAR, 1, 2 or 4 bytes wide. 86Box owns the standard config header (IDs,
   command/status, BAR sizing and relocation, INTx pin, interrupt line).
   Config offsets >= cfg_fwd are forwarded to the device (CFGR/CFGW), so a
   capability list or vendor registers are the RTL's own.

   BUS MASTER. After any response the device may leave a request in
   pci.m_op. 86Box does it (only while the command register's bus-master bit
   is set) through its normal bus-master path, then sends ISAB_MDONE. A read
   puts the data in the buffer first; for a write the device filled it. One
   request at a time, at most ISAB_PCI_BUF_BYTES. The access completes at the
   virtual time of the response that carried the request: the model has no
   bus arbitration or transfer latency of its own.

   INTx. resp_irq bit0 is the level of the INTA#..INTD# pin chosen by
   int_pin; 86Box applies the command register's interrupt-disable bit. */
#define ISAB_PCI_EXT_OFF   1024u
#define ISAB_PCI_BUF_OFF   2048u
#define ISAB_PCI_BUF_BYTES 2048u

#define ISAB_BAR_MEM      1u
#define ISAB_BAR_IO       2u
#define ISAB_BAR_PREFETCH 0x1u /* isab_pci_bar_t.flags; memory BARs only */

#define ISAB_M_NONE  0u
#define ISAB_M_READ  1u /* device reads host memory into the buffer */
#define ISAB_M_WRITE 2u /* device writes the buffer to host memory */

typedef struct isab_pci_bar_t {
    uint32_t kind;  /* ISAB_BAR_*, 0 = BAR not implemented */
    uint32_t size;  /* bytes, power of two; memory BARs are rounded up to 4096 */
    uint32_t flags;
    uint32_t reserved;
} isab_pci_bar_t;

typedef struct isab_pci_desc_t {
    uint32_t       vendor;
    uint32_t       device;
    uint32_t       subsys_vendor;
    uint32_t       subsys_id;
    uint32_t       class_code; /* base << 16 | sub << 8 | prog-if */
    uint32_t       revision;
    uint32_t       int_pin;    /* 0 = none, 1..4 = INTA#..INTD# */
    uint32_t       cfg_fwd;    /* first forwarded config offset, 0x40 minimum */
    uint32_t       caps_ptr;   /* 0, or the head of a capability list in the forwarded part */
    uint32_t       reserved[3];
    isab_pci_bar_t bar[6];
} isab_pci_desc_t;

typedef struct isab_pci_ext_t {
    isab_pci_desc_t desc;
    uint32_t        m_op;   /* ISAB_M_*, written by the device */
    uint32_t        m_addr; /* physical address */
    uint32_t        m_len;  /* bytes */
    uint32_t        reserved[5];
} isab_pci_ext_t;

#endif /*EMU_ISA_BRIDGE_PROTO_H*/
