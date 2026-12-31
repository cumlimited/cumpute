// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "aml.h"
// The firmware tables (DSDT, FADT, MADT, MCFG, XSDT in one blob, plus the RSDP and the
// table-loader records), built without a VM. The blobs sit in static buffers.
typedef struct { u8 dev, gsi; } AcpiPci; // one _PRT device: PCI device number, global system interrupt
typedef struct {
    const u8 *tables, *rsdp, *loader;
    u32 tables_len, rsdp_len, loader_len;
} AcpiBlobs;
extern int acpi_rsdt; // also a table of 32-bit pointers, for systems older than ACPI 2.0's XSDT
AcpiBlobs acpi_build_tables(u32 lowram, const AcpiPci *pci, int npci, int ncpu, int hpet, int battery, int serial_monitor); // hpet: HPET=1; battery: SF_BATTERY!=0
