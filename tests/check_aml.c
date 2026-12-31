// SPDX-License-Identifier: GPL-3.0-only
// make build/check_aml && build/check_aml
#include "../src/aml.h"
#include "../src/acpi.h"
#include "../src/battery.h"
#include "../src/q35.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
static void check(const char *name, int ok) {
    checks++;
    if (!ok)
        fprintf(stderr, "FAIL %s\n", name), fails++;
}
static void eq(const char *name, u64 got, u64 want) {
    checks++;
    if (got != want)
        fprintf(stderr, "FAIL %s: got %llx want %llx\n", name, (unsigned long long)got, (unsigned long long)want), fails++;
}
static u32 get32(const void *p) { u32 v; memcpy(&v, p, 4); return v; }
static u64 get64(const void *p) { u64 v; memcpy(&v, p, 8); return v; }

/* ---- a minimal AML walker: every PkgLength must end where its contents end ---- */
static const u8 *wp, *we;
static int wbad, wpkg[5];
static int wseg(int c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }
static int wmore(u32 n) { return !wbad && (size_t)(we - wp) >= n; }
static void wpath(void) {
    if (wp < we && *wp == 0x5c)
        wp++;
    if (wp >= we || !wseg(*wp))
        wbad = 1;
    while (wp < we && wseg(*wp))
        wp++;
}
static void wseg4(void) {
    if (!wmore(4))
        wbad = 1;
    else
        wp += 4;
}
static u64 wint(void) {
    if (wp >= we)
        return wbad = 1, 0;
    u8 op = *wp;
    if (op < 2)
        return wp++, op;
    int n = op == 0x0a ? 1 : op == 0x0b ? 2 : op == 0x0c ? 4 : op == 0x0e ? 8 : 0;
    if (!n || !wmore(1 + n))
        return wbad = 1, 0;
    u64 v = 0;
    for (int k = 0; k < n; k++)
        v |= (u64)wp[1 + k] << 8 * k;
    wp += 1 + n;
    return v;
}
static const u8 *wpkglen(void) { // at the PkgLength; returns where the package ends
    if (wp >= we)
        return wbad = 1, we;
    const u8 *s = wp;
    u32 b = *wp, f = b >> 6, len;
    if (!wmore(f + 1))
        return wbad = 1, we;
    len = f == 0 ? b & 63 : (b & 15) | (u32)wp[1] << 4;
    if (f >= 2)
        len |= (u32)wp[2] << 12;
    if (f >= 3)
        len |= (u32)wp[3] << 20;
    wpkg[f + 1]++;
    wp += f + 1;
    if (len < f + 1 || s + len > we)
        wbad = 1;
    return s + len;
}
static void wterm(void);
static void wterms(const u8 *e) {
    while (!wbad && wp < e)
        wterm();
    if (wp != e)
        wbad = 1;
}
static void wterm(void) {
    if (wp >= we)
        return wbad = 1, (void)0;
    u8 op = *wp;
    if (op < 2 || op == 0x0a || op == 0x0b || op == 0x0c || op == 0x0e)
        wint();
    else if (op >= 0x68 && op <= 0x6f)
        wp++; // Arg0..6
    else if (op == 0x0d) { // a string
        wp++;
        while (wp < we && *wp)
            wp++;
        if (wp < we)
            wp++;
        else
            wbad = 1;
    } else if (op == 0x08) { // NameOp
        wp++, wpath(), wterm();
    } else if (op == 0x70) // StoreOp: source, target
        wp++, wterm(), wterm();
    else if (op == 0x10) { // ScopeOp
        wp++;
        const u8 *e = wpkglen();
        wpath(), wterms(e);
    } else if (op == 0x14) { // MethodOp
        wp++;
        const u8 *e = wpkglen();
        wseg4();
        if (!wmore(1))
            wbad = 1;
        else
            wp++;
        wterms(e);
    } else if (op == 0x12) { // PackageOp: a count byte, then that many objects
        wp++;
        const u8 *e = wpkglen();
        if (wp >= e)
            wbad = 1;
        else
            for (int k = 0, cnt = *wp++; k < cnt; k++)
                wterm();
        if (wp != e)
            wbad = 1;
    } else if (op == 0x11) { // BufferOp: a size, then that many bytes
        wp++;
        const u8 *e = wpkglen();
        u64 sz = wint();
        if (wp > e || sz > (u64)(e - wp))
            wbad = 1;
        else
            wp += sz;
        if (wp != e)
            wbad = 1;
    } else if (op == 0x5b && wp + 1 < we && wp[1] == 0x22) { // SleepOp: milliseconds
        wp += 2, wterm();
    } else if (op == 0x5b && wp + 1 < we && wp[1] == 0x80) { // OpRegionOp: Name, Space, Offset, Len
        wp += 2;
        wseg4();
        if (!wmore(1))
            wbad = 1;
        else
            wp++;
        wint();
        wint();
    } else if (op == 0x5b && wp + 1 < we && wp[1] == 0x81) { // FieldOp: PkgLength, RegionName, Flags, FieldList
        wp += 2;
        const u8 *e = wpkglen();
        wseg4();
        if (!wmore(1))
            wbad = 1;
        else
            wp++;
        while (!wbad && wp < e) {
            if (*wp == 0x00)
                wp++;
            else
                wseg4();
            if (!wmore(1)) {
                wbad = 1;
                break;
            }
            u32 b = *wp, f = b >> 6;
            if (!wmore(f + 1)) {
                wbad = 1;
                break;
            }
            wp += f + 1;
        }
        if (wp != e)
            wbad = 1;
    } else if (op == 0x5b && wp + 1 < we && wp[1] == 0x82) { // DeviceOp
        wp += 2;
        const u8 *e = wpkglen();
        wseg4(), wterms(e);
    } else if (op == 0xa0) { // IfOp: PkgLength, Predicate, TermList
        wp++;
        const u8 *e = wpkglen();
        wterm();
        wterms(e);
    } else if (op == 0xa4) { // ReturnOp: TermArg
        wp++;
        wterm();
    } else if (op == 0x88) { // IndexOp: BuffPkgStrObj, IndexValue, Target (or NullName)
        wp++;
        wterm();
        wterm();
        if (wp < we && *wp == 0x00)
            wp++;
        else
            wterm();
    } else if (op == 0x78) { // DivideOp: Dividend, Divisor, Remainder, Quotient
        wp++;
        wterm();
        wterm();
        if (wp < we && *wp == 0x00)
            wp++;
        else
            wterm();
        if (wp < we && *wp == 0x00)
            wp++;
        else
            wterm();
    } else if (op == 0x5c || wseg(op)) // a name path (a StoreOp target, say)
        wpath();
    else
        wbad = 1;
}
static int walk(const u8 *b, u32 n, int widths[5]) {
    wp = b, we = b + n, wbad = 0;
    memset(wpkg, 0, sizeof wpkg);
    while (!wbad && wp < we)
        wterm();
    if (wp != we)
        wbad = 1;
    memcpy(widths, wpkg, sizeof wpkg);
    return !wbad;
}

