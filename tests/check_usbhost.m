// SPDX-License-Identifier: GPL-3.0-only
// Exercise the real worker and completion queue without opening any services.
#import "../src/usbhost.m"
#include <assert.h>

static int kicks, aborts, destroyed;
void pc_kick(void) { kicks++; }
static IOUSBHostCompletionHandler saved;
static NSMutableData *buffer;
@interface Fixture : NSObject
@end
@implementation Fixture
- (BOOL)enqueueIORequestWithData:(NSMutableData *)data completionTimeout:(NSTimeInterval)t
                          error:(NSError **)error completionHandler:(IOUSBHostCompletionHandler)cb {
    assert(t == 0);
    saved = cb;
    buffer = data;
    return YES;
}
- (BOOL)enqueueDeviceRequest:(IOUSBDeviceRequest)req data:(NSMutableData *)data
          completionTimeout:(NSTimeInterval)t error:(NSError **)error completionHandler:(IOUSBHostCompletionHandler)cb {
    assert(req.bRequest == 6 && req.wLength == 8 && t == 5);
    memcpy(data.mutableBytes, "abcd", 4);
    cb(kIOReturnUnderrun, 4);
    return YES;
}
- (BOOL)abortWithOption:(IOUSBHostAbortOption)option error:(NSError **)error {
    aborts++;
    return YES;
}
- (BOOL)configureWithValue:(NSUInteger)value matchInterfaces:(BOOL)match error:(NSError **)error {
    if (value) {
        if (error) *error = [NSError errorWithDomain:@"Synthetic USB" code:1 userInfo:nil];
        return NO;
    }
    return YES;
}
- (void)destroy { destroyed++; }
@end
@interface Interface : Fixture
@property unsigned address;
@end
@implementation Interface
- (IOUSBHostPipe *)copyPipeWithAddress:(NSUInteger)a error:(NSError **)error {
    return a == self.address ? (id)[Fixture new] : nil;
}
- (BOOL)selectAlternateSetting:(NSUInteger)value error:(NSError **)error { return YES; }
@end

static void drain(void) { dispatch_sync(worker, ^{}); }
static UsbRequest *job(int address) {
    UsbRequest *r = calloc(1, sizeof *r + 8);
    r->length = 8;
    r->connection = usb_connection();
    r->address = address;
    r->interrupt = !!address;
    r->in = 1;
    if (!address) memcpy(r->setup, (uint8_t[]){128, 6, 0, 1, 0, 0, 8, 0}, 8);
    usb_submit(r);
    drain();
    return r;
}
int main(void) {
    @autoreleasepool {
        unsigned v;
        assert(hex("0x1234", &v, 4) && v == 0x1234 && hex("abCD0000", &v, 8) && v == 0xabcd0000);
        assert(!hex("-1", &v, 8) && !hex("", &v, 4) && !hex("10000", &v, 4));
        UsbDevice selected = {.location = 0x12345678, .vid = 0x1234, .pid = 0x5678, .registry_id = 100};
        UsbDevice replacement = selected;
        replacement.registry_id = 101;
        assert(usb_same_device(&selected, &selected));
        assert(!usb_same_device(&selected, &replacement)); // same port and VID/PID, new registry object
        setenv("XHCI", "0", 1);
        assert(usb_change((UsbDevice){0}, selected) == USB_SELECT_DISABLED);
        setenv("XHCI", "1", 1);
        UsbDevice unverified = selected;
        unverified.registry_id = 0;
        assert(usb_change((UsbDevice){0}, unverified) == USB_SELECT_STALE);
        usb_control("detach 00000000"); // initializes the worker without enumerating
        dispatch_sync(worker, ^{
            device = (id)[Fixture new];
            pipes[0x81] = (id)[Fixture new];
            connection = 0x101;
            location = 0x12345678;
            set_attached(selected);
        });
        assert(usb_change((UsbDevice){0}, replacement) == USB_SELECT_STALE);
        assert(usb_change(replacement, (UsbDevice){0}) == USB_SELECT_STALE);
        assert(usb_change(selected, selected) == USB_SELECT_OK);
        assert(usb_change(selected, unverified) == USB_SELECT_STALE);
        assert(usb_connection() && !destroyed);
        UsbRequest *configuration = calloc(1, sizeof *configuration);
        configuration->connection = usb_connection();
        memcpy(configuration->setup, (uint8_t[]){0, 9, 1, 0, 0, 0, 0, 0}, 8);
        usb_submit(configuration); drain();
        assert(usb_take() == configuration && configuration->code == 6 && get_attached().config_failed);
        configuration->setup[2] = 0;
        usb_submit(configuration); drain();
        assert(usb_take() == configuration && configuration->code == 1 && get_attached().config_failed);
        free(configuration);
        dispatch_sync(worker, ^{ pipes[0x81] = (id)[Fixture new]; });
        UsbRequest *r = job(0);
        drain();
        assert(usb_take() == r && r->code == 1 && r->actual == 4 && !memcmp(r->data, "abcd", 4));
        free(r);
        r = job(0x81);
        assert(!usb_take());
        IOUSBHostCompletionHandler late = saved;
        usb_cancel(r);
        drain();
        assert(usb_take() == r && r->code == 4 && aborts == 1);
        free(r);
        r = job(0x81);
        late(kIOReturnSuccess, 8);
        drain();
        assert(!usb_take());
        memcpy(buffer.mutableBytes, "ok", 2);
        saved(kIOReturnSuccess, 2);
        drain();
        assert(usb_take() == r && r->code == 1 && r->actual == 2 && !memcmp(r->data, "ok", 2));
        free(r);
        r = job(0x81);
        saved(kUSBHostReturnPipeStalled, 0);
        drain();
        assert(usb_take() == r && r->code == 6);
        free(r);
        // Another interface changes its alternate setting: this one's read goes on.
        dispatch_sync(worker, ^{
            Interface *one = [Interface new], *two = [Interface new];
            one.address = 0x81, two.address = 0x82;
            interfaces = [@{@0: one, @1: two} mutableCopy];
            pipes[0x81] = nil;
        });
        r = job(0x81);
        UsbRequest *set = calloc(1, sizeof *set);
        set->connection = usb_connection();
        memcpy(set->setup, (uint8_t[]){1, 11, 1, 0, 1, 0, 0, 0}, 8);
        usb_submit(set);
        drain();
        assert(usb_take() == set && set->code == 1 && !usb_take() && aborts == 1);
        free(set);
        // Its own interface does end it.
        set = calloc(1, sizeof *set);
        set->connection = usb_connection();
        memcpy(set->setup, (uint8_t[]){1, 11, 1, 0, 0, 0, 0, 0}, 8);
        usb_submit(set);
        drain();
        assert(usb_take() == r && r->code == 4 && aborts == 2);
        assert(usb_take() == set && set->code == 1);
        free(set), free(r);
        dispatch_sync(worker, ^{ interfaces = nil, pipes[0x81] = (id)[Fixture new]; });
        r = job(0x81);
        usb_control("detach 12345679");
        assert(usb_connection() && !destroyed);
        assert(usb_change(selected, (UsbDevice){0}) == USB_SELECT_OK);
        assert(usb_change(selected, (UsbDevice){0}) == USB_SELECT_STALE);
        assert(usb_change((UsbDevice){0}, (UsbDevice){0}) == USB_SELECT_OK);
        assert(!usb_connection() && destroyed == 1 && aborts == 3);
        assert(usb_take() == r && r->code == 4);
        free(r);
        saved(kIOReturnAborted, 0);
        drain();
        assert(!usb_take() && kicks == 11);
    }
    puts("USB host worker OK");
}
