// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static inline int usb_xhci_enabled(void) {
    const char *x = getenv("XHCI");
    const char *t = getenv("SF_TABLET");
    if (x && !strcmp(x, "0")) return 0;
    if (x && !strcmp(x, "1")) return 1;
    return t && !strcmp(t, "1");
}

static inline int usb_tablet_enabled(void) {
    const char *v = getenv("SF_TABLET");
    return usb_xhci_enabled() && !(v && !strcmp(v, "0"));
}

static inline int usb_uhci_enabled(void) { // the old controllers instead, for Windows Vista and 7 (uhci.h)
    const char *v = getenv("UHCI");
    return !usb_xhci_enabled() && v && !strcmp(v, "1");
}

static inline int usb_pads_enabled(void) { // the Mac's game controllers, on ports of their own
    const char *v = getenv("SF_PADS");
    return (usb_xhci_enabled() || usb_uhci_enabled()) && !(v && !strcmp(v, "0"));
}

// Ownership passes to usb_submit and back through usb_take, even after cancellation.
// Host callbacks never see guest pointers. One outstanding request per endpoint.
typedef struct UsbRequest {
    struct UsbRequest *next;
    uint64_t connection;
    unsigned char setup[8], address, in, interrupt;
    unsigned length, actual;
    int code; // xHCI completion code
    unsigned char data[];
} UsbRequest;
uint64_t usb_connection(void); // generation and xHCI speed ID in low byte, zero if absent
void usb_submit(UsbRequest *);
void usb_cancel(UsbRequest *);
UsbRequest *usb_take(void);
typedef enum { USB_SUPPORT_CANDIDATE, USB_SUPPORT_DRIVER_PRESENT, USB_SUPPORT_UNSUPPORTED } UsbSupport;
typedef struct UsbDevice { // one host device, as usb list prints it
    unsigned location, vid, pid;
    char name[64];
    int attached;
    uint64_t registry_id; // identity of this enumeration, never a remembered port
    UsbSupport support; // advisory: a matched driver does not prove exclusive ownership
    int config_failed; // last guest SET_CONFIGURATION failed, only for current selection
} UsbDevice;
typedef enum { USB_SELECT_OK, USB_SELECT_DISABLED, USB_SELECT_STALE,
               USB_SELECT_UNAVAILABLE, USB_SELECT_OPEN_FAILED } UsbSelectResult;
UsbSelectResult usb_change(UsbDevice previous, UsbDevice next); // zero identities mean No device; worker-serialized
int usb_devices(UsbDevice *devices, int max); // devices filled, -1 when XHCI is off
void usb_control(const char *args);