/* ---- the tables as the old q35.c writer made them (with the _S4_ suspend package and its fixed-button FADT flags), for the configuration in test_tables ---- */
static const u8 old_tables[] = {
    70,65,67,83,64,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    68,83,68,84,124,3,0,0,2,0,83,70,65,83,84,32,
    83,85,80,69,82,70,83,84,1,0,0,0,83,70,83,84,
    1,0,0,0,8,95,83,52,95,18,8,4,10,2,10,2,
    0,0,8,95,83,53,95,18,6,4,0,0,0,0,8,80,
    73,67,77,0,20,142,0,0,95,80,73,67,1,112,104,80,
    73,67,77,16,136,50,0,92,95,83,66,95,91,130,129,45,
    0,80,67,73,48,8,95,72,73,68,12,65,208,10,8,8,
    95,67,73,68,12,65,208,10,3,8,95,65,68,82,0,8,
    95,66,66,78,0,8,95,85,73,68,0,8,95,67,82,83,
    17,142,8,0,11,136,0,136,13,0,2,12,0,0,0,0,
    0,255,0,0,0,0,1,71,1,248,12,248,12,1,8,136,
    13,0,1,12,3,0,0,0,0,247,12,0,0,248,12,136,
    13,0,1,12,3,0,0,0,13,255,255,0,0,0,243,135,
    23,0,0,12,3,0,0,0,0,0,0,10,0,255,255,11,
    0,0,0,0,0,0,0,2,0,135,23,0,0,12,1,0,
    0,0,0,0,0,0,128,255,255,255,223,0,0,0,0,0,
    0,0,96,135,23,0,0,12,1,0,0,0,0,0,0,0,
    240,255,255,191,254,0,0,0,0,0,0,192,14,121,0,8,
    95,80,82,84,18,140,7,0,8,18,142,0,0,4,12,255,
    255,1,0,10,0,0,10,17,18,142,0,0,4,12,255,255,
    1,0,10,1,0,10,17,18,142,0,0,4,12,255,255,1,
    0,10,2,0,10,17,18,142,0,0,4,12,255,255,1,0,
    10,3,0,10,17,18,142,0,0,4,12,255,255,31,0,10,
    0,0,10,19,18,142,0,0,4,12,255,255,31,0,10,1,
    0,10,19,18,142,0,0,4,12,255,255,31,0,10,2,0,
    10,19,18,142,0,0,4,12,255,255,31,0,10,3,0,10,
    19,91,130,140,24,0,73,83,65,95,8,95,65,68,82,12,
    0,0,31,0,91,130,137,3,0,80,83,50,75,8,95,72,
    73,68,12,65,208,3,3,8,95,83,84,65,10,15,8,95,
    67,82,83,17,139,1,0,11,21,0,71,1,96,0,96,0,
    1,1,71,1,100,0,100,0,1,1,34,2,0,121,0,91,
    130,137,2,0,80,83,50,77,8,95,72,73,68,12,65,208,
    15,19,8,95,83,84,65,10,15,8,95,67,82,83,17,139,
    0,0,11,5,0,34,0,16,121,0,91,130,129,3,0,82,
    84,67,95,8,95,72,73,68,12,65,208,11,0,8,95,83,
    84,65,10,15,8,95,67,82,83,17,131,1,0,11,13,0,
    71,1,112,0,112,0,1,2,34,0,1,121,0,91,130,136,
    3,0,67,79,77,49,8,95,72,73,68,12,65,208,5,1,
    8,95,85,73,68,10,1,8,95,83,84,65,10,15,8,95,
    67,82,83,17,131,1,0,11,13,0,71,1,248,3,248,3,
    1,8,34,16,0,121,0,91,130,136,3,0,67,79,77,50,
    8,95,72,73,68,12,65,208,5,1,8,95,85,73,68,10,
    2,8,95,83,84,65,10,15,8,95,67,82,83,17,131,1,
    0,11,13,0,71,1,248,2,248,2,1,8,34,8,0,121,
    0,91,130,129,3,0,84,73,77,82,8,95,72,73,68,12,
    65,208,1,0,8,95,83,84,65,10,15,8,95,67,82,83,
    17,131,1,0,11,13,0,71,1,64,0,64,0,1,4,34,
    1,0,121,0,91,130,137,3,0,80,73,67,95,8,95,72,
    73,68,12,65,208,0,0,8,95,83,84,65,10,15,8,95,
    67,82,83,17,139,1,0,11,21,0,71,1,32,0,32,0,
    1,2,71,1,160,0,160,0,1,2,34,4,0,121,0,91,
    130,139,4,0,77,66,82,68,8,95,72,73,68,12,65,208,
    12,2,8,95,67,82,83,17,132,3,0,11,46,0,71,1,
    0,6,0,6,1,128,71,1,208,4,208,4,1,2,71,1,
    249,12,249,12,1,1,71,1,16,5,16,5,1,12,134,9,
    0,1,0,0,0,224,0,0,0,16,121,0,0,0,0,0,
    70,65,67,80,244,0,0,0,4,0,83,70,65,83,84,32,
    83,85,80,69,82,70,83,84,1,0,0,0,83,70,83,84,
    1,0,0,0,0,0,0,0,64,0,0,0,0,1,9,0,
    0,0,0,0,0,0,0,0,0,6,0,0,0,0,0,0,
    4,6,0,0,0,0,0,0,0,0,0,0,8,6,0,0,
    0,0,0,0,0,0,0,0,4,2,0,4,0,0,0,0,
    255,15,255,15,0,0,0,0,0,0,0,0,50,3,0,0,
    5,4,0,0,1,8,0,1,249,12,0,0,0,0,0,0,
    6,0,0,0,0,0,0,0,0,0,0,0,64,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    65,80,73,67,90,0,0,0,3,0,83,70,65,83,84,32,
    83,85,80,69,82,70,83,84,1,0,0,0,83,70,83,84,
    1,0,0,0,0,0,224,254,1,0,0,0,0,8,0,0,
    1,0,0,0,1,12,0,0,0,0,192,254,0,0,0,0,
    2,10,0,0,2,0,0,0,0,0,2,10,0,9,9,0,
    0,0,13,0,4,6,255,0,0,1,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    77,67,70,71,60,0,0,0,1,0,83,70,65,83,84,32,
    83,85,80,69,82,70,83,84,1,0,0,0,83,70,83,84,
    1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,224,
    0,0,0,0,0,0,0,255,0,0,0,0,0,0,0,0,
    88,83,68,84,60,0,0,0,1,0,83,70,65,83,84,32,
    83,85,80,69,82,70,83,84,1,0,0,0,83,70,83,84,
    1,0,0,0,192,3,0,0,0,0,0,0,192,4,0,0,
    0,0,0,0,64,5,0,0,0,0,0,0,
};
static const u8 old_rsdp[] = {
    82,83,68,32,80,84,82,32,0,83,70,65,83,84,32,2,
    0,0,0,0,36,0,0,0,128,5,0,0,0,0,0,0,
    0,0,0,0,
};
static const u16 old_loader_nz[][2] = {
    {0,1},{4,101},{5,116},{6,99},{7,47},{8,97},
    {9,99},{10,112},{11,105},{12,47},{13,116},{14,97},
    {15,98},{16,108},{17,101},{18,115},{60,64},{64,1},
    {128,1},{132,101},{133,116},{134,99},{135,47},{136,97},
    {137,99},{138,112},{139,105},{140,47},{141,114},{142,115},
    {143,100},{144,112},{188,16},{192,2},{256,2},{260,101},
    {261,116},{262,99},{263,47},{264,97},{265,99},{266,112},
    {267,105},{268,47},{269,116},{270,97},{271,98},{272,108},
    {273,101},{274,115},{316,101},{317,116},{318,99},{319,47},
    {320,97},{321,99},{322,112},{323,105},{324,47},{325,116},
    {326,97},{327,98},{328,108},{329,101},{330,115},{372,228},
    {373,3},{376,4},{384,2},{388,101},{389,116},{390,99},
    {391,47},{392,97},{393,99},{394,112},{395,105},{396,47},
    {397,116},{398,97},{399,98},{400,108},{401,101},{402,115},
    {444,101},{445,116},{446,99},{447,47},{448,97},{449,99},
    {450,112},{451,105},{452,47},{453,116},{454,97},{455,98},
    {456,108},{457,101},{458,115},{500,232},{501,3},{504,4},
    {512,2},{516,101},{517,116},{518,99},{519,47},{520,97},
    {521,99},{522,112},{523,105},{524,47},{525,116},{526,97},
    {527,98},{528,108},{529,101},{530,115},{572,101},{573,116},
    {574,99},{575,47},{576,97},{577,99},{578,112},{579,105},
    {580,47},{581,116},{582,97},{583,98},{584,108},{585,101},
    {586,115},{628,68},{629,4},{632,8},{640,2},{644,101},
    {645,116},{646,99},{647,47},{648,97},{649,99},{650,112},
    {651,105},{652,47},{653,116},{654,97},{655,98},{656,108},
    {657,101},{658,115},{700,101},{701,116},{702,99},{703,47},
    {704,97},{705,99},{706,112},{707,105},{708,47},{709,116},
    {710,97},{711,98},{712,108},{713,101},{714,115},{756,76},
    {757,4},{760,8},{768,2},{772,101},{773,116},{774,99},
    {775,47},{776,97},{777,99},{778,112},{779,105},{780,47},
    {781,116},{782,97},{783,98},{784,108},{785,101},{786,115},
    {828,101},{829,116},{830,99},{831,47},{832,97},{833,99},
    {834,112},{835,105},{836,47},{837,116},{838,97},{839,98},
    {840,108},{841,101},{842,115},{884,164},{885,5},{888,8},
    {896,2},{900,101},{901,116},{902,99},{903,47},{904,97},
    {905,99},{906,112},{907,105},{908,47},{909,116},{910,97},
    {911,98},{912,108},{913,101},{914,115},{956,101},{957,116},
    {958,99},{959,47},{960,97},{961,99},{962,112},{963,105},
    {964,47},{965,116},{966,97},{967,98},{968,108},{969,101},
    {970,115},{1012,172},{1013,5},{1016,8},{1024,2},{1028,101},
    {1029,116},{1030,99},{1031,47},{1032,97},{1033,99},{1034,112},
    {1035,105},{1036,47},{1037,116},{1038,97},{1039,98},{1040,108},
    {1041,101},{1042,115},{1084,101},{1085,116},{1086,99},{1087,47},
    {1088,97},{1089,99},{1090,112},{1091,105},{1092,47},{1093,116},
    {1094,97},{1095,98},{1096,108},{1097,101},{1098,115},{1140,180},
    {1141,5},{1144,8},{1152,3},{1156,101},{1157,116},{1158,99},
    {1159,47},{1160,97},{1161,99},{1162,112},{1163,105},{1164,47},
    {1165,116},{1166,97},{1167,98},{1168,108},{1169,101},{1170,115},
    {1212,73},{1216,64},{1220,124},{1221,3},{1280,3},{1284,101},
    {1285,116},{1286,99},{1287,47},{1288,97},{1289,99},{1290,112},
    {1291,105},{1292,47},{1293,116},{1294,97},{1295,98},{1296,108},
    {1297,101},{1298,115},{1340,201},{1341,3},{1344,192},{1345,3},
    {1348,244},{1408,3},{1412,101},{1413,116},{1414,99},{1415,47},
    {1416,97},{1417,99},{1418,112},{1419,105},{1420,47},{1421,116},
    {1422,97},{1423,98},{1424,108},{1425,101},{1426,115},{1468,201},
    {1469,4},{1472,192},{1473,4},{1476,90},{1536,3},{1540,101},
    {1541,116},{1542,99},{1543,47},{1544,97},{1545,99},{1546,112},
    {1547,105},{1548,47},{1549,116},{1550,97},{1551,98},{1552,108},
    {1553,101},{1554,115},{1596,73},{1597,5},{1600,64},{1601,5},
    {1604,60},{1664,3},{1668,101},{1669,116},{1670,99},{1671,47},
    {1672,97},{1673,99},{1674,112},{1675,105},{1676,47},{1677,116},
    {1678,97},{1679,98},{1680,108},{1681,101},{1682,115},{1724,137},
    {1725,5},{1728,128},{1729,5},{1732,60},{1792,2},{1796,101},
    {1797,116},{1798,99},{1799,47},{1800,97},{1801,99},{1802,112},
    {1803,105},{1804,47},{1805,114},{1806,115},{1807,100},{1808,112},
    {1852,101},{1853,116},{1854,99},{1855,47},{1856,97},{1857,99},
    {1858,112},{1859,105},{1860,47},{1861,116},{1862,97},{1863,98},
    {1864,108},{1865,101},{1866,115},{1908,24},{1912,8},{1920,3},
    {1924,101},{1925,116},{1926,99},{1927,47},{1928,97},{1929,99},
    {1930,112},{1931,105},{1932,47},{1933,114},{1934,115},{1935,100},
    {1936,112},{1980,8},{1988,20},{2048,3},{2052,101},{2053,116},
    {2054,99},{2055,47},{2056,97},{2057,99},{2058,112},{2059,105},
    {2060,47},{2061,114},{2062,115},{2063,100},{2064,112},{2108,32},
    {2116,36},
};

