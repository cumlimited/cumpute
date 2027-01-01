// SPDX-License-Identifier: GPL-3.0-only
// Shared by the real guest window and its synthetic menu test; no hardware I/O.
#pragma once
#import <Cocoa/Cocoa.h>
#include "usb.h"

typedef struct { UsbDevice previous, next; } UsbMenuChoice;
static NSString *usb_device_name(UsbDevice d) {
    NSString *name = nil;
    // The byte-limited registry snapshot may end midway through a UTF-8 character.
    for (size_t length = strnlen(d.name, sizeof d.name); length && !name; length--)
        name = [[NSString alloc] initWithBytes:d.name length:length encoding:NSUTF8StringEncoding];
    name = [[name componentsSeparatedByCharactersInSet:NSCharacterSet.controlCharacterSet] componentsJoinedByString:@" "];
    return name.length ? name : @"USB device";
}
static NSString *usb_device_short_title(UsbDevice d) {
    return [NSString stringWithFormat:@"%@ (%04x:%04x)", usb_device_name(d), d.vid, d.pid];
}
static NSString *usb_device_title(UsbDevice d) {
    return [NSString stringWithFormat:@"%@  (%04x:%04x · Port %08x)", usb_device_name(d), d.vid, d.pid, d.location];
}
static void usb_menu_note(NSMenu *menu, NSString *text) {
    [menu addItemWithTitle:text action:nil keyEquivalent:@""].enabled = NO;
}
static void usb_menu_choice(NSMenu *menu, id target, SEL action, UsbDevice previous, UsbDevice next, NSString *title) {
    UsbMenuChoice choice = {previous, next};
    NSMenuItem *item = [menu addItemWithTitle:title action:action keyEquivalent:@""];
    item.target = target;
    item.representedObject = [NSData dataWithBytes:&choice length:sizeof choice];
    item.state = previous.registry_id == next.registry_id ? NSControlStateValueOn : NSControlStateValueOff;
    item.toolTip = next.registry_id ? usb_device_title(next) : @"Release the connected USB device back to macOS.";
    item.enabled = next.support != USB_SUPPORT_UNSUPPORTED;
    if (next.config_failed) {
        item.title = [title stringByAppendingString:@" — USB setup failed"];
        item.toolTip = @"The guest could not configure this USB device. Check the log; select No device to release it.";
    } else if (next.support == USB_SUPPORT_UNSUPPORTED) {
        item.title = [title stringByAppendingString:@" — Not supported"];
        item.toolTip = @"Essplode cannot attach this USB hub or device of unknown link speed.";
    } else if (next.support == USB_SUPPORT_DRIVER_PRESENT) {
        item.title = [title stringByAppendingString:@" — macOS driver"];
        item.toolTip = @"A macOS driver is matched to an interface; USB passthrough may be unavailable.";
    }
}
static void usb_menu_fill(NSMenu *menu, id target, SEL action, const UsbDevice *devices, int n, BOOL busy) {
    [menu removeAllItems];
    menu.autoenablesItems = NO;
    if (busy) { usb_menu_note(menu, @"USB connection is changing…"); return; }
    if (n < 0) {
        usb_menu_note(menu, @"USB passthrough is off");
        usb_menu_note(menu, @"Enable USB and game controllers in VM Sharing settings.");
        return;
    }
    UsbDevice previous = {0};
    for (int i = 0; i < n; i++) if (devices[i].attached) { previous = devices[i]; break; }
    usb_menu_choice(menu, target, action, previous, (UsbDevice){0}, @"No device");
    for (int i = 0; i < n; i++) {
        NSString *title = usb_device_short_title(devices[i]);
        BOOL duplicate = NO;
        for (int j = 0; j < n && !duplicate; j++) if (j != i && [title isEqual:usb_device_short_title(devices[j])]) duplicate = YES;
        usb_menu_choice(menu, target, action, previous, devices[i], duplicate ? usb_device_title(devices[i]) : title);
    }
    if (!n) usb_menu_note(menu, @"No eligible USB devices found");
}
static NSString *usb_selection_error(UsbSelectResult result) {
    switch (result) {
        case USB_SELECT_OK: return nil;
        case USB_SELECT_DISABLED: return @"USB passthrough is disabled. Enable it in the VM’s Sharing settings before startup.";
        case USB_SELECT_STALE: return @"The device list has changed. Open USB Devices again and select the intended device.";
        case USB_SELECT_UNAVAILABLE: return @"This device cannot be passed through.";
        case USB_SELECT_OPEN_FAILED: return @"A macOS driver, another process, device removal or capture authorization may have prevented opening it. If a host application is using the device, close it and try again. No new device was connected; check the current selection.";
    }
    return @"The USB operation could not be completed.";
}
