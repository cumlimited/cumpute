// SPDX-License-Identifier: GPL-3.0-only
// The guest's screen in a window, with its keyboard and mouse. A click gives the mouse to the guest; Control-Option gives
// it back. Runs on the main thread; the machine has a thread of its own.
#import <Cocoa/Cocoa.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#include "q35.h"
#include "screen_diff.h"
#include "gpu.h"
#include "guest.h"
#include "hda.h"
#include "clipbmp.h"
#include "cliphash.h"
#include "drop.h"
#include "usb.h"
#import "usbmenu.h"
#include "pads.h"
#include "keys.h"
#include "live.h"
#include <limits.h>
#include <pthread.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "dav.h"

static NSMenu *share_menu;
static pthread_mutex_t edit_mu = PTHREAD_MUTEX_INITIALIZER;

static void save_shares(NSArray *entries) {
    const char *file = getenv("SF_SETTINGS");
    if (!file || !*file) return;
    NSString *path = @(file);
    NSData *data = [NSData dataWithContentsOfFile:path];
    id obj = data ? [NSJSONSerialization JSONObjectWithData:data options:NSJSONReadingMutableContainers error:nil] : nil;
    if ([obj isKindOfClass:NSMutableDictionary.class]) {
        obj[@"shares"] = entries;
        data = [NSJSONSerialization dataWithJSONObject:obj options:NSJSONWritingPrettyPrinted error:nil];
        if ([data writeToFile:path atomically:YES]) return;
    }
    fprintf(stderr, "share: could not read or update %s, changes are temporary\n", file);
}
// Tells the guest tools which shared folders changed on the Mac: an open Explorer window on Z: does not find out by
// itself (WebDAV has no notifications). Changes the guest made come back too, which is harmless.
static void shares_moved(ConstFSEventStreamRef s, void *info, size_t n, void *paths, const FSEventStreamEventFlags *flags, const FSEventStreamEventId *ids) {
    (void)s, (void)info, (void)flags, (void)ids;
    if (!guest_tools_connected()) return;
    DavShares sh;
    char *spec = dav_shares_get();
    dav_shares_list(spec, &sh);
    free(spec);
    NSMutableOrderedSet<NSString *> *seen = [NSMutableOrderedSet orderedSet];
    for (size_t k = 0; k < n && seen.count < 64; k++) { // a guest with none of them open has nothing to do for each
        const char *p = ((char **)paths)[k];
        for (int i = 0; i < sh.n; i++) {
            size_t r = strlen(sh.share[i].root);
            if (strncmp(p, sh.share[i].root, r) || (p[r] && p[r] != '/')) continue;
            NSString *rel = [NSString stringWithUTF8String:p + r];
            if (sh.n > 1) rel = [@(sh.share[i].vname) stringByAppendingString:rel ?: @""];
            rel = [rel.precomposedStringWithCanonicalMapping stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"/"]];
            if (rel) [seen addObject:rel];
        }
    }
    for (NSString *rel in seen) guest_open([@"\1" stringByAppendingString:rel].UTF8String);
}
static void watch_shares(void) { // main queue; again whenever the list changes
    static FSEventStreamRef stream;
    if (stream) FSEventStreamStop(stream), FSEventStreamInvalidate(stream), FSEventStreamRelease(stream), stream = NULL;
    DavShares sh;
    char *spec = dav_shares_get();
    dav_shares_list(spec, &sh);
    free(spec);
    NSMutableArray *roots = [NSMutableArray array];
    for (int i = 0; i < sh.n; i++) [roots addObject:@(sh.share[i].root)];
    if (!roots.count) return;
    stream = FSEventStreamCreate(NULL, shares_moved, NULL, (__bridge CFArrayRef)roots, kFSEventStreamEventIdSinceNow, 1.0, kFSEventStreamCreateFlagNone);
    if (!stream) return;
    FSEventStreamSetDispatchQueue(stream, dispatch_get_main_queue());
    if (!FSEventStreamStart(stream)) fprintf(stderr, "share: cannot watch the shared folders for changes\n");
}
static NSString *edit_share(const char *cmd, NSString *expected) {
    DavShares sh;
    char *spec = dav_shares_get();
    if (!spec) return @"out of memory";
    dav_shares_list(spec, &sh);
    NSString *s = @(spec);
    free(spec);
    if (!s) return @"invalid UTF-8 share list";
    NSMutableArray *entries = s.length ? [[s componentsSeparatedByString:@":"] mutableCopy] : [NSMutableArray array];
    if (!strcmp(cmd, "list")) {
        for (int i = 0; i < sh.n; i++)
            fprintf(stderr, "share: %s\t%s\n", sh.share[i].vname, sh.share[i].root);
        if (!sh.n) fprintf(stderr, "share: none\n");
        return nil;
    } else if (!strncmp(cmd, "add ", 4) && cmd[4]) {
        char path[PATH_MAX], stage[PATH_MAX];
        struct stat st;
        if (!realpath(cmd + 4, path) || stat(path, &st) || !S_ISDIR(st.st_mode)) return @"expected an existing directory";
        if (strchr(path, ':') || strchr(" \t", path[strlen(path) - 1]) || ![NSString stringWithUTF8String:path]) return @"unsupported folder path";
        if (!strcmp(path, "/")) return @"cannot share root directory";
        const char *root = drop_root();
        if (root && realpath(root, stage)) {
            size_t n = strlen(stage), m = strlen(path);
            if ((!strncmp(stage, path, n) && (!path[n] || path[n] == '/')) ||
                (!strncmp(path, stage, m) && stage[m] == '/')) return @"cannot share drop staging";
        }
        for (int i = 0; i < sh.n; i++)
            if (!strcmp(path, sh.share[i].root)) return @"already shared";
        if (sh.n >= 8) return @"limit of 8 shared folders";
        [entries addObject:@(path)];
    } else if (!strncmp(cmd, "remove ", 7) && cmd[7]) {
        int i = 0;
        while (i < sh.n && strcasecmp(sh.share[i].vname, cmd + 7)) i++;
        if (i == sh.n || (expected && ![expected isEqualToString:@(sh.share[i].root)])) return @"unknown shared folder";
        [entries removeObjectAtIndex:sh.share[i].index];
    } else return @"usage: share list | add PATH | remove NAME";
    if (!dav_shares_set([entries componentsJoinedByString:@":"].UTF8String)) return @"out of memory";
    save_shares(entries);
    guest_shares_changed(!sh.n);
    dispatch_async(dispatch_get_main_queue(), ^{ watch_shares(); });
    return nil;
}
static NSString *share_command(const char *cmd, NSString *expected) {
    pthread_mutex_lock(&edit_mu);
    NSString *error = edit_share(cmd, expected);
    pthread_mutex_unlock(&edit_mu);
    if (error) fprintf(stderr, "share: %s\n", error.UTF8String);
    return error;
}
void share_control(const char *command) {
    @autoreleasepool { share_command(command, nil); }
}

@interface View : NSView <NSWindowDelegate, NSApplicationDelegate, NSDraggingDestination, NSDraggingSource, NSMenuDelegate>
- (NSRect)pictureIn:(NSSize)size w:(int)cw h:(int)ch;
@end
static pthread_mutex_t display_mu = PTHREAD_MUTEX_INITIALIZER;
void window_pause_display(int pause) {
    if (pause) pthread_mutex_lock(&display_mu);
    else pthread_mutex_unlock(&display_mu);
}
static NSWindow *win;

// Copy, paste and drag all need the guest tools. If they have not spoken for 3 minutes (a fresh boot, or they were
// removed inside the guest: Windows 11 lost its copy once, 2026-12-20, and nothing said so), the title bar says it.
static void watchTools(NSWindow *window) {
    if (getenv("SF_TOOLSHINT") && !strcmp(getenv("SF_TOOLSHINT"), "0"))
        return;
    __block u64 last_ok = host_ns();
    __block int warned = 0;
    [NSTimer scheduledTimerWithTimeInterval:2 repeats:YES block:^(NSTimer *timer) {
        u64 now = host_ns();
        if (guest_tools_connected())
            last_ok = now;
        int warn = now - last_ok > 180ull * 1000000000ull;
        if (warn == warned)
            return;
        warned = warn;
        window.subtitle = warn ? @"Guest tools not running: copy, paste and drag need them" : @"";
        if (warn)
            fprintf(stderr, "guest tools: not heard from for 3 minutes (the title bar says so)\n");
    }];
}
static void addDiskLight(NSWindow *window) {
    NSTitlebarAccessoryViewController *accessory = [NSTitlebarAccessoryViewController new];
    accessory.layoutAttribute = NSLayoutAttributeRight;
    NSView *holder = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 24, 22)];
    NSView *dot = [[NSView alloc] initWithFrame:NSMakeRect(7, 6, 10, 10)];
    dot.autoresizingMask = NSViewMinYMargin | NSViewMaxYMargin;
    dot.wantsLayer = YES;
    dot.layer.cornerRadius = 5;
    dot.layer.backgroundColor = NSColor.systemGrayColor.CGColor;
    dot.alphaValue = 0.35;
    [holder addSubview:dot];
    accessory.view = holder;
    [window addTitlebarAccessoryViewController:accessory];

    __block u64 last = host_ns(), reads = q35_disk_read_bytes(), writes = q35_disk_write_bytes();
    [NSTimer scheduledTimerWithTimeInterval:0.125 repeats:YES block:^(NSTimer *timer) {
        u64 now = host_ns(), r = q35_disk_read_bytes(), w = q35_disk_write_bytes();
        if (now <= last) return;
        double scale = 1000.0 / (now - last); // bytes/ns to decimal MB/s
        double rd = r >= reads ? (r - reads) * scale : 0;
        double wr = w >= writes ? (w - writes) * scale : 0;
        reads = r;
        writes = w;
        last = now;
        NSString *tip = [NSString stringWithFormat:@"Disk: R %.2f MB/s, W %.2f MB/s", rd, wr];
        if (![tip isEqualToString:holder.toolTip])
            holder.toolTip = tip;
        if (rd || wr) {
            NSColor *color = wr ? NSColor.systemOrangeColor : NSColor.systemBlueColor;
            dot.layer.backgroundColor = color.CGColor;
            dot.alphaValue = 1;
        } else if (dot.alphaValue > 0.35) {
            dot.alphaValue = MAX(0.35, dot.alphaValue - 0.25);
            if (dot.alphaValue <= 0.35)
                dot.layer.backgroundColor = NSColor.systemGrayColor.CGColor;
        }
    }];
}

static View *view;
static CADisplayLink *dl; // not `link`, which unistd.h has
static u64 frame_last, frame_link_hz;
static int frame_drawn;
static ScreenState scr;
static int cw, ch, buttons, down[128];
static int moving; // the window is on its way out of Essplode's picture or back: nothing is drawn or resized
static int inside; // SF_INSIDE=1: the window waits, for `show`, a click on the Dock icon or a switch to this app
static u64 inside_since;
static int shown_w, shown_h; // the last picture drawn, for the layer's scaling
static BOOL captured;
static int seen; // our driver has shown Windows' pointer: the Mac's pointer can drive it without capture
static int shown(void);
static NSCursor *transparent_cursor(void) {
    static NSCursor *none;
    if (!none)
        none = [[NSCursor alloc] initWithImage:[[NSImage alloc] initWithSize:NSMakeSize(1, 1)] hotSpot:NSZeroPoint];
    return none;
}
static int graphics;
static int retina; // SF_RETINA=1 / -R: ask Windows for points x backingScaleFactor, not points alone
static int integer_scale; // SF_INTEGER_SCALE=1: whole-number scaling, centred
static CAMetalLayer *output;
static CALayer *pointer;
static double fx, fy;
static int keys_pc;
static NSUInteger release_flags;
static char release_label[64];
static NSUInteger modifier_flag(const char *b, size_t n) {
    static const struct { const char *name; NSUInteger f; } t[] = {
        {"ctrl", NSEventModifierFlagControl}, {"control", NSEventModifierFlagControl},
        {"opt", NSEventModifierFlagOption}, {"option", NSEventModifierFlagOption}, {"alt", NSEventModifierFlagOption},
        {"cmd", NSEventModifierFlagCommand}, {"command", NSEventModifierFlagCommand},
        {"shift", NSEventModifierFlagShift},
    };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++)
        if (strlen(t[i].name) == n && !strncasecmp(b, t[i].name, n))
            return t[i].f;
    return 0;
}
static NSUInteger release_combo(const char *s) { // SF_RELEASE: modifier names joined by '+', 0 if invalid
    NSUInteger f = 0;
    if (!s || !*s)
        return 0;
    while (*s) {
        while (*s == ' ' || *s == '\t')
            s++;
        const char *b = s;
        while (*s && *s != '+' && *s != ' ' && *s != '\t')
            s++;
        if (s == b)
            return 0;
        NSUInteger m = modifier_flag(b, (size_t)(s - b));
        if (!m)
            return 0;
        f |= m;
        while (*s == ' ' || *s == '\t')
            s++;
        if (*s == '+') {
            s++;
            while (*s == ' ' || *s == '\t')
                s++;
            if (!*s)
                return 0;
        } else if (*s)
            return 0;
    }
    return __builtin_popcountll(f) >= 2 ? f : 0;
}
static void release_init(void) {
    const char *s = getenv("SF_RELEASE");
    release_flags = s ? release_combo(s) : 0;
    if (!release_flags)
        release_flags = NSEventModifierFlagControl | NSEventModifierFlagOption;
    static const struct { NSUInteger f; const char *name; } t[] = {
        {NSEventModifierFlagControl, "Control"}, {NSEventModifierFlagOption, "Option"},
        {NSEventModifierFlagCommand, "Command"}, {NSEventModifierFlagShift, "Shift"},
    };
    size_t n = 0;
    for (size_t i = 0; i < sizeof t / sizeof *t; i++)
        if (release_flags & t[i].f)
            n += (size_t)snprintf(release_label + n, sizeof release_label - n, "%s%s", n ? "-" : "", t[i].name);
}

