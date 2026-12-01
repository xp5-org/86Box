/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Definitions for the external PCI bridge.
 *
 * Authors: xp5-org
 *
 *          Copyright 2026
 *
 */

#ifndef EMU_PCI_XBRIDGE_H
#define EMU_PCI_XBRIDGE_H

#include <86box/device.h>

#define PCI_XBRIDGE_MAX 2

#ifdef __cplusplus
extern "C" {
#endif

/* [Other peripherals] pci_bridge<n>_enabled, slot n = index + 1. */
extern int pci_xbridge_enabled[PCI_XBRIDGE_MAX];

extern const device_t pci_xbridge_device;

/* Config section of slot `inst` (1..PCI_XBRIDGE_MAX). */
extern void pci_xbridge_section(int inst, char *buf, int len);

/* Same helpers as isa_bridge.h, for the settings UI. */
extern void pci_xbridge_seed_defaults(int inst);
extern void pci_xbridge_delete_config(int inst);
extern int  pci_xbridge_launch_server(int inst);
extern int  pci_xbridge_launch_monitor(int inst);
extern int  pci_xbridge_prog_status(int inst, int prog, const char *cmd);

#ifdef __cplusplus
}
#endif

#endif /*EMU_PCI_XBRIDGE_H*/
