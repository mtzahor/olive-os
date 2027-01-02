#pragma once

#include <olive/types.h>

#define PCI_MAX_DEVICES 64

typedef struct {
    u16 segment;
    u8  bus;
    u8  dev;
    u8  func;
    u16 vendor_id;
    u16 device_id;
    u8  class_code;
    u8  subclass;
    u8  prog_if;
    u8  revision;
    u8  header_type;
    u8  irq_line;
    u8  irq_pin;
    u64 bar[6];
    u64 bar_size[6];
    bool bar_is_io[6];
    bool has_msi;
    u8  msi_offset;
    bool has_msix;
    u8  msix_offset;
} PciDevice;

void pci_init(void);
u32  pci_device_count(void);
const PciDevice *pci_device(u32 idx);
const PciDevice *pci_find_class(u8 class_code, u8 subclass, u8 prog_if);

u32  pci_cfg_read32(u8 bus, u8 dev, u8 func, u16 offset);
u16  pci_cfg_read16(u8 bus, u8 dev, u8 func, u16 offset);
u8   pci_cfg_read8(u8 bus, u8 dev, u8 func, u16 offset);
void pci_cfg_write32(u8 bus, u8 dev, u8 func, u16 offset, u32 val);
void pci_cfg_write16(u8 bus, u8 dev, u8 func, u16 offset, u16 val);
void pci_enable_mmio_busmaster(const PciDevice *d);
void pci_disable_intx(const PciDevice *d);
bool pci_enable_msi(const PciDevice *d, u8 vector, u32 dest_apic_id);
void pci_disable_aspm(const PciDevice *d);
void pci_clear_bar0(const PciDevice *d, u16 orig_cmd);
void pci_set_power_d0(const PciDevice *d);
void pci_set_fb_range(u64 phys, u64 size);
u64  pci_assign_bar0(const PciDevice *d, bool prefer_gap);
bool pci_is_valid_mmio_bar(u64 phys, usize size);
bool pci_overlaps_mmio_bar(u64 phys, usize len);
bool pci_overlaps_io_bar(u64 base, u64 len);
u32  pci_snapshot_text(char *buf, usize max_len);
const char *pci_class_name(u8 class_code, u8 subclass, u8 prog_if);