static BOOL clipboard_off(void) { const char *v = getenv("SF_CLIPBOARD"); return v && !strcmp(v, "0"); }
static NSPasteboard *board(void) { // SF_PASTEBOARD=name: a private pasteboard, so tests leave the Mac's clipboard alone
    static NSPasteboard *b;
    if (!b)
        b = getenv("SF_PASTEBOARD") && *getenv("SF_PASTEBOARD") ? [NSPasteboard pasteboardWithName:@(getenv("SF_PASTEBOARD"))] : NSPasteboard.generalPasteboard;
    return b;
}
static NSInteger clip_seen;
static ClipHash clip_last; // what was last sent or taken: only a duplicate within 15 s and with no Windows change since is skipped
static unsigned clip_last_gen;
static double clip_last_t;
static void clip_remember(ClipHash h) { clip_last = h, clip_last_gen = guest_clip_gen(), clip_last_t = CFAbsoluteTimeGetCurrent(); }
static int clip_dup(ClipHash h) { // a Windows copy, a guest reset or a lost transfer must not block a re-copy
    return clip_same(h, clip_last) && clip_last_gen == guest_clip_gen() && CFAbsoluteTimeGetCurrent() - clip_last_t < 15;
}
static NSArray<NSString *> *file_paths(NSPasteboard *pb) {
    NSMutableArray *paths = [NSMutableArray new];
    NSArray<NSURL *> *urls = [pb readObjectsForClasses:@[[NSURL class]] options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}];
    for (NSURL *u in urls) { // filePathURL resolves Finder file-reference URLs to real paths
        NSURL *fp = u.filePathURL ?: u;
        if (fp.path)
            [paths addObject:fp.path];
    }
    if (!paths.count)
        for (NSPasteboardItem *i in pb.pasteboardItems) {
            NSData *d = [i dataForType:NSPasteboardTypeFileURL];
            NSString *s = d ? [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] : nil;
            s = [s stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
            NSURL *u = s ? [NSURL URLWithString:s] : nil;
            if (u.isFileURL) {
                NSURL *fp = u.filePathURL ?: u;
                if (fp.path)
                    [paths addObject:fp.path];
            } else if (s.length && [s hasPrefix:@"/"])
                [paths addObject:s]; // a plain path, not a file URL
        }
    return paths;
}
static _Atomic long latest_cc; // the pasteboard's newest change seen or made here: a staged file copy older than it is dropped
static void stage_clipfiles(NSArray<NSString *> *paths, long cc, ClipHash hash) {
    static dispatch_once_t once;
    static dispatch_queue_t q;
    dispatch_once(&once, ^{ q = dispatch_queue_create("clipfiles", DISPATCH_QUEUE_SERIAL); });
    dispatch_async(q, ^{
        const char **cpaths = malloc(paths.count * sizeof *cpaths);
        if (!cpaths)
            return;
        for (NSUInteger i = 0; i < paths.count; i++)
            cpaths[i] = [paths[i] UTF8String];
        char *list = drop_stage(cpaths, (int)paths.count); // batch ID and basenames, as type 12 carries
        free(cpaths);
        if (!list) {
            fprintf(stderr, "clipboard: could not stage the files for Windows\n");
            return;
        }
        // The check and the send run on the main thread, where every other clipboard send happens, so nothing newer can
        // slip in between them. A dropped batch is released back on this queue.
        dispatch_async(dispatch_get_main_queue(), ^{
            if (atomic_load(&latest_cc) == cc && board().changeCount == cc && strlen(list) <= GUEST_CLIP_MAX) {
                clip_remember(hash);
                guest_clipfiles_set(list);
                fprintf(stderr, "clipboard: files staged and sent to Windows\n");
                free(list);
                return;
            }
            fprintf(stderr, "clipboard: staged files not sent (a newer copy came, or the list is too long)\n");
            dispatch_async(q, ^{
                char id[8] = {0};
                memcpy(id, list, 7);
                drop_done(id);
                free(list);
            });
        });
    });
}
static NSString *clip_batch;        // the Windows files now on the Mac pasteboard, kept until it changes
static NSInteger clip_batch_cc;
// Image copies are converted, hashed and staged on a serial queue, never on the main thread (a big screenshot froze the
// window). Each step that decides or sends runs on the main thread, where every other clipboard
// send happens; a copy older than the pasteboard's newest change is dropped at each hop.
static dispatch_queue_t clipimg_q(void) {
    static dispatch_once_t once;
    static dispatch_queue_t q;
    dispatch_once(&once, ^{ q = dispatch_queue_create("clipimg", DISPATCH_QUEUE_SERIAL); });
    return q;
}
static int clip_current(long cc) { return atomic_load(&latest_cc) == cc && board().changeCount == cc; } // main thread
static void clip_image(NSData *d, BOOL is_png, long cc) {
    dispatch_async(clipimg_q(), ^{
        if (atomic_load(&latest_cc) != cc) return;
        NSBitmapImageRep *rep = [NSBitmapImageRep imageRepWithData:d];
        NSData *bmp = rep ? dib_bmp(rep, GUEST_CLIPIMG_MAX) : nil;
        if (!bmp) {
            fprintf(stderr, "clipboard: image conversion failed or BMP too large\n");
            return;
        }
        ClipHash hash = clip_pixels(rep);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!clip_current(cc) || clip_dup(hash)) return; // the duplicate check happens before any staging
            if (!guest_imgshare_ok()) {
                guest_clipimg_set(bmp.bytes, (int)bmp.length);
                clip_remember(hash);
                fprintf(stderr, "clipboard: legacy image %lu bytes as BMP\n", (unsigned long)bmp.length);
                return;
            }
            dispatch_async(clipimg_q(), ^{
                NSData *png = is_png ? d : [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
                char *list = png.length && png.length <= GUEST_CLIPIMG_MAX ? drop_image(png.bytes, png.length, bmp.bytes, bmp.length) : NULL;
                if (!list) {
                    fprintf(stderr, "clipboard: could not stage image\n");
                    return;
                }
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (clip_current(cc) && !clip_dup(hash) && guest_imgshare_ok()) {
                        guest_imgshare_set(list);
                        clip_remember(hash);
                        fprintf(stderr, "clipboard: image %.7s via WebDAV (%zu bytes on COM2 including header)\n", list, strlen(list) + 5);
                        free(list);
                        return;
                    }
                    dispatch_async(clipimg_q(), ^{ // a newer copy came while staging: release the batch
                        list[7] = 0;
                        drop_done(list);
                        free(list);
                    });
                });
            });
        });
    });
}
// Types may come before their data, without another change of the count: look for 2 s.
static BOOL clip_maybe_later(NSInteger cc) {
    static NSInteger last = -1;
    static int looks;
    if (cc != last)
        last = cc, looks = 0;
    return ++looks < 8; // of clip_poll, every 0.25 s
}
static void clip_poll(void) {
    if (clipboard_off())
        return;
    NSPasteboard *pb = board();
    NSInteger cc = pb.changeCount;
    atomic_store(&latest_cc, cc);
    if (clip_batch && cc != clip_batch_cc) { // the Windows files were pasted over on the Mac: their copies go
        drop_discard(clip_batch.UTF8String);
        clip_batch = nil;
    }
    if (cc == clip_seen)
        return;
    if (!pb.types.count) // apps empty it and fill it a moment later, and only the emptying changes the count: look again
        return;
    if (!drop_off()) {
        NSArray<NSString *> *paths = file_paths(pb);
        if (paths.count) {
            const char *test = getenv("SF_PASTEBOARD");
            if (!win || (!win.isKeyWindow && !(test && *test))) return;
            clip_seen = cc;
            NSMutableArray *items = [NSMutableArray array];
            for (NSString *path in paths) {
                NSDictionary *attrs = [NSFileManager.defaultManager attributesOfItemAtPath:path error:nil];
                [items addObject:@[path, attrs[NSFileModificationDate] ?: @0, attrs[NSFileSize] ?: @0]];
            }
            NSData *data = [NSPropertyListSerialization dataWithPropertyList:items format:NSPropertyListBinaryFormat_v1_0 options:0 error:nil];
            ClipHash hash = clip_hash(GUEST_TYPE_CLIPFILES, data.bytes, data.length);
            if (!clip_dup(hash))
                stage_clipfiles(paths, cc, hash);
            return;
        }
    }
    NSString *s = nil;
    for (NSPasteboardItem *i in pb.pasteboardItems)
        if ((s = [i stringForType:NSPasteboardTypeString]))
            break;
    if (s) { // text wins: an image is sent only when there is no text
        clip_seen = cc;
        const char *u = s.UTF8String;
        if (u && strlen(u) <= GUEST_CLIP_MAX) {
            ClipHash hash = clip_hash(GUEST_TYPE_CLIP, u, strlen(u));
            if (clip_dup(hash) || pb.changeCount != cc) return;
            guest_clip_set(u);
            clip_remember(hash);
            fprintf(stderr, "clipboard: %zu bytes of text sent to the guest\n", strlen(u));
        } else
            fprintf(stderr, "clipboard: text of %zu bytes is too big for Windows\n", u ? strlen(u) : 0);
        return;
    }
    for (NSPasteboardItem *i in pb.pasteboardItems) {
        NSData *png = [i dataForType:NSPasteboardTypePNG];
        NSData *d = png ?: [i dataForType:NSPasteboardTypeTIFF];
        if (d) {
            clip_seen = cc;
            clip_image(d, png != nil, cc);
            return;
        }
    }
    if (!clip_maybe_later(cc))
        clip_seen = cc;
}
static char *pending_clip; // at most one guest clipboard text waits for the main queue
static pthread_mutex_t clip_mu = PTHREAD_MUTEX_INITIALIZER;
static void clip_drain(void) { // main thread
    pthread_mutex_lock(&clip_mu);
    char *copy = pending_clip;
    pending_clip = 0;
    pthread_mutex_unlock(&clip_mu);
    if (!copy)
        return;
    if (clipboard_off()) {
        free(copy);
        return;
    }
    NSString *s = [NSString stringWithUTF8String:copy];
    free(copy);
    if (!s)
        return;
    NSPasteboard *pb = board();
    [pb clearContents];
    if ([pb setString:s forType:NSPasteboardTypeString])
        clip_remember(clip_hash(GUEST_TYPE_CLIP, s.UTF8String, strlen(s.UTF8String)));
    fprintf(stderr, "clipboard: text from Windows, %zu bytes\n", strlen(s.UTF8String));
    clip_seen = pb.changeCount; // ours: the next poll must not send it back
    atomic_store(&latest_cc, clip_seen);
}
static void clip_from_guest(const char *utf8) { // on a virtual CPU's thread: coalesce, then hop to the main queue
    if (clipboard_off())
        return;
    char *copy = strdup(utf8);
    if (!copy)
        return;
    pthread_mutex_lock(&clip_mu);
    int first = !pending_clip;
    free(pending_clip);
    pending_clip = copy;
    pthread_mutex_unlock(&clip_mu);
    if (first) // a flooding guest replaces the pending text instead of queueing unbounded blocks
        dispatch_async(dispatch_get_main_queue(), ^{ clip_drain(); });
}
// A PNG signature and an IHDR within the limits clipbmp_ok sets for a BMP (16384 a side, 32 Mi pixels).
static int png_ok(const u8 *p, int n) {
    if (n < 33 || memcmp(p, "\x89PNG\r\n\x1a\n", 8) || memcmp(p + 8, "\0\0\0\x0dIHDR", 8))
        return 0;
    u32 w = (u32)p[16] << 24 | p[17] << 16 | p[18] << 8 | p[19], h = (u32)p[20] << 24 | p[21] << 16 | p[22] << 8 | p[23];
    return w >= 1 && h >= 1 && w <= 16384 && h <= 16384 && (u64)w * h <= 33554432;
}
static u8 *pending_img; // at most one guest clipboard image waits for the main queue, like pending_clip
static int pending_img_len;
static void clipimg_drain(void) { // main thread
    pthread_mutex_lock(&clip_mu);
    u8 *copy = pending_img;
    int len = pending_img_len;
    pending_img = 0, pending_img_len = 0;
    pthread_mutex_unlock(&clip_mu);
    if (!copy)
        return;
    if (clipboard_off() || len > GUEST_CLIPIMG_MAX) {
        free(copy);
        return;
    }
    // Windows sends a BMP (checked by hand first). The Linux tools send the PNG their clipboard holds: its IHDR is
    // checked by hand too, so ImageIO never sees a huge or bogus image, and it is re-encoded, so only pixels reach the
    // pasteboard (no ancillary chunks or trailing data from the guest).
    int is_png = png_ok(copy, len);
    if (!is_png && !clipbmp_ok(copy, len)) {
        static int bad_logged;
        if (!bad_logged)
            bad_logged = 1, fprintf(stderr, "guest clipboard image: invalid BMP or PNG (%d bytes), dropped\n", len);
        free(copy);
        return;
    }
    NSBitmapImageRep *rep = [NSBitmapImageRep imageRepWithData:[NSData dataWithBytes:copy length:len]];
    free(copy);
    if (!rep)
        return;
    ClipHash hash = clip_pixels(rep);
    if (is_png && clip_dup(hash)) // our own image coming back
        return;
    NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    if (!png) return;
    NSPasteboard *pb = board();
    [pb clearContents];
    if ([pb setData:png forType:NSPasteboardTypePNG])
        clip_remember(hash);
    clip_seen = pb.changeCount;
    atomic_store(&latest_cc, clip_seen);
}
static void clipimg_from_guest(const u8 *bmp, int n) { // on a virtual CPU's thread, like clip_from_guest
    if (clipboard_off() || !bmp || n < 14 || n > GUEST_CLIPIMG_MAX)
        return;
    u8 *copy = malloc(n);
    if (!copy)
        return;
    memcpy(copy, bmp, n);
    pthread_mutex_lock(&clip_mu);
    int first = !pending_img;
    free(pending_img);
    pending_img = copy, pending_img_len = n;
    pthread_mutex_unlock(&clip_mu);
    if (first)
        dispatch_async(dispatch_get_main_queue(), ^{ clipimg_drain(); });
}
typedef struct { int w, h, hx, hy; u8 *pix; } CursorFrame;
static CursorFrame *pending_cursor;
static pthread_mutex_t cursor_mu = PTHREAD_MUTEX_INITIALIZER;
static CursorFrame cur_frame;
static int cur_known, cur_visible;
static NSCursor *guest_cursor;
static int native_pointer(void) {
    return guest_pos_ok() && cur_known && (!cur_visible || guest_cursor);
}
static double hidden_since;
static int shown(void) {
    Pointer p;
    int v = native_pointer() ? cur_visible : q35_pointer(&p) || guest_software_cursor() || q35_tablet();
    if (v)
        hidden_since = 0;
    else if (!hidden_since)
        hidden_since = CACurrentMediaTime();
    seen |= v;
    return v;
}
static unsigned long cursor_gen, cursor_built_gen;
static int cursor_built_cw, cursor_built_ch;
static double cursor_built_w, cursor_built_h, cursor_built_b;
static void scale_cursor(const u8 *src, int sw, int sh, u8 *dst, int dw, int dh, double kx, double ky) {
    int nx = fabs(kx - round(kx)) < 1e-6, ny = fabs(ky - round(ky)) < 1e-6;
    for (int y = 0; y < dh; y++) {
        int y0, y1;
        double wy;
        if (ny) {
            y0 = y1 = (int)((y + 0.5) * sh / dh);
            if (y0 >= sh) y0 = y1 = sh - 1;
            wy = 0;
        } else {
            double fy = (y + 0.5) * sh / dh - 0.5;
            int q = (int)floor(fy);
            wy = fy - q;
            if (q < 0) q = 0, wy = 0;
            if (q >= sh - 1) q = sh - 1, wy = 0;
            y0 = q, y1 = MIN(q + 1, sh - 1);
        }
        for (int x = 0; x < dw; x++) {
            u8 *o = dst + ((size_t)y * dw + x) * 4;
            if (nx) {
                int q = (int)((x + 0.5) * sw / dw);
                if (q >= sw) q = sw - 1;
                const u8 *a = src + ((size_t)y0 * sw + q) * 4, *b = src + ((size_t)y1 * sw + q) * 4;
                for (int c = 0; c < 4; c++)
                    o[c] = (u8)(a[c] + (b[c] - a[c]) * wy + 0.5);
            } else {
                double fx = (x + 0.5) * sw / dw - 0.5;
                int q = (int)floor(fx);
                double wx = fx - q;
                if (q < 0) q = 0, wx = 0;
                if (q >= sw - 1) q = sw - 1, wx = 0;
                int x1 = MIN(q + 1, sw - 1);
                const u8 *p00 = src + ((size_t)y0 * sw + q) * 4, *p10 = src + ((size_t)y0 * sw + x1) * 4;
                const u8 *p01 = src + ((size_t)y1 * sw + q) * 4, *p11 = src + ((size_t)y1 * sw + x1) * 4;
                for (int c = 0; c < 4; c++) {
                    double a = p00[c] + (p10[c] - p00[c]) * wx;
                    double b = p01[c] + (p11[c] - p01[c]) * wx;
                    int v = (int)(a + (b - a) * wy + 0.5);
                    o[c] = (u8)(v < 0 ? 0 : v > 255 ? 255 : v);
                }
            }
        }
    }
}
static void update_guest_cursor(void) {
    if (!view || !win)
        return;
    if ((!cur_known || !cur_visible) && cursor_built_gen == cursor_gen) return;
    if (!cur_known) {
        guest_cursor = nil;
        cursor_built_gen = cursor_gen;
        [win invalidateCursorRectsForView:view];
        return;
    }
    if (!cur_visible) {
        guest_cursor = nil;
        cursor_built_gen = cursor_gen;
        [win invalidateCursorRectsForView:view];
        if (!captured && guest_pos_ok() && win.isKeyWindow) {
            NSPoint l = [view convertPoint:win.mouseLocationOutsideOfEventStream fromView:nil];
            if (NSPointInRect(l, view.bounds))
                [transparent_cursor() set];
        }
        return;
    }
    if (!cw || !ch)
        return;
    NSRect bounds = view.bounds;
    double bw = bounds.size.width, bh = bounds.size.height;
    if (bw <= 0 || bh <= 0)
        return;
    NSSize backing = [view convertRectToBacking:bounds].size;
    double b = backing.width / bw;
    if (b <= 0)
        b = 1;
    NSRect pic = [view pictureIn:bounds.size w:cw h:ch];
    if (cursor_built_gen == cursor_gen && cursor_built_cw == cw && cursor_built_ch == ch &&
        cursor_built_w == pic.size.width && cursor_built_h == pic.size.height && cursor_built_b == b && guest_cursor)
        return;
    double kx = pic.size.width / cw * b, ky = pic.size.height / ch * b;
    if (cur_frame.w * kx > 1024 || cur_frame.h * ky > 1024) { // shrink to fit, never leave the old cursor up
        double f = fmin(1024 / (cur_frame.w * kx), 1024 / (cur_frame.h * ky));
        kx *= f, ky *= f;
    }
    int pw = (int)lround(cur_frame.w * kx), ph = (int)lround(cur_frame.h * ky);
    if (pw > 1024) pw = 1024;
    if (ph > 1024) ph = 1024;
    if (pw < 1) pw = 1;
    if (ph < 1) ph = 1;
    u8 *dst = malloc((size_t)pw * ph * 4);
    if (!dst)
        return;
    scale_cursor(cur_frame.pix, cur_frame.w, cur_frame.h, dst, pw, ph, kx, ky);
    NSData *d = [NSData dataWithBytes:dst length:(size_t)pw * ph * 4];
    free(dst);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGDataProviderRef pr = CGDataProviderCreateWithCFData((__bridge CFDataRef)d);
    CGImageRef cg = CGImageCreate(pw, ph, 8, 32, pw * 4, cs,
        kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst, pr, 0, NO, 0);
    if (!cg) {
        CGDataProviderRelease(pr);
        CGColorSpaceRelease(cs);
        return;
    }
    NSImage *img = [[NSImage alloc] initWithCGImage:cg size:NSMakeSize(pw / b, ph / b)];
    double dx = lround(cur_frame.hx * kx), dy = lround(cur_frame.hy * ky);
    if (dx < 0) dx = 0;
    if (dx >= pw) dx = pw - 1;
    if (dy < 0) dy = 0;
    if (dy >= ph) dy = ph - 1;
    NSPoint hot = NSMakePoint(dx / b, dy / b);
    guest_cursor = [[NSCursor alloc] initWithImage:img hotSpot:hot];
    CGImageRelease(cg);
    CGDataProviderRelease(pr);
    CGColorSpaceRelease(cs);
    cursor_built_gen = cursor_gen;
    cursor_built_cw = cw, cursor_built_ch = ch;
    cursor_built_w = pic.size.width, cursor_built_h = pic.size.height, cursor_built_b = b;
    [win invalidateCursorRectsForView:view];
    if (!captured && guest_pos_ok() && win.isKeyWindow) {
        NSPoint l = [view convertPoint:win.mouseLocationOutsideOfEventStream fromView:nil];
        if (NSPointInRect(l, bounds))
            [guest_cursor set];
    }
}
static void cursor_drain(void) {
    pthread_mutex_lock(&cursor_mu);
    CursorFrame *f = pending_cursor;
    pending_cursor = 0;
    pthread_mutex_unlock(&cursor_mu);
    if (!f)
        return;
    free(cur_frame.pix);
    cur_frame = *f;
    free(f);
    cur_known = cur_frame.w >= 0;
    cur_visible = cur_frame.w > 0 && cur_frame.h > 0 && cur_frame.pix;
    cursor_gen++;
    update_guest_cursor();
    shown();
}
static void cursor_from_guest(int w, int h, int hx, int hy, const u8 *bgra) { // on a virtual CPU's thread: coalesce, then hop to the main queue
    CursorFrame *f = calloc(1, sizeof *f);
    if (!f)
        return;
    if (w > 0 && h > 0) {
        if (!bgra) {
            free(f);
            return;
        }
        size_t n = (size_t)w * h * 4;
        f->pix = malloc(n);
        if (!f->pix) {
            free(f);
            return;
        }
        memcpy(f->pix, bgra, n);
    }
    f->w = w, f->h = h, f->hx = hx, f->hy = hy;
    pthread_mutex_lock(&cursor_mu);
    int first = !pending_cursor;
    if (pending_cursor) {
        free(pending_cursor->pix);
        free(pending_cursor);
    }
    pending_cursor = f;
    pthread_mutex_unlock(&cursor_mu);
    if (first)
        dispatch_async(dispatch_get_main_queue(), ^{ cursor_drain(); });
}
static void title(void) {
    static NSString *name; // the machine's name from Essplode (SF_NAME), else Essplode
    if (!name) {
        const char *n = getenv("SF_NAME");
        name = n && *n ? [NSString stringWithUTF8String:n] : nil;
        if (!name) name = @"Essplode";
    }
    win.title = captured ? [NSString stringWithFormat:@"%@ (%s releases the mouse)", name, release_label] : name;
}
static void key(int k, int on) {
    if (k < 128 && keys[k] && (on || down[k]))
        down[k] = on, q35_key(keys[k], on);
}
static int cmd_down, cmd_used, cmd_sent, cmd_side; // Command held, used with a key or click, and sent as the Windows key
static void cmd_use(void) {
    if (!cmd_down)
        return;
    cmd_used = 1;
    if ((captured || keys_pc) && !cmd_sent) {
        cmd_sent = 1;
        key(cmd_side, 1);
    }
}
static void cmd_clear(void) {
    if (cmd_sent)
        key(cmd_side, 0);
    cmd_down = cmd_used = cmd_sent = 0;
}
static NSString *outside;
static NSEvent *dragEvent;
@interface GuestBatch : NSObject
@property(nonatomic, strong) dispatch_group_t ready;
@property(nonatomic) BOOL complete;
@property(nonatomic, copy) NSString *bid;
@property(nonatomic) NSInteger remaining; // promises still to write (main thread): at 0 the staged copy goes
@end
@implementation GuestBatch
- (void)dealloc { // a drop target that never asked for every promise: the copy goes once AppKit lets go
    if (_remaining > 0 && _bid) drop_discard(_bid.UTF8String);
}
@end
static NSMutableDictionary<NSString *, GuestBatch *> *waiting;
static GuestBatch *dragging;        // the drag session in progress, if any
static void promise_finished(GuestBatch *job) { // main thread
    if (--job.remaining <= 0) drop_discard(job.bid.UTF8String);
}