/* ---- builder units ---- */
static void expect_int(const char *name, u64 v, const u8 *want, u32 n) {
    u8 buf[16];
    Aml b;
    aml_init(&b, buf, sizeof buf);
    aml_int(&b, v);
    check(name, b.n == n && !memcmp(buf, want, n));
}
static void expect_pkglen(const char *name, u32 len, const u8 *want, u32 n) {
    u8 buf[4] = {0};
    eq(name, aml_pkglength(buf, len) == n && !memcmp(buf, want, n), 1);
}
static void test_units(void) {
    expect_int("int-zero", 0, (u8[]){0}, 1);
    expect_int("int-one", 1, (u8[]){1}, 1);
    expect_int("int-byte", 2, (u8[]){0x0a, 2}, 2);
    expect_int("int-byte-max", 255, (u8[]){0x0a, 255}, 2);
    expect_int("int-word", 256, (u8[]){0x0b, 0, 1}, 3);
    expect_int("int-word-max", 65535, (u8[]){0x0b, 255, 255}, 3);
    expect_int("int-dword", 65536, (u8[]){0x0c, 0, 0, 1, 0}, 5);
    expect_int("int-dword-max", 0xffffffffull, (u8[]){0x0c, 255, 255, 255, 255}, 5);
    expect_int("int-qword", 0x100000000ull, (u8[]){0x0e, 0, 0, 0, 0, 1, 0, 0, 0}, 9);
    expect_pkglen("pkglen-63", 63, (u8[]){63}, 1);
    expect_pkglen("pkglen-64", 64, (u8[]){0x40, 4}, 2);
    expect_pkglen("pkglen-4095", 4095, (u8[]){0x4f, 0xff}, 2);
    expect_pkglen("pkglen-4096", 4096, (u8[]){0x80, 0, 1}, 3);
    expect_pkglen("pkglen-3max", 0xfffff, (u8[]){0x8f, 0xff, 0xff}, 3);
    expect_pkglen("pkglen-4byte", 0x100000, (u8[]){0xc0, 0, 0, 1}, 4);
}
static void test_packages(void) {
    u8 buf[8192];
    Aml b;
    int widths[5];
    aml_init(&b, buf, sizeof buf);
    aml_device(&b, "TEST");
    aml_name(&b, "_STA");
    aml_int(&b, 15);
    aml_close(&b);
    check("device-minimal", b.n == 14 && !memcmp(buf, (u8[]){0x5b, 0x82, 12, 'T', 'E', 'S', 'T', 0x08, '_', 'S', 'T', 'A', 0x0a, 15}, 14));
    check("device-minimal-walk", walk(buf, b.n, widths) && widths[1] == 1);
    aml_init(&b, buf, sizeof buf);
    aml_scope(&b, "\\_SB_", 5);
    aml_method(&b, "_PIC", 1);
    aml_u8(&b, 0x70), aml_u8(&b, 0x68), aml_raw(&b, "PICM", 4);
    aml_close(&b);
    aml_close(&b);
    check("scope-method-walk", walk(buf, b.n, widths) && widths[1] == 2 && buf[1] == 19);
    aml_init(&b, buf, sizeof buf);
    b.w = 3;
    aml_device(&b, "TEST");
    aml_name(&b, "_STA");
    aml_int(&b, 15);
    aml_close(&b);
    check("device-wide", b.n == 16 && buf[2] == 0x8e && buf[3] == 0 && buf[4] == 0 && walk(buf, b.n, widths) && widths[3] == 1);
    aml_init(&b, buf, sizeof buf);
    aml_package(&b, 100);
    for (int k = 0; k < 100; k++)
        aml_int(&b, 0);
    aml_close(&b);
    check("package-2byte", buf[1] == 0x47 && buf[2] == 6 && walk(buf, b.n, widths) && widths[2] == 1);
    aml_init(&b, buf, sizeof buf);
    aml_device(&b, "BIG0");
    for (int k = 0; k < 5000; k++)
        aml_int(&b, 0);
    aml_close(&b);
    check("device-3byte", buf[2] == 0x8f && buf[3] == 0x38 && buf[4] == 1 && walk(buf, b.n, widths) && widths[3] == 1);
    // A package written as raw bytes for values above 1 is malformed (the _S4_ bug); the walker says so.
    check("package-raw-rejected", !walk((u8[]){0x12, 6, 4, 2, 2, 0, 0}, 7, widths));
    aml_init(&b, buf, sizeof buf);
    aml_package(&b, 4);
    aml_int(&b, 2), aml_int(&b, 2), aml_int(&b, 0), aml_int(&b, 0);
    aml_close(&b);
    check("package-built", b.n == 9 && walk(buf, b.n, widths) && widths[1] == 1);
    aml_init(&b, buf, sizeof buf);
    aml_name(&b, "_S5_");
    aml_package(&b, 4);
    for (int k = 0; k < 4; k++)
        aml_int(&b, 0);
    aml_close(&b);
    check("s5-as-in-main", b.n == 12 && !memcmp(buf, (u8[]){0x08, '_', 'S', '5', '_', 0x12, 6, 4, 0, 0, 0, 0}, 12));
    u32 big = 0x100000;
    u8 *out = malloc(big + 64), *zeros = calloc(big, 1);
    check("big-alloc", out && zeros);
    if (out && zeros) {
        static const u8 bop[] = {0x11};
        aml_init(&b, out, big + 64);
        aml_device(&b, "BIG0");
        aml_open(&b, bop, 1);
        aml_qword(&b, big);
        aml_raw(&b, zeros, big);
        aml_close(&b);
        aml_close(&b);
        check("device-4byte", out[2] == 0xc6 && walk(out, b.n, widths) && widths[4] == 2);
    }
    free(out), free(zeros);
}

