// SPDX-License-Identifier: GPL-3.0-only
// The ACPI tables for the q35 machine, through fw_cfg's table loader: the DSDT is built with the
// AML writer in aml.c, the rest is the header, FADT, MADT, MCFG and XSDT byte layouts.
#include "acpi.h"
#include "battery.h" // BATTERY_IO_BASE, BATTERY_IO_SIZE
#include "q35.h" // Q35_ECAM
#include <string.h>

static void put16(void *p, u16 v) { memcpy(p, &v, 2); }
static void put32(void *p, u32 v) { memcpy(p, &v, 4); }
static void put64(void *p, u64 v) { memcpy(p, &v, 8); }
static u32 get32(const void *p) { u32 v; memcpy(&v, p, 4); return v; }

/* ---- the table loader records and table headers ---- */
static u8 tb[65536], ld[8192];
static u32 tn, ln;
static void ld_cmd(u32 cmd, const char *a, const char *b, u32 x, u32 y, u32 z) {
    u8 *e = ld + ln;
    ln += 128;
    put32(e, cmd);
    strcpy((char *)e + 4, a);
    if (cmd == 1)
        put32(e + 60, x), e[64] = y;
    else if (cmd == 2)
        strcpy((char *)e + 60, b), put32(e + 116, x), e[120] = y;
    else
        put32(e + 60, x), put32(e + 64, y), put32(e + 68, z);
}
static u32 table(const char *sig, int rev, const void *body, u32 n) {
    tn = (tn + 63) & ~63u;
    u32 at = tn;
    memcpy(tb + at, sig, 4), put32(tb + at + 4, 36 + n);
    tb[at + 8] = rev;
    memcpy(tb + at + 10, "SFAST SUPERFST\1\0\0\0SFST\1\0\0\0", 26);
    memcpy(tb + at + 36, body, n);
    tn += 36 + n;
    return at;
}
#define TBL "etc/acpi/tables"
static void sum(u32 at) { ld_cmd(3, TBL, 0, at + 9, at, get32(tb + at + 4)); }