static void cancel_outside(void) {
    if (outside) guest_drag("");
    outside = nil;
    dragEvent = nil;
}
@interface GuestPromise : NSObject <NSFilePromiseProviderDelegate>
@property(nonatomic, strong) NSURL *source;
@property(nonatomic, strong) GuestBatch *batch;
@end
@implementation GuestPromise
- (NSString *)filePromiseProvider:(NSFilePromiseProvider *)provider fileNameForType:(NSString *)type {
    return self.source.lastPathComponent;
}
- (void)filePromiseProvider:(NSFilePromiseProvider *)provider writePromiseToURL:(NSURL *)url completionHandler:(void (^)(NSError *))done {
    dispatch_group_notify(self.batch.ready, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        if (!self.batch.complete)
            error = [NSError errorWithDomain:NSCocoaErrorDomain code:NSFileReadUnknownError userInfo:nil];
        else
            [NSFileManager.defaultManager copyItemAtURL:self.source toURL:url error:&error];
        done(error);
        GuestBatch *job = self.batch;
        dispatch_async(dispatch_get_main_queue(), ^{ promise_finished(job); });
    });
}
@end

// The control command dragout: a drag out of the window without a Mac mouse, for tests. The guest sees what a real one
// sends (a press, moves to the screen's right edge, the armed id, a release once it has answered), and the files go to dir.
static struct { _Atomic int busy, armed, listed, done; int x, y; char id[9], dir[1024]; } dragout; // done: 1 ready, -1 failed
static void *dragout_run(void *a) {
    (void)a;
    Screen s;
    int w = q35_screen(&s) ? s.w : 0, x = dragout.x, y = dragout.y;
    const char *what = "the guest did not answer";
    q35_point(x, y); // as the Mac's mouse does: without the USB tablet, q35_window_mouse carries only the button
    q35_window_mouse(x, y, 0, 0), usleep(200000);
    q35_window_mouse(x, y, 0, 1), usleep(200000);
    for (int k = 1; k <= 40; k++) {
        int to = x + (w - 1 - x) * k / 40;
        q35_point(to, y);
        q35_window_mouse(to, y, 0, 1), usleep(15000);
    }
    guest_drag(dragout.id);
    for (int k = 0; k < 300 && !dragout.listed; k++)
        usleep(10000);
    q35_window_mouse(-1, 0, 0, 0);
    if (!dragout.listed)
        guest_drag("");
    for (int k = 0; k < 6000 && dragout.listed && !dragout.done; k++)
        usleep(10000);
    if (dragout.listed)
        what = dragout.done ? "the guest gave up" : "timed out";
    if (dragout.done > 0 && drop_claim(dragout.id)) {
        @autoreleasepool {
            NSFileManager *fm = NSFileManager.defaultManager;
            NSString *from = [NSString stringWithFormat:@"%s/%s", drop_root(), dragout.id], *to = @(dragout.dir);
            what = "copied";
            for (NSString *name in [fm contentsOfDirectoryAtPath:from error:nil])
                if (![fm copyItemAtPath:[from stringByAppendingPathComponent:name] toPath:[to stringByAppendingPathComponent:name] error:nil])
                    what = "cannot copy (is it there already?)";
        }
        drop_discard(dragout.id);
    } else
        drop_discard_out(dragout.id);
    fprintf(stderr, "control: dragout: %d items: %s\n", dragout.listed, what);
    dragout.armed = 0, dragout.busy = 0;
    return 0;
}
void window_dragout(int x, int y, const char *dir) {
    pthread_t t;
    if (!win || drop_off() || !*dir || strlen(dir) >= sizeof dragout.dir || atomic_exchange(&dragout.busy, 1)) {
        fprintf(stderr, "control: dragout: needs a window, drag and drop on, a folder and no other dragout\n");
        return;
    }
    dragout.listed = dragout.done = 0, dragout.x = x, dragout.y = y;
    snprintf(dragout.id, sizeof dragout.id, "%08x", arc4random());
    strcpy(dragout.dir, dir);
    dragout.armed = 1;
    if (pthread_create(&t, 0, dragout_run, 0)) dragout.armed = 0, dragout.busy = 0;
    else pthread_detach(t);
}

