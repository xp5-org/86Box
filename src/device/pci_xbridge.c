/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          PCI front end of the external bridge: one PCI function whose
 *          BARs, interrupt pin and bus-master requests are forwarded to
 *          another process (Verilog) over the shared memory file
 *          (transport in bus_bridge.c, wire format in isa_bridge_proto.h).
 *
 *          86Box owns the standard config header; offsets from the
 *          device's cfg_fwd up are the RTL's. A PCI-PCI bridge in front of
 *          the card (an AGP slot) is the machine's business, not ours.
 *
 *          POSIX only (mmap). Windows & MacOS not implemented or tested
 *
 * Authors: xp5-org
 *
 *          Copyright 2026
 *
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define HAVE_STDARG_H
#include <86box/86box.h>
#include "cpu.h"
#include <86box/timer.h>
#include <86box/io.h>
#include <86box/mem.h>
#include <86box/dma.h>
#include <86box/pci.h>
#include <86box/device.h>
#include <86box/ini.h>
#include <86box/config.h>
#include <86box/plat_unused.h>
#include <86box/bus_bridge.h>
#include <86box/pci_xbridge.h>
#include <86box/isa_bridge_proto.h>

#define PCIX_SECTION_NAME  "External PCI Bridge"
#define PCIX_SLOT_BASE     5 /* bus_bridge_launch slots: ISA owns 1..5 */
#define PCIX_BURST_MAX     64
#define PCIX_CMD_WRITABLE  0x0547 /* I/O, mem, bus master, parity, SERR, INTx disable */
#define PCIX_STATUS_RMA    0x2000

struct pci_xbridge_t;

/* What a BAR handler gets as its priv. */
typedef struct pcix_bar_t {
    struct pci_xbridge_t *dev;
    uint32_t              idx;
    uint32_t              base; /* where it is mapped now */
    uint32_t              size;
    int                   active;
    int                   added; /* mem only: mapping struct is in use */
} pcix_bar_t;

typedef struct pci_xbridge_t {
    bus_bridge_t br; /* transport and clock: bus_bridge.c */

    int     inst;
    uint8_t pci_slot;
    uint8_t irq_state;

    isab_pci_desc_t pd; /* copy of the device's PCI descriptor */

    uint32_t   bar_val[6];
    pcix_bar_t bar[6];
    mem_mapping_t mapping[6];

    uint16_t command;
    uint16_t status; /* sticky error bits only */
    uint8_t  cache_line;
    uint8_t  latency;
    uint8_t  int_line;

    uint32_t irq_level;
    int      irq_asserted;
} pci_xbridge_t;

int pci_xbridge_enabled[PCI_XBRIDGE_MAX];

#ifdef ENABLE_PCI_XBRIDGE_LOG
int pci_xbridge_do_log = ENABLE_PCI_XBRIDGE_LOG;