/* ---- the DSDT ---- */
static void isa_dev(Aml *b, const char *nm, const char *id, int uid, const u8 *r, u32 n) {
    aml_device(b, nm);
    aml_hid(b, id);
    if (uid) {
        aml_name(b, "_UID");
        aml_byte(b, uid);
    }
    aml_name(b, "_STA");
    aml_byte(b, 0x0f);
    aml_crs(b, r, n);
    aml_close(b);
}
#define IO(a, n) 0x47, 1, (a) & 255, (a) >> 8, (a) & 255, (a) >> 8, 1, n
#define IRQ(k) 0x22, (1 << (k)) & 255, (1 << (k)) >> 8
#define ISA(b, nm, id, uid, ...) do { static const u8 r_[] = {__VA_ARGS__}; isa_dev(b, nm, id, uid, r_, sizeof r_); } while (0)
static void build_battery(Aml *b) {
    // Shared SystemIO register block at BATTERY_IO_BASE (0x680), length BATTERY_IO_SIZE (0x20).
    aml_opregion(b, "BTRG", 0x01 /* SystemIO */, BATTERY_IO_BASE, BATTERY_IO_SIZE);
    aml_field(b, "BTRG", 0x03 /* DWordAcc | NoLock | Preserve */);
    aml_field_item(b, "BPRE", 1);
    aml_field_item(b, "BACO", 1);
    aml_field_item(b, NULL, 30);
    aml_field_item(b, "BSTS", 32);
    aml_field_item(b, "BRCP", 32);
    aml_field_item(b, "BFCP", 32);
    aml_field_item(b, "BDCP", 32);
    aml_field_item(b, "BRAT", 32);
    aml_field_item(b, "BVOL", 32);
    aml_field_item(b, "BDVL", 32);
    aml_close(b);

    // AC adapter: ACPI0003
    aml_device(b, "AC__");
    aml_name(b, "_HID");
    aml_string(b, "ACPI0003");
    aml_name(b, "_STA");
    aml_byte(b, 0x0f);
    aml_name(b, "_PCL");
    aml_package(b, 1);
    aml_raw(b, "\\_SB_", 5);
    aml_close(b);
    aml_method(b, "_PSR", 0);
    aml_return(b);
    aml_raw(b, "BACO", 4);
    aml_close(b);
    aml_close(b);

    // Control-method battery: PNP0C0A
    aml_device(b, "BAT0");
    aml_hid(b, "PNP0C0A");
    aml_name(b, "_UID");
    aml_int(b, 0);
    aml_name(b, "_PCL");
    aml_package(b, 1);
    aml_raw(b, "\\_SB_", 5);
    aml_close(b);

    // _STA: 0x1f when battery present (includes ACPI battery-present bit 4), 0x00 on desktop Macs.
    aml_method(b, "_STA", 0);
    aml_if(b);
    aml_raw(b, "BPRE", 4);
    aml_return(b);
    aml_byte(b, 0x1f);
    aml_close(b);
    aml_return(b);
    aml_int(b, 0);
    aml_close(b);

    // _BIF: 13-element static battery information package (Power Unit 0 = mWh / mW).
    aml_name(b, "PBIF");
    aml_package(b, 13);
    aml_int(b, 0);              // 0: Power Unit (mWh / mW)
    aml_dword(b, BATT_NOMINAL_MWH); // 1: Design Capacity
    aml_dword(b, BATT_NOMINAL_MWH); // 2: Last Full Charge Capacity
    aml_int(b, 1);              // 3: Battery Technology (secondary)
    aml_dword(b, BATT_NOMINAL_MV);  // 4: Design Voltage (mV)
    aml_dword(b, 5000);         // 5: Design Capacity of Warning (10% of nominal)
    aml_dword(b, 2500);         // 6: Design Capacity of Low (5% of nominal)
    aml_dword(b, 500);          // 7: Granularity 1 (1% of nominal)
    aml_dword(b, 500);          // 8: Granularity 2 (1% of nominal)
    aml_string(b, "SF-BAT");    // 9: Model Number
    aml_string(b, "0001");      // 10: Serial Number
    aml_string(b, "Li-ion");    // 11: Battery Type
    aml_string(b, "Superfast"); // 12: OEM Information
    aml_close(b);

    /* Windows XP takes a battery status for current while it is less than 4 s old, and an unread one counts as read when its
       kernel started. Asked earlier than that, it goes by zeros: no charge, no mains, and a "Low Battery" warning. It asks
       for _BIF first, so the first _BIF sleeps for longer. */
    if (acpi_rsdt) {
        aml_name(b, "BWAI");
        aml_int(b, 1);
    }
    aml_method(b, "_BIF", 0x08 /* Serialized */);
    if (acpi_rsdt) {
        aml_if(b);
        aml_raw(b, "BWAI", 4);
        aml_raw(b, "\x70\x00" "BWAI", 6); // Store (Zero, BWAI)
        aml_raw(b, "\x5b\x22", 2);       // Sleep (4100)
        aml_int(b, 4100);
        aml_close(b);
    }
    aml_store_index(b, "BDCP", "PBIF", 1);
    aml_store_index(b, "BFCP", "PBIF", 2);
    aml_store_index(b, "BDVL", "PBIF", 4);
    aml_div_index(b, "BFCP", 10, "PBIF", 5); // Warning: 10% of full charge capacity
    aml_div_index(b, "BFCP", 20, "PBIF", 6); // Low: 5% of full charge capacity
    aml_return(b);
    aml_raw(b, "PBIF", 4);
    aml_close(b);

    // _BIX: 20-element extended battery information package (ACPI 4.0 Revision 0).
    aml_name(b, "PBIX");
    aml_package(b, 20);
    aml_int(b, 0);              // 0: Revision
    aml_int(b, 0);              // 1: Power Unit (mWh / mW)
    aml_dword(b, BATT_NOMINAL_MWH); // 2: Design Capacity
    aml_dword(b, BATT_NOMINAL_MWH); // 3: Last Full Charge Capacity
    aml_int(b, 1);              // 4: Battery Technology (secondary)
    aml_dword(b, BATT_NOMINAL_MV);  // 5: Design Voltage (mV)
    aml_dword(b, 5000);         // 6: Design Capacity of Warning
    aml_dword(b, 2500);         // 7: Design Capacity of Low
    aml_int(b, 0);              // 8: Cycle Count
    aml_dword(b, 100000);       // 9: Measurement Accuracy (100.000%)
    aml_dword(b, 5000);         // 10: Max Sampling Time (ms)
    aml_dword(b, 1000);         // 11: Min Sampling Time (ms)
    aml_dword(b, BATT_UNKNOWN); // 12: Max Averaging Interval
    aml_dword(b, BATT_UNKNOWN); // 13: Min Averaging Interval
    aml_dword(b, 500);          // 14: Granularity 1
    aml_dword(b, 500);          // 15: Granularity 2
    aml_string(b, "SF-BAT");    // 16: Model Number
    aml_string(b, "0001");      // 17: Serial Number
    aml_string(b, "Li-ion");    // 18: Battery Type
    aml_string(b, "Superfast"); // 19: OEM Information
    aml_close(b);

    aml_method(b, "_BIX", 0x08 /* Serialized */);
    aml_store_index(b, "BDCP", "PBIX", 2);
    aml_store_index(b, "BFCP", "PBIX", 3);
    aml_store_index(b, "BDVL", "PBIX", 5);
    aml_div_index(b, "BFCP", 10, "PBIX", 6); // Warning: 10% of full charge capacity
    aml_div_index(b, "BFCP", 20, "PBIX", 7); // Low: 5% of full charge capacity
    aml_return(b);
    aml_raw(b, "PBIX", 4);
    aml_close(b);

    // _BST: 4-element battery status package.
    aml_name(b, "PBST");
    aml_package(b, 4);
    aml_int(b, 0);              // 0: Battery State
    aml_dword(b, BATT_UNKNOWN); // 1: Present Rate
    aml_dword(b, BATT_UNKNOWN); // 2: Remaining Capacity
    aml_dword(b, BATT_NOMINAL_MV); // 3: Present Voltage
    aml_close(b);

    aml_method(b, "_BST", 0x08 /* Serialized */);
    aml_store_index(b, "BSTS", "PBST", 0);
    aml_store_index(b, "BRAT", "PBST", 1);
    aml_store_index(b, "BRCP", "PBST", 2);
    aml_store_index(b, "BVOL", "PBST", 3);
    aml_return(b);
    aml_raw(b, "PBST", 4);
    aml_close(b);

    aml_close(b); // BAT0
}