static void receive_files(int type, NSString *list) {
    NSArray<NSString *> *lines = [list componentsSeparatedByString:@"\n"];
    NSString *batch = lines.firstObject;
    const char *root = drop_root();
    if (!root || !batch) return;
    if (dragout.armed && [batch isEqual:@(dragout.id)]) {
        if (type == GUEST_TYPE_DRAG) dragout.listed = (int)lines.count - 1;
        else dragout.done = type == GUEST_TYPE_READY ? 1 : -1;
        return;
    }
    NSURL *dir = [[NSURL fileURLWithFileSystemRepresentation:root isDirectory:YES relativeToURL:nil] URLByAppendingPathComponent:batch isDirectory:YES];
    if (type == GUEST_TYPE_READY || type == GUEST_TYPE_FAILED) {
        GuestBatch *job = waiting[batch];
        if (!job) {
            if (type == GUEST_TYPE_FAILED) drop_discard_out(batch.UTF8String); // a clipboard copy that broke off: the guest names it, so only its upload
            return;
        }
        [waiting removeObjectForKey:batch];
        job.complete = type == GUEST_TYPE_READY && drop_claim(batch.UTF8String);
        if (!job.complete) drop_discard(batch.UTF8String);
        dispatch_group_leave(job.ready);
        return;
    }
    BOOL drag = type == GUEST_TYPE_DRAG;
    void (^reject)(void) = ^{ if (drag) drop_discard_out(batch.UTF8String); }; // a guest-named id: never a claimed batch; its upload may already be running: stop and remove it
    if (drag && (![outside isEqual:batch] || captured || !(buttons & 1) || !(NSEvent.pressedMouseButtons & 1) ||
                 !dragEvent || NSPointInRect([view convertPoint:win.mouseLocationOutsideOfEventStream fromView:nil], view.bounds))) return reject();
    NSMutableArray *items = [NSMutableArray array];
    GuestBatch *job = [GuestBatch new];
    job.ready = dispatch_group_create();
    job.bid = batch;
    if (!drag && (clipboard_off() || !drop_claim(batch.UTF8String))) return drop_discard_out(batch.UTF8String);
    for (NSUInteger i = 1; i < lines.count; i++) {
        NSString *name = lines[i];
        BOOL folder = drag && [name hasPrefix:@"D"];
        if (drag) {
            if (!folder && ![name hasPrefix:@"F"]) return reject();
            name = [name substringFromIndex:1];
            if (!name.length || [name isEqual:@"."] || [name isEqual:@".."]) return reject();
        }
        NSURL *url = [dir URLByAppendingPathComponent:name isDirectory:folder];
        if (!drag) {
            BOOL isdir;
            if (![NSFileManager.defaultManager fileExistsAtPath:url.path isDirectory:&isdir]) return drop_discard(batch.UTF8String);
            [items addObject:[dir URLByAppendingPathComponent:name isDirectory:isdir]];
            continue;
        }
        GuestPromise *promise = [GuestPromise new];
        promise.source = url;
        promise.batch = job;
        UTType *content = folder ? UTTypeFolder : [UTType typeWithFilenameExtension:name.pathExtension] ?: UTTypeData;
        NSFilePromiseProvider *provider = [[NSFilePromiseProvider alloc] initWithFileType:content.identifier delegate:promise];
        provider.userInfo = promise;
        NSDraggingItem *item = [[NSDraggingItem alloc] initWithPasteboardWriter:provider];
        NSPoint p = [view convertPoint:dragEvent.locationInWindow fromView:nil];
        NSImage *icon = [NSWorkspace.sharedWorkspace iconForContentType:content];
        [item setDraggingFrame:NSMakeRect(p.x - 16, p.y - 16, 32, 32) contents:icon];
        [items addObject:item];
    }
    if (!drag) {
        NSPasteboard *pb = board();
        [pb clearContents];
        [pb writeObjects:items];
        clip_seen = pb.changeCount;
        atomic_store(&latest_cc, clip_seen);
        if (clip_batch) drop_discard(clip_batch.UTF8String);
        clip_batch = batch, clip_batch_cc = pb.changeCount;
        return;
    }
    if (!items.count) return reject();
    job.remaining = (NSInteger)items.count;
    if (!waiting) waiting = [NSMutableDictionary dictionary];
    dispatch_group_enter(job.ready);
    waiting[batch] = job;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 600 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (waiting[batch] == job) {
            [waiting removeObjectForKey:batch];
            drop_discard(batch.UTF8String); // never finished: stop the upload and free its space
            dispatch_group_leave(job.ready);
        }
    });
    NSEvent *event = dragEvent;
    outside = nil;
    dragEvent = nil;
    q35_window_mouse(-1, 0, 0, buttons &= ~1);
    dragging = job;
    [view beginDraggingSessionWithItems:items event:event source:view];
}
static void files_from_guest(int type, const char *list) {
    static _Atomic int pending;
    int counted = 0;
    if (type != GUEST_TYPE_READY && type != GUEST_TYPE_FAILED) { // completing a drag must never wait behind the FILES cap
        if (atomic_fetch_add(&pending, 1) >= 32) {
            atomic_fetch_sub(&pending, 1);
            return;
        }
        counted = 1;
    }
    char *copy = strdup(list);
    dispatch_async(dispatch_get_main_queue(), ^{
        if (copy) receive_files(type, [NSString stringWithUTF8String:copy]);
        free(copy);
        if (counted) atomic_fetch_sub(&pending, 1);
    });
}
static void release_all(void) { // focus went elsewhere: nothing may stay held down in Windows
    cancel_outside();
    cmd_clear();
    if (buttons) {
        if (captured) q35_mouse(0, 0, 0, buttons = 0);
        else q35_window_mouse(-1, 0, 0, buttons = 0);
    }
    for (int k = 0; k < 128; k++)
        key(k, 0);
}
void window_show(void);
static int no_autocapture; // SF_AUTOCAPTURE=0: a click never takes the mouse and keyboard; the machine menu still can
static int until_tools; // captured by a click while no guest tools ran (a sign-in screen): let go once they do
static void capture(BOOL on) {
    until_tools = 0;
    if (on == captured) {
        if (!on)
            cmd_clear();
        return;
    }
    if (!on)
        cmd_clear();
    if (on && buttons && q35_tablet())
        q35_window_mouse(-1, 0, 0, buttons = 0);
    captured = on;
    if (!on && !native_pointer())
        hidden_since = 0; // visibility was not tracked during capture
    if (on)
        q35_point(-1, 0);
    CGAssociateMouseAndMouseCursorPosition(!on);
    if (on)
        [NSCursor hide];
    else {
        [NSCursor unhide];
        if (buttons)
            q35_mouse(0, 0, 0, buttons = 0);
        for (int k = 0; k < 128; k++)
            key(k, 0);
    }
    title();
}
static void capture_click(void) {
    if (captured)
        return;
    capture(YES);
    until_tools = !guest_tools_connected();
    fprintf(stderr, "mouse: locked to the window%s\n", until_tools ? " until the guest tools run" : "");
}
static void capture_poll(void) {
    static double since; // when the tools began to place the pointer
    if (!captured || !until_tools || !guest_pos_ok()) {
        since = 0;
        return;
    }
    double now = CACurrentMediaTime();
    if (!since)
        since = now;
    if (now - since > 10) // no pointer to be seen: a game has it, and keeps the mouse
        until_tools = 0;
    else if (now - since > 1 && !buttons && shown()) { // after a second the tools have sent the pointer's picture
        fprintf(stderr, "mouse: let go, the guest tools run now\n");
        capture(NO);
    }
}

static NSMenu *recent_menu;
static NSString *disc_problem(NSString *path) { // nil: a disc, with an ISO 9660 or UDF descriptor from sector 16 on
    NSString *name = path.lastPathComponent;
    int fd = open(path.fileSystemRepresentation, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode)) {
        if (fd >= 0)
            close(fd);
        return [NSString stringWithFormat:@"“%@” could not be read.", name];
    }
    int ok = 0;
    for (int k = 16; k < 20 && !ok; k++) {
        char b[6];
        ok = pread(fd, b, 6, k * 2048) == 6 && (!memcmp(b + 1, "CD001", 5) || !memcmp(b + 1, "BEA01", 5) || !memcmp(b + 1, "NSR02", 5) || !memcmp(b + 1, "NSR03", 5));
    }
    close(fd);
    return ok ? nil : [NSString stringWithFormat:@"“%@” is not a disc image. Choose an .iso file. If it came in a .zip or another archive, unpack that first.", name];
}
static NSString *tools_disc(void) { // in the app's Resources, or where the project builds it
    NSString *dir = NSBundle.mainBundle.executablePath.stringByResolvingSymlinksInPath.stringByDeletingLastPathComponent;
    for (NSString *p in @[@"../Resources/driver.iso", @"driver.iso", @"../build/driver.iso"]) {
        NSString *f = [dir stringByAppendingPathComponent:p].stringByStandardizingPath;
        if ([NSFileManager.defaultManager fileExistsAtPath:f])
            return f;
    }
    return nil;
}
static void recent_save(NSString *path) {
    NSUserDefaults *d = NSUserDefaults.standardUserDefaults;
    NSMutableArray *list = [NSMutableArray new];
    [list addObject:path];
    for (id p in [d arrayForKey:@"SFRecentISOs"])
        if ([p isKindOfClass:NSString.class] && ![p isEqualToString:path] && list.count < 8)
            [list addObject:p];
    [d setObject:list forKey:@"SFRecentISOs"];
}
static void recent_fill(void) {
    if (!recent_menu)
        return;
    [recent_menu removeAllItems];
    NSFileManager *fm = NSFileManager.defaultManager;
    for (id p in [NSUserDefaults.standardUserDefaults arrayForKey:@"SFRecentISOs"]) {
        if (![p isKindOfClass:NSString.class] || ![(NSString *)p length] || ![fm fileExistsAtPath:p])
            continue;
        NSMenuItem *it = [recent_menu addItemWithTitle:p action:@selector(insertRecent:) keyEquivalent:@""];
        it.target = view;
        it.representedObject = p;
    }
    if (recent_menu.numberOfItems)
        [recent_menu addItem:NSMenuItem.separatorItem];
    NSMenuItem *clear = [recent_menu addItemWithTitle:@"Clear Menu" action:@selector(clearRecent:) keyEquivalent:@""];
    clear.target = view;
}
static NSMenu *usb_menu;
static BOOL usb_changing; // main-thread only; one operation/confirmation at a time
static void usb_fill(void) {
    UsbDevice devices[64];
    int n = usb_changing ? 0 : usb_devices(devices, 64);
    usb_menu_fill(usb_menu, view, @selector(toggleUSB:), devices, n, usb_changing);
}

static int vgpu_env(void);
@implementation View
- (void)openShare:(NSMenuItem *)sender {
    NSString *path = sender.representedObject;
    if (sender.isAlternate || (NSEvent.modifierFlags & NSEventModifierFlagOption)) {
        NSURL *url = [NSURL fileURLWithPath:path isDirectory:YES];
        [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[url]];
        return;
    }
    DavShares sh;
    char *spec = dav_shares_get();
    dav_shares_list(spec, &sh);
    free(spec);
    for (int i = 0; i < sh.n; i++)
        if ([path isEqualToString:@(sh.share[i].root)] && [sender.title isEqualToString:@(sh.share[i].vname)])
            guest_open(sh.n == 1 ? "" : sh.share[i].vname);
}
- (void)changeShare:(NSMenuItem *)sender {
    NSString *cmd;
    if (sender.representedObject)
        cmd = [@"remove " stringByAppendingString:sender.title];
    else {
        NSOpenPanel *panel = NSOpenPanel.openPanel;
        panel.canChooseFiles = NO;
        panel.canChooseDirectories = YES;
        if ([panel runModal] != NSModalResponseOK) return;
        cmd = [@"add " stringByAppendingString:panel.URL.path];
    }
    NSString *error = share_command(cmd.UTF8String, sender.representedObject);
    if (error) {
        NSAlert *alert = [NSAlert new];
        alert.messageText = @"Could not change shared folders";
        alert.informativeText = error;
        [alert runModal];
    }
}
- (void)fillShares {
    [share_menu removeAllItems];
    NSMenu *remove = [[NSMenu alloc] initWithTitle:@"Remove"];
    DavShares sh;
    char *spec = dav_shares_get();
    dav_shares_list(spec, &sh);
    free(spec);
    for (int i = 0; i < sh.n; i++) {
        NSString *name = @(sh.share[i].vname), *path = @(sh.share[i].root);
        if (!name || !path) continue;
        NSMenuItem *item = [share_menu addItemWithTitle:name action:@selector(openShare:) keyEquivalent:@""];
        item.target = self;
        item.toolTip = item.representedObject = path;
        item.enabled = guest_tools_connected();
        item = [share_menu addItemWithTitle:[@"Reveal in Finder: " stringByAppendingString:name] action:@selector(openShare:) keyEquivalent:@""];
        item.target = self;
        item.representedObject = path;
        item.keyEquivalentModifierMask = NSEventModifierFlagOption;
        item.alternate = YES;
        item.enabled = YES;
        item = [remove addItemWithTitle:name action:@selector(changeShare:) keyEquivalent:@""];
        item.target = self;
        item.representedObject = path;
    }
    if (!sh.n) [share_menu addItemWithTitle:@"No shared folders" action:nil keyEquivalent:@""].enabled = NO;
    [share_menu addItem:NSMenuItem.separatorItem];
    [share_menu addItemWithTitle:@"Add Shared Folder…" action:@selector(changeShare:) keyEquivalent:@""].target = self;
    NSMenuItem *item = [share_menu addItemWithTitle:@"Remove" action:nil keyEquivalent:@""];
    item.submenu = remove;
    item.enabled = sh.n > 0;
}
- (int)putDisc:(NSString *)path {
    NSString *why = disc_problem(path);
    int error = why ? 0 : q35_cd(path.fileSystemRepresentation);
    if (!why && !error)
        return 1;
    NSAlert *alert = [NSAlert new];
    alert.messageText = @"Could not insert CD";
    alert.informativeText = why ?: [NSString stringWithUTF8String:strerror(error)];
    [alert beginSheetModalForWindow:win completionHandler:nil];
    return 0;
}
- (void)insertPath:(NSString *)path {
    if (![self putDisc:path])
        return;
    recent_save(path);
    recent_fill();
}
- (void)insertCD:(id)sender {
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.prompt = @"Insert";
    NSMutableArray *types = [NSMutableArray array];
    for (NSString *e in @[@"iso", @"img", @"cdr", @"dmg", @"udf"]) {
        UTType *t = [UTType typeWithFilenameExtension:e];
        if (t)
            [types addObject:t];
    }
    panel.allowedContentTypes = types;
    [panel beginSheetModalForWindow:win completionHandler:^(NSModalResponse response) {
        if (response != NSModalResponseOK)
            return;
        [panel orderOut:nil]; // a message about the file would wait behind it
        [self insertPath:panel.URL.path];
    }];
}
- (void)installTools:(id)sender {
    NSString *disc = tools_disc();
    if (!disc) {
        NSAlert *alert = [NSAlert new];
        alert.messageText = @"The guest tools disc is missing";
        alert.informativeText = @"driver.iso was not found next to the emulator.";
        [alert beginSheetModalForWindow:win completionHandler:nil];
        return;
    }
    if (![self putDisc:disc])
        return;
    const char *steps = getenv("SF_TOOLS_STEPS"); // the app knows which system it is
    NSAlert *alert = [NSAlert new];
    alert.messageText = @"Install Guest Tools";
    alert.informativeText = steps && *steps ? [NSString stringWithUTF8String:steps] ?: @"" : @"The disc is in the drive. In Windows, open drive D:, right-click setup.cmd, Run as administrator, then restart Windows.";
    [alert beginSheetModalForWindow:win completionHandler:nil];
}
- (void)insertRecent:(id)sender {
    NSString *path = [sender representedObject];
    if ([path isKindOfClass:NSString.class])
        [self insertPath:path];
}
- (void)clearRecent:(id)sender {
    [NSUserDefaults.standardUserDefaults removeObjectForKey:@"SFRecentISOs"];
    recent_fill();
}
- (void)menuNeedsUpdate:(NSMenu *)menu {
    if (menu == share_menu)
        [self fillShares];
    else if (menu == recent_menu)
        recent_fill();
    else if (menu == usb_menu)
        usb_fill();
}
- (BOOL)menuHasKeyEquivalent:(NSMenu *)menu forEvent:(NSEvent *)e target:(id *)t action:(SEL *)a {
    return NO; // neither submenu has shortcuts: never rebuild them (a USB scan) to look for one
}
- (void)ejectCD:(id)sender {
    q35_cd(NULL);
}
- (void)toggleNet:(id)sender {
    q35_link(!q35_link(-1));
}
- (void)muteSound:(id)sender {
    atomic_store(&audio_muted, !atomic_load(&audio_muted));
}
- (void)toggleUSB:(NSMenuItem *)item {
    NSData *data = item.representedObject;
    if (usb_changing || ![data isKindOfClass:NSData.class] || data.length != sizeof(UsbMenuChoice)) return;
    UsbMenuChoice choice;
    [data getBytes:&choice length:sizeof choice];
    if (choice.previous.registry_id == choice.next.registry_id) return;
    BOOL attach = choice.next.registry_id != 0;
    BOOL releasing = choice.previous.registry_id != 0;
    usb_changing = YES;
    NSAlert *confirm = [NSAlert new];
    confirm.messageText = attach ? [NSString stringWithFormat:@"Connect %@?", usb_device_title(choice.next)]
                                 : [NSString stringWithFormat:@"Disconnect %@?", usb_device_title(choice.previous)];
    if (releasing && attach)
        confirm.informativeText = [NSString stringWithFormat:@"This will release %@ and connect %@ to this VM. Finish any operation or firmware update in the guest before switching.", usb_device_name(choice.previous), usb_device_name(choice.next)];
    else if (releasing)
        confirm.informativeText = @"Finish any operation or firmware update in the guest and safely remove the device before disconnecting it.";
    else
        confirm.informativeText = @"This VM will have raw read and write access to the selected device. Only connect a device you recognize and are not using in macOS.";
    if (attach && choice.next.support == USB_SUPPORT_DRIVER_PRESENT)
        confirm.informativeText = [confirm.informativeText stringByAppendingString:@" A macOS driver is matched to this device; the guest may be unable to claim its interfaces."];
    [confirm addButtonWithTitle:releasing && attach ? @"Switch Device" : attach ? @"Connect" : @"Disconnect"];
    [confirm addButtonWithTitle:@"Cancel"];
    [confirm beginSheetModalForWindow:win completionHandler:^(NSModalResponse response) {
        if (response != NSAlertFirstButtonReturn) { usb_changing = NO; return; }
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            UsbSelectResult result = usb_change(choice.previous, choice.next);
            dispatch_async(dispatch_get_main_queue(), ^{
                usb_changing = NO;
                NSString *error = usb_selection_error(result);
                if (error) {
                    NSAlert *alert = [NSAlert new];
                    alert.messageText = @"Could not change USB device";
                    alert.informativeText = error;
                    [alert beginSheetModalForWindow:win completionHandler:nil];
                }
            });
        });
    }];
}

- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent *)e { return NO; }
- (BOOL)wantsUpdateLayer { return YES; }
- (void)resetCursorRects { // Windows draws its own pointer; hide the Mac's over the window while it drives it
    if (captured)
        return;
    if (native_pointer())
        [self addCursorRect:self.bounds cursor:cur_visible && guest_cursor ? guest_cursor : transparent_cursor()];
    else if (seen && shown())
        [self addCursorRect:self.bounds cursor:transparent_cursor()];
}
// virtio-gpu (Linux): the Mac draws the guest's cursor picture itself, as for Windows' guest tools, so the pointer
// moves at the Mac's own rate (GNOME updates its cursor about 50 times a second, which looked choppy at 120 Hz).
// The guest's pointer follows the Mac's through the tools' exact placement. Picture and hotspot are taken when the
// device's cursor changes; a hidden guest cursor hides the Mac's.
static void sync_vgpu_cursor(void) {
    static u32 serial;
    static int shown = -1;
    if (!q35_has_vgpu())
        return;
    Pointer p;
    int on = q35_pointer(&p) && p.premult;
    if (on && (shown != 1 || p.serial != serial)) {
        if (shown == -1)
            fprintf(stderr, "pointer: the Mac draws the guest's cursor (virtio-gpu)\n");
        cursor_from_guest(p.w, p.h, p.hx < p.w ? p.hx : 0, p.hy < p.h ? p.hy : 0, p.p);
        serial = p.serial, shown = 1;
    } else if (!on && shown == 1) {
        cursor_from_guest(0, 0, 0, 0, NULL);
        shown = 0;
    }
}
- (void)applyScaling {
    if (!shown_w || !shown_h)
        return;
    double b = MAX(1, self.window.backingScaleFactor);
    NSSize bsz = self.bounds.size;
    double k = integer_scale && shown_w > 0 && shown_h > 0 && bsz.width > 0 && bsz.height > 0
        ? floor(MIN(bsz.width * b / shown_w, bsz.height * b / shown_h)) : 0;
    [CATransaction begin];
    CATransaction.disableActions = YES;
    if (integer_scale && k >= 1) {
        self.layer.contentsGravity = kCAGravityCenter;
        self.layer.contentsScale = b / k;
        self.layer.magnificationFilter = kCAFilterNearest;
    } else {
        double f = MIN(bsz.width * b / shown_w, bsz.height * b / shown_h);
        self.layer.contentsGravity = kCAGravityResizeAspect;
        self.layer.magnificationFilter = f == floor(f) ? kCAFilterNearest : kCAFilterLinear;
        self.layer.contentsScale = b;
    }
    [CATransaction commit];
}
- (void)drawPointer { // of our Windows driver, or virtio-gpu's when the Mac cannot draw it
    sync_vgpu_cursor();
    static int was, was_guest;
    int guest_drawn = !captured && native_pointer(); // captured: the Mac cursor is hidden, so the layer draws
    int now = !captured && shown() && !guest_drawn;
    if (now != was)
        was = now, [self.window invalidateCursorRectsForView:self];
    if (guest_drawn != was_guest) {
        was_guest = guest_drawn, [self.window invalidateCursorRectsForView:self];
        // The Mac's pointer changes at its next move otherwise, and until then there are two: its own and Windows'.
        if (!captured && (guest_drawn || now) && self.window.isKeyWindow &&
            NSPointInRect([self convertPoint:self.window.mouseLocationOutsideOfEventStream fromView:nil], self.bounds))
            [(guest_drawn && cur_visible && guest_cursor ? guest_cursor : transparent_cursor()) set];
    }
    static u32 serial;
    Pointer p;
    int on = !guest_drawn && q35_pointer(&p);
    if (!pointer) {
        if (!on)
            return;
        pointer = [CALayer layer];
        pointer.anchorPoint = CGPointZero;
        pointer.zPosition = 1;
        [self.layer addSublayer:pointer];
        self.layer.masksToBounds = YES;
    }
    [CATransaction begin];
    CATransaction.disableActions = YES;
    pointer.hidden = !on;
    if (on) {
        if (p.serial != serial) {
            serial = p.serial;
            NSData *d = [NSData dataWithBytes:p.p length:p.w * p.h * 4];
            CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            CGDataProviderRef q = CGDataProviderCreateWithCFData((__bridge CFDataRef)d);
            CGImageRef i = CGImageCreate(p.w, p.h, 8, 32, p.w * 4, cs, kCGBitmapByteOrder32Little | (p.premult ? kCGImageAlphaPremultipliedFirst : kCGImageAlphaFirst), q, 0, NO, 0);
            pointer.contents = (__bridge id)i;
            CGImageRelease(i);
            CGDataProviderRelease(q);
            CGColorSpaceRelease(cs);
        }
        NSRect pic = [self pictureIn:self.bounds.size w:cw h:ch];
        double fx = cw > 0 ? pic.size.width / cw : 0;
        double fy = ch > 0 ? pic.size.height / ch : 0;
        pointer.bounds = CGRectMake(0, 0, p.w * fx, p.h * fy);
        pointer.position = CGPointMake(pic.origin.x + p.x * fx, pic.origin.y + pic.size.height - (p.y + p.h) * fy);
    }
    [CATransaction commit];
}
- (void)tick:(id)x {
    capture_poll();
    u32 hz = q35_hz();
    u64 now = host_ns();
    // virtio-gpu has no host vblank, so Linux paces its own 60 Hz timer. Boost to 120 Hz only while virtio-gpu
    // frames are actively arriving (250 ms window); idle desktops and UEFI/Bochs boot stay at hz with the old throttle.
    int boost = screen_vgpu_boost(&scr, q35_has_vgpu(), now);
    u32 target_hz = boost && hz < 120 ? 120 : hz;
    if (dl && frame_link_hz != target_hz) {
        frame_link_hz = target_hz;
        if (@available(macOS 14.0, *))
            dl.preferredFrameRateRange = CAFrameRateRangeMake(hz, target_hz, target_hz);
    }
    u64 period = 1000000000ull / hz;
    if (!boost && frame_drawn && now - frame_last < period * 3 / 4)
        return;
    if (dl && dl.targetTimestamp > dl.timestamp)
        q35_display_tick((u64)(dl.timestamp * 1e9), (u64)((dl.targetTimestamp - dl.timestamp) * 1e9));
    if (moving || pthread_mutex_trylock(&display_mu)) return;
    frame_last = now, frame_drawn = 1;
    [self refreshDisplay];
    update_guest_cursor();
    pthread_mutex_unlock(&display_mu);
}
- (void)refreshDisplay {
    if (graphics) {
        id<MTLTexture> image = metal_latest();
        if (image) {
            if (!output) {
                output = [CAMetalLayer layer];
                output.device = image.device;
                output.pixelFormat = MTLPixelFormatBGRA8Unorm;
                output.opaque = YES;
                self.layer.contents = nil;
                [self.layer addSublayer:output];
                win.contentAspectRatio = NSMakeSize(GPU_W, GPU_H);
                [win setContentSize:NSMakeSize(GPU_W, GPU_H)];
                cw = ch = 0;
            }
            if (!win.miniaturized && (win.occlusionState & NSWindowOcclusionStateVisible)) {
                NSRect r = self.bounds;
                NSSize pixels = [self convertRectToBacking:r].size;
                if (pixels.width < 1 || pixels.height < 1) return;
                [CATransaction begin];
                CATransaction.disableActions = YES;
                output.frame = r;
                output.drawableSize = pixels;
                [CATransaction commit];
                metal_display(output, image);
            }
            return;
        }
        [output removeFromSuperlayer];
        output = nil;
    }
    Screen s;
    if (!q35_screen(&s))
        return;
    static int drawstat = -1, framestat = -1; // SF_DRAWSTAT=1 / SF_FRAMESTAT=1
    static u64 ds_since, ds_calls, ds_shown, ds_ns, ds_max;
    static u64 fs_since, fs_ticks, fs_presents, fs_dropped, fs_last_present, fs_last_seq;
    static u64 fs_gap_sum, fs_gap_max, fs_gap_n, fs_b0, fs_b1, fs_b2, fs_b3;
    static u64 fs_lat_sum, fs_lat_max, fs_lat_n, fs_draw_sum, fs_draw_max;
    if (drawstat < 0) drawstat = getenv("SF_DRAWSTAT") && *getenv("SF_DRAWSTAT") == '1';
    if (framestat < 0) framestat = getenv("SF_FRAMESTAT") && *getenv("SF_FRAMESTAT") == '1';
    u64 ds_t0 = 0;
    if (drawstat || framestat) {
        ds_t0 = host_ns();
        if (drawstat) {
            if (!ds_since) ds_since = ds_t0;
            if (ds_t0 - ds_since >= 1000000000ull) {
                fprintf(stderr, "draw: %llu ticks, %llu pictures shown, %.1f ms on the main thread for them (max %.2f ms)\n", ds_calls, ds_shown, ds_ns / 1e6, ds_max / 1e6);
                ds_since = ds_t0 = host_ns(), ds_calls = ds_shown = ds_ns = ds_max = 0;
            }
            ds_calls++;
        }
        if (framestat) {
            if (!fs_since) fs_since = ds_t0;
            if (ds_t0 - fs_since >= 1000000000ull) {
                double gavg = fs_gap_n ? (fs_gap_sum / (double)fs_gap_n) / 1e6 : 0;
                double lavg = fs_lat_n ? (fs_lat_sum / (double)fs_lat_n) / 1e6 : 0;
                double davg = fs_presents ? (fs_draw_sum / (double)fs_presents) / 1e6 : 0;
                fprintf(stderr, "framestat: %llu presents (%llu ticks, %llu dropped_flushes), gap avg %.1f max %.1f ms [<20:%llu 20-40:%llu 40-80:%llu >80:%llu], flush->screen avg %.1f max %.1f ms, draw avg %.2f max %.2f ms\n",
                    fs_presents, fs_ticks, fs_dropped, gavg, fs_gap_max / 1e6, fs_b0, fs_b1, fs_b2, fs_b3, lavg, fs_lat_max / 1e6, davg, fs_draw_max / 1e6);
                fs_since = ds_t0, fs_ticks = fs_presents = fs_dropped = 0;
                fs_gap_sum = fs_gap_max = fs_gap_n = fs_b0 = fs_b1 = fs_b2 = fs_b3 = 0;
                fs_lat_sum = fs_lat_max = fs_lat_n = fs_draw_sum = fs_draw_max = 0;
            }
            fs_ticks++;
        }
    }
    static int following;
    if (q35_follows() && !following) { // our driver: Windows takes the window's size, whatever it is
        following = 1;
        win.contentResizeIncrements = NSMakeSize(1, 1); // and no fixed aspect
        if (restore_size.width > 0 && !(win.styleMask & NSWindowStyleMaskFullScreen)) // SF_WINSTATE: boot screens resized the window meanwhile
            [win setContentSize:restore_size], [win center];
        q35_native_due();
        [self sizeToWindow];
    } else if (following && q35_native_due())
        [self sizeToWindow];
    int resized = 0;
    const u8 *src_base = NULL;
    size_t src_pitch = 0;
    if (s.w != cw || s.h != ch) {
        cw = s.w, ch = s.h;
        if (!following) {
            NSSize v = win.screen.visibleFrame.size;
            double f = MIN(1, MIN(v.width / cw, (v.height - 40) / ch));
            win.contentAspectRatio = NSMakeSize(cw, ch);
            [win setContentSize:NSMakeSize(cw * f, ch * f)];
        }
    }
    [self drawPointer];
    if (!screen_prepare(&scr, &s, host_ns(), &src_base, &src_pitch, &resized))
        return;
    (void)resized;
    static CGColorSpaceRef cs;
    if (!cs)
        cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    // The picture goes to Core Animation in an IOSurface, which it shows as it is: no image to build and no upload
    // per frame. Four surfaces in turn, so the one being written is never the one on screen or queued in WindowServer.
    enum { NSURF = 4 };
    static IOSurfaceRef surf[NSURF];
    static int sw, sh, sn;
    if (sw != cw || sh != ch) {
        for (int k = 0; k < NSURF; k++)
            if (surf[k]) CFRelease(surf[k]), surf[k] = NULL;
        sw = cw, sh = ch;
        NSDictionary *props = @{(id)kIOSurfaceWidth: @(cw), (id)kIOSurfaceHeight: @(ch), (id)kIOSurfaceBytesPerElement: @4,
                                (id)kIOSurfacePixelFormat: @((u32)'BGRA')};
        CFPropertyListRef space = CGColorSpaceCopyPropertyList(cs);
        for (int k = 0; k < NSURF; k++) {
            surf[k] = IOSurfaceCreate((__bridge CFDictionaryRef)props);
            if (surf[k] && space) IOSurfaceSetValue(surf[k], kIOSurfaceColorSpace, space);
        }
        if (space) CFRelease(space);
    }
    IOSurfaceRef out = NULL; // the next one nobody is showing; all busy: the image fallback
    for (int j = 1; j <= NSURF && !out; j++)
        if (surf[(sn + j) % NSURF] && !IOSurfaceIsInUse(surf[(sn + j) % NSURF]))
            sn = (sn + j) % NSURF, out = surf[sn];
    id contents = nil;
    CGImageRef i = NULL;
    CGDataProviderRef p = NULL;
    if (out && !IOSurfaceLock(out, 0, NULL)) {
        u8 *base = IOSurfaceGetBaseAddress(out);
        size_t stride = IOSurfaceGetBytesPerRow(out);
#if defined(__aarch64__)
        uint32x4_t alpha = vdupq_n_u32(0xff000000u);
#endif
        for (int y = 0; y < ch; y++) { // the fourth byte is padding (X8) in a guest's picture: opaque here, as the image was
            const u32 *src = (const u32 *)(src_base + (size_t)y * src_pitch);
            u32 *dst = (u32 *)(base + y * stride);
            int x = 0;
#if defined(__aarch64__)
            for (; x + 16 <= cw; x += 16) {
                uint32x4_t v0 = vorrq_u32(vld1q_u32(src + x + 0), alpha);
                uint32x4_t v1 = vorrq_u32(vld1q_u32(src + x + 4), alpha);
                uint32x4_t v2 = vorrq_u32(vld1q_u32(src + x + 8), alpha);
                uint32x4_t v3 = vorrq_u32(vld1q_u32(src + x + 12), alpha);
                vst1q_u32(dst + x + 0, v0);
                vst1q_u32(dst + x + 4, v1);
                vst1q_u32(dst + x + 8, v2);
                vst1q_u32(dst + x + 12, v3);
            }
#endif
            for (; x < cw; x++)
                dst[x] = src[x] | 0xff000000u;
        }
        IOSurfaceUnlock(out, 0, NULL);
        contents = (__bridge id)out;
    } else { // no surface: the picture as an image, as before
        if (s.seq) {
            if (!screen_ensure_copy(&scr, cw, ch, 0))
                return;
            scr.copy_w = scr.copy_h = 0;
            for (int y = 0; y < ch; y++)
                memcpy(scr.copy + (size_t)y * cw * 4, src_base + (size_t)y * src_pitch, (size_t)cw * 4);
        }
        NSData *d = [NSData dataWithBytes:scr.copy length:(size_t)cw * ch * 4];
        p = CGDataProviderCreateWithCFData((__bridge CFDataRef)d);
        i = CGImageCreate(cw, ch, 8, 32, cw * 4, cs, kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst, p, 0, NO, 0);
        contents = (__bridge id)i;
    }
    if (shown_w != cw || shown_h != ch) {
        shown_w = cw, shown_h = ch;
        [self applyScaling];
    }
    [CATransaction begin];
    CATransaction.disableActions = YES;
    self.layer.contents = contents;
    self.layer.opaque = YES;
    [CATransaction commit];
    if (i) CGImageRelease(i);
    if (p) CGDataProviderRelease(p);
    if (drawstat || framestat) {
        u64 now = host_ns(), dt = now - ds_t0;
        if (drawstat) {
            ds_shown++, ds_ns += dt;
            if (dt > ds_max) ds_max = dt;
        }
        if (framestat) {
            fs_presents++;
            fs_draw_sum += dt;
            if (dt > fs_draw_max) fs_draw_max = dt;
            if (s.seq && fs_last_seq && s.seq > fs_last_seq + 1)
                fs_dropped += s.seq - fs_last_seq - 1;
            if (s.seq) fs_last_seq = s.seq;
            if (fs_last_present) {
                u64 gap = now - fs_last_present;
                if (gap < 2000000000ull) {
                    fs_gap_sum += gap, fs_gap_n++;
                    if (gap > fs_gap_max) fs_gap_max = gap;
                    if (gap < 20000000ull) fs_b0++;
                    else if (gap < 40000000ull) fs_b1++;
                    else if (gap < 80000000ull) fs_b2++;
                    else fs_b3++;
                }
            }
            fs_last_present = now;
            if (s.flush_ns && now >= s.flush_ns) {
                u64 lat = now - s.flush_ns;
                fs_lat_sum += lat, fs_lat_n++;
                if (lat > fs_lat_max) fs_lat_max = lat;
            }
        }
    }
}
static int fs_anim; // full-screen transition: windowDidEnter/ExitFullScreen sends the final size
static NSTimer *resize_timer;
static void cancel_resize_timer(void) { [resize_timer invalidate]; resize_timer = nil; }
- (void)sizeToWindow {
    if (q35_follows()) {
        double f = retina ? MAX(1, self.window.backingScaleFactor) : 1;
        q35_native((int)(self.bounds.size.width * f), (int)(self.bounds.size.height * f), (int)(f * 100));
    }
    update_guest_cursor();
}
static NSSize restore_size; // the size SF_WINSTATE asked for, put back once our driver follows the window
static void save_winstate(void) { // SF_WINSTATE (Essplode: the machine folder's window.txt): "W H F", the windowed content size and full screen
    const char *path = getenv("SF_WINSTATE");
    if (!path || !*path || !win || moving)
        return;
    static int w, h;
    int fs = (win.styleMask & NSWindowStyleMaskFullScreen) != 0;
    if (!fs) {
        NSSize c = [win contentRectForFrameRect:win.frame].size;
        w = (int)c.width, h = (int)c.height;
    }
    if (w < 400 || h < 300) // full screen before any windowed size was seen: keep the stored one
        sscanf([[NSString stringWithContentsOfFile:@(path) encoding:NSUTF8StringEncoding error:nil] UTF8String] ?: "", "%d %d", &w, &h);
    if (w < 400 || h < 300)
        return;
    [[NSString stringWithFormat:@"%d %d %d\n", w, h, fs] writeToFile:@(path) atomically:YES encoding:NSUTF8StringEncoding error:nil];
}
- (void)windowDidEndLiveResize:(NSNotification *)n { // an animated setFrame ends with this too
    if (moving)
        return;
    [self sizeToWindow];
    save_winstate();
}
- (void)windowDidResize:(NSNotification *)n { // zoom, tiling: debounce so animations do not flood the guest
    if (win.inLiveResize || fs_anim || moving)
        return;
    cancel_resize_timer();
    resize_timer = [NSTimer scheduledTimerWithTimeInterval:0.15 repeats:NO block:^(NSTimer *t) {
        resize_timer = nil;
        [self sizeToWindow];
        save_winstate();
    }];
}
- (void)windowWillEnterFullScreen:(NSNotification *)n { fs_anim = 1; cancel_resize_timer(); }
- (void)windowWillExitFullScreen:(NSNotification *)n { fs_anim = 1; cancel_resize_timer(); }
- (void)windowDidEnterFullScreen:(NSNotification *)n { fs_anim = 0; [self sizeToWindow]; save_winstate(); }
- (void)windowDidExitFullScreen:(NSNotification *)n { fs_anim = 0; [self sizeToWindow]; save_winstate(); }
- (void)windowDidFailToEnterFullScreen:(NSWindow *)w { fs_anim = 0; }
- (void)windowDidFailToExitFullScreen:(NSWindow *)w { fs_anim = 0; }
- (void)setFrameSize:(NSSize)s {
    [super setFrameSize:s];
    [self applyScaling];
}
- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    [self applyScaling];
}
- (void)windowDidChangeScreen:(NSNotification *)n { [self sizeToWindow]; }
- (void)windowDidChangeBackingProperties:(NSNotification *)n { [self sizeToWindow]; [self applyScaling]; } // NSWindowDidChangeBackingPropertiesNotification: the scale changed (a Retina screen gained or lost): re-ask at the new scale
- (void)keyDown:(NSEvent *)e {
    if (cmd_down && (captured || keys_pc))
        cmd_use();
    if (!e.isARepeat || down[e.keyCode & 127])
        key(e.keyCode, 1);
}
- (void)keyUp:(NSEvent *)e { key(e.keyCode, 0); }
- (BOOL)performKeyEquivalent:(NSEvent *)e { // with the mouse, the guest has the Command key too
    if (e.type == NSEventTypeKeyDown && (e.modifierFlags & NSEventModifierFlagControl) && (e.modifierFlags & NSEventModifierFlagCommand) && [e.charactersIgnoringModifiers.lowercaseString isEqualToString:@"f"])
        return NO; // Control-Command-F is the Mac's Enter Full Screen (View menu), captured or not: never the guest's
    if (!captured && e.type == NSEventTypeKeyDown && (e.modifierFlags & NSEventModifierFlagCommand) && self.window.isKeyWindow) {
        unsigned short k = e.keyCode;
        NSString *c = e.charactersIgnoringModifiers.lowercaseString; // by letter, not key position (AZERTY, Dvorak)
        cmd_used = 1;
        // Command-Q and Command-H stay the Mac's
        if ([c isEqualToString:@"q"] || [c isEqualToString:@"h"] || k >= 128 || !keys[k])
            return NO;
        if (!keys_pc) { // Command+key is Control+key in Windows (copy, paste, undo, save...), as Mac users expect
            int had = down[0x3b]; // Control already held by hand stays held
            if (!had)
                key(0x3b, 1);
            key(k, 1), key(k, 0);
            if (!had)
                key(0x3b, 0);
            return YES;
        }
        if (!cmd_down)
            cmd_down = 1, cmd_side = 0x37;
        cmd_use();
        key(k, 1), key(k, 0);
        return YES;
    }
    if (!captured || e.type != NSEventTypeKeyDown)
        return NO;
    if (e.modifierFlags & NSEventModifierFlagCommand) {
        if (!cmd_down)
            cmd_down = 1, cmd_side = 0x37;
        cmd_use();
    }
    [self keyDown:e];
    if (e.modifierFlags & NSEventModifierFlagCommand) // no keyUp comes while Command is down
        key(e.keyCode, 0);
    return YES;
}
- (void)flagsChanged:(NSEvent *)e {
    static const struct { int k; NSUInteger f; } m[] = {{0x38, 2}, {0x3c, 4}, {0x3b, 1}, {0x3e, 0x2000}, {0x3a, 0x20}, {0x3d, 0x40}, {0x37, 8}, {0x36, 0x10}};
    static double cmd_start;
    NSUInteger f = e.modifierFlags;
    if (cmd_down && e.keyCode != cmd_side)
        cmd_used = 1;
    if (captured && (f & release_flags) == release_flags) {
        capture(NO);
        return;
    }
    if (e.keyCode == 0x39) { // Caps Lock: macOS tells only of the change
        key(0x39, 1), key(0x39, 0);
        return;
    }
    if (e.keyCode == 0x37 || e.keyCode == 0x36) { // Command alone, pressed and let go: the Windows key (Start)
        int on = (f & (e.keyCode == 0x37 ? 8 : 0x10)) != 0;
        NSUInteger other = f & (NSEventModifierFlagShift | NSEventModifierFlagControl | NSEventModifierFlagOption);
        if (on && !cmd_down) {
            cmd_down = 1, cmd_used = other != 0, cmd_sent = 0, cmd_side = e.keyCode, cmd_start = e.timestamp;
        } else if (!on && cmd_down && (e.keyCode == cmd_side || !(f & 0x18))) { // ignore releasing the other Command while the first is still held
            if (cmd_sent)
                key(cmd_side, 0);
            else if (!cmd_used && !other && CGEventSourceSecondsSinceLastEventType(kCGEventSourceStateHIDSystemState, kCGEventKeyDown) >=
                                  NSProcessInfo.processInfo.systemUptime - cmd_start)
                key(!captured && !keys_pc ? 0x37 : cmd_side, 1), key(!captured && !keys_pc ? 0x37 : cmd_side, 0);
            cmd_down = cmd_used = cmd_sent = 0;
        }
        return;
    }
    for (int i = 0; i < 8; i++)
        if (m[i].k == e.keyCode && (captured || (m[i].k != 0x37 && m[i].k != 0x36)))
            key(e.keyCode, (f & m[i].f) != 0);
}
- (NSRect)pictureIn:(NSSize)size w:(int)cw h:(int)ch {
    if (cw <= 0 || ch <= 0 || size.width <= 0 || size.height <= 0)
        return NSMakeRect(0, 0, size.width, size.height);
    double b = MAX(1, self.window.backingScaleFactor);
    if (integer_scale) {
        double k = floor(MIN(size.width * b / cw, size.height * b / ch));
        if (k >= 1) {
            double w = cw * k / b, h = ch * k / b;
            return NSMakeRect((size.width - w) / 2, (size.height - h) / 2, w, h);
        }
    }
    double f = MIN(size.width / cw, size.height / ch);
    return NSMakeRect((size.width - cw * f) / 2, (size.height - ch * f) / 2, cw * f, ch * f);
}
- (void)position:(NSPoint)location x:(int *)px y:(int *)py {
    if (cw && ch) { // put Windows' pointer under the Mac's (steering does nothing until our driver shows it)
        NSPoint l = [self convertPoint:location fromView:nil];
        NSSize b = self.bounds.size;
        int inside = l.x >= 0 && l.y >= 0 && l.x < b.width && l.y < b.height;
        if (b.width > 0 && b.height > 0 && (inside || buttons)) { // outside the window Windows' pointer stays put, unless dragging
            NSRect pic = [self pictureIn:b w:cw h:ch]; // the picture is shown in the view: map into it, not the letterbox
            double fw = pic.size.width, fh = pic.size.height, ox = pic.origin.x, oy = pic.origin.y;
            int x = (int)((l.x - ox) * cw / fw), y = (int)((oy + fh - l.y) * ch / fh);
            *px = x < 0 ? 0 : x >= cw ? cw - 1 : x;
            *py = y < 0 ? 0 : y >= ch ? ch - 1 : y;
        }
    }
}
- (void)pointAt:(NSPoint)location {
    int x = -1, y = 0;
    [self position:location x:&x y:&y];
    if (x >= 0) q35_point(x, y);
}
- (void)windowMouse:(NSEvent *)e wheel:(int)wheel buttons:(int)next {
    int x = -1, y = 0;
    [self position:e.locationInWindow x:&x y:&y]; // compute unconditionally to avoid TOCTOU with q35_window_mouse
    q35_window_mouse(x, y, wheel, buttons = next);
}
- (void)windowDidBecomeKey:(NSNotification *)n {
    if (!captured)
        [self pointAt:self.window.mouseLocationOutsideOfEventStream];
    [self.window invalidateCursorRectsForView:self];
}
- (void)button:(int)b on:(int)on event:(NSEvent *)e {
    if (cmd_down)
        cmd_used = 1; // Command-click is not a press of the Windows key
    if (!captured) {
        int visible = shown();
        if (on && !visible && !no_autocapture && (!seen || CACurrentMediaTime() - hidden_since >= 0.5)) {
            capture_click();
            return;
        }
        if (!seen)
            return;
        if (on)
            [self pointAt:e.locationInWindow];
        if (on)
            cmd_use();
        [self windowMouse:e wheel:0 buttons:(on ? buttons | b : buttons & ~b)];
        return;
    }
    if (on)
        cmd_use();
    q35_mouse(0, 0, 0, buttons = on ? buttons | b : buttons & ~b);
}
- (void)moved:(NSEvent *)e {
    if (!captured) {
        shown();
        [self pointAt:e.locationInWindow];
        return;
    }
    fx += e.deltaX, fy -= e.deltaY;
    int x = fx, y = fy;
    fx -= x, fy -= y;
    q35_mouse(x, y, 0, buttons);
}
- (void)mouseDown:(NSEvent *)e { [self button:1 on:1 event:e]; }
- (void)mouseUp:(NSEvent *)e { cancel_outside(); [self button:1 on:0 event:e]; }
- (void)rightMouseDown:(NSEvent *)e { [self button:2 on:1 event:e]; }
- (void)rightMouseUp:(NSEvent *)e { [self button:2 on:0 event:e]; }
- (void)otherMouseDown:(NSEvent *)e { [self button:4 on:1 event:e]; }
- (void)otherMouseUp:(NSEvent *)e { [self button:4 on:0 event:e]; }
- (void)mouseMoved:(NSEvent *)e { [self moved:e]; }
- (void)mouseDragged:(NSEvent *)e {
    [self moved:e];
    if (captured || !(buttons & 1) || drop_off() || NSPointInRect([self convertPoint:e.locationInWindow fromView:nil], self.bounds)) {
        cancel_outside();
        return;
    }
    dragEvent = e;
    if (!outside) {
        outside = [NSString stringWithFormat:@"%08x", arc4random()];
        guest_drag(outside.UTF8String);
    }
}
- (NSDragOperation)draggingSession:(NSDraggingSession *)session sourceOperationMaskForDraggingContext:(NSDraggingContext)context {
    return context == NSDraggingContextOutsideApplication ? NSDragOperationCopy : NSDragOperationNone;
}
- (void)draggingSession:(NSDraggingSession *)session endedAtPoint:(NSPoint)p operation:(NSDragOperation)op {
    GuestBatch *job = dragging;
    dragging = nil;
    if (!job || op != NSDragOperationNone) return; // dropped: each promise frees its share when written
    if (waiting[job.bid] == job) { // cancelled while Windows still uploads: stop it
        [waiting removeObjectForKey:job.bid];
        dispatch_group_leave(job.ready);
    }
    drop_discard(job.bid.UTF8String);
}
- (void)rightMouseDragged:(NSEvent *)e { [self moved:e]; }
- (void)otherMouseDragged:(NSEvent *)e { [self moved:e]; }
- (void)scrollWheel:(NSEvent *)e {
    static double w;
    w += e.hasPreciseScrollingDeltas ? e.scrollingDeltaY / 20 : e.scrollingDeltaY;
    int n = w;
    w -= n;
    if ((captured || seen) && n) {
        if (cmd_down && (captured || keys_pc))
            cmd_use();
        if (captured) q35_mouse(0, 0, -n, buttons);
        else [self windowMouse:e wheel:-n buttons:buttons];
    }
}
- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)info {
    if (drop_off())
        return NSDragOperationNone;
    static int told;
    if (!told++) fprintf(stderr, "drop: a drag entered the window\n");
    return [[[info draggingPasteboard] types] containsObject:NSPasteboardTypeFileURL] ? NSDragOperationCopy : NSDragOperationNone;
}
- (BOOL)performDragOperation:(id<NSDraggingInfo>)info {
    if (drop_off())
        return NO;
    NSPasteboard *pb = info.draggingPasteboard;
    NSArray<NSString *> *paths = file_paths(pb);
    fprintf(stderr, "drop: %lu item(s) from the Mac\n", (unsigned long)paths.count);
    if (!paths.count)
        return NO;
    NSPoint loc = [self convertPoint:info.draggingLocation fromView:nil];
    NSSize size = self.bounds.size;
    if (size.width <= 0 || size.height <= 0)
        return NO;
    NSRect fit = [self pictureIn:size w:cw h:ch]; // the picture is shown in the view: map into the picture, not the letterbox
    int x = MAX(0, MIN(65535, (loc.x - fit.origin.x) * 65536 / fit.size.width));
    int y = MAX(0, MIN(65535, (fit.origin.y + fit.size.height - loc.y) * 65536 / fit.size.height));
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        const char **cpaths = malloc(paths.count * sizeof *cpaths);
        if (!cpaths)
            return;
        for (NSUInteger i = 0; i < paths.count; i++)
            cpaths[i] = [paths[i] UTF8String];
        char *list = drop_stage(cpaths, (int)paths.count);
        free(cpaths);
        if (!list)
            fprintf(stderr, "drop: nothing could be staged (%s)\n", drop_root() ? "copies failed" : "no staging folder");
        else
            fprintf(stderr, "drop: staged for the guest tools%s\n", guest_tools_connected() ? "" : ", which are not connected");
        if (list) {
            char *msg;
            if (asprintf(&msg, "%d %d\n%s", x, y, list) >= 0)
                guest_drop_set(msg), free(msg);
            else { // the guest will never say DONE for a batch it never saw: free it here (list starts with the 7-byte batch id)
                char id[8] = {0};
                memcpy(id, list, 7);
                drop_done(id);
            }
            free(list);
        }
    });
    return YES;
}
- (void)applicationDidResignActive:(NSNotification *)n { capture(NO), release_all(), pads_active(0); }
- (void)applicationDidBecomeActive:(NSNotification *)n {
    pads_active(1);
    if (inside && host_ns() - inside_since > 3000000000ull) // chosen with Command-Tab; not the start itself
        window_show();
}
- (BOOL)applicationShouldHandleReopen:(NSApplication *)a hasVisibleWindows:(BOOL)visible { // the Dock icon
    if (!inside)
        return YES;
    window_show();
    return NO;
}
- (void)windowDidResignKey:(NSNotification *)n { capture(NO), release_all(); }
- (void)enterFullScreen:(id)x {
    if (!(win.styleMask & NSWindowStyleMaskFullScreen))
        [win toggleFullScreen:x];
}
- (BOOL)validateMenuItem:(NSMenuItem *)item {
    if (item.action == @selector(suspend:)) {
        const char *sf = getenv("SF_SUSPEND"); // Essplode: empty for a machine that cannot; without it the file is named after the disk
        return !sf || *sf;
    }
    if (item.action == @selector(muteSound:)) {
        int on = q35_audio();
        item.state = on && atomic_load(&audio_muted) ? NSControlStateValueOn : NSControlStateValueOff;
        return on;
    }
    if (item.action == @selector(toggleNet:)) {
        int on = q35_network();
        item.state = on && q35_link(-1) ? NSControlStateValueOn : NSControlStateValueOff;
        return on;
    }
    return item.action != @selector(enterFullScreen:) || !(win.styleMask & NSWindowStyleMaskFullScreen);
}
// Not on this thread: it holds the devices' lock until the process ends, and the window still has to move then.
static void suspend_soon(void) { dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ machine_suspend(NULL); }); }
- (void)suspend:(id)x { suspend_soon(); }
- (void)captureInput:(id)x { capture(YES); }
- (void)restart:(id)x {
    capture(NO);
    NSAlert *q = [NSAlert new];
    q.messageText = @"Restart the machine?";
    q.informativeText = vgpu_env() ? @"This is like pressing a reset button: anything not saved in the guest is lost. To restart cleanly, use Restart in the system's own power menu."
                                    : @"This is like pressing a reset button: anything not saved in the guest is lost. To restart cleanly, use Restart in Windows' Start menu.";
    [q addButtonWithTitle:@"Restart"];
    [q addButtonWithTitle:@"Cancel"];
    if ([q runModal] == NSAlertFirstButtonReturn)
        pc_reset(), hv_kick(); // the machine's loop sees pc_resets and starts over
}
static int vgpu_env(void) { // Linux machines get the virtio-gpu display (Essplode sets VGPU=1)
    const char *v = getenv("VGPU");
    return v && !strcmp(v, "1");
}
- (void)shutDown:(id)x {
    capture(NO);
    NSAlert *q = [NSAlert new];
    q.messageText = @"Shut down the machine?";
    q.informativeText = vgpu_env() ? @"The system shuts down as from its own power menu, and the window closes when it is done."
                                   : @"Windows shuts down as from its Start menu, and the window closes when it is done.";
    [q addButtonWithTitle:@"Shut Down"];
    [q addButtonWithTitle:@"Cancel"];
    if ([q runModal] == NSAlertFirstButtonReturn)
        pc_power_button();
}
- (BOOL)windowShouldClose:(id)w {
    capture(NO);
    int can_suspend = getenv("SF_SUSPEND") && *getenv("SF_SUSPEND");
    NSAlert *q = [NSAlert new];
    q.messageText = @"Close the machine?";
    q.informativeText = can_suspend ? (vgpu_env() ? @"Suspend keeps everything open exactly as it is and picks up there next time. Shut Down shuts the system down as from its own power menu."
                                                  : @"Suspend keeps everything open exactly as it is and picks up there next time. Shut Down closes Windows as from its Start menu.")
                                    : vgpu_env() ? @"The system shuts down as from its own power menu, and the window closes when it is done."
                                                 : @"Windows shuts down as from its Start menu, and the window closes when it is done.";
    NSButton *first = [q addButtonWithTitle:can_suspend ? @"Suspend" : @"Shut Down"];
    (void)first;
    [q addButtonWithTitle:@"Cancel"];
    if (can_suspend)
        [q addButtonWithTitle:@"Shut Down"];
    [q addButtonWithTitle:@"Turn Off Now"];
    NSModalResponse r = [q runModal];
    if (can_suspend) {
        if (r == NSAlertFirstButtonReturn)
            suspend_soon();
        else if (r == NSAlertThirdButtonReturn)
            pc_power_button();
        else if (r == NSAlertThirdButtonReturn + 1)
            pc_stop(0), hv_kick();
    } else if (r == NSAlertFirstButtonReturn)
        pc_power_button();
    else if (r == NSAlertThirdButtonReturn)
        pc_stop(0), hv_kick();
    return NO;
}
- (NSApplicationTerminateReply)applicationShouldTerminate:(id)a {
    capture(NO);
    NSAlert *q = [NSAlert new];
    q.messageText = @"Turn the machine off?";
    q.informativeText = @"This is like pulling the plug: the guest does not get to save anything.";
    [q addButtonWithTitle:@"Cancel"];
    [q addButtonWithTitle:@"Turn Off"];
    if ([q runModal] == NSAlertSecondButtonReturn)
        pc_stop(0), hv_kick(); // the machine's thread ends the process
    return NSTerminateCancel;
}
@end