/* ---- the tables, five configurations ---- */
static u32 tbl_at(const u8 *t, u32 len, const char *sig) {
    for (u32 at = 0; at + 36 <= len;) {
        u32 n = get32(t + at + 4);
        if (n < 36 || at + n > len)
            break;
        if (!memcmp(t + at, sig, 4))
            return at;
        at = (at + n + 63) & ~63u;
    }
    return ~0u;
}
static void apply_checksums(const u8 *loader, u32 n, u8 *tables, u8 *rsdp) {
    for (u32 at = 0; at + 128 <= n; at += 128) {
        const u8 *e = loader + at;
        if (get32(e) != 3)
            continue;
        u8 *f = !strcmp((char *)e + 4, "etc/acpi/rsdp") ? rsdp : tables;
        u32 off = get32(e + 60), start = get32(e + 64), len = get32(e + 68);
        u8 s = 0;
        for (u32 k = 0; k < len; k++)
            s += f[start + k];
        f[off] -= s;
    }
}
static int sum8(const u8 *p, u32 n) {
    int s = 0;
    for (u32 k = 0; k < n; k++)
        s += p[k];
    return s & 255;
}
static void test_tables(const char *what, u32 lowram, const AcpiPci *pci, int npci, int ncpu, int golden) {
    AcpiBlobs bl = acpi_build_tables(lowram, pci, npci, ncpu, 0, 0, 0); // the golden tables have no HPET or battery
    char nm[96];
    u32 d = tbl_at(bl.tables, bl.tables_len, "DSDT"), fadt = tbl_at(bl.tables, bl.tables_len, "FACP");
    u32 madt = tbl_at(bl.tables, bl.tables_len, "APIC"), mcfg = tbl_at(bl.tables, bl.tables_len, "MCFG");
    u32 xs = tbl_at(bl.tables, bl.tables_len, "XSDT"), facs = tbl_at(bl.tables, bl.tables_len, "FACS");
    snprintf(nm, sizeof nm, "%s-found", what);
    check(nm, d != ~0u && fadt != ~0u && madt != ~0u && mcfg != ~0u && xs != ~0u && facs == 0);
    u32 dn = get32(bl.tables + d + 4) - 36;
    int widths[5];
    snprintf(nm, sizeof nm, "%s-dsdt-walk", what);
    check(nm, walk(bl.tables + d + 36, dn, widths));
    snprintf(nm, sizeof nm, "%s-rsdp", what);
    check(nm, bl.rsdp_len == 36 && !memcmp(bl.rsdp, "RSD PTR ", 8) && get32(bl.rsdp + 24) == xs);
    snprintf(nm, sizeof nm, "%s-pointers", what);
    check(nm, get32(bl.tables + fadt + 36) == facs && get32(bl.tables + fadt + 40) == d &&
              get64(bl.tables + fadt + 132) == facs && get64(bl.tables + fadt + 140) == d &&
              get64(bl.tables + xs + 36) == fadt && get64(bl.tables + xs + 44) == madt && get64(bl.tables + xs + 52) == mcfg);
    snprintf(nm, sizeof nm, "%s-madt", what);
    check(nm, get32(bl.tables + madt + 4) == 82u + 8u * ncpu);
    int apics = 1;
    for (int k = 0; k < ncpu; k++)
        apics &= bl.tables[madt + 36 + 8 + k * 8 + 2] == k;
    check(nm, apics);
    snprintf(nm, sizeof nm, "%s-mcfg", what);
    check(nm, get32(bl.tables + mcfg + 36 + 8) == Q35_ECAM);
    // The loader records, in order: two allocations, seven table pointers, five checksums, the RSDP pointer, two checksums.
    u32 fp[7][2] = {{fadt + 36, 4}, {fadt + 40, 4}, {fadt + 132, 8}, {fadt + 140, 8}, {xs + 36, 8}, {xs + 44, 8}, {xs + 52, 8}};
    u32 starts[5] = {d, fadt, madt, mcfg, xs};
    int recs = bl.loader_len == 17 * 128 && get32(bl.loader) == 1 && get32(bl.loader + 128) == 1 &&
           !strcmp((char *)bl.loader + 4, "etc/acpi/tables") && !strcmp((char *)bl.loader + 128 + 4, "etc/acpi/rsdp");
    for (int k = 0; k < 7; k++) {
        const u8 *e = bl.loader + (2 + k) * 128;
        recs &= get32(e) == 2 && !strcmp((char *)e + 4, "etc/acpi/tables") && !strcmp((char *)e + 60, "etc/acpi/tables") &&
                get32(e + 116) == fp[k][0] && e[120] == fp[k][1];
    }
    for (int k = 0; k < 5; k++) {
        const u8 *e = bl.loader + (9 + k) * 128;
        recs &= get32(e) == 3 && !strcmp((char *)e + 4, "etc/acpi/tables") && get32(e + 60) == starts[k] + 9 &&
                get32(e + 64) == starts[k] && get32(e + 68) == get32(bl.tables + starts[k] + 4);
    }
    const u8 *rp = bl.loader + 14 * 128, *rc0 = bl.loader + 15 * 128, *rc1 = bl.loader + 16 * 128;
    recs &= get32(rp) == 2 && !strcmp((char *)rp + 4, "etc/acpi/rsdp") && !strcmp((char *)rp + 60, "etc/acpi/tables") &&
            get32(rp + 116) == 24 && rp[120] == 8;
    recs &= get32(rc0) == 3 && get32(rc0 + 60) == 8 && get32(rc0 + 64) == 0 && get32(rc0 + 68) == 20;
    recs &= get32(rc1) == 3 && get32(rc1 + 60) == 32 && get32(rc1 + 64) == 0 && get32(rc1 + 68) == 36;
    snprintf(nm, sizeof nm, "%s-loader", what);
    check(nm, recs);
    // Applying the checksum records leaves every table and the RSDP summing to zero.
    u8 *tc = malloc(bl.tables_len), rc[36];
    memcpy(tc, bl.tables, bl.tables_len), memcpy(rc, bl.rsdp, 36);
    apply_checksums(bl.loader, bl.loader_len, tc, rc);
    int sums = 1;
    for (int k = 0; k < 5; k++)
        sums &= sum8(tc + starts[k], get32(tc + starts[k] + 4)) == 0;
    sums &= sum8(rc, 20) == 0 && sum8(rc, 36) == 0;
    snprintf(nm, sizeof nm, "%s-checksums", what);
    check(nm, sums);
    free(tc);
    if (golden) {
        check("golden-tables-len", bl.tables_len == sizeof old_tables);
        check("golden-tables", bl.tables_len == sizeof old_tables && !memcmp(bl.tables, old_tables, sizeof old_tables));
        check("golden-rsdp", bl.rsdp_len == sizeof old_rsdp && !memcmp(bl.rsdp, old_rsdp, sizeof old_rsdp));
        static u8 want_loader[17 * 128];
        memset(want_loader, 0, sizeof want_loader);
        for (unsigned k = 0; k < sizeof old_loader_nz / sizeof old_loader_nz[0]; k++)
            want_loader[old_loader_nz[k][0]] = old_loader_nz[k][1];
        check("golden-loader-len", bl.loader_len == sizeof want_loader);
        check("golden-loader", bl.loader_len == sizeof want_loader && !memcmp(bl.loader, want_loader, sizeof want_loader));
        if (bl.tables_len == sizeof old_tables && memcmp(bl.tables, old_tables, sizeof old_tables)) {
            u32 at = 0;
            while (at < bl.tables_len && bl.tables[at] == old_tables[at])
                at++;
            fprintf(stderr, "tables first differ at %u: got %02x want %02x\n", at,
                    at < bl.tables_len ? bl.tables[at] : 0, at < sizeof old_tables ? old_tables[at] : 0);
        }
    }
}