static void
pci_xbridge_log(const char *fmt, ...)
{
    va_list ap;

    if (pci_xbridge_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define pci_xbridge_log(fmt, ...)
#endif

void
pci_xbridge_section(int inst, char *buf, int len)
{
    snprintf(buf, len, PCIX_SECTION_NAME " #%i", inst);
}

static volatile isab_pci_ext_t *
pcix_ext(bus_bridge_t *br)
{
    return (volatile isab_pci_ext_t *) ((volatile uint8_t *) br->shm + ISAB_PCI_EXT_OFF);
}

static volatile uint8_t *
pcix_buf(bus_bridge_t *br)
{
    return (volatile uint8_t *) br->shm + ISAB_PCI_BUF_OFF;
}

static uint32_t
pcix_xfer(pci_xbridge_t *dev, uint32_t type, uint32_t region, uint32_t addr,
          uint32_t data, uint32_t width, uint32_t flags)
{
    return bus_bridge_xfer(&dev->br, type, region, addr, data, width, flags);
}

/* ---- BAR access ----------------------------------------------------- */

static uint8_t
pcix_io_readb(uint16_t port, void *priv)
{
    pcix_bar_t *b = (pcix_bar_t *) priv;

    return (uint8_t) pcix_xfer(b->dev, ISAB_IOR, b->idx, port - b->base, 0, 1, 0);
}

static uint16_t
pcix_io_readw(uint16_t port, void *priv)
{
    pcix_bar_t *b = (pcix_bar_t *) priv;

    return (uint16_t) pcix_xfer(b->dev, ISAB_IOR, b->idx, port - b->base, 0, 2, 0);
}

static uint32_t
pcix_io_readl(uint16_t port, void *priv)
{
    pcix_bar_t *b = (pcix_bar_t *) priv;

    return pcix_xfer(b->dev, ISAB_IOR, b->idx, port - b->base, 0, 4, 0);
}

static void
pcix_io_writeb(uint16_t port, uint8_t val, void *priv)
{
    pcix_bar_t *b = (pcix_bar_t *) priv;

    pcix_xfer(b->dev, ISAB_IOW, b->idx, port - b->base, val, 1, 0);
}

static void
pcix_io_writew(uint16_t port, uint16_t val, void *priv)
{
    pcix_bar_t *b = (pcix_bar_t *) priv;

    pcix_xfer(b->dev, ISAB_IOW, b->idx, port - b->base, val, 2, 0);
}

static void
pcix_io_writel(uint16_t port, uint32_t val, void *priv)
{
    pcix_bar_t *b = (pcix_bar_t *) priv;

    pcix_xfer(b->dev, ISAB_IOW, b->idx, port - b->base, val, 4, 0);
}

static uint8_t
pcix_mem_readb(uint32_t addr, void *priv)
{
    pcix_bar_t *b = (pcix_bar_t *) priv;

    return (uint8_t) pcix_xfer(b->dev, ISAB_MEMR, b->idx, addr - b->base, 0, 1, 0);
}

static uint16_t
pcix_mem_readw(uint32_t addr, void *priv)
{
    pcix_bar_t *b = (pcix_bar_t *) priv;

    return (uint16_t) pcix_xfer(b->dev, ISAB_MEMR, b->idx, addr - b->base, 0, 2, 0);
}

static uint32_t
pcix_mem_readl(uint32_t addr, void *priv)
{
    pcix_bar_t *b = (pcix_bar_t *) priv;

    return pcix_xfer(b->dev, ISAB_MEMR, b->idx, addr - b->base, 0, 4, 0);
}

static void
pcix_mem_writeb(uint32_t addr, uint8_t val, void *priv)
{
    pcix_bar_t *b = (pcix_bar_t *) priv;

    pcix_xfer(b->dev, ISAB_MEMW, b->idx, addr - b->base, val, 1, 0);
}

static void
pcix_mem_writew(uint32_t addr, uint16_t val, void *priv)
{
    pcix_bar_t *b = (pcix_bar_t *) priv;

    pcix_xfer(b->dev, ISAB_MEMW, b->idx, addr - b->base, val, 2, 0);
}

static void
pcix_mem_writel(uint32_t addr, uint32_t val, void *priv)
{
    pcix_bar_t *b = (pcix_bar_t *) priv;

    pcix_xfer(b->dev, ISAB_MEMW, b->idx, addr - b->base, val, 4, 0);
}

/* ---- BAR registers and mappings -------------------------------------- */

static uint32_t
pcix_bar_size(const pci_xbridge_t *dev, int i)
{
    uint32_t size = dev->pd.bar[i].size;

    if (dev->pd.bar[i].kind == ISAB_BAR_MEM) {
        if (size < 4096)
            size = 4096; /* the memory mapper's granularity */
    } else if (size < 4)
        size = 4;
    return size;
}

/* Address bits of BAR i that the guest can set. */
static uint32_t
pcix_bar_mask(const pci_xbridge_t *dev, int i)
{
    uint32_t mask = ~(pcix_bar_size(dev, i) - 1);

    if (dev->pd.bar[i].kind == ISAB_BAR_IO)
        mask &= 0xfffffffc;
    return mask;
}

/* Low (type) bits of BAR i, read back with the address. */
static uint32_t
pcix_bar_flags(const pci_xbridge_t *dev, int i)
{
    if (dev->pd.bar[i].kind == ISAB_BAR_IO)
        return 1;
    return (dev->pd.bar[i].flags & ISAB_BAR_PREFETCH) ? 8 : 0;
}

static void
pcix_bar_unmap(pci_xbridge_t *dev, int i)
{
    pcix_bar_t *b = &dev->bar[i];

    if (!b->active)
        return;
    if (dev->pd.bar[i].kind == ISAB_BAR_IO)
        io_removehandler((uint16_t) b->base, (uint16_t) b->size,
                         pcix_io_readb, pcix_io_readw, pcix_io_readl,
                         pcix_io_writeb, pcix_io_writew, pcix_io_writel, b);
    else
        mem_mapping_disable(&dev->mapping[i]);
    b->active = 0;
}

/* Put every BAR where the guest's BAR and command registers say. */
static void
pcix_remap(pci_xbridge_t *dev)
{
    if (dev->br.shm == NULL)
        return;

    for (int i = 0; i < 6; i++) {
        pcix_bar_t *b    = &dev->bar[i];
        uint32_t    kind = dev->pd.bar[i].kind;
        uint32_t    base = dev->bar_val[i] & pcix_bar_mask(dev, i);
        uint32_t    size = pcix_bar_size(dev, i);
        int         on;

        pcix_bar_unmap(dev, i);
        if (kind == 0)
            continue;

        b->dev  = dev;
        b->idx  = (uint32_t) i;
        b->base = base;
        b->size = size;
        if (kind == ISAB_BAR_IO)
            on = (dev->command & PCI_COMMAND_L_IO) && (base != 0) && ((base + size) <= 0x10000);
        else
            on = (dev->command & PCI_COMMAND_L_MEM) && (base != 0);
        if (!on)
            continue;

        if (kind == ISAB_BAR_IO) {
            io_sethandler((uint16_t) base, (uint16_t) size,
                          pcix_io_readb, pcix_io_readw, pcix_io_readl,
                          pcix_io_writeb, pcix_io_writew, pcix_io_writel, b);
        } else if (!b->added) {
            mem_mapping_add(&dev->mapping[i], base, size,
                            pcix_mem_readb, pcix_mem_readw, pcix_mem_readl,
                            pcix_mem_writeb, pcix_mem_writew, pcix_mem_writel,
                            NULL, MEM_MAPPING_EXTERNAL, b);
            b->added = 1;
        } else {
            mem_mapping_set_addr(&dev->mapping[i], base, size);
            mem_mapping_enable(&dev->mapping[i]);
        }
        b->active = 1;
        pci_xbridge_log("PCI bridge #%i: BAR%i %s %08X-%08X\n", dev->inst, i,
                        (kind == ISAB_BAR_IO) ? "io" : "mem", base, base + size - 1);
    }
}

/* ---- INTx ------------------------------------------------------------ */

static void
pcix_update_irq(pci_xbridge_t *dev)
{
    int want = dev->irq_level && (dev->pd.int_pin != 0) && !(dev->command & 0x0400);

    if (want == dev->irq_asserted)
        return;
    dev->irq_asserted = want;
    if (want)
        pci_set_irq(dev->pci_slot, (uint8_t) dev->pd.int_pin, &dev->irq_state);
    else
        pci_clear_irq(dev->pci_slot, (uint8_t) dev->pd.int_pin, &dev->irq_state);
}

/* ---- Config space ---------------------------------------------------- */

static uint8_t
pcix_cfg_read(int func, int addr, UNUSED(int len), void *priv)
{
    pci_xbridge_t *dev = (pci_xbridge_t *) priv;
    const isab_pci_desc_t *pd = &dev->pd;
    uint16_t status;

    /* Not connected yet: an empty slot. */
    if ((func != 0) || (dev->br.shm == NULL))
        return 0xff;

    addr &= 0xff;
    if (addr >= (int) pd->cfg_fwd)
        return (uint8_t) pcix_xfer(dev, ISAB_CFGR, 0, (uint32_t) addr, 0, 1, 0);

    switch (addr) {
        case PCI_REG_VENDOR_ID_L:  return pd->vendor & 0xff;
        case PCI_REG_VENDOR_ID_H:  return pd->vendor >> 8;
        case PCI_REG_DEVICE_ID_L:  return pd->device & 0xff;
        case PCI_REG_DEVICE_ID_H:  return pd->device >> 8;
        case PCI_REG_COMMAND_L:    return dev->command & 0xff;
        case PCI_REG_COMMAND_H:    return dev->command >> 8;
        case PCI_REG_STATUS_L:
        case PCI_REG_STATUS_H:
            /* Medium DEVSEL#, 33 MHz, capability list if there is one. */
            status = dev->status | 0x0200;
            if (pd->caps_ptr != 0)
                status |= 0x0010;
            if (dev->irq_level)
                status |= 0x0008;
            return (addr == PCI_REG_STATUS_L) ? (status & 0xff) : (status >> 8);
        case PCI_REG_REVISION:     return pd->revision & 0xff;
        case PCI_REG_PROG_IF:      return pd->class_code & 0xff;
        case PCI_REG_SUBCLASS:     return (pd->class_code >> 8) & 0xff;
        case PCI_REG_CLASS:        return (pd->class_code >> 16) & 0xff;
        case PCI_REG_CACHELINE_SIZE: return dev->cache_line;
        case PCI_REG_LATENCY_TIMER:  return dev->latency;
        case PCI_REG_HEADER_TYPE:  return 0;
        case PCI_REG_BIST:         return 0;
        case PCI_REG_SUBVEN_ID_L:  return pd->subsys_vendor & 0xff;
        case PCI_REG_SUBVEN_ID_H:  return pd->subsys_vendor >> 8;
        case PCI_REG_SUBSYS_ID_L:  return pd->subsys_id & 0xff;
        case PCI_REG_SUBSYS_ID_H:  return pd->subsys_id >> 8;
        case PCI_REG_CAPS_PTR:     return pd->caps_ptr & 0xff;
        case PCI_REG_INT_LINE:     return dev->int_line;
        case 0x3d:                 return pd->int_pin & 0xff;
        default:
            if ((addr >= PCI_REG_BAR0_BYTE0) && (addr <= 0x27)) {
                int      i = (addr - PCI_REG_BAR0_BYTE0) >> 2;
                uint32_t v;

                if (pd->bar[i].kind == 0)
                    return 0;
                v = (dev->bar_val[i] & pcix_bar_mask(dev, i)) | pcix_bar_flags(dev, i);
                return (uint8_t) (v >> (8 * (addr & 3)));
            }
            return 0;
    }
}

static void
pcix_cfg_write(int func, int addr, UNUSED(int len), uint8_t val, void *priv)
{
    pci_xbridge_t *dev = (pci_xbridge_t *) priv;
    const isab_pci_desc_t *pd = &dev->pd;

    if ((func != 0) || (dev->br.shm == NULL))
        return;

    addr &= 0xff;
    if (addr >= (int) pd->cfg_fwd) {
        pcix_xfer(dev, ISAB_CFGW, 0, (uint32_t) addr, val, 1, 0);
        return;
    }

    switch (addr) {
        case PCI_REG_COMMAND_L:
            dev->command = (dev->command & 0xff00) | (val & (PCIX_CMD_WRITABLE & 0xff));
            pcix_remap(dev);
            pcix_update_irq(dev);
            break;
        case PCI_REG_COMMAND_H:
            dev->command = (dev->command & 0x00ff) | ((val & (PCIX_CMD_WRITABLE >> 8)) << 8);
            pcix_update_irq(dev);
            break;
        case PCI_REG_STATUS_H:
            dev->status &= ~((uint16_t) val << 8); /* write 1 to clear */
            break;
        case PCI_REG_CACHELINE_SIZE:
            dev->cache_line = val;
            break;
        case PCI_REG_LATENCY_TIMER:
            dev->latency = val;
            break;
        case PCI_REG_INT_LINE:
            dev->int_line = val;
            break;
        default:
            if ((addr >= PCI_REG_BAR0_BYTE0) && (addr <= 0x27)) {
                int      i     = (addr - PCI_REG_BAR0_BYTE0) >> 2;
                int      shift = 8 * (addr & 3);

                if (pd->bar[i].kind == 0)
                    break;
                dev->bar_val[i] = (dev->bar_val[i] & ~(0xffu << shift)) | ((uint32_t) val << shift);
                dev->bar_val[i] &= pcix_bar_mask(dev, i);
                pcix_remap(dev);
            }
            break;
    }
}

/* ---- Bridge callbacks ------------------------------------------------ */

static void
pcix_map(bus_bridge_t *br)
{
    pci_xbridge_t *dev = (pci_xbridge_t *) br->fe;

    memcpy(&dev->pd, (const void *) &pcix_ext(br)->desc, sizeof(isab_pci_desc_t));
    if (dev->pd.cfg_fwd < 0x40)
        dev->pd.cfg_fwd = 0x40;
    if (dev->pd.cfg_fwd > 0x100)
        dev->pd.cfg_fwd = 0x100;
    if (dev->pd.int_pin > 4)
        dev->pd.int_pin = 0;

    for (int i = 0; i < 6; i++) {
        uint32_t size = dev->pd.bar[i].size;

        if ((dev->pd.bar[i].kind != ISAB_BAR_MEM) && (dev->pd.bar[i].kind != ISAB_BAR_IO))
            dev->pd.bar[i].kind = 0;
        else if ((size == 0) || (size & (size - 1))) {
            pclog("PCI bridge #%i: BAR%i size %X is not a power of two, ignoring\n", dev->inst, i, size);
            dev->pd.bar[i].kind = 0;
        }
    }
    pclog("PCI bridge #%i: device %04X:%04X, class %06X, INT%c\n", dev->inst,
          dev->pd.vendor, dev->pd.device, dev->pd.class_code,
          dev->pd.int_pin ? 'A' + dev->pd.int_pin - 1 : '-');

    dev->command = 0;
    dev->status  = 0;
    memset(dev->bar_val, 0, sizeof(dev->bar_val));
    pcix_remap(dev);
}

static void
pcix_unmap(bus_bridge_t *br)
{
    pci_xbridge_t *dev = (pci_xbridge_t *) br->fe;

    for (int i = 0; i < 6; i++)
        pcix_bar_unmap(dev, i);
    dev->irq_level = 0;
    pcix_update_irq(dev);
}

static void
pcix_pins(bus_bridge_t *br)
{
    pci_xbridge_t *dev = (pci_xbridge_t *) br->fe;

    dev->irq_level = br->shm->resp_irq & 1;
    pcix_update_irq(dev);
}

/* The device is a bus master: do what it left in pci.m_op. */
static void
pcix_service(bus_bridge_t *br)
{
    pci_xbridge_t *dev = (pci_xbridge_t *) br->fe;

    for (int n = 0; (n < PCIX_BURST_MAX) && (br->shm != NULL); n++) {
        volatile isab_pci_ext_t *ext = pcix_ext(br);
        uint32_t                 op  = ext->m_op;
        uint32_t                 addr;
        uint32_t                 len;
        int                      failed = 0;

        if (op == ISAB_M_NONE)
            break;
        addr = ext->m_addr;
        len  = ext->m_len;

        if (!(dev->command & PCI_COMMAND_L_BM) || (len == 0) || (len > ISAB_PCI_BUF_BYTES)
            || ((op != ISAB_M_READ) && (op != ISAB_M_WRITE))) {
            failed = 1;
            dev->status |= PCIX_STATUS_RMA;
        } else {
            int ts = (((addr | len) & 3) == 0) ? 4 : 1;

            if (op == ISAB_M_READ)
                dma_bm_read(addr, (uint8_t *) pcix_buf(br), len, ts);
            else
                dma_bm_write(addr, (const uint8_t *) pcix_buf(br), len, ts);
        }
        ext->m_op = ISAB_M_NONE;
        pcix_xfer(dev, ISAB_MDONE, 0, 0, len, 0, failed ? 1 : 0);
    }
}

static const bus_bridge_ops_t pcix_ops = {
    .bus     = ISAB_BUS_PCI,
    .name    = "PCI",
    .map     = pcix_map,
    .unmap   = pcix_unmap,
    .pins    = pcix_pins,
    .service = pcix_service
};

static void
pcix_reset(void *priv)
{
    pci_xbridge_t *dev = (pci_xbridge_t *) priv;

    dev->command = 0;
    dev->status  = 0;
    memset(dev->bar_val, 0, sizeof(dev->bar_val));
    dev->int_line = 0;
    pcix_remap(dev);
    pcix_xfer(dev, ISAB_RESET, 0, 0, 0, 0, 0);
}

/* ---- Device ---------------------------------------------------------- */

static const char *
pcix_shm_path(int inst, const char *sec, char *buf, size_t len)
{
    const char *path = config_get_string((char *) sec, "shm_path", "");

    if ((path == NULL) || (*path == '\0'))
        snprintf(buf, len, "/dev/shm/pcibridge%i", inst);
    else
        snprintf(buf, len, "%s", path);
    return buf;
}

int
pci_xbridge_launch_server(int inst)
{
    char sec[64];
    char shm[512];

    pci_xbridge_section(inst, sec, sizeof(sec));
    return bus_bridge_launch(PCIX_SLOT_BASE + inst, sec, BUS_PROG_SERVER, pcix_shm_path(inst, sec, shm, sizeof(shm)));
}

int
pci_xbridge_launch_monitor(int inst)
{
    char sec[64];

    pci_xbridge_section(inst, sec, sizeof(sec));
    return bus_bridge_launch(PCIX_SLOT_BASE + inst, sec, BUS_PROG_MONITOR, NULL);
}

int
pci_xbridge_prog_status(int inst, int prog, const char *cmd)
{
    char sec[64];
    char shm[512];

    pci_xbridge_section(inst, sec, sizeof(sec));
    return bus_bridge_prog_status(PCIX_SLOT_BASE + inst, prog, cmd, pcix_shm_path(inst, sec, shm, sizeof(shm)));
}

/* ---- Config helpers for the settings UI ----------------------------- */

void
pci_xbridge_seed_defaults(int inst)
{
    char sec[64];
    char path[64];

    if ((inst < 1) || (inst > PCI_XBRIDGE_MAX))
        return;
    pci_xbridge_section(inst, sec, sizeof(sec));
    config_create_section(sec);

    if (!ini_has_entry(config_find_section(sec), "shm_path")) {
        snprintf(path, sizeof(path), "/dev/shm/pcibridge%i", inst);
        config_set_string(sec, "shm_path", path);
    }
}

void
pci_xbridge_delete_config(int inst)
{
    static const char *const keys[] = { "sync_us", "shm_path", "server_cmd", "server_auto",
                                        "monitor_cmd", "monitor_auto", NULL };
    char                     sec[64];

    if ((inst < 1) || (inst > PCI_XBRIDGE_MAX))
        return;
    pci_xbridge_section(inst, sec, sizeof(sec));
    if (config_find_section(sec) == NULL)
        return;
    for (int i = 0; keys[i] != NULL; i++)
        config_delete_var(sec, keys[i]);
    ini_delete_section_if_empty(config_get_ini(), config_find_section(sec));
}

static void *
pcix_init(UNUSED(const device_t *info))
{
    pci_xbridge_t *dev = (pci_xbridge_t *) calloc(1, sizeof(pci_xbridge_t));
    char           shm[512];
    char           sec[64];

    dev->inst = device_get_instance();
    if (dev->inst < 1)
        dev->inst = 1;
    pci_xbridge_section(dev->inst, sec, sizeof(sec));
    pcix_shm_path(dev->inst, sec, shm, sizeof(shm));

    /* The slot is claimed now; the device behind it shows up (as a
       present card) once the server is connected. Start the server
       before the guest probes the bus. */
    pci_add_card(PCI_ADD_NORMAL, pcix_cfg_read, pcix_cfg_write, dev, &dev->pci_slot);

    if (config_get_int(sec, "server_auto", 0))
        bus_bridge_launch(PCIX_SLOT_BASE + dev->inst, sec, BUS_PROG_SERVER, shm);

    if (bus_bridge_open(&dev->br, &pcix_ops, dev, dev->inst, shm,
                        (double) config_get_int(sec, "sync_us", 1000)))
        pcix_xfer(dev, ISAB_RESET, 0, 0, 0, 0, 0);
    else
        pclog("PCI bridge #%i: %s not there yet, will keep retrying\n", dev->inst, shm);

    if (config_get_int(sec, "monitor_auto", 0))
        bus_bridge_launch(PCIX_SLOT_BASE + dev->inst, sec, BUS_PROG_MONITOR, NULL);

    return dev;
}

static void
pcix_close(void *priv)
{
    pci_xbridge_t *dev = (pci_xbridge_t *) priv;

    bus_bridge_close(&dev->br);
    free(dev);
}

const device_t pci_xbridge_device = {
    .name          = PCIX_SECTION_NAME,
    .internal_name = "pci_xbridge",
    .flags         = DEVICE_PCI,
    .local         = 0,
    .init          = pcix_init,
    .close         = pcix_close,
    .reset         = pcix_reset,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = NULL
};