// SF_PICTURE names a file in which Essplode keeps where on the screen it shows this machine's picture: "X Y W H PID", from the
// bottom left like NSWindow's frames. The window grows out of it and goes back into it. Only when that place really shows
// Essplode: a window that comes out of another app's looks lost.
static int picture_pid; // whose window it is
static int picture_spot(NSRect *r) { // 1: in view, -1: there, but under another app's window, 0: no
    const char *path = getenv("SF_PICTURE");
    double x, y, w, h;
    int pid;
    NSString *t = path && *path ? [NSString stringWithContentsOfFile:@(path) encoding:NSUTF8StringEncoding error:nil] : nil;
    if (!t || sscanf(t.UTF8String, "%lf %lf %lf %lf %d", &x, &y, &w, &h, &pid) != 5 || !(w >= 100 && w < 20000 && h >= 60 && h < 20000) ||
        pid <= 1 || kill(pid, 0) || !NSScreen.screens.count)
        return 0;
    CGPoint mid = CGPointMake(x + w / 2, NSScreen.screens[0].frame.size.height - (y + h / 2)); // the window list counts from the top
    int covered = 0;
    NSArray *list = CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID));
    for (NSDictionary *d in list) { // front to back
        CGRect b;
        int owner = [d[(id)kCGWindowOwnerPID] intValue];
        if (owner == getpid() || [d[(id)kCGWindowLayer] intValue] || [d[(id)kCGWindowAlpha] doubleValue] <= 0 ||
            !CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)d[(id)kCGWindowBounds], &b) || !CGRectContainsPoint(b, mid))
            continue;
        if (owner != pid) {
            covered = 1;
            continue;
        }
        *r = NSMakeRect(x, y, w, h);
        picture_pid = pid;
        return covered ? -1 : 1;
    }
    return 0;
}
static void move_window(NSRect to, double seconds, void (^done)(void)) { // the guest hears nothing of the sizes on the way
    moving = 1;
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext *c) {
        c.duration = seconds;
        c.timingFunction = [CAMediaTimingFunction functionWithControlPoints:0.3 :0.0 :0.15 :1.0];
        [win.animator setFrame:to display:YES];
    } completionHandler:done];
}
static void open_window(View *v, int background, int fs) {
    NSRect from;
    int grow = fs < 1 && picture_spot(&from) > 0; // asked again: it may have moved or been covered meanwhile
    NSRect to = win.frame;
    moving = grow;
    cancel_resize_timer();
    if (grow) {
        if (!pthread_mutex_trylock(&display_mu)) { // the size of the boot screen first, or the window would jump to it afterwards
            [v refreshDisplay];
            pthread_mutex_unlock(&display_mu);
        }
        [win center];
        to = win.frame;
        [win setFrame:from display:YES];
    }
    if (background) [win orderFront:nil];
    else [win makeKeyAndOrderFront:nil];
    if (!background) [NSApp activateIgnoringOtherApps:YES];
    if (fs >= 1 && !(win.styleMask & NSWindowStyleMaskFullScreen))
        [win toggleFullScreen:nil];
    if (grow)
        move_window(to, 0.42, ^{
            moving = 0;
            [v sizeToWindow];
        });
}
// The window stays inside: Essplode shows the screen in its picture and has a button for the window. Nothing opens by itself.
static Live *live;
static NSTimer *live_timer;
static int inside_bg, inside_fs;
static void live_tick(void) {
    static u8 *shot;
    Screen s;
    if (!live || !live_wanted(live, host_ns()) || pthread_mutex_trylock(&display_mu)) // the lock: not while a suspend saves the machine
        return;
    if (graphics && (shot || (shot = malloc(GPU_W * GPU_H * 4))) && metal_snapshot(shot))
        live_put(live, shot, GPU_W, GPU_H, GPU_W * 4);
    else if (q35_screen(&s))
        live_put(live, s.p, s.w, s.h, s.pitch);
    pthread_mutex_unlock(&display_mu);
}
static void stay_inside(int background, int fs) {
    if (!(live = live_open())) { // Essplode could not show it
        open_window(view, background, fs);
        return;
    }
    inside = moving = 1, inside_since = host_ns();
    inside_bg = background, inside_fs = fs;
    atexit_b(^{ if (inside) live_close(NULL); });
    live_timer = [NSTimer timerWithTimeInterval:1 / 30. repeats:YES block:^(NSTimer *t) { live_tick(); }];
    live_timer.tolerance = 0.004;
    [NSRunLoop.mainRunLoop addTimer:live_timer forMode:NSRunLoopCommonModes];
}
void window_show(void) {
    dispatch_async(dispatch_get_main_queue(), ^{
        if (inside) {
            inside = moving = 0;
            [live_timer invalidate], live_timer = nil;
            live_close(live), live = NULL;
            open_window(view, inside_bg, inside_fs);
        } else if (win.visible || win.miniaturized) { // else it is about to open
            if (win.miniaturized)
                [win deminiaturize:nil];
            [win makeKeyAndOrderFront:nil];
            [NSApp activateIgnoringOtherApps:YES];
        }
    });
}
void window_away(void) { // the machine is off or suspended: back into Essplode's picture before the process ends
    dispatch_semaphore_t gone = dispatch_semaphore_create(0);
    void (^away)(void) = ^{
        NSRect to;
        int spot = 0;
        if (!win || !win.visible || win.miniaturized || (win.styleMask & NSWindowStyleMaskFullScreen) || fs_anim || moving || !(spot = picture_spot(&to)) ||
            (spot < 0 && !NSApp.isActive)) { // under another app, and that is where the user is
            dispatch_semaphore_signal(gone);
            return;
        }
        cancel_resize_timer();
        if (spot < 0) { // the user leaves this window for Essplode's: bring that one up, under this one
            NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:picture_pid];
            if (app) {
                win.level = NSFloatingWindowLevel;
                if (@available(macOS 14.0, *)) {
                    [NSApp yieldActivationToApplication:app];
                    [app activateFromApplication:NSRunningApplication.currentApplication options:0];
                }
            }
        }
        move_window(to, 0.32, ^{ dispatch_semaphore_signal(gone); });
    };
    if (pthread_main_np())
        return;
    dispatch_async(dispatch_get_main_queue(), away);
    dispatch_semaphore_wait(gone, dispatch_time(DISPATCH_TIME_NOW, 700 * NSEC_PER_MSEC)); // no longer, also when the window is busy
}