static int has_bytes(const u8 *hay, u32 hn, const void *needle, u32 nn) {
    if (nn > hn)
        return 0;
    for (u32 i = 0; i + nn <= hn; i++)
        if (!memcmp(hay + i, needle, nn))
            return 1;
    return 0;
}
static void test_battery_dsdt(void) {
    static const AcpiPci two[] = {{1, 17}, {31, 19}};
    AcpiBlobs bl = acpi_build_tables(64u << 20, two, 2, 1, 0, 1, 0);
    u32 d = tbl_at(bl.tables, bl.tables_len, "DSDT");
    u32 fadt = tbl_at(bl.tables, bl.tables_len, "FACP");
    u32 madt = tbl_at(bl.tables, bl.tables_len, "APIC");
    u32 mcfg = tbl_at(bl.tables, bl.tables_len, "MCFG");
    u32 xs = tbl_at(bl.tables, bl.tables_len, "XSDT");
    check("batt-tables-found", d != ~0u && fadt != ~0u && madt != ~0u && mcfg != ~0u && xs != ~0u);
    u32 dn = get32(bl.tables + d + 4) - 36;
    const u8 *dsdt = bl.tables + d + 36;
    int widths[5];
    check("batt-dsdt-walk", walk(dsdt, dn, widths));
    // Verify OpRegion BTRG, SystemIO (0x01), offset 0x0680 (WordConst 0x0b 0x80 0x06), len 0x20 (ByteConst 0x0a 0x20).
    static const u8 opreg[] = {0x5b, 0x80, 'B', 'T', 'R', 'G', 0x01, 0x0b, 0x80, 0x06, 0x0a, 0x20};
    check("batt-opregion", has_bytes(dsdt, dn, opreg, sizeof opreg));
    check("batt-ac-dev", has_bytes(dsdt, dn, "AC__", 4) && has_bytes(dsdt, dn, "ACPI0003", 9) && has_bytes(dsdt, dn, "_PSR", 4));
    u32 bat_hid = aml_eisa("PNP0C0A");
    u8 hid_pat[5] = {0x0c, bat_hid, bat_hid >> 8, bat_hid >> 16, bat_hid >> 24};
    check("batt-dev-hid", has_bytes(dsdt, dn, "BAT0", 4) && has_bytes(dsdt, dn, hid_pat, sizeof hid_pat));
    check("batt-methods", has_bytes(dsdt, dn, "_BIF", 4) && has_bytes(dsdt, dn, "_BIX", 4) &&
                          has_bytes(dsdt, dn, "_BST", 4) && has_bytes(dsdt, dn, "_PCL", 4));
    // Verify _BIF/_BIX compute Warning (BFCP/10) and Low (BFCP/20) dynamically with DivideOp.
    static const u8 div_bif_w[] = {0x78, 'B', 'F', 'C', 'P', 0x0a, 10, 0x00, 0x88, 'P', 'B', 'I', 'F', 0x0a, 5, 0x00};
    static const u8 div_bif_l[] = {0x78, 'B', 'F', 'C', 'P', 0x0a, 20, 0x00, 0x88, 'P', 'B', 'I', 'F', 0x0a, 6, 0x00};
    static const u8 div_bix_w[] = {0x78, 'B', 'F', 'C', 'P', 0x0a, 10, 0x00, 0x88, 'P', 'B', 'I', 'X', 0x0a, 6, 0x00};
    static const u8 div_bix_l[] = {0x78, 'B', 'F', 'C', 'P', 0x0a, 20, 0x00, 0x88, 'P', 'B', 'I', 'X', 0x0a, 7, 0x00};
    check("batt-dynamic-thresholds", has_bytes(dsdt, dn, div_bif_w, sizeof div_bif_w) &&
                                     has_bytes(dsdt, dn, div_bif_l, sizeof div_bif_l) &&
                                     has_bytes(dsdt, dn, div_bix_w, sizeof div_bix_w) &&
                                     has_bytes(dsdt, dn, div_bix_l, sizeof div_bix_l));
    // Verify checksums still apply cleanly to zero.
    u8 *tc = malloc(bl.tables_len), rc[36];
    memcpy(tc, bl.tables, bl.tables_len), memcpy(rc, bl.rsdp, 36);
    apply_checksums(bl.loader, bl.loader_len, tc, rc);
    u32 starts[5] = {d, fadt, madt, mcfg, xs};
    int sums = 1;
    for (int k = 0; k < 5; k++)
        sums &= sum8(tc + starts[k], get32(tc + starts[k] + 4)) == 0;
    sums &= sum8(rc, 20) == 0 && sum8(rc, 36) == 0;
    check("batt-checksums", sums);
    free(tc);
    // Verify MBRD reserves IO 0x680..0x69f when battery is enabled.
    static const u8 mbrd_io[] = {0x47, 1, 0x80, 0x06, 0x80, 0x06, 1, 0x20};
    check("batt-mbrd-io", has_bytes(dsdt, dn, mbrd_io, sizeof mbrd_io));
    // Verify PBIF (13), PBIX (20) and PBST (4) package element counts (3-byte PkgLength in DSDT).
    int found_pbif = 0, found_pbix = 0, found_pbst = 0;
    for (u32 i = 0; i + 9 <= dn; i++) {
        if (dsdt[i + 4] != 0x12)
            continue;
        u32 f = dsdt[i + 5] >> 6;
        if (i + 6 + f >= dn)
            continue;
        u8 cnt = dsdt[i + 6 + f];
        if (!memcmp(dsdt + i, "PBIF", 4))
            found_pbif = (cnt == 13);
        else if (!memcmp(dsdt + i, "PBIX", 4))
            found_pbix = (cnt == 20);
        else if (!memcmp(dsdt + i, "PBST", 4))
            found_pbst = (cnt == 4);
    }
    check("batt-pbif-cnt", found_pbif);
    check("batt-pbix-cnt", found_pbix);
    check("batt-pbst-cnt", found_pbst);
    // Verify the Field block sums to exactly 256 bits (32 bytes = BATTERY_IO_SIZE).
    u32 field_bits = 0;
    int found_field = 0;
    for (u32 i = 0; i + 10 <= dn; i++) {
        if (dsdt[i] == 0x5b && dsdt[i + 1] == 0x81) {
            const u8 *saved_wp = wp, *saved_we = we;
            int saved_bad = wbad;
            wp = dsdt + i + 2, we = dsdt + dn, wbad = 0;
            const u8 *end = wpkglen();
            if (!wbad && wp + 5 <= end && !memcmp(wp, "BTRG", 4) && wp[4] == 0x03) {
                found_field = 1;
                wp += 5;
                while (wp < end) {
                    if (*wp == 0x00) wp++;
                    else wp += 4;
                    if (wp >= end) { found_field = 0; break; }
                    u32 b = *wp++;
                    if (b >> 6) { found_field = 0; break; }
                    field_bits += b & 63;
                }
            }
            wp = saved_wp, we = saved_we, wbad = saved_bad;
            break;
        }
    }
    check("batt-field-256bits", found_field && field_bits == BATTERY_IO_SIZE * 8);
    // Off switch produces no battery objects.
    AcpiBlobs off = acpi_build_tables(64u << 20, two, 2, 1, 0, 0, 0);
    u32 od = tbl_at(off.tables, off.tables_len, "DSDT");
    u32 odn = get32(off.tables + od + 4) - 36;
    const u8 *odsdt = off.tables + od + 36;
    check("batt-off-absent", !has_bytes(odsdt, odn, "BTRG", 4) && !has_bytes(odsdt, odn, "BAT0", 4) &&
                             !has_bytes(odsdt, odn, "AC__", 4) && !has_bytes(odsdt, odn, mbrd_io, sizeof mbrd_io));
    // For Windows XP alone, the first _BIF takes 4.1 s: If (BWAI) {Store (Zero, BWAI) Sleep (4100)}. Lengths take three bytes.
    static const u8 nap[] = {'_', 'B', 'I', 'F', 0x08, 0xa0, 0x82, 0x01, 0x00, 'B', 'W', 'A', 'I', 0x70, 0x00, 'B', 'W', 'A', 'I', 0x5b, 0x22, 0x0b, 0x04, 0x10};
    check("batt-no-sleep", !has_bytes(dsdt, dn, "BWAI", 4));
    acpi_rsdt = 1;
    AcpiBlobs xp = acpi_build_tables(64u << 20, two, 2, 1, 0, 1, 0);
    acpi_rsdt = 0;
    u32 xd = tbl_at(xp.tables, xp.tables_len, "DSDT");
    u32 xdn = get32(xp.tables + xd + 4) - 36;
    check("batt-xp-walk", walk(xp.tables + xd + 36, xdn, widths));
    check("batt-xp-sleep", has_bytes(xp.tables + xd + 36, xdn, nap, sizeof nap));
}

