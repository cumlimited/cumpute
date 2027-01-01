// SPDX-License-Identifier: GPL-3.0-only
// One explicitly selected physical device. Only the serial worker touches
// IOUSBHost objects. Framework callbacks come from independent queues.
#import <Foundation/Foundation.h>
#import <IOUSBHost/IOUSBHost.h>
#import <IOKit/IOMessage.h>
#import <IOKit/usb/IOUSBHostFamilyDefinitions.h>
#include <pthread.h>
#include <stdatomic.h>
#include "usb.h"
extern void pc_kick(void);

static dispatch_queue_t worker;
static IOUSBHostDevice *device;
static NSMutableDictionary<NSNumber *, IOUSBHostInterface *> *interfaces;
static IOUSBHostPipe *pipes[256];
static int pipe_interface[256]; // whose pipe it is, as another interface's alternate setting leaves it alone
static unsigned location;
static pthread_mutex_t attached_lock = PTHREAD_MUTEX_INITIALIZER;
static UsbDevice attached_snapshot; // current device identity and name for the Devices menu
static void set_attached(UsbDevice d) {
    pthread_mutex_lock(&attached_lock);
    attached_snapshot = d;
    pthread_mutex_unlock(&attached_lock);
}
static UsbDevice get_attached(void) {
    pthread_mutex_lock(&attached_lock);
    UsbDevice d = attached_snapshot;
    pthread_mutex_unlock(&attached_lock);
    return d;
}
static _Atomic uint64_t connection;
static uint64_t generation, serial[256];
static UsbRequest *active[256];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static UsbRequest *head, **tail = &head;