void window_front(void) { // a hidden, minimized or full-screen window stays as it is
    dispatch_async(dispatch_get_main_queue(), ^{
        if (win.visible && !win.miniaturized && !(win.styleMask & NSWindowStyleMaskFullScreen))
            [win orderFrontRegardless];
    });
}
void window_capture(int on) { // as a click in the window does (control command `capture`)
    dispatch_async(dispatch_get_main_queue(), ^{
        if (win)
            on ? capture_click() : capture(NO);
    });
}
// The Dock names every machine Essplode, after the bundle: the machine's own name goes on its icon.
@interface NamedIcon : NSView {
@public
    NSString *name;
}
@end
@implementation NamedIcon
- (void)drawRect:(NSRect)r {
    NSRect b = self.bounds;
    [NSApp.applicationIconImage drawInRect:b];
    NSMutableParagraphStyle *p = [NSMutableParagraphStyle new];
    p.alignment = NSTextAlignmentCenter, p.lineBreakMode = NSLineBreakByTruncatingTail;
    double h = b.size.height * .26, size = h * .66;
    NSDictionary *a;
    double wide;
    do { // a long name gets smaller, then cut
        a = @{NSFontAttributeName: [NSFont systemFontOfSize:size weight:NSFontWeightSemibold], NSForegroundColorAttributeName: NSColor.whiteColor, NSParagraphStyleAttributeName: p};
        wide = [name sizeWithAttributes:a].width;
    } while (wide > b.size.width - h * .7 && (size *= .94) > h * .42);
    double w = MIN(b.size.width, wide + h * .7), line = [name sizeWithAttributes:a].height;
    NSRect pill = NSMakeRect((b.size.width - w) / 2, 0, w, h);
    [[NSColor colorWithWhite:.1 alpha:.88] setFill];
    [[NSBezierPath bezierPathWithRoundedRect:pill xRadius:h / 2 yRadius:h / 2] fill];
    [name drawInRect:NSMakeRect(pill.origin.x + h * .3, (h - line) / 2, w - h * .6, line) withAttributes:a];
}
@end
static void dock_name(void) {
    const char *n = getenv("SF_NAME"), *f = getenv("SF_DOCK_PNG"); // SF_DOCK_PNG: also draw it into a file, for tests
    NSString *name = n && *n ? [NSString stringWithUTF8String:n] : nil;
    if (!name)
        return;
    NamedIcon *v = [[NamedIcon alloc] initWithFrame:NSMakeRect(0, 0, 128, 128)];
    v->name = name;
    NSApp.dockTile.contentView = v;
    [NSApp.dockTile display];
    if (f && *f) {
        NSBitmapImageRep *rep = [v bitmapImageRepForCachingDisplayInRect:v.bounds];
        [v cacheDisplayInRect:v.bounds toBitmapImageRep:rep];
        [[rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:[NSString stringWithUTF8String:f] atomically:YES];
        fprintf(stderr, "dock: name drawn into %s\n", f);
    }
}
void window_run(int gpu, int retina_on) {
    graphics = gpu, retina = retina_on;
    integer_scale = getenv("SF_INTEGER_SCALE") && !strcmp(getenv("SF_INTEGER_SCALE"), "1");
    const char *km = getenv("SF_KEYS");
    keys_pc = km && !strcmp(km, "pc");
    release_init();
    @autoreleasepool {
        NSApplication *app = NSApplication.sharedApplication;
        const char *bg = getenv("SF_BACKGROUND");
        int background = bg && !strcmp(bg, "1"); // for tests: a window that does not take the keyboard from what the user is typing in
        app.activationPolicy = background ? NSApplicationActivationPolicyAccessory : NSApplicationActivationPolicyRegular;
        pads_start();
        NSMenu *bar = [NSMenu new], *m = [NSMenu new];
        [bar addItem:[NSMenuItem new]];
        [m addItemWithTitle:@"Shut Down" action:@selector(shutDown:) keyEquivalent:@""]; // Command-W goes to Windows (Control-W closes a tab there)
        [m addItemWithTitle:@"Suspend" action:@selector(suspend:) keyEquivalent:@""];
        [m addItemWithTitle:@"Restart" action:@selector(restart:) keyEquivalent:@""];
        [m addItemWithTitle:@"Capture Mouse and Keyboard" action:@selector(captureInput:) keyEquivalent:@""];
        { const char *ac = getenv("SF_AUTOCAPTURE"); no_autocapture = ac && !strcmp(ac, "0"); }
        [m addItemWithTitle:@"Turn Off and Quit" action:@selector(terminate:) keyEquivalent:@"q"];
        bar.itemArray[0].submenu = m;
        app.mainMenu = bar;
        int width, height;
        char extra;
        const char *size = getenv("SF_DISPLAY");
        if (!size || sscanf(size, "%4dx%4d%c", &width, &height, &extra) != 2 ||
            width < 800 || width > 4096 || height < 600 || height > 2304)
            width = 1280, height = 800;
        NSWindow.allowsAutomaticWindowTabbing = NO; // one window a process: no Show Tab Bar in the View menu
        win = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, width, height)
                                          styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                            backing:NSBackingStoreBuffered
                                              defer:NO];
        win.releasedWhenClosed = NO;
        const char *light = getenv("SF_DISKLIGHT");
        if (light && !strcmp(light, "1"))
            addDiskLight(win);
        watchTools(win);
        win.backgroundColor = NSColor.blackColor;
        win.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
        View *v = [View new];
        view = v;
        NSMenu *devices = [[NSMenu alloc] initWithTitle:@"Devices"];
        NSMenuItem *insert = [devices addItemWithTitle:@"Insert CD/ISO…" action:@selector(insertCD:) keyEquivalent:@""];
        insert.target = v;
        recent_menu = [[NSMenu alloc] initWithTitle:@"Insert Recent"];
        recent_menu.delegate = v;
        NSMenuItem *recent = [devices addItemWithTitle:@"Insert Recent" action:nil keyEquivalent:@""];
        recent.submenu = recent_menu;
        recent_fill();
        [devices addItemWithTitle:@"Eject CD" action:@selector(ejectCD:) keyEquivalent:@""].target = v;
        [devices addItem:NSMenuItem.separatorItem];
        [devices addItemWithTitle:@"Install Guest Tools…" action:@selector(installTools:) keyEquivalent:@""].target = v;
        [devices addItem:NSMenuItem.separatorItem];
        NSMenuItem *sfitem = [devices addItemWithTitle:@"Shared Folders" action:nil keyEquivalent:@""];
        share_menu = [[NSMenu alloc] initWithTitle:@"Shared Folders"];
        share_menu.autoenablesItems = NO;
        share_menu.delegate = v;
        sfitem.submenu = share_menu;
        usb_menu = [[NSMenu alloc] initWithTitle:@"USB Devices"];
        usb_menu.delegate = v;
        [devices addItemWithTitle:@"USB Devices" action:nil keyEquivalent:@""].submenu = usb_menu;
        [devices addItem:NSMenuItem.separatorItem];
        [devices addItemWithTitle:@"Mute Sound" action:@selector(muteSound:) keyEquivalent:@""].target = v;
        [devices addItemWithTitle:@"Network Connected" action:@selector(toggleNet:) keyEquivalent:@""].target = v;
        [bar addItemWithTitle:@"Devices" action:nil keyEquivalent:@""].submenu = devices;
        NSMenu *view = [[NSMenu alloc] initWithTitle:@"View"];
        NSMenuItem *fullscreen = [view addItemWithTitle:@"Enter Full Screen" action:@selector(enterFullScreen:) keyEquivalent:@"f"];
        fullscreen.keyEquivalentModifierMask = NSEventModifierFlagControl | NSEventModifierFlagCommand;
        fullscreen.target = v;
        [bar addItemWithTitle:@"View" action:nil keyEquivalent:@""].submenu = view;
        v.wantsLayer = YES;
        if (!drop_off())
            [v registerForDraggedTypes:@[NSPasteboardTypeFileURL]];
        win.contentView = v;
        win.delegate = v;
        app.delegate = v;
        win.acceptsMouseMovedEvents = YES;
        title();
        dock_name();
        int fs = getenv("SF_FULLSCREEN") ? atoi(getenv("SF_FULLSCREEN")) : 0; // 1-based in [NSScreen screens]; 0 or absent: windowed
        NSArray<NSScreen *> *screens = NSScreen.screens;
        const char *ws = getenv("SF_WINSTATE");
        if (ws && *ws) { // the window as it was left last time: its size, and full screen if it was
            int sw = 0, sh = 0, sf = 0;
            NSString *t = [NSString stringWithContentsOfFile:@(ws) encoding:NSUTF8StringEncoding error:nil];
            if (t && sscanf(t.UTF8String, "%d %d %d", &sw, &sh, &sf) >= 2 && sw >= 400 && sh >= 300) {
                NSRect vis = (screens.count ? screens[0] : NSScreen.mainScreen).visibleFrame;
                restore_size = NSMakeSize(MIN(sw, (int)vis.size.width), MIN(sh, (int)vis.size.height));
                [win setContentSize:restore_size];
                if (sf == 1 && fs < 1)
                    fs = 1;
            }
        }
        if (fs > (int)screens.count)
            fprintf(stderr, "SF_FULLSCREEN=%d: only %lu screens, using screen 1\n", fs, (unsigned long)screens.count), fs = screens.count ? 1 : 0;
        if (fs >= 1) { // on that screen first, so FullScreenPrimary puts the full-screen space there
            NSScreen *s = screens[fs - 1];
            NSRect f = win.frame;
            f.origin.x = s.frame.origin.x + (s.frame.size.width - f.size.width) / 2;
            f.origin.y = s.frame.origin.y + (s.frame.size.height - f.size.height) / 2;
            [win setFrame:f display:YES];
        } else
            [win center];
        [win makeFirstResponder:v];
        NSRect from;
        const char *in = getenv("SF_INSIDE");
        live_close(NULL); // of a killed process that had this number
        if (in && !strcmp(in, "1"))
            stay_inside(background, fs);
        else if (picture_spot(&from) > 0) { // Essplode's window is in view: the machine starts behind it while it shows that
            moving = 1;
            [NSTimer scheduledTimerWithTimeInterval:1 repeats:NO block:^(NSTimer *t) { open_window(v, background, fs); }];
        } else
            open_window(v, background, fs);
        id act = [NSProcessInfo.processInfo beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical reason:@"running a machine"];
        dl = [v displayLinkWithTarget:v selector:@selector(tick:)];
        u32 hz = q35_hz();
        frame_link_hz = hz;
        if (@available(macOS 14.0, *))
            dl.preferredFrameRateRange = CAFrameRateRangeMake(hz, hz, hz);
        [dl addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
        if (!drop_off()) guest_set_files_cb(files_from_guest, !clipboard_off());
        watch_shares();
        if (!clipboard_off()) {
            guest_set_clip_cb(clip_from_guest);
            guest_set_clipimg_cb(clipimg_from_guest);
            clip_seen = board().changeCount;
            [NSTimer scheduledTimerWithTimeInterval:0.25 repeats:YES block:^(NSTimer *t) { clip_poll(); }];
        }
        guest_set_cursor_cb(cursor_from_guest);
        [app run];
        (void)act;
    }
}