static void test_serial_monitor_dsdt(void) {
    AcpiBlobs off = acpi_build_tables(64u << 20, 0, 0, 1, 0, 0, 0);
    u32 d = tbl_at(off.tables, off.tables_len, "DSDT");
    const u8 *body = off.tables + d + 36;
    u32 len = get32(off.tables + d + 4) - 36;
    check("com3-hidden-by-default", !has_bytes(body, len, "COM3", 4));
    AcpiBlobs on = acpi_build_tables(64u << 20, 0, 0, 1, 0, 0, 1);
    d = tbl_at(on.tables, on.tables_len, "DSDT");
    body = on.tables + d + 36;
    len = get32(on.tables + d + 4) - 36;
    check("serial-monitor-ports", has_bytes(body, len, "COM1", 4) && has_bytes(body, len, "COM2", 4) && has_bytes(body, len, "COM3", 4));
}

int main(void) {
    test_units();
    test_packages();
    static const AcpiPci two[] = {{1, 17}, {31, 19}};
    static const AcpiPci all[] = {{1, 17}, {2, 20}, {31, 19}, {27, 21}, {3, 22}};
    static const AcpiPci audio[] = {{1, 17}, {31, 19}, {27, 20}};
    test_tables("cfg-basic", 64u << 20, two, 2, 1, 1); // the configuration check_dev boots
    test_tables("cfg-ecam", 0x80000000u, two, 2, 1, 0);
    test_tables("cfg-big", 0xc0000000u, all, 5, 4, 0);
    test_tables("cfg-audio", 0x40000000u, audio, 3, 2, 0);
    test_tables("cfg-none", 0, 0, 0, MAXCPU, 0);
    test_battery_dsdt();
    test_serial_monitor_dsdt();
    if (fails) {
        fprintf(stderr, "AML FAIL %d/%d checks failed\n", fails, checks);
        return 1;
    }
    printf("AML OK %d checks\n", checks);
    return 0;
}