static void build_dsdt(Aml *b, u32 lowram, const AcpiPci *pci, int npci, int battery, int serial_monitor) {
    aml_name(b, "_S4_"); // hibernation: Package (4) {2, 2, 0, 0}; 2 needs a BytePrefix, so the length is 8
    aml_package_w(b, 4, 1);
    aml_int(b, 2), aml_int(b, 2), aml_int(b, 0), aml_int(b, 0);
    aml_close(b);
    aml_name(b, "_S5_");
    aml_package_w(b, 4, 1);
    for (int k = 0; k < 4; k++)
        aml_int(b, 0);
    aml_close(b);
    aml_name(b, "PICM");
    aml_int(b, 0);
    aml_method(b, "_PIC", 1); // Store (Arg0, PICM)
    aml_u8(b, 0x70), aml_u8(b, 0x68), aml_raw(b, "PICM", 4);
    aml_close(b);
    aml_scope(b, "\\_SB_", 5);
    aml_device(b, "PCI0");
    aml_hid(b, "PNP0A08");
    aml_name(b, "_CID");
    aml_dword(b, aml_eisa("PNP0A03"));
    aml_name(b, "_ADR");
    aml_int(b, 0);
    aml_name(b, "_BBN");
    aml_int(b, 0);
    aml_name(b, "_UID");
    aml_int(b, 0);
    u8 r[256];
    int n = 0;
#define R8(...) do { u8 t_[] = {__VA_ARGS__}; memcpy(r + n, t_, sizeof t_); n += sizeof t_; } while (0)
    R8(0x88, 13, 0, 2, 0x0c, 0, 0, 0, 0, 0, 0xff, 0, 0, 0, 0, 1);             // buses 0-255
    R8(0x47, 1, 0xf8, 0x0c, 0xf8, 0x0c, 1, 8);                               // the configuration ports
    R8(0x88, 13, 0, 1, 0x0c, 3, 0, 0, 0, 0, 0xf7, 0x0c, 0, 0, 0xf8, 0x0c);     // ports 0-cf7
    R8(0x88, 13, 0, 1, 0x0c, 3, 0, 0, 0, 0x0d, 0xff, 0xff, 0, 0, 0, 0xf3);     // ports d00-ffff
    u32 w[3][2] = {{0xa0000, 0xbffff}, {lowram > 0x80000000u ? lowram : 0x80000000u, Q35_ECAM - 1}, {Q35_ECAM + 0x10000000u, 0xfebfffff}};
    for (int k = 0; k < 3; k++) {
        R8(0x87, 23, 0, 0, 0x0c, k ? 1 : 3, 0, 0, 0, 0);
        put32(r + n, w[k][0]), put32(r + n + 4, w[k][1]), put32(r + n + 8, 0), put32(r + n + 12, w[k][1] - w[k][0] + 1);
        n += 16;
    }
    aml_crs(b, r, n);
    aml_name(b, "_PRT");
    aml_package(b, 4 * npci);
    for (int k = 0; k < npci; k++) {
        for (int pin = 0; pin < 4; pin++) { // Package () {device << 16 | 0xffff, pin, 0, GSI}
            aml_package(b, 4);
            aml_dword(b, (u32)pci[k].dev << 16 | 0xffff);
            aml_byte(b, pin);
            aml_int(b, 0);
            aml_byte(b, pci[k].gsi);
            aml_close(b);
        }
    }
    aml_close(b);
    aml_device(b, "ISA_");
    aml_name(b, "_ADR");
    aml_dword(b, 0x001f0000);
    ISA(b, "PS2K", "PNP0303", 0, IO(0x60, 1), IO(0x64, 1), IRQ(1));
    ISA(b, "PS2M", "PNP0F13", 0, IRQ(12));
    ISA(b, "RTC_", "PNP0B00", 0, IO(0x70, 2), IRQ(8));
    ISA(b, "COM1", "PNP0501", 1, IO(0x3f8, 8), IRQ(4));
    ISA(b, "COM2", "PNP0501", 2, IO(0x2f8, 8), IRQ(3));
    if (serial_monitor) { ISA(b, "COM3", "PNP0501", 3, IO(0x3e8, 8), IRQ(5)); }
    ISA(b, "TIMR", "PNP0100", 0, IO(0x40, 4), IRQ(0));
    ISA(b, "PIC_", "PNP0000", 0, IO(0x20, 2), IO(0xa0, 2), IRQ(2));
    aml_close(b);
    aml_close(b);
    aml_device(b, "MBRD"); // what the chipset itself uses
    aml_hid(b, "PNP0C02");
    n = 0;
    R8(IO(0x600, 0x80), IO(0x4d0, 2), IO(0xcf9, 1), IO(0x510, 12));
    if (battery)
        R8(IO(BATTERY_IO_BASE, BATTERY_IO_SIZE));
    R8(0x86, 9, 0, 1);
    put32(r + n, Q35_ECAM), put32(r + n + 4, 0x10000000), n += 8;
    aml_crs(b, r, n);
    aml_close(b);
    if (battery)
        build_battery(b);
    aml_close(b);
#undef R8
}