uint64_t usb_connection(void) { return atomic_load(&connection); }
UsbRequest *usb_take(void) {
    pthread_mutex_lock(&lock);
    UsbRequest *r = head;
    if (r && !(head = r->next)) tail = &head;
    pthread_mutex_unlock(&lock);
    return r;
}
static void complete(UsbRequest *r, int code, unsigned n) {
    r->actual = n;
    r->code = code;
    pthread_mutex_lock(&lock);
    *tail = r;
    tail = &r->next;
    pthread_mutex_unlock(&lock);
    pc_kick();
}
static void abort_io(unsigned a) {
    UsbRequest *r = active[a];
    if (!r) return;
    active[a] = NULL;
    serial[a]++;
    if (a)
        [pipes[a] abortWithOption:IOUSBHostAbortOptionAsynchronous error:NULL];
    else
        [device abortDeviceRequestsWithOption:IOUSBHostAbortOptionAsynchronous error:NULL];
    complete(r, 4, 0);
}
void usb_cancel(UsbRequest *r) {
    unsigned a = r->address;
    // A completion may already be queued. Never dereference r in this block.
    dispatch_async(worker, ^{ if (active[a] == r) abort_io(a); });
}
static void close_pipes(int interface) { // -1: those of every interface
    for (unsigned a = 1; a < 256; a++) {
        if (interface >= 0 && (!pipes[a] || pipe_interface[a] != interface)) continue;
        abort_io(a);
        pipes[a] = nil;
    }
}
static void close_interfaces(void) {
    close_pipes(-1);
    for (IOUSBHostInterface *i in interfaces.allValues) [i destroy];
    interfaces = nil;
}
static void detach(void) {
    if (!device) return;
    connection = 0;
    abort_io(0);
    close_interfaces();
    [device destroy];
    device = nil;
    fprintf(stderr, "usb: detached %08x\n", location);
    location = 0;
    set_attached((UsbDevice){0});
    pc_kick();
}
static void shutdown_usb(void) {
    dispatch_sync(worker, ^{ detach(); });
}
static id property(io_service_t service, CFStringRef key) {
    return CFBridgingRelease(IORegistryEntryCreateCFProperty(service, key, NULL, 0));
}
static BOOL configure(unsigned value, NSError **error) {
    close_interfaces();
    if (![device configureWithValue:value matchInterfaces:NO error:error]) return NO;
    if (!value) return YES;
    interfaces = [NSMutableDictionary dictionary];
    const IOUSBConfigurationDescriptor *cfg = [device configurationDescriptorWithConfigurationValue:value error:error];
    if (!cfg) return NO;
    // Interface services may appear shortly after configure returns.
    for (int attempt = 0; attempt < 50; attempt++) {
        io_iterator_t iter;
        if (IORegistryEntryGetChildIterator(device.ioService, kIOServicePlane, &iter)) break;
        io_service_t child;
        while ((child = IOIteratorNext(iter))) {
            if (IOObjectConformsTo(child, "IOUSBHostInterface")) {
                NSNumber *num = property(child, CFSTR("bInterfaceNumber"));
                if (num && !interfaces[num]) {
                    IOUSBHostInterface *i = [[IOUSBHostInterface alloc] initWithIOService:child
                        options:0 queue:nil error:error interestHandler:nil];
                    if (i) interfaces[num] = i;
                }
            }
            IOObjectRelease(child);
        }
        IOObjectRelease(iter);
        if (interfaces.count == cfg->bNumInterfaces) return YES;
        usleep(10000);
    }
    close_interfaces();
    return NO;
}
static IOUSBHostPipe *pipe_for(unsigned a) {
    if (!pipes[a])
        for (NSNumber *n in interfaces)
            if ((pipes[a] = [interfaces[n] copyPipeWithAddress:a error:NULL])) {
                pipe_interface[a] = n.intValue;
                break;
            }
    return pipes[a];
}
static void submit(UsbRequest *r) {
    unsigned a = r->address;
    if (!device || r->connection != usb_connection() || active[a])
        return complete(r, 4, 0);
    NSError *error = nil;
    IOUSBDeviceRequest req;
    memcpy(&req, r->setup, sizeof req);
    if (!a && !req.wLength && !(req.bmRequestType & 0x60)) {
        BOOL ok = YES;
        // The physical address belongs to macOS. Configuration and alternate
        // setting changes also have to update the kernel's pipe objects.
        if (req.bmRequestType == 0 && req.bRequest == 5)
            return complete(r, 1, 0);
        if (req.bmRequestType == 0 && req.bRequest == 9) {
            ok = configure(req.wValue, &error);
            // Deconfiguration alone does not establish that a failed interface now works.
            if (!ok || req.wValue) {
                UsbDevice selected = get_attached();
                selected.config_failed = !ok;
                set_attached(selected);
            }
        }
        else if (req.bmRequestType == 1 && req.bRequest == 11) {
            close_pipes(req.wIndex);
            ok = [interfaces[@(req.wIndex)] selectAlternateSetting:req.wValue error:&error];
        } else if (req.bmRequestType == 2 && req.bRequest == 1 && !req.wValue)
            ok = (req.wIndex & 255) ? [pipe_for(req.wIndex & 255) clearStallWithError:&error] : YES; // endpoint 0 has no pipe
        else goto forward;
        if (!ok) fprintf(stderr, "usb: request %u failed: %s\n", req.bRequest,
                         error ? error.localizedDescription.UTF8String : "interface or pipe unavailable");
        return complete(r, ok ? 1 : 6, 0);
    }
forward:;
    IOUSBHostPipe *pipe = a ? pipe_for(a) : nil;
    if (a && !pipe) return complete(r, 6, 0);
    NSMutableData *data = r->length ? [NSMutableData dataWithLength:r->length] : nil;
    if (r->length && !r->in) memcpy(data.mutableBytes, r->data, r->length);
    uint64_t token = ++serial[a];
    active[a] = r;
    IOUSBHostCompletionHandler callback = ^(IOReturn status, NSUInteger n) {
        dispatch_async(worker, ^{
            // Abort/destroy can race a late callback. The buffer is retained
            // by the block, the request may already have been reclaimed.
            if (serial[a] != token || !active[a]) return;
            UsbRequest *job = active[a];
            active[a] = NULL;
            int code = status == kUSBHostReturnPipeStalled ? 6 :
                       status && status != kIOReturnUnderrun ? 4 : 1;
            if (n > job->length || n > data.length) return complete(job, 3, 0);
            if (job->in && n) memcpy(job->data, data.bytes, n);
            complete(job, code, (unsigned)n);
        });
    };
    BOOL queued = a ? [pipe enqueueIORequestWithData:data completionTimeout:r->interrupt ? 0 : 30
                             error:&error completionHandler:callback]
                    : [device enqueueDeviceRequest:req data:data completionTimeout:5
                               error:&error completionHandler:callback];
    if (!queued) {
        active[a] = NULL;
        complete(r, (IOReturn)error.code == kUSBHostReturnPipeStalled ? 6 : 4, 0);
    }
}
void usb_submit(UsbRequest *r) {
    dispatch_async(worker, ^{ @autoreleasepool { submit(r); } });
}

