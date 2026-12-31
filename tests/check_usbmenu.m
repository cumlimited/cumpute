// SPDX-License-Identifier: GPL-3.0-only
#import <Cocoa/Cocoa.h>
#include <assert.h>
#import "../src/usbmenu.h"

int main(void) {
    @autoreleasepool {
        NSMenu *menu = [[NSMenu alloc] initWithTitle:@"USB Devices"];
        UsbDevice devices[] = {
            {.location=0x100, .vid=0x1234, .pid=0x5678, .name="Sample Charger", .registry_id=1},
            {.location=0x200, .vid=0x1234, .pid=0x5678, .name="Sample Charger", .registry_id=2},
        };
        usb_menu_fill(menu, nil, @selector(description), devices, 2, NO);
        assert(!menu.autoenablesItems);
        assert([menu.itemArray[0].title isEqual:@"No device"] && menu.itemArray[0].state == NSControlStateValueOn);
        NSMenuItem *one = menu.itemArray[1], *two = menu.itemArray[2];
        assert(one.enabled && two.enabled && one.state == NSControlStateValueOff);
        assert([one.title containsString:@"Sample Charger"] && [one.title containsString:@"1234:5678"]);
        assert(![one.title isEqual:two.title]); // identical names disambiguated by location
        UsbDevice distinct[] = {devices[0], devices[1]};
        snprintf(distinct[1].name, sizeof distinct[1].name, "Sample Iron");
        usb_menu_fill(menu, nil, @selector(description), distinct, 2, NO);
        assert([menu.itemArray[2].title isEqual:@"Sample Iron (1234:5678)"]);
        usb_menu_fill(menu, nil, @selector(description), devices, 2, NO);
        two = menu.itemArray[2];
        UsbMenuChoice choice;
        [(NSData *)two.representedObject getBytes:&choice length:sizeof choice];
        assert(!choice.previous.registry_id && choice.next.registry_id == 2 && choice.next.location == 0x200);
        devices[1].attached = 1;
        usb_menu_fill(menu, nil, @selector(description), devices, 2, NO);
        assert(menu.itemArray[0].state == NSControlStateValueOff);
        assert(menu.itemArray[1].enabled && menu.itemArray[1].state == NSControlStateValueOff);
        assert(menu.itemArray[2].enabled && menu.itemArray[2].state == NSControlStateValueOn);
        [(NSData *)menu.itemArray[0].representedObject getBytes:&choice length:sizeof choice];
        assert(choice.previous.registry_id == 2 && !choice.next.registry_id);
        [(NSData *)menu.itemArray[1].representedObject getBytes:&choice length:sizeof choice];
        assert(choice.previous.registry_id == 2 && choice.next.registry_id == 1);
        usb_menu_fill(menu, nil, @selector(description), devices, 2, YES);
        for (NSMenuItem *item in menu.itemArray) assert(!item.enabled);
        usb_menu_fill(menu, nil, @selector(description), devices, -1, NO);
        assert([menu.itemArray[0].title containsString:@"off"] && !menu.itemArray[0].enabled);
        usb_menu_fill(menu, nil, @selector(description), devices, 0, NO);
        assert([menu.itemArray[0].title isEqual:@"No device"] && menu.itemArray[0].state == NSControlStateValueOn);
        assert([menu.itemArray[1].title containsString:@"No eligible"] && !menu.itemArray[1].enabled);
        assert(usb_selection_error(USB_SELECT_STALE).length && usb_selection_error(USB_SELECT_OPEN_FAILED).length);
        assert(usb_selection_error(USB_SELECT_OK) == nil);
        UsbDevice truncated = {0};
        memset(truncated.name, 'a', 62);
        truncated.name[62] = (char)0xc3; // incomplete two-byte UTF-8 character at the byte limit
        assert(usb_device_name(truncated).length == 62);
        assert([usb_selection_error(USB_SELECT_OPEN_FAILED) containsString:@"authorization"]);
        UsbDevice warnings[] = {
            {.location=0x100, .vid=0x303a, .pid=0x1001, .name="USB serial", .registry_id=1, .support=USB_SUPPORT_DRIVER_PRESENT},
            {.location=0x200, .vid=0x1234, .pid=0x0001, .name="USB Hub", .registry_id=2, .support=USB_SUPPORT_UNSUPPORTED},
        };
        usb_menu_fill(menu, nil, @selector(description), warnings, 2, NO);
        assert(menu.itemArray[1].enabled && [menu.itemArray[1].title containsString:@"macOS driver"]);
        assert(!menu.itemArray[2].enabled && [menu.itemArray[2].title containsString:@"Not supported"]);
        warnings[0].attached = 1;
        usb_menu_fill(menu, nil, @selector(description), warnings, 2, NO);
        assert(menu.itemArray[1].state == NSControlStateValueOn && [menu.itemArray[1].title containsString:@"macOS driver"]);
        warnings[0].config_failed = 1;
        usb_menu_fill(menu, nil, @selector(description), warnings, 2, NO);
        assert(menu.itemArray[1].state == NSControlStateValueOn && [menu.itemArray[1].title containsString:@"USB setup failed"]);
        assert(menu.itemArray[0].enabled);
    }
    puts("USB selector menu OK");
}