int acpi_rsdt;
AcpiBlobs acpi_build_tables(u32 lowram, const AcpiPci *pci, int npci, int ncpu, int hpet, int battery, int serial_monitor) {
    static u8 am[8192], rs[36];
    memset(tb, 0, sizeof tb), memset(ld, 0, sizeof ld), memset(rs, 0, sizeof rs);
    Aml b;
    aml_init(&b, am, sizeof am);
    b.w = 3; // every PkgLength three bytes wide, as this table has always had them
    build_dsdt(&b, lowram, pci, npci, battery, serial_monitor);
    tn = 0, ln = 0;
    ld_cmd(1, TBL, 0, 64, 1, 0);
    ld_cmd(1, "etc/acpi/rsdp", 0, 16, 2, 0);
    u32 facs = 0;
    memcpy(tb, "FACS", 4), put32(tb + 4, 64);
    tn = 64;
    u32 d = table("DSDT", 2, am, b.n);
    u8 f[244 - 36] = {0};
#define PUT(off, type, v) memcpy(f + (off) - 36, &(type){v}, sizeof(type))
    PUT(36, u32, facs), PUT(40, u32, d), PUT(45, u8, 1), PUT(46, u16, 9);
    PUT(56, u32, 0x600), PUT(64, u32, 0x604), PUT(76, u32, 0x608), PUT(88, u8, 4), PUT(89, u8, 2), PUT(91, u8, 4);
    PUT(96, u16, 0xfff), PUT(98, u16, 0xfff), PUT(108, u8, 0x32);
    PUT(109, u16, 1 | 2); // legacy devices, a keyboard controller
    PUT(112, u32, 1 | 4 | 1 << 10), // ACPI Table 5.10: clear bits 4 and 5 for fixed power and sleep buttons
    PUT(116, u32, 0x00000801 | 0x01 << 24), PUT(120, u64, 0xcf9), PUT(128, u8, 6);
    PUT(132, u64, facs), PUT(140, u64, d);
    u32 fadt = table("FACP", 4, f, sizeof f);
    u8 mt[8 + MAXCPU * 8 + 64] = {0, 0, 0xe0, 0xfe, 1, 0, 0, 0}, mr[] = {1, 12, 0, 0, 0, 0, 0xc0, 0xfe, 0, 0, 0, 0,
               2, 10, 0, 0, 2, 0, 0, 0, 0, 0, 2, 10, 0, 9, 9, 0, 0, 0, 13, 0, 4, 6, 0xff, 0, 0, 1};
    for (int k = 0; k < ncpu; k++)
        memcpy(mt + 8 + k * 8, (u8[]){0, 8, k, k, 1, 0, 0, 0}, 8);
    memcpy(mt + 8 + ncpu * 8, mr, sizeof mr);
    u32 madt = table("APIC", 3, mt, 8 + ncpu * 8 + sizeof mr);
    u8 mc[24] = {0};
    put32(mc + 8, Q35_ECAM), mc[8 + 11] = 255;
    u32 mcfg = table("MCFG", 1, mc, sizeof mc);
    u32 hp = 0; // HPET=1 only: one block at 0xfed00000
    if (hpet) {
        u8 hb[20] = {0};
        put32(hb, 0xa201); // event timer block ID: revision 1, three timers, 64-bit counter, legacy capable
        hb[4] = 0, hb[5] = 64, hb[6] = 0, hb[7] = 3; // GAS: system memory, 64-bit, offset 0, QWord access
        put64(hb + 8, 0xfed00000);
        hb[16] = 0, put16(hb + 17, 0x1f4), hb[19] = 0; // HPET number 0, minimum clock ticks, page protection 0
        hp = table("HPET", 1, hb, sizeof hb);
    }
    u64 x[4] = {fadt, madt, mcfg, hp};
    int xn = hpet ? 4 : 3;
    u32 xs = table("XSDT", 1, x, xn * 8);
    u32 fp[][2] = {{fadt + 36, 4}, {fadt + 40, 4}, {fadt + 132, 8}, {fadt + 140, 8}, {xs + 36, 8}, {xs + 44, 8}, {xs + 52, 8}, {xs + 60, 8}};
    for (int k = 0; k < 4 + xn; k++)
        ld_cmd(2, TBL, TBL, fp[k][0], fp[k][1], 0);
    u32 rt = 0;
    if (acpi_rsdt) {
        u32 y[4] = {fadt, madt, mcfg, hp};
        rt = table("RSDT", 1, y, xn * 4);
        for (int k = 0; k < xn; k++)
            ld_cmd(2, TBL, TBL, rt + 36 + k * 4, 4, 0);
        sum(rt);
        put32(rs + 16, rt);
    }
    sum(d), sum(fadt), sum(madt), sum(mcfg), sum(xs);
    if (hp)
        sum(hp);
    memcpy(rs, "RSD PTR ", 8), memcpy(rs + 9, "SFAST ", 6);
    rs[15] = 2, rs[20] = 36;
    put32(rs + 24, xs);
    ld_cmd(2, "etc/acpi/rsdp", TBL, 24, 8, 0);
    if (rt)
        ld_cmd(2, "etc/acpi/rsdp", TBL, 16, 4, 0);
    ld_cmd(3, "etc/acpi/rsdp", 0, 8, 0, 20);
    ld_cmd(3, "etc/acpi/rsdp", 0, 32, 0, 36);
    return (AcpiBlobs){tb, rs, ld, tn, sizeof rs, ln};
}