static unsigned speed(io_service_t service) {
    uint64_t rate = [property(service, CFSTR("UsbLinkSpeed")) unsignedLongLongValue];
    if (rate == 1500000) return 2;
    if (rate == 12000000) return 1;
    if (rate == 480000000) return 3;
    if (rate >= 5000000000ull) return 4;
    NSNumber *n = property(service, CFSTR("USBSpeed"));
    if (!n) return 0;
    return n.intValue == 0 ? 2 : n.intValue == 1 ? 1 : n.intValue == 2 ? 3 : 4;
}
static BOOL internal_device(io_service_t s) {
    id fixed = property(s, CFSTR("non-removable"));
    return property(s, CFSTR("built-in")) != nil ||
           (fixed && ![[fixed description].lowercaseString isEqual:@"no"] && ![fixed isEqual:@NO]);
}
static BOOL blocked(io_service_t s) {
    return internal_device(s) || [property(s, CFSTR("bDeviceClass")) intValue] == 9;
}
// Read-only hint: a service matched below an interface may be a host driver.
// This is not a claim that the interface is exclusively open or that capture is available.
static BOOL driver_present(io_service_t service) {
    io_iterator_t iter;
    if (IORegistryEntryGetChildIterator(service, kIOServicePlane, &iter)) return NO;
    BOOL present = NO;
    io_service_t interface;
    while (!present && (interface = IOIteratorNext(iter))) {
        if (IOObjectConformsTo(interface, "IOUSBHostInterface")) {
            io_iterator_t clients;
            if (!IORegistryEntryGetChildIterator(interface, kIOServicePlane, &clients)) {
                io_service_t client;
                while (!present && (client = IOIteratorNext(clients))) {
                    present = !IOObjectConformsTo(client, "IOUserClient");
                    IOObjectRelease(client);
                }
                IOObjectRelease(clients);
            }
        }
        IOObjectRelease(interface);
    }
    IOObjectRelease(iter);
    return present;
}
static uint64_t registry_id(io_service_t service) {
    uint64_t entry = 0;
    return IORegistryEntryGetRegistryEntryID(service, &entry) == KERN_SUCCESS ? entry : 0;
}
static UsbDevice identify(io_service_t service) {
    UsbDevice d = {.location = [property(service, CFSTR("locationID")) unsignedIntValue],
                   .vid = [property(service, CFSTR("idVendor")) unsignedIntValue],
                   .pid = [property(service, CFSTR("idProduct")) unsignedIntValue],
                   .registry_id = registry_id(service)};
    snprintf(d.name, sizeof d.name, "%s", [property(service, CFSTR("USB Product Name")) description].UTF8String ?: "");
    return d;
}
static BOOL usb_same_device(const UsbDevice *a, const UsbDevice *b) {
    return a->registry_id && a->registry_id == b->registry_id && a->location == b->location &&
           a->vid == b->vid && a->pid == b->pid;
}
static UsbSelectResult open_device(io_service_t service, unsigned loc) {
    unsigned link = speed(service);
    UsbDevice attached = identify(service);
    if (!loc || !attached.registry_id || !link || blocked(service)) {
        fprintf(stderr, "usb: refusing internal device, hub or unknown speed/location\n");
        return USB_SELECT_UNAVAILABLE;
    }
    unsigned options = 0;
    if (getenv("USB_CAPTURE") && !strcmp(getenv("USB_CAPTURE"), "1")) {
        IOReturn result = IOServiceAuthorize(service, kIOServiceInteractionAllowed);
        if (result) {
            fprintf(stderr, "usb: capture authorization failed (%#x)\n", result);
            return USB_SELECT_OPEN_FAILED;
        }
        options = IOUSBHostObjectInitOptionsDeviceCapture;
    }
    NSError *error = nil;
    device = [[IOUSBHostDevice alloc] initWithIOService:service options:options queue:nil error:&error
        interestHandler:^(IOUSBHostObject *obj, uint32_t msg, void *arg) {
            if (msg == kIOMessageServiceIsTerminated)
                dispatch_async(worker, ^{ if (obj == device) detach(); });
        }];
    if (!device) {
        fprintf(stderr, "usb: open %08x failed: %s (%#x)\n", loc, error.localizedDescription.UTF8String, (unsigned)error.code);
        return USB_SELECT_OPEN_FAILED;
    }
    location = loc;
    attached.location = loc;
    attached.attached = 1;
    attached.support = driver_present(service) ? USB_SUPPORT_DRIVER_PRESENT : USB_SUPPORT_CANDIDATE;
    set_attached(attached);
    connection = (++generation << 8) | link;
    fprintf(stderr, "usb: attached id=%08x speed=%u\n", loc, link);
    pc_kick();
    return USB_SELECT_OK;
}
static void scan(BOOL list, BOOL pair, unsigned x, unsigned y) {
    io_iterator_t iter;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostDevice"), &iter)) {
        fprintf(stderr, "usb: enumeration failed\n");
        return;
    }
    io_service_t found = 0, s;
    unsigned count = 0, loc = 0;
    while ((s = IOIteratorNext(iter))) {
        unsigned l = [property(s, CFSTR("locationID")) unsignedIntValue];
        unsigned v = [property(s, CFSTR("idVendor")) unsignedIntValue];
        unsigned p = [property(s, CFSTR("idProduct")) unsignedIntValue];
        if (list) {
            count++;
            fprintf(stderr, "usb: %08x %04x:%04x %s%s\n", l, v, p,
                    [property(s, CFSTR("USB Product Name")) description].UTF8String ?: "",
                    device && location == l ? " [attached]" : blocked(s) ? " [internal/hub]" : "");
        } else if (pair ? v == x && p == y : l == x) {
            if (!count++) IOObjectRetain(s), found = s, loc = l;
        }
        IOObjectRelease(s);
    }
    IOObjectRelease(iter);
    if (list && !count) fprintf(stderr, "usb: no devices found\n");
    if (!list) {
        if (count == 1) open_device(found, loc);
        else fprintf(stderr, "usb: %s\n", count ? "ambiguous selection, use location" : "device not found");
    }
    if (found) IOObjectRelease(found);
}
static BOOL hex(const char *s, unsigned *value, unsigned digits) {
    if (!strncmp(s, "0x", 2)) s += 2;
    size_t n = strlen(s);
    if (!n || n > digits || strspn(s, "0123456789abcdefABCDEF") != n) return NO;
    *value = (unsigned)strtoul(s, NULL, 16);
    return YES;
}
static BOOL xhci_on(void) { return usb_xhci_enabled(); }
static dispatch_queue_t usb_worker(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        worker = dispatch_queue_create("superfast.usb", DISPATCH_QUEUE_SERIAL);
        atexit(shutdown_usb);
    });
    return worker;
}
int usb_devices(UsbDevice *devices, int max) { // the IORegistry only, never the worker: the main thread calls this
    if (!xhci_on() || !devices || max <= 0)
        return -1;
    int count = 0;
    UsbDevice attached = get_attached();
    if (attached.registry_id) { attached.attached = 1; devices[count++] = attached; }
    @autoreleasepool {
        io_iterator_t iter;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostDevice"), &iter))
            return count;
        io_service_t s;
        while ((s = IOIteratorNext(iter))) {
            UsbDevice identity = identify(s);
            if (count < max && identity.location && identity.registry_id &&
                identity.registry_id != attached.registry_id && !internal_device(s)) {
                identity.support = (blocked(s) || !speed(s)) ? USB_SUPPORT_UNSUPPORTED :
                                   driver_present(s) ? USB_SUPPORT_DRIVER_PRESENT : USB_SUPPORT_CANDIDATE;
                devices[count++] = identity;
            }
            IOObjectRelease(s);
        }
        IOObjectRelease(iter);
    }
    return count;
}
// UI selection must refer to the same enumerated service, not just a reusable port or VID:PID.
UsbSelectResult usb_change(UsbDevice previous, UsbDevice next) {
    if (!xhci_on()) return USB_SELECT_DISABLED;
    // A zero-initialized selection means no device; a port without an identity is invalid.
    if ((next.registry_id == 0) != (next.location == 0) ||
        (previous.registry_id == 0) != (previous.location == 0))
        return USB_SELECT_STALE;
    __block UsbSelectResult result = USB_SELECT_STALE;
    dispatch_sync(usb_worker(), ^{ @autoreleasepool {
        UsbDevice current = get_attached();
        if (device ? !usb_same_device(&previous, &current) : previous.registry_id != 0) return;
        if (!next.registry_id) {
            if (device) detach();
            result = USB_SELECT_OK;
        } else if (device && usb_same_device(&next, &current)) {
            result = USB_SELECT_OK;
        } else {
            io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault,
                                      IORegistryEntryIDMatching(next.registry_id));
            if (service) {
                if (IOObjectConformsTo(service, "IOUSBHostDevice")) {
                    UsbDevice selected = identify(service);
                    if (usb_same_device(&next, &selected)) {
                        if (!speed(service) || blocked(service)) result = USB_SELECT_UNAVAILABLE;
                        else {
                            // Validate the new identity before releasing the old one; never auto-capture.
                            if (device) detach();
                            result = open_device(service, selected.location);
                        }
                    }
                }
                IOObjectRelease(service);
            }
        }
    } });
    return result;
}
void usb_control(const char *args) {
    if (!xhci_on()) {
        fprintf(stderr, "usb: start with XHCI=1\n");
        return;
    }
    // FIFO ordering also makes attach followed by list deterministic.
    dispatch_sync(usb_worker(), ^{ @autoreleasepool {
        unsigned x, y = 0;
        char arg[32], extra;
        if (!strcmp(args, "list")) scan(YES, NO, 0, 0);
        else if (!strncmp(args, "detach ", 7) && sscanf(args + 7, "%31s %c", arg, &extra) == 1 && hex(arg, &x, 8)) {
            if (device && location == x) detach();
            else fprintf(stderr, "usb: no such attachment\n");
        } else if (!strncmp(args, "attach ", 7) && sscanf(args + 7, "%31s %c", arg, &extra) == 1) {
            char *sep = strchr(arg, ':');
            if (sep) *sep++ = 0;
            if (device) fprintf(stderr, "usb: detach %08x first\n", location);
            else if (hex(arg, &x, sep ? 4 : 8) && (!sep || hex(sep, &y, 4)))
                scan(NO, sep != NULL, x, y);
            else fprintf(stderr, "usb: invalid selector\n");
        } else fprintf(stderr, "usage: usb list | usb attach VID:PID|LOCATION | usb detach ID\n");
    } });
}
