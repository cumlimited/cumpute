// SPDX-License-Identifier: GPL-3.0-only
// Superfast guest tools: the clipboard half, and dropped files. A hidden message-only
// window watches the Windows clipboard and sends its text to the Mac over COM2; a reader
// thread takes the Mac's text off COM2 and puts it on the Windows clipboard. Framing,
// both ways: a 4-byte little-endian payload length, a 1-byte type, then the payload (no
// terminating NUL on the wire). Type 1 is clipboard text in UTF-8. Type 2, from the Mac,
// carries normalized drop coordinates, a batch ID and UTF-8 names on separate lines.
// Types 13/14 list outgoing clipboard files / drag promises. Type 15 completes a drag, 16 fails it.
// Type 3 returns the batch ID after the Shell finishes copying from WebDAV.
// Type 5, from the Mac, is UTC as a little-endian u64 Unix millisecond count; set the system clock if it differs by more than 2 s.
// Type 8, from the Mac, is "X Y" in screen pixels for SetCursorPos; the other way, an
// empty frame every second says we can do that, and "0" instead that we cannot now: Windows shows
// a desktop that is not ours (its permission question, the lock screen), or an administrator's program is in front. Type 12, from the Mac, is a staged batch ID
// and names like type 2 without coordinates: we put those files on the Windows clipboard
// as CF_HDROP (plus Preferred DropEffect = copy) and answer type 3 only when that
// clipboard entry is replaced. Type 9, from us, is the cursor picture:
// four little-endian u16 (width, height, hotspot x, hotspot y) then premultiplied BGRA
// (empty payload when hidden), polled every 16 ms. Type 11, either way, is a clipboard
// image as a complete BMP file. Empty type 13 offers WebDAV images instead from the Mac
// (batch ID, newline, image.png, with image.bmp alongside). We send CF_DIB when ours has a bitmap
// and no text. Text over 1 MiB and images over 32 MiB are dropped. There is no CRT:
// the few declarations below are the ones this program needs, and memcpy/memset are its own.
#include <stdint.h>

typedef uint16_t WCHAR;
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t i32;
typedef void *HANDLE, *HWND, *HINSTANCE, *HICON, *HCURSOR, *HBRUSH, *HGLOBAL, *LPVOID, *HDC, *HBITMAP, *HGDIOBJ;
typedef const WCHAR *LPCWSTR;
typedef uint32_t DWORD, UINT;
typedef int BOOL;
typedef uintptr_t WPARAM;
typedef intptr_t LPARAM, LRESULT;
typedef i32 LONG;
typedef DWORD (*THREADFN)(LPVOID);
typedef LRESULT (*WNDPROC)(HWND, UINT, WPARAM, LPARAM);

#ifndef NULL
#define NULL ((void *)0)
#endif
#define TRUE 1
#define FALSE 0
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define OPEN_EXISTING 3
#define FILE_ATTRIBUTE_DIRECTORY 0x10
#define FILE_ATTRIBUTE_NORMAL 0x80
#define CP_UTF8 65001
#define CF_DIB 8
#define CF_UNICODETEXT 13
#define CF_HDROP 15
#define DROPEFFECT_COPY 1
#define WM_DESTROY 2
#define WM_CLIPBOARDUPDATE 0x031d
#define WM_APP 0x8000
#define GMEM_FIXED 0
#define GMEM_MOVEABLE 0x0002
#define GMEM_ZEROINIT 0x0040
#define PURGE_TX 5 // PURGE_TXCLEAR | PURGE_TXABORT. Never PURGE_RXCLEAR: serial.sys clears only its own buffer then, not
                   // the 16550 FIFO, so the host would not know and would go on mid-frame. Opening the port resets the chip.
#define DRIVE_REMOTE 4
#define RESOURCE_CONNECTED 1
#define RESOURCETYPE_DISK 1
#define SW_SHOWNORMAL 1
#define FILE_FLAG_OVERLAPPED 0x40000000u
#define ERROR_IO_PENDING 997
#define WAIT_OBJECT_0 0
#define INFINITE 0xFFFFFFFFu
#define COINIT_APARTMENTTHREADED 2
#define CURSOR_SHOWING 1
#define CURSOR_SUPPRESSED 2

void *memcpy(void *dst, const void *src, uintptr_t n) {
    volatile u8 *d = dst;
    const volatile u8 *s = src;
    while (n--)
        *d++ = *s++;
    return dst;
}
void *memset(void *dst, int v, uintptr_t n) {
    volatile u8 *d = dst;
    while (n--)
        *d++ = v;
    return dst;
}
u64 strlen(const char *s) { // the compiler turns its own length loops into calls to this
    volatile const char *p = s;
    u64 n = 0;
    while (*p++)
        n++;
    return n;
}
u64 wcslen(const WCHAR *s) {
    volatile const WCHAR *p = s;
    u64 n = 0;
    while (*p++)
        n++;
    return n;
}

typedef struct {
    DWORD len, baud, flags;
    u16 reserved, xonlim, xofflim;
    u8 bytesize, parity, stopbits;
    char xonchar, xoffchar, errorchar, eofchar, evtchar;
    u16 reserved1;
} DCB;
typedef struct { DWORD ri, rm, rc, wm, wc; } COMMTIMEOUTS;
typedef struct {
    uintptr_t in, inh;
    DWORD off, offh;
    HANDLE event;
} OVERLAPPED;
typedef struct { LONG x, y; } POINT;
typedef struct { DWORD pFiles; POINT pt; BOOL fNC; BOOL fWide; } DROPFILES; // as ShlObj_core.h: 20 bytes
_Static_assert(sizeof(DROPFILES) == 20, "Win64 DROPFILES ABI");
typedef struct { u16 year, month, dow, day, hour, minute, second, milli; } SYSTEMTIME;
typedef struct { DWORD lo, hi; } FILETIME;
_Static_assert(sizeof(SYSTEMTIME) == 16 && sizeof(FILETIME) == 8, "Win64 time ABI");
typedef struct {
    HWND hwnd;
    UINT message;
    WPARAM wparam;
    LPARAM lparam;
    DWORD time;
    POINT pt;
} MSG;
typedef struct {
    DWORD cbSize, flags;
    HCURSOR hCursor;
    POINT ptScreenPos;
} CURSORINFO;
typedef struct {
    BOOL fIcon;
    DWORD xHotspot, yHotspot;
    HBITMAP hbmMask, hbmColor;
} ICONINFO;
typedef struct {
    LONG bmType, bmWidth, bmHeight, bmWidthBytes;
    u16 bmPlanes, bmBitsPixel;
    void *bmBits;
} BITMAP;
typedef struct {
    DWORD biSize;
    LONG biWidth, biHeight;
    u16 biPlanes, biBitCount;
    DWORD biCompression, biSizeImage;
    LONG biXPelsPerMeter, biYPelsPerMeter;
    DWORD biClrUsed, biClrImportant;
} BITMAPINFOHEADER;
typedef struct { u8 blue, green, red, reserved; } RGBQUAD;
_Static_assert(sizeof(CURSORINFO) == 24 && sizeof(ICONINFO) == 32 && sizeof(BITMAP) == 32 && sizeof(BITMAPINFOHEADER) == 40, "Win64 cursor ABI");
typedef struct { BITMAPINFOHEADER h; RGBQUAD c[2]; } BITMAPINFO;
typedef struct {
    UINT style;
    WNDPROC proc;
    int clsextra, wndextra;
    HINSTANCE inst;
    HICON icon;
    HCURSOR cursor;
    HBRUSH brush;
    LPCWSTR menu, cls;
} WNDCLASSW;

HANDLE CreateFileW(LPCWSTR, DWORD, DWORD, LPVOID, DWORD, DWORD, DWORD);
BOOL CloseHandle(HANDLE);
BOOL GetCommState(HANDLE, DCB *);
BOOL SetCommState(HANDLE, const DCB *);
void GetSystemTimeAsFileTime(FILETIME *);
BOOL FileTimeToSystemTime(const FILETIME *, SYSTEMTIME *);
BOOL SetSystemTime(const SYSTEMTIME *);
BOOL SetCommTimeouts(HANDLE, const COMMTIMEOUTS *);
BOOL PurgeComm(HANDLE, DWORD);
BOOL SetupComm(HANDLE, DWORD, DWORD);
DWORD GetTickCount(void);
BOOL GetFileSizeEx(HANDLE, int64_t *);
BOOL ReadFile(HANDLE, LPVOID, DWORD, DWORD *, LPVOID);
BOOL WriteFile(HANDLE, const LPVOID, DWORD, DWORD *, LPVOID);
HANDLE CreateThread(LPVOID, uintptr_t, THREADFN, LPVOID, DWORD, DWORD *);
void Sleep(DWORD);
HANDLE CreateEventW(LPVOID, BOOL, BOOL, LPCWSTR);
BOOL ResetEvent(HANDLE);
BOOL SetEvent(HANDLE);
DWORD WaitForSingleObject(HANDLE, DWORD);
BOOL ReleaseMutex(HANDLE);
BOOL GetOverlappedResult(HANDLE, OVERLAPPED *, DWORD *, BOOL);
BOOL CancelIo(HANDLE);
void *GetProcAddress(HINSTANCE, const char *);
// Not in Windows XP x64: NULL there (find_new)
static BOOL (*pCancelIoEx)(HANDLE, OVERLAPPED *);
#define STRICT (pCancelIoEx ? 0x80 : 0) // WC_ERR_INVALID_CHARS, which Windows XP refuses
static BOOL (*pAddClipboardFormatListener)(HWND), (*pRemoveClipboardFormatListener)(HWND), (*pSetProcessDPIAware)(void);
void ExitProcess(UINT);
HINSTANCE GetModuleHandleW(LPCWSTR);
i32 CoInitializeEx(LPVOID, DWORD);
void CoUninitialize(void);
DWORD GetClipboardSequenceNumber(void);
HANDLE CreateMutexW(LPVOID, BOOL, LPCWSTR);
DWORD GetLastError(void);
LPVOID GlobalAlloc(UINT, uintptr_t);
LPVOID GlobalLock(HGLOBAL);
BOOL GlobalUnlock(HGLOBAL);
HGLOBAL GlobalFree(HGLOBAL);
uintptr_t GlobalSize(HGLOBAL);
int WideCharToMultiByte(UINT, DWORD, const WCHAR *, int, char *, int, const char *, int *);
int MultiByteToWideChar(UINT, DWORD, const char *, int, WCHAR *, int);
u16 RegisterClassW(const WNDCLASSW *);
HWND CreateWindowExW(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, LPVOID, HINSTANCE, LPVOID);
LRESULT DefWindowProcW(HWND, UINT, WPARAM, LPARAM);
int GetMessageW(MSG *, HWND, UINT, UINT);
void DispatchMessageW(const MSG *);
BOOL PostMessageW(HWND, UINT, WPARAM, LPARAM);
void PostQuitMessage(int);
HWND GetClipboardOwner(void);
BOOL OpenClipboard(HWND);
BOOL CloseClipboard(void);
BOOL EmptyClipboard(void);
HGLOBAL SetClipboardData(UINT, HGLOBAL);
HGLOBAL GetClipboardData(UINT);
BOOL IsClipboardFormatAvailable(UINT);
UINT RegisterClipboardFormatW(LPCWSTR);
DWORD GetDriveTypeW(LPCWSTR);
typedef struct {
    DWORD scope, type, display, usage;
    LPCWSTR local, remote, comment, provider;
} NETRESOURCEW;
DWORD WNetAddConnection2W(NETRESOURCEW *, LPCWSTR, LPCWSTR, DWORD);
DWORD WNetCancelConnection2W(LPCWSTR, DWORD, BOOL);
DWORD GetFileAttributesW(LPCWSTR);
DWORD GetModuleFileNameW(HINSTANCE, WCHAR *, DWORD);
DWORD GetEnvironmentVariableW(LPCWSTR, WCHAR *, DWORD);
BOOL CreateDirectoryW(LPCWSTR, LPVOID);
BOOL CopyFileW(LPCWSTR, LPCWSTR, BOOL);
BOOL SetFileAttributesW(LPCWSTR, DWORD);
i32 RegCreateKeyExW(HANDLE, LPCWSTR, DWORD, WCHAR *, DWORD, DWORD, void *, HANDLE *, DWORD *);
i32 RegSetValueExW(HANDLE, LPCWSTR, DWORD, DWORD, const void *, DWORD);
i32 RegDeleteValueW(HANDLE, LPCWSTR);
i32 RegCloseKey(HANDLE);
BOOL GetCursorInfo(CURSORINFO *);
HANDLE OpenInputDesktop(DWORD, BOOL, DWORD);
HANDLE GetThreadDesktop(DWORD);
BOOL GetUserObjectInformationW(HANDLE, int, LPVOID, DWORD, DWORD *);
BOOL CloseDesktop(HANDLE);
DWORD GetCurrentThreadId(void);
BOOL GetIconInfo(HCURSOR, ICONINFO *);
BOOL SystemParametersInfoW(UINT, UINT, LPVOID, UINT);
HDC CreateCompatibleDC(HDC);
BOOL DeleteDC(HDC);
int GetDIBits(HDC, HBITMAP, UINT, UINT, LPVOID, BITMAPINFO *, UINT);
int GetObjectW(HGDIOBJ, int, LPVOID);
BOOL DeleteObject(HGDIOBJ);


enum { MAXTEXT = 1 << 20, MAXIMG = 32 << 20, TYPE_CLIP = 1, TYPE_DROP = 2, TYPE_DONE = 3, TYPE_SHARE = 4, TYPE_TIME = 5, TYPE_POS = 8, TYPE_CURSOR = 9, TYPE_CLIPIMG = 11, TYPE_CLIPFILES = 12, TYPE_FILES = 13, TYPE_DRAG = 14, TYPE_READY = 15, TYPE_FAILED = 16, TYPE_IMGSHARE = 17, TYPE_SIZE = 10, TYPE_CLIPCHG = 18, TYPE_OPEN = 19 }; // 13-16: drag-out
// COM2 is overlapped: the reader and the writer each own an OVERLAPPED and never block
// each other. The window thread only queues frames for the writer thread.
static HANDLE com, ev_rx, ev_tx, q_ev, com_mu, q_mu;
static OVERLAPPED ov_rx, ov_tx;
static volatile int com_dead; // an I/O failed: the reader closes and reopens COM2
static HWND win;
static char *last; // the last text queued to the Mac (window thread only)
static u8 *lastimg; // the last BMP queued to the Mac, and its length (window thread only)
static int lastimglen;
static HANDLE wr_mu; // held by the writer while it uses a COM2 handle: reopen_com waits for it before closing
static DWORD seq_sent, seq_from_mac; // clipboard sequence numbers: our own changes never echo back
static char pending_id[8]; // staged batch an HDROP entry of ours still points at (window thread only)
static int have_pending;
static void send_done(const char *id);
static void lockm(HANDLE m) {
    if (m)
        WaitForSingleObject(m, INFINITE);
}
static void unlockm(HANDLE m) {
    if (m)
        ReleaseMutex(m);
}
static HANDLE com_now(void) {
    lockm(com_mu);
    HANDLE h = com;
    unlockm(com_mu);
    return h;
}
static int slen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static int wlen(const WCHAR *s) { int n = 0; while (s[n]) n++; return n; }
static int sequal(const char *a, const char *b) {
    if (!a || !b)
        return 0;
    for (int i = 0;; i++)
        if (a[i] != b[i])
            return 0;
        else if (!a[i])
            return 1;
}
static void remember(char *u) { // takes ownership
    if (last)
        GlobalFree(last);
    last = u;
    if (lastimg) // the last thing sent is text now, not that image: copying it again must send again
        GlobalFree(lastimg), lastimg = NULL, lastimglen = 0;
}
static void remember_img(u8 *bmp, int n) { // takes ownership
    if (lastimg)
        GlobalFree(lastimg);
    lastimg = bmp, lastimglen = n;
    if (last)
        GlobalFree(last), last = NULL;
}
static int same_bytes(const u8 *a, const u8 *b, int n) {
    for (int i = 0; i < n; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}
static void put32(u8 *p, u32 v) { p[0] = v, p[1] = v >> 8, p[2] = v >> 16, p[3] = v >> 24; }
struct Frame {
    char *buf;
    int len;
    struct Frame *next;
};
static struct Frame *qhead, *qtail, *queued_cursor;
static int queue_frame(char *buf, int len) { // takes buf either way
    struct Frame *f = GlobalAlloc(GMEM_FIXED, sizeof *f);
    if (!f) {
        GlobalFree(buf);
        return 0;
    }
    f->buf = buf, f->len = len, f->next = NULL;
    lockm(q_mu);
    if (buf[4] == TYPE_CURSOR) {
        // Only the latest unsent shape matters, even if COM2 is temporarily blocked.
        if (queued_cursor) {
            GlobalFree(queued_cursor->buf);
            queued_cursor->buf = buf;
            queued_cursor->len = len;
            GlobalFree(f);
            unlockm(q_mu);
            return 1;
        }
        queued_cursor = f;
    }
    if (qtail)
        qtail->next = f;
    else
        qhead = f;
    qtail = f;
    SetEvent(q_ev);
    unlockm(q_mu);
    return 1;
}
static int write_all_ov(HANDLE h, const u8 *b, int n) { // the writer thread's OVERLAPPED only
    while (n > 0) {
        memset(&ov_tx, 0, sizeof ov_tx);
        ov_tx.event = ev_tx;
        ResetEvent(ev_tx);
        DWORD done = 0;
        BOOL ok = WriteFile(h, b, (DWORD)n, &done, &ov_tx);
        if (!ok && GetLastError() == ERROR_IO_PENDING) {
            while (WaitForSingleObject(ev_tx, pCancelIoEx ? INFINITE : 50))
                if (com_dead) CancelIo(h); // Windows XP: only the thread that began it can; else reopen_com does
            ok = GetOverlappedResult(h, &ov_tx, &done, FALSE);
        }
        if (!ok || !done)
            return 0;
        b += done, n -= (int)done;
    }
    return 1;
}
static DWORD writer(LPVOID a) { // owns ov_tx; a dead COM2 surfaces here as com_dead for the reader
    (void)a;
    for (;;) {
        WaitForSingleObject(q_ev, INFINITE);
        for (;;) {
            lockm(q_mu);
            struct Frame *f = qhead;
            if (f) {
                if (queued_cursor == f) queued_cursor = NULL;
                qhead = f->next;
                if (!qhead)
                    qtail = NULL;
            } else
                ResetEvent(q_ev);
            unlockm(q_mu);
            if (!f)
                break;
            while (com_dead)
                Sleep(10);
            lockm(wr_mu);
            HANDLE h = com_now();
            if (!h || h == INVALID_HANDLE_VALUE || !write_all_ov(h, (u8 *)f->buf, f->len))
                if (h == com_now())
                    com_dead = 1; // the reader reopens; this frame is dropped rather than half-sent again
            unlockm(wr_mu);
            GlobalFree(f->buf);
            GlobalFree(f);
        }
    }
    return 0;
}
static void note(const char *what, DWORD err) { // a failure, to COM1 (the machine's serial.txt): "sftools: WHAT failed, error N"
    char b[96];
    int n = 0;
    for (const char *p = "sftools: "; *p; p++) b[n++] = *p;
    for (; *what && n < 60; what++) b[n++] = *what;
    for (const char *p = " failed, error "; *p; p++) b[n++] = *p;
    char d[12];
    int k = 0;
    do d[k++] = (char)('0' + err % 10), err /= 10; while (err && k < 11);
    while (k) b[n++] = d[--k];
    b[n++] = '\r', b[n++] = '\n';
    HANDLE h = CreateFileW(L"\\\\.\\COM1", GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, 0);
    if (h == INVALID_HANDLE_VALUE)
        return;
    DWORD done;
    WriteFile(h, b, (DWORD)n, &done, NULL);
    CloseHandle(h);
}
static DWORD clip_err; // GetLastError of open_clip's last try
static int open_clip(void) { // the clipboard is routinely busy for a few milliseconds
    for (int i = 0; i < 10; i++) {
        if (OpenClipboard(win))
            return 1;
        clip_err = GetLastError();
        if (i < 9)
            Sleep(10);
    }
    return 0;
}
static void send_img_clip(DWORD seq) { // window thread: CF_DIB out, as a BMP file, when there is no text
    if (!IsClipboardFormatAvailable(CF_DIB) || !open_clip())
        return;
    HGLOBAL h = GetClipboardData(CF_DIB);
    const u8 *dib = h ? GlobalLock(h) : NULL;
    uintptr_t dsz = dib ? GlobalSize(h) : 0;
    u32 dn = dsz <= MAXIMG ? (u32)dsz : 0, total = 0;
    char *fr = NULL;
    u8 *img = NULL;
    if (dib && dn >= sizeof(BITMAPINFOHEADER) && dn + 14 <= MAXIMG) {
        const BITMAPINFOHEADER *bi = (const BITMAPINFOHEADER *)dib;
        u32 entries = bi->biBitCount <= 8 ? bi->biClrUsed ? bi->biClrUsed : 1u << bi->biBitCount : bi->biClrUsed;
        u32 masks = bi->biSize == 40 && bi->biCompression == 3 ? 12 : 0;
        u64 off = 14 + (u64)bi->biSize + masks + (u64)entries * 4;
        if (bi->biSize >= sizeof(BITMAPINFOHEADER) && bi->biWidth && bi->biHeight && entries <= 256 && off >= 14 + sizeof(BITMAPINFOHEADER) && off <= (u64)dn + 14) {
            total = dn + 14;
            fr = GlobalAlloc(GMEM_FIXED, total + 5);
            img = fr ? GlobalAlloc(GMEM_FIXED, total) : NULL;
            if (fr && img) {
                u8 *bmp = (u8 *)fr + 5;
                put32((u8 *)fr, total), fr[4] = TYPE_CLIPIMG;
                bmp[0] = 'B', bmp[1] = 'M';
                put32(bmp + 2, total);
                put32(bmp + 6, 0);
                put32(bmp + 10, (u32)off);
                memcpy(bmp + 14, dib, dn);
                memcpy(img, bmp, total);
            }
        }
    }
    if (dib)
        GlobalUnlock(h);
    CloseClipboard();
    if (!fr || !img || (lastimg && lastimglen == (int)total && same_bytes(lastimg, (const u8 *)fr + 5, (int)total))) {
        if (fr)
            GlobalFree(fr);
        if (img)
            GlobalFree(img);
        return;
    }
    if (queue_frame(fr, (int)total + 5)) {
        remember_img(img, (int)total);
        seq_sent = seq;
    } else
        GlobalFree(img);
}
typedef struct { DWORD attr; FILETIME times[3]; DWORD size[2], reserved[2]; WCHAR name[260], alt[14]; } FindData;
HANDLE FindFirstFileW(LPCWSTR, FindData *);
int lstrcmpiW(LPCWSTR, LPCWSTR);
BOOL FindNextFileW(HANDLE, FindData *);
BOOL FindClose(HANDLE);
UINT DragQueryFileW(HANDLE, UINT, WCHAR *, UINT);
HANDLE WinHttpOpen(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
HANDLE WinHttpConnect(HANDLE, LPCWSTR, u16, DWORD);
HANDLE WinHttpOpenRequest(HANDLE, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR *, DWORD);
BOOL WinHttpSendRequest(HANDLE, LPCWSTR, DWORD, void *, DWORD, DWORD, uintptr_t);
BOOL WinHttpWriteData(HANDLE, void *, DWORD, DWORD *);
BOOL WinHttpReceiveResponse(HANDLE, void *);
BOOL WinHttpQueryHeaders(HANDLE, DWORD, LPCWSTR, void *, DWORD *, DWORD *);
BOOL WinHttpCloseHandle(HANDLE);

static int files_enabled;
typedef struct {
    DWORD seq, count;
    HANDLE conn;
    char id[9], *frame;
    int len;
    WCHAR path[1032], url[4096], src[1];
} Upload;
static int ext_path(WCHAR *dst, int cap, const WCHAR *src) { // \\?\ form, so paths past MAX_PATH reach Win32 whole
    int n = wlen(src);
    if (n > 4 && src[0] == '\\' && src[1] == '\\' && src[2] == '?' && src[3] == '\\') {
        if (n + 1 > cap) return 0;
        memcpy(dst, src, (n + 1) * 2);
    } else if (n > 2 && src[0] == '\\' && src[1] == '\\') { // \\server\share\... -> \\?\UNC\server\share\...
        if (n + 7 > cap) return 0;
        memcpy(dst, L"\\\\?\\UNC\\", 16); // \\?\UNC\ is 8 characters
        memcpy(dst + 8, src + 2, (n - 1) * 2);
    } else if (n > 2 && src[1] == ':' && src[2] == '\\' && ((src[0] >= 'A' && src[0] <= 'Z') || (src[0] >= 'a' && src[0] <= 'z'))) {
        if (n + 5 > cap) return 0;
        memcpy(dst, L"\\\\?\\", 8); // \\?\ is 4 characters
        memcpy(dst + 4, src, (n + 1) * 2);
    } else {
        if (n + 1 > cap) return 0;
        memcpy(dst, src, (n + 1) * 2);
    }
    return 1;
}
static int put_file(Upload *u, int dir) {
    HANDLE h = WinHttpOpenRequest(u->conn, dir ? L"MKCOL" : L"PUT", u->url, NULL, NULL, NULL, 0x40);
    if (!h) return 0;
    int64_t size = 0;
    HANDLE f = dir ? NULL : CreateFileW(u->path, GENERIC_READ, 7, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL); // share read|write|delete: a file open elsewhere still copies
    int ok = dir || (f != INVALID_HANDLE_VALUE && GetFileSizeEx(f, &size));
    WCHAR headers[80] = L"If-None-Match: *\r\n";
    DWORD total = (DWORD)size;
    if (size >= 0xffffffff) { // WinHTTP takes a DWORD total, or zero with an explicit 64-bit length
        int k = wlen(headers);
        memcpy(headers + k, L"Content-Length: ", 32);
        k += 16;
        WCHAR digits[20];
        int n = 0;
        for (u64 v = size; v; v /= 10) digits[n++] = '0' + v % 10;
        while (n) headers[k++] = digits[--n];
        memcpy(headers + k, L"\r\n", 6);
        total = 0;
    }
    if (ok) ok = WinHttpSendRequest(h, headers, wlen(headers), NULL, 0, total, 0);
    void *buf = size && ok ? GlobalAlloc(0, 131072) : NULL;
    while (ok && size) {
        if (u->seq && GetClipboardSequenceNumber() != u->seq) { ok = 0; break; }
        DWORD n, m;
        ok = buf && ReadFile(f, buf, size > 131072 ? 131072 : (DWORD)size, &n, NULL) && n &&
             WinHttpWriteData(h, buf, n, &m) && m == n;
        if (ok) size -= n;
    }
    if (buf) GlobalFree(buf);
    if (f && f != INVALID_HANDLE_VALUE) CloseHandle(f);
    DWORD status, len = sizeof status;
    ok = ok && WinHttpReceiveResponse(h, NULL) && WinHttpQueryHeaders(h, 19 | 0x20000000, NULL, &status, &len, NULL) &&
         status == 201;
    WinHttpCloseHandle(h);
    return ok;
}
static int upload_tree(Upload *u, WCHAR *name, int depth) {
    int p = wlen(u->path), q = wlen(u->url);
    DWORD attr = GetFileAttributesW(u->path);
    char bytes[256];
    int n = WideCharToMultiByte(CP_UTF8, STRICT, name, wlen(name), bytes, sizeof bytes, NULL, NULL);
    if (u->seq && GetClipboardSequenceNumber() != u->seq) return 0;
    if (!n || n > 255 || depth > 64 || (attr & 0x400) || q + n * 3 + 2 > 4096) return 0; // reparse: shortcuts and OneDrive placeholders alike are not followed
    u->url[q++] = '/';
    for (int i = 0; i < n; i++) {
        unsigned c = (u8)bytes[i];
        if (c < 32 || c == '/' || c == ':' || c == '\\') return 0;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-')
            u->url[q++] = c;
        else {
            u->url[q++] = '%';
            u->url[q++] = "0123456789ABCDEF"[c >> 4];
            u->url[q++] = "0123456789ABCDEF"[c & 15];
        }
    }
    u->url[q] = 0;
    if (!put_file(u, attr & 16)) return 0;
    if (!(attr & 16)) return 1;
    if (p + 3 > 1032) return 0;
    memcpy(u->path + p, L"\\*", 6);
    FindData d;
    HANDLE h = FindFirstFileW(u->path, &d);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == 2;
    int ok = 1;
    do {
        if (d.name[0] == '.' && (!d.name[1] || (d.name[1] == '.' && !d.name[2]))) continue;
        int len = wlen(d.name) + 1;
        if (p + 1 + len > 1032) { ok = 0; break; }
        memcpy(u->path + p + 1, d.name, len * 2);
        u->url[q] = 0;
        if (!upload_tree(u, d.name, depth + 1)) { ok = 0; break; }
    } while (FindNextFileW(h, &d));
    ok = ok && GetLastError() == 18;
    FindClose(h);
    return ok;
}
static WCHAR *leaf(WCHAR *p) {
    WCHAR *s = p;
    while (*p) { if (*p == '\\' || *p == '/') s = p + 1; p++; }
    return s;
}
static DWORD upload(void *arg) {
    Upload *u = arg;
    HANDLE session = WinHttpOpen(L"sftools", 1, NULL, NULL, 0);
    u->conn = session ? WinHttpConnect(session, L"10.0.2.2", 80, 0) : NULL;
    memcpy(u->url, L"/_out/", 12);
    for (int i = 0; i < 8; i++) u->url[6+i] = u->id[i];
    u->url[14] = 0;
    int ok = u->conn && put_file(u, 1);
    WCHAR *s = u->src;
    for (DWORD i = 0; ok && i < u->count; i++) {
        int n = ext_path(u->path, 1032, s);
        u->url[14] = 0;
        ok = n && upload_tree(u, leaf(s), 0);
        s += wlen(s) + 1;
    }
    if (u->conn) WinHttpCloseHandle(u->conn);
    if (session) WinHttpCloseHandle(session);
    if (!ok && !u->seq) u->frame[4] = TYPE_FAILED;
    if (!u->seq || (ok && GetClipboardSequenceNumber() == u->seq))
        queue_frame(u->frame, u->len);
    else { // a clipboard copy that broke off or was replaced: the Mac removes what reached it
        char *f = GlobalAlloc(GMEM_FIXED, 13);
        if (f) {
            f[0] = 8, f[1] = f[2] = f[3] = 0, f[4] = TYPE_FAILED;
            memcpy(f + 5, u->frame + 5, 8);
            queue_frame(f, 13);
        }
        GlobalFree(u->frame);
    }
    if (!ok) note("file upload", GetLastError());
    GlobalFree(u);
    return 0;
}
static int export_files(HANDLE data, DWORD seq, const char *drag) {
    UINT count = data ? DragQueryFileW(data, ~0u, NULL, 0) : 0;
    if (!count || count > 512) return 0;
    Upload *u = GlobalAlloc(0, sizeof *u + count * 2048);
    char *fr = GlobalAlloc(0, 65541);
    if (!u || !fr) goto fail;
    u->seq = seq, u->count = count;
    FILETIME t;
    GetSystemTimeAsFileTime(&t);
    static DWORD seq_id;
    u32 v = t.lo ^ t.hi ^ (DWORD)(++seq_id * 2654435761u);
    for (int i = 0; i < 8; i++) fr[5+i] = u->id[i] = drag ? drag[i] : "0123456789abcdef"[(v >> (4*i)) & 15];
    WCHAR *s = u->src;
    int len = 13;
    for (UINT i = 0; i < count; i++) {
        UINT n = DragQueryFileW(data, i, NULL, 0);
        if (!n || n >= 1024 || DragQueryFileW(data, i, s, 1024) != n) goto fail;
        WCHAR ext[1032];
        if (!ext_path(ext, 1032, s)) goto fail;
        DWORD attr = GetFileAttributesW(ext);
        if (attr == 0xffffffffu || attr & 0x400) goto fail; // reparse: shortcuts and OneDrive placeholders alike are not followed
        WCHAR *base = leaf(s);
        if (!*base || (base[0] == '.' && (!base[1] || (base[1] == '.' && !base[2])))) goto fail;
        for (WCHAR *p = base; *p; p++)
            if (*p < 32 || *p == ':' || *p == '/' || *p == '\\') goto fail;
        for (WCHAR *prev = u->src; prev < s; prev += wlen(prev) + 1)
            if (!lstrcmpiW(leaf(prev), base)) goto fail;
        if (!*base || len + 258 > 65541) goto fail;
        fr[len++] = '\n';
        if (drag) fr[len++] = attr & 16 ? 'D' : 'F';
        int k = WideCharToMultiByte(CP_UTF8, STRICT, base, wlen(base), fr + len, 255, NULL, NULL);
        if (!k) goto fail;
        len += k;
        s += n + 1;
    }
    put32((u8 *)fr, len - 5);
    fr[4] = drag ? TYPE_DRAG : TYPE_FILES;
    if (drag) {
        char *ready = GlobalAlloc(0, 13);
        if (!ready) goto fail;
        memcpy(ready, fr, 13);
        if (!queue_frame(fr, len)) { fr = ready; goto fail; }
        fr = ready, len = 13;
        put32((u8 *)fr, 8);
        fr[4] = TYPE_READY;
    }
    u->frame = fr, u->len = len;
    HANDLE thread = CreateThread(NULL, 0, upload, u, 0, NULL);
    if (!thread) {
        if (drag) fr[4] = TYPE_FAILED, queue_frame(fr, len), fr = NULL;
        goto fail;
    }
    CloseHandle(thread);
    return 1;
fail:
    if (fr) GlobalFree(fr);
    if (u) GlobalFree(u);
    return 0;
}
static void send_clip(void) { // the window's thread, on WM_CLIPBOARDUPDATE; queues, never writes
    DWORD seq = GetClipboardSequenceNumber();
    if (GetClipboardOwner() == win || (seq && (seq == seq_sent || seq == seq_from_mac)))
        return; // a change we already sent, or one we just took from the Mac
    { // tell the Mac the Windows clipboard moved on, even if nothing below is sent (files, app objects, too big), so it
      // forgets what it last sent and a re-copy of that on the Mac is not taken for a duplicate (older hosts skip this)
        char *ch = GlobalAlloc(GMEM_FIXED, 5);
        if (ch) {
            ch[0] = ch[1] = ch[2] = ch[3] = 0, ch[4] = TYPE_CLIPCHG;
            queue_frame(ch, 5); // takes ch either way
        }
    }
    if (seq && have_pending) { // someone else replaced our file entry: its staging can go
        send_done(pending_id);
        have_pending = 0;
    }
    if (files_enabled && IsClipboardFormatAvailable(CF_HDROP)) {
        if (!open_clip()) return;
        HANDLE data = GetClipboardData(CF_HDROP);
        seq = GetClipboardSequenceNumber();
        if (seq && export_files(data, seq, NULL)) seq_sent = seq, remember(NULL);
        CloseClipboard();
        return;
    }
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        send_img_clip(seq); // no text: a bitmap, if there is one, goes as an image instead
        return;
    }
    if (!open_clip())
        return;
    HGLOBAL h = GetClipboardData(CF_UNICODETEXT);
    const WCHAR *w = h ? GlobalLock(h) : NULL;
    if (!w) {
        CloseClipboard();
        return;
    }
    int wn = wlen(w), need = wn ? WideCharToMultiByte(CP_UTF8, 0, w, wn, NULL, 0, NULL, NULL) : 0;
    char *u = need >= 0 && need <= MAXTEXT ? GlobalAlloc(GMEM_FIXED, need + 1) : NULL;
    if (u) {
        if (wn)
            WideCharToMultiByte(CP_UTF8, 0, w, wn, u, need, NULL, NULL);
        u[need] = 0;
    }
    GlobalUnlock(h);
    CloseClipboard();
    if (!u || sequal(u, last)) {
        if (u)
            GlobalFree(u);
        return;
    }
    int n = slen(u);
    char *fr = GlobalAlloc(GMEM_FIXED, n + 5);
    if (!fr) {
        GlobalFree(u);
        return;
    }
    fr[0] = n, fr[1] = n >> 8, fr[2] = n >> 16, fr[3] = n >> 24, fr[4] = TYPE_CLIP;
    if (n)
        memcpy(fr + 5, u, n);
    if (queue_frame(fr, n + 5)) {
        remember(u);
        seq_sent = seq;
    } else
        GlobalFree(u);
}

struct Incoming { HGLOBAL wide, dib, png; char *utf8; DWORD seq, generation; };
static DWORD generation;
static void set_clip(struct Incoming *in) { // the window's thread, on WM_APP
    int placed = 0, emptied = 0;
    if (in->wide && !open_clip())
        note("OpenClipboard for text", clip_err);
    else if (in->wide) {
        EmptyClipboard();
        emptied = 1;
        if (SetClipboardData(CF_UNICODETEXT, in->wide)) {
            in->wide = NULL;
            placed = 1;
            seq_from_mac = GetClipboardSequenceNumber(); // read while ours is still the latest change
        } else
            note("SetClipboardData(CF_UNICODETEXT)", GetLastError());
        CloseClipboard();
    }
    if (in->dib && !open_clip())
        note("OpenClipboard for an image", clip_err);
    // a newer Mac copy (generation) or a real Windows copy since (sequence moved AND someone else owns it now: Windows also
    // bumps the sequence for its own delayed synthesis of our previous image) wins
    else if (in->dib && in->png && (in->generation != generation || (in->seq != GetClipboardSequenceNumber() && GetClipboardOwner() != win)))
        CloseClipboard();
    else if (in->dib) {
        EmptyClipboard();
        emptied = 1;
        if (SetClipboardData(CF_DIB, in->dib)) {
            in->dib = NULL;
            UINT fmt = in->png ? RegisterClipboardFormatW(L"PNG") : 0;
            if (fmt && SetClipboardData(fmt, in->png))
                in->png = NULL;
            placed = 1;
            seq_from_mac = GetClipboardSequenceNumber();
        } else
            note("SetClipboardData(CF_DIB)", GetLastError());
        CloseClipboard();
    }
    if (emptied && have_pending) { // our text or image replaced (or emptied) a file entry from the Mac
        send_done(pending_id);
        have_pending = 0;
    }
    if (placed) { // Mac content is on the Windows clipboard now: the same Windows content copied again must still go to the Mac
        if (last)
            GlobalFree(last), last = NULL;
        if (lastimg)
            GlobalFree(lastimg), lastimg = NULL, lastimglen = 0;
    }
    if (in->utf8)
        GlobalFree(in->utf8);
    if (in->wide)
        GlobalFree(in->wide);
    if (in->dib)
        GlobalFree(in->dib);
    if (in->png)
        GlobalFree(in->png);
    GlobalFree(in);
}
static void set_clipfiles(struct Incoming *in) { // the window's thread, on WM_APP + 3
    char *list = in->utf8;
    char *id = list;
    if (!list || slen(id) < 9 || id[0] != 'b' || id[7] != '\n') {
        GlobalFree(in->utf8);
        GlobalFree(in);
        return;
    }
    for (int i = 1; i < 7; i++)
        if (!((id[i] >= '0' && id[i] <= '9') || ((id[i] | 32) >= 'a' && (id[i] | 32) <= 'z'))) {
            GlobalFree(in->utf8);
            GlobalFree(in);
            return;
        }
    list += 8;
    WCHAR prefix[] = L"\\\\10.0.2.2\\DavWWWRoot\\_drop\\b000000\\";
    int plen = wlen(prefix), count = 1;
    for (int i = 0; i < 7; i++)
        prefix[plen - 8 + i] = id[i];
    for (char *p = list; *p; p++)
        if (*p == '\n') count++;
    int bytes = (int)sizeof(DROPFILES) + (slen(list) + count * plen + count + 2) * (int)sizeof(WCHAR);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, (uintptr_t)bytes);
    WCHAR *base = h ? GlobalLock(h) : NULL;
    if (!base) {
        send_done(id);
        if (h)
            GlobalFree(h);
        GlobalFree(in->utf8);
        GlobalFree(in);
        return;
    }
    DROPFILES *df = (DROPFILES *)base;
    df->pFiles = (DWORD)sizeof(DROPFILES);
    df->fWide = TRUE;
    WCHAR *out = (WCHAR *)(base + sizeof(DROPFILES) / sizeof(WCHAR));
    int good = 0;
    for (int i = 0; i < count; i++) { // as in open_dropped: a name Windows cannot have is skipped
        char *start = list;
        int bad = 0;
        for (; *list && *list != '\n'; list++)
            if ((unsigned char)*list < 32 || *list == '/' || *list == '\\' || *list == ':' || *list == '?' ||
                *list == '*' || *list == '"' || *list == '<' || *list == '>' || *list == '|')
                bad = 1;
        int len = (int)(list - start);
        if (*list) list++;
        if (bad || !len || start[len - 1] == '.' || start[len - 1] == ' ')
            continue;
        memcpy(out, prefix, plen * 2);
        int wn = MultiByteToWideChar(CP_UTF8, 8, start, len, out + plen, len);
        if (!wn || plen + wn >= 260)
            continue;
        out += plen + wn;
        *out++ = 0;
        good++;
    }
    *out = 0;
    GlobalUnlock(h);
    if (!good) {
        GlobalFree(h);
        send_done(id);
        GlobalFree(in->utf8);
        GlobalFree(in);
        return;
    }
    static UINT pref_fmt;
    if (!pref_fmt)
        pref_fmt = RegisterClipboardFormatW(L"Preferred DropEffect");
    HGLOBAL eff = NULL;
    if (pref_fmt) {
        eff = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DWORD));
        DWORD *d = eff ? GlobalLock(eff) : NULL;
        if (d) {
            *d = DROPEFFECT_COPY;
            GlobalUnlock(eff);
        } else if (eff) {
            GlobalFree(eff), eff = NULL;
        }
    }
    if (!open_clip()) {
        GlobalFree(h);
        if (eff)
            GlobalFree(eff);
        send_done(id);
        GlobalFree(in->utf8);
        GlobalFree(in);
        return;
    }
    EmptyClipboard();
    int placed = SetClipboardData(CF_HDROP, h) != NULL;
    if (placed)
        h = NULL;
    if (placed && eff && SetClipboardData(pref_fmt, eff))
        eff = NULL;
    seq_from_mac = GetClipboardSequenceNumber(); // read while ours is still the latest change
    CloseClipboard();
    if (placed) {
        if (last) // the Mac's files replaced Windows' text or image: the same one copied again must still go to the Mac
            GlobalFree(last), last = NULL;
        if (lastimg)
            GlobalFree(lastimg), lastimg = NULL, lastimglen = 0;
        if (have_pending)
            send_done(pending_id);
        memcpy(pending_id, id, 7);
        pending_id[7] = 0;
        have_pending = 1;
    } else { // EmptyClipboard already dropped whatever entry was there
        if (have_pending) {
            send_done(pending_id);
            have_pending = 0;
        }
        send_done(id);
    }
    if (h)
        GlobalFree(h);
    if (eff)
        GlobalFree(eff);
    GlobalFree(in->utf8);
    GlobalFree(in);
}

static HANDLE z_mu;
static int opening, refreshing, mapping;
static int z_ok(void) { return GetFileAttributesW(L"Z:\\") != 0xFFFFFFFFu; }
static void map_z(void) { // map the shared folder if Z: is not usable: a drive Windows restored at sign-in before the network was up stays "Unavailable"
    if (z_ok())
        return;
    if (GetDriveTypeW(L"Z:\\") == DRIVE_REMOTE)
        WNetCancelConnection2W(L"Z:", 0, TRUE);
    NETRESOURCEW nr;
    memset(&nr, 0, sizeof nr);
    nr.scope = RESOURCE_CONNECTED, nr.type = RESOURCETYPE_DISK;
    nr.local = L"Z:", nr.remote = pCancelIoEx ? L"http://10.0.2.2/" : L"\\\\10.0.2.2\\_mac"; // Windows XP cannot make files in a server's root
    WNetAddConnection2W(&nr, NULL, NULL, 0); // no WebDAV: Explorer will fail on its own
}
static void ensure_z(void) {
    lockm(z_mu);
    map_z();
    unlockm(z_mu);
}
HINSTANCE ShellExecuteW(HWND, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, int);
void SHChangeNotify(LONG, UINT, const void *, const void *);
enum { SHCNE_UPDATEDIR = 0x1000, SHCNF_PATHW = 5 };
static int notifying;
static DWORD changed_thread(LPVOID path) { // a window open on this folder reads it again
    SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW, path, NULL);
    GlobalFree(path);
    __atomic_sub_fetch(&notifying, 1, __ATOMIC_RELAXED);
    return 0;
}
static void folder_changed(const u8 *data, u32 len) { // a path under Z: with slashes, empty for Z: itself
    WCHAR *path = len < 4096 ? GlobalAlloc(GMEM_FIXED, (4 + len) * sizeof(WCHAR)) : NULL;
    if (!path) return;
    memcpy(path, L"Z:\\", 3 * sizeof(WCHAR));
    int n = len ? MultiByteToWideChar(CP_UTF8, 8, (const char *)data, len, path + 3, len) : 0, bad = len && !n;
    for (int i = 3; i < 3 + n; i++) {
        if (path[i] == '/') path[i] = '\\';
        else bad |= path[i] < 32 || path[i] == '\\' || path[i] == ':';
    }
    path[3 + n] = 0;
    if (!bad && __atomic_add_fetch(&notifying, 1, __ATOMIC_RELAXED) <= 64) {
        HANDLE t = CreateThread(NULL, 0, changed_thread, path, 0, NULL);
        if (t) { CloseHandle(t); return; }
    }
    if (!bad) __atomic_sub_fetch(&notifying, 1, __ATOMIC_RELAXED);
    GlobalFree(path);
}
static DWORD open_thread(LPVOID arg) {
    WCHAR *path = arg;
    int *count = path ? &opening : &refreshing;
    if (!path)
        SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW, L"Z:\\", NULL);
    else {
        for (int i = 0; i < 10; i++) {
            ensure_z();
            if (z_ok()) break;
            Sleep(1000);
        }
        DWORD attr = GetFileAttributesW(path);
        if (attr != 0xFFFFFFFFu && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            int com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED) >= 0;
            ShellExecuteW(NULL, L"explore", path, NULL, NULL, 1);
            if (com) CoUninitialize();
        }
        GlobalFree(path);
    }
    __atomic_sub_fetch(count, 1, __ATOMIC_RELAXED);
    return 0;
}
static int reserved_device(const WCHAR *name, int n) {
    int k = 0;
    while (k < n && name[k] != '.') k++;
    while (k && name[k - 1] == ' ') k--;
    if (k != 3 && k != 4) return 0;
    WCHAR a = name[0] | 32, b = name[1] | 32, c = name[2] | 32;
    if (k == 3)
        return (a == 'c' && b == 'o' && c == 'n') || (a == 'p' && b == 'r' && c == 'n') ||
               (a == 'a' && b == 'u' && c == 'x') || (a == 'n' && b == 'u' && c == 'l');
    WCHAR d = name[3];
    return ((a == 'c' && b == 'o' && c == 'm') || (a == 'l' && b == 'p' && c == 't')) &&
           ((d >= '1' && d <= '9') || d == 0xb9 || d == 0xb2 || d == 0xb3);
}
static void open_share(const u8 *data, u32 len) {
    WCHAR *path = NULL;
    if (len != 1 || data[0] != 1) {
        WCHAR name[256];
        if (len > 255) return;
        int n = len ? MultiByteToWideChar(CP_UTF8, 8, (const char *)data, len, name, 256) : 0;
        if (len && (!n || reserved_device(name, n))) return;
        for (int i = 0; i < n; i++) {
            if (name[i] < 32 || name[i] == 0x7f) return;
            for (LPCWSTR p = L"\\/:*?\"<>|"; *p; p++)
                if (name[i] == *p) return;
        }
        if (n && (name[n - 1] == '.' || name[n - 1] == ' ')) return;
        path = GlobalAlloc(GMEM_FIXED, (4 + n) * sizeof(WCHAR));
        if (!path) return;
        memcpy(path, L"Z:\\", 3 * sizeof(WCHAR));
        memcpy(path + 3, name, n * sizeof(WCHAR));
        path[3 + n] = 0;
    }
    // Keep a separate refresh slot even when Explorer calls are blocked.
    int *count = path ? &opening : &refreshing;
    if (__atomic_add_fetch(count, 1, __ATOMIC_RELAXED) <= (path ? 4 : 1)) {
        HANDLE t = CreateThread(NULL, 0, open_thread, path, 0, NULL);
        if (t) { CloseHandle(t); return; }
    }
    __atomic_sub_fetch(count, 1, __ATOMIC_RELAXED);
    if (path) GlobalFree(path);
}
static DWORD z_thread(LPVOID a) { // at sign-in: keep trying for two minutes until Z: works
    (void)a;
    for (int i = 0; i < 60 && !z_ok(); i++) {
        ensure_z();
        if (!z_ok())
            Sleep(2000);
    }
    __atomic_store_n(&mapping, 0, __ATOMIC_RELAXED);
    return 0;
}
// Win64 uses a single calling convention. Slots below include IUnknown (0..2)
// and, on the automation interfaces, IDispatch (3..6).
typedef struct { u32 a; u16 b, c; u8 d[8]; } GUID;
typedef struct { u16 vt, reserved[3]; union { LONG index; u64 pair[2]; }; } Variant;
typedef struct { void **vt; } Com;
#define METHOD(o, slot, ...) ((i32 (*)(Com *, __VA_ARGS__))((o)->vt[slot]))
static void release(Com *o) {
    if (o) ((u32 (*)(Com *))o->vt[2])(o);
}
static int query(Com *o, const GUID *iid, Com **out) {
    return METHOD(o, 0, const GUID *, Com **)(o, iid, out) == 0 && *out;
}
static const GUID shellWindows = {0x9ba05972,0xf6a8,0x11cf,{0xa4,0x42,0,0xa0,0xc9,0x0a,0x8f,0x39}};
static const GUID windowsIID = {0x85cb6900,0x4d95,0x11cf,{0x96,0x0c,0,0x80,0xc7,0xf4,0xee,0x85}};
static const GUID webApp = {0x0002df05,0,0,{0xc0,0,0,0,0,0,0,0x46}};
static const GUID provider = {0x6d5140c1,0x7436,0x11ce,{0x80,0x34,0,0xaa,0,0x60,0x09,0xfa}};
static const GUID topBrowser = {0x4c96be40,0x915c,0x11cf,{0x99,0xd3,0,0xaa,0,0x4a,0xe8,0x37}};
static const GUID shellBrowser = {0x000214e2,0,0,{0xc0,0,0,0,0,0,0,0x46}};
static const GUID folderView = {0xcde725b0,0xccc9,0x4519,{0x91,0x7e,0x32,0x5d,0x72,0xfa,0xb4,0xce}};
static const GUID persistFolder = {0x1ac3d9f0,0x175c,0x11d1,{0x95,0xbe,0,0x60,0x97,0x97,0xea,0x4f}};
i32 CoCreateInstance(const GUID *, void *, DWORD, const GUID *, Com **);
void CoTaskMemFree(void *);
BOOL GetCursorPos(POINT *);
int GetSystemMetrics(int);
HWND WindowFromPoint(POINT);
HWND GetAncestor(HWND, UINT);
BOOL IsWindowVisible(HWND);
BOOL SetCursorPos(int, int);
typedef struct { WCHAR name[32]; uint16_t spec, drv, size, extra; DWORD fields; i32 x, y; DWORD orient, fixed; short color, duplex, yres, tt, collate; WCHAR form[32]; uint16_t logpix; DWORD bpp, w, h, flags, freq, icm[8]; } DevMode; // DEVMODEW, 220 bytes
_Static_assert(sizeof(DevMode) == 220, "DEVMODEW");
BOOL EnumDisplaySettingsW(const WCHAR *, DWORD, DevMode *);
i32 ChangeDisplaySettingsExW(const WCHAR *, DevMode *, HWND, DWORD, void *);
static i32 want_size; // "W H" from the Mac's window (type 10), packed w | h << 16
static int size_tries;
static int apply_size(void) { // 1: done or nothing to do; 0: the driver does not offer that size yet // Windows 10 keeps the mode it had when our driver replugs its monitor at a new size; Windows 11 follows on its own
    i32 v = __atomic_load_n(&want_size, __ATOMIC_ACQUIRE);
    DWORD w = (DWORD)v & 65535, h = (DWORD)v >> 16, i;
    DevMode m;
    if (!w || !h) return 1;
    memset(&m, 0, sizeof m), m.size = sizeof m;
    if (!EnumDisplaySettingsW(NULL, (DWORD)-1, &m) || (m.w == w && m.h == h)) return 1; // ENUM_CURRENT_SETTINGS
    if (!pCancelIoEx) { // Windows XP: our driver (drv/xp) offers the window's own size, Windows' has fixed ones: the largest that fits
        DWORD bw = 0, bh = 0;
        DevMode e;
        for (i = 0; memset(&e, 0, sizeof e), e.size = sizeof e, EnumDisplaySettingsW(NULL, i, &e); i++)
            if (e.w <= w && e.h <= h && (u64)e.w * e.h > (u64)bw * bh) bw = e.w, bh = e.h;
        if ((bw != w || bh != h) && size_tries < 2) return 0; // XP's first list can be from before the change
        if (!bw || (m.w == bw && m.h == bh)) return 1;
        w = bw, h = bh;
    }
    for (i = 0; ; i++) { // only a mode the driver offers now (its first is the Mac's size)
        DevMode e;
        memset(&e, 0, sizeof e), e.size = sizeof e;
        if (!EnumDisplaySettingsW(NULL, i, &e)) return 0;
        if (e.w == w && e.h == h) break;
    }
    m.w = w, m.h = h, m.fields = 0x80000 | 0x100000; // DM_PELSWIDTH | DM_PELSHEIGHT
    ChangeDisplaySettingsExW(NULL, &m, NULL, 1, NULL); // CDS_UPDATEREGISTRY
    return 1;
}
BOOL SHGetPathFromIDListW(const void *, WCHAR *);
i32 SHGetFolderPathW(HWND, int, HANDLE, DWORD, WCHAR *);

static int window_folder(Com *item, HWND target, WCHAR *path) {
    Com *app = NULL, *sp = NULL, *browser = NULL, *view = NULL, *fv = NULL, *pf = NULL;
    intptr_t hwnd = 0;
    HWND vw = NULL;
    void *pidl = NULL;
    int ok = query(item, &webApp, &app) &&
        METHOD(app, 37, intptr_t *)(app, &hwnd) == 0 && (HWND)hwnd == target && // get_HWND
        query(item, &provider, &sp) &&
        METHOD(sp, 3, const GUID *, const GUID *, Com **)(sp, &topBrowser, &shellBrowser, &browser) == 0 && browser &&
        METHOD(browser, 15, Com **)(browser, &view) == 0 && view && // QueryActiveShellView
        (METHOD(view, 3, HWND *)(view, &vw) != 0 || !vw || IsWindowVisible(vw)) && // IOleWindow::GetWindow: Windows 11 tabs share the frame, only the shown tab's view is visible
        query(view, &folderView, &fv) &&
        METHOD(fv, 5, const GUID *, Com **)(fv, &persistFolder, &pf) == 0 && pf && // GetFolder
        METHOD(pf, 5, void **)(pf, &pidl) == 0 && pidl && // GetCurFolder
        SHGetPathFromIDListW(pidl, path);
    CoTaskMemFree(pidl);
    release(pf); release(fv); release(view); release(browser); release(sp); release(app);
    return ok;
}
static void send_done(const char *id) {
    char *frame = GlobalAlloc(GMEM_FIXED, 12);
    if (frame) {
        memset(frame, 0, 5);
        frame[0] = 7;
        frame[4] = TYPE_DONE;
        memcpy(frame + 5, id, 7);
        queue_frame(frame, 12);
    }
}
static int explorer_folder(POINT pt, WCHAR *path) {
    HWND target = GetAncestor(WindowFromPoint(pt), 2); // GA_ROOT
    Com *windows = NULL;
    if (!target || CoCreateInstance(&shellWindows, NULL, 4, &windowsIID, &windows) != 0)
        return 0;
    LONG count = 0;
    int found = 0;
    METHOD(windows, 7, LONG *)(windows, &count); // get_Count
    for (LONG i = 0; i < count && !found; i++) {
        Variant v = {0};
        v.vt = 3; // VT_I4, passed by value to IShellWindows::Item
        v.index = i;
        Com *item = NULL;
        if (METHOD(windows, 8, Variant, Com **)(windows, v, &item) == 0 && item)
            found = window_folder(item, target, path);
        release(item);
    }
    release(windows);
    return found;
}

typedef struct {
    HWND owner;
    UINT func;
    LPCWSTR from, to;
    u16 flags;
    BOOL aborted;
    void *maps;
    LPCWSTR title;
} FileOp;
_Static_assert(sizeof(Variant) == 24 && sizeof(FileOp) == 56, "Win64 shell ABI");
int SHFileOperationW(FileOp *);
enum { FO_COPY = 2, FOF_RENAMEONCOLLISION = 8,
       FOF_ALLOWUNDO = 64, FOF_NOCONFIRMMKDIR = 512 };

static int coordinate(char **s, char end, int *value) {
    char *p = *s;
    int n = 0;
    while (*p >= '0' && *p <= '9') {
        n = 10 * n + *p++ - '0';
        if (n > 65535) return 0;
    }
    if (p == *s || *p != end) return 0;
    *value = n;
    *s = p + 1;
    return 1;
}
static void open_dropped(char *list) {
    POINT pt = {0};
    GetCursorPos(&pt);
    int x, y;
    if (!coordinate(&list, ' ', &x) || !coordinate(&list, '\n', &y)) return;
    // Finder drags bypass guest mouse events. Use the saved location if the
    // cursor moved during staging, without warping the user's pointer.
    int width = GetSystemMetrics(0), height = GetSystemMetrics(1);
    if (width > 0 && height > 0) {
        pt.x = (u64)x * width >> 16;
        pt.y = (u64)y * height >> 16;
    }
    char *id = list;
    if (slen(id) < 9 || id[0] != 'b' || id[7] != '\n') return;
    for (int i = 1; i < 7; i++)
        if (!(id[i] >= '0' && id[i] <= '9') && !((id[i] | 32) >= 'a' && (id[i] | 32) <= 'z')) return;
    list += 8;
    WCHAR to[261] = {0};
    int desktop = !explorer_folder(pt, to);
    if (desktop && SHGetFolderPathW(NULL, 0x10, NULL, 0, to) != 0) { send_done(id); return; }
    to[wlen(to) + 1] = 0;
    WCHAR prefix[] = L"\\\\10.0.2.2\\DavWWWRoot\\_drop\\b000000\\";
    int plen = wlen(prefix), count = 1;
    for (int i = 0; i < 7; i++) prefix[plen - 8 + i] = id[i];
    for (char *p = list; *p; p++)
        if (*p == '\n') count++;
    WCHAR *from = GlobalAlloc(GMEM_FIXED, (slen(list) + count * plen + 2) * sizeof(WCHAR));
    if (!from) { send_done(id); return; }
    WCHAR *out = from;
    int good = 0;
    for (int i = 0; i < count; i++) { // a name Windows cannot have is skipped, the rest still copied
        char *start = list;
        int bad = 0;
        for (; *list && *list != '\n'; list++)
            if ((unsigned char)*list < 32 || *list == '/' || *list == '\\' || *list == ':' || *list == '?' ||
                *list == '*' || *list == '"' || *list == '<' || *list == '>' || *list == '|')
                bad = 1;
        int len = (int)(list - start);
        if (*list) list++;
        if (bad || !len || start[len - 1] == '.' || start[len - 1] == ' ')
            continue;
        memcpy(out, prefix, plen * 2);
        int wn = MultiByteToWideChar(CP_UTF8, 8, start, len, out + plen, len);
        if (!wn || plen + wn >= 260)
            continue;
        out += plen + wn;
        *out++ = 0;
        good++;
    }
    *out = 0;
    if (!good) goto done;
    FileOp op = {NULL, FO_COPY, from, to, FOF_ALLOWUNDO | FOF_NOCONFIRMMKDIR | FOF_RENAMEONCOLLISION};
    SHFileOperationW(&op);
done:
    GlobalFree(from);
    send_done(id); // copied, cancelled or failed: Windows is done with the batch either way, so the Mac frees it
}
static u8 cur_px[256 * 256 * 4], cur_mask[256 * 32 * 2];
static void put16(char *p, u16 v) { p[0] = v, p[1] = v >> 8; }
static int send_cursor(u16 w, u16 h, u16 hx, u16 hy) {
    int n = (int)w * h * 4, len = n ? 8 + n : 0;
    char *fr = GlobalAlloc(GMEM_FIXED, len + 5);
    if (!fr)
        return 0;
    fr[0] = len, fr[1] = len >> 8, fr[2] = len >> 16, fr[3] = len >> 24, fr[4] = TYPE_CURSOR;
    if (n) put16(fr + 5, w), put16(fr + 7, h), put16(fr + 9, hx), put16(fr + 11, hy);
    if (n)
        memcpy(fr + 13, cur_px, n);
    return queue_frame(fr, len + 5);
}
static int mbit(const u8 *m, int stride, int x, int y) {
    return m[y * stride + (x >> 3)] >> (7 - (x & 7)) & 1;
}
static int get_planes(HDC dc, HBITMAP bm, int w, int h, int bpp, u8 *out) {
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.h.biSize = sizeof bi.h;
    bi.h.biWidth = w, bi.h.biHeight = -h;
    bi.h.biPlanes = 1, bi.h.biBitCount = bpp;
    if (bpp == 1)
        bi.c[0].red = bi.c[0].green = bi.c[0].blue = 0,
        bi.c[1].red = bi.c[1].green = bi.c[1].blue = 0xff;
    return GetDIBits(dc, bm, 0, h, out, &bi, 0) == h;
}
static int extract_cursor(HCURSOR hc, u16 *w, u16 *h, u16 *hx, u16 *hy) {
    ICONINFO ii;
    if (!GetIconInfo(hc, &ii))
        return 0;
    BITMAP bm;
    int ok = 0;
    HDC dc = NULL;
    HBITMAP src = ii.hbmColor ? ii.hbmColor : ii.hbmMask;
    if (src && GetObjectW(src, sizeof bm, &bm) && bm.bmWidth > 0 && bm.bmWidth <= 256 && bm.bmHeight > 0) {
        int cw = bm.bmWidth, ch = bm.bmHeight, mh;
        u8 *out = cur_px;
        dc = CreateCompatibleDC(NULL);
        if (dc && ii.hbmColor) {
            if (ch <= 256 && get_planes(dc, ii.hbmColor, cw, ch, 32, out)) {
                int any = 0, n = cw * ch * 4;
                for (int i = 3; i < n; i += 4)
                    if (out[i]) { any = 1; break; }
                mh = ch;
                int stride = (cw + 31) / 32 * 4;
                int have_mask = ii.hbmMask && stride * mh <= (int)sizeof cur_mask &&
                    get_planes(dc, ii.hbmMask, cw, mh, 1, cur_mask);
                if (any) {
                    for (int i = 0; i < n; i += 4) {
                        u32 a = out[i + 3];
                        if (!a)
                            out[i] = out[i + 1] = out[i + 2] = 0;
                        else if (a < 255) {
                            out[i] = (out[i] * a + 127) / 255;
                            out[i + 1] = (out[i + 1] * a + 127) / 255;
                            out[i + 2] = (out[i + 2] * a + 127) / 255;
                        }
                    }
                    ok = 1;
                } else if (have_mask) { // legacy color: AND=1 transparent, AND=0 opaque
                    for (int y = 0; y < ch; y++)
                        for (int x = 0; x < cw; x++) {
                            u8 *p = out + (y * cw + x) * 4;
                            if (mbit(cur_mask, stride, x, y))
                                p[0] = p[1] = p[2] = p[3] = 0;
                            else
                                p[3] = 255;
                        }
                    ok = 1;
                }
            }
        } else if (dc && !ii.hbmColor && !(ch & 1) && ch >= 2 && ch / 2 <= 256) {
            int mw = cw, h2 = ch / 2, stride = (mw + 31) / 32 * 4;
            if (stride * ch <= (int)sizeof cur_mask && get_planes(dc, ii.hbmMask, mw, ch, 1, cur_mask)) {
                const u8 *am = cur_mask, *xm = cur_mask + h2 * stride;
                for (int y = 0; y < h2; y++)
                    for (int x = 0; x < mw; x++) {
                        int a = mbit(am, stride, x, y), v = mbit(xm, stride, x, y);
                        u8 *p = out + (y * mw + x) * 4;
                        if (a && !v) { // transparent, unless beside an inverted pixel: white outline
                            int edge = 0;
                            for (int d = 0; d < 4 && !edge; d++) {
                                int nx = x + (d == 0) - (d == 1), ny = y + (d == 2) - (d == 3);
                                if (nx >= 0 && nx < mw && ny >= 0 && ny < h2 &&
                                    mbit(am, stride, nx, ny) && mbit(xm, stride, nx, ny))
                                    edge = 1;
                            }
                            if (edge)
                                p[0] = p[1] = p[2] = p[3] = 255;
                            else
                                p[0] = p[1] = p[2] = p[3] = 0;
                        } else if (!a && !v)
                            p[0] = p[1] = p[2] = 0, p[3] = 255;
                        else if (!a && v)
                            p[0] = p[1] = p[2] = p[3] = 255;
                        else
                            p[0] = p[1] = p[2] = 0, p[3] = 255;
                    }
                cw = mw, ch = h2;
                ok = 1;
            }
        }
        if (ok) {
            *w = (u16)cw, *h = (u16)ch;
            int hxv = (int)ii.xHotspot, hyv = (int)ii.yHotspot;
            if (hxv < 0) hxv = 0;
            if (hxv >= cw) hxv = cw - 1;
            if (hyv < 0) hyv = 0;
            if (hyv >= ch) hyv = ch - 1;
            *hx = (u16)hxv, *hy = (u16)hyv;
        }
    }
    if (dc)
        DeleteDC(dc);
    if (ii.hbmMask)
        DeleteObject(ii.hbmMask);
    if (ii.hbmColor)
        DeleteObject(ii.hbmColor);
    return ok;
}
// Is the desktop on the screen ours? SetCursorPos and GetCursorInfo reach no other: not the one of Windows' permission
// question or sign-in screen, which we may not even open, nor a screen saver's.
static int our_desktop(void) {
    WCHAR here[64], shown[64];
    DWORD n;
    HANDLE d = OpenInputDesktop(0, FALSE, 1); // DESKTOP_READOBJECTS
    if (!d) return 0;
    int ok = GetUserObjectInformationW(d, 2, shown, sizeof shown, &n) && // UOI_NAME
             GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), 2, here, sizeof here, &n);
    CloseDesktop(d);
    return !ok || !lstrcmpiW(here, shown);
}
static void send_hello(int off) { // "I place the pointer", or "0": not now. Only cursor_thread sends it, so an old one never comes last
    char *f = GlobalAlloc(GMEM_FIXED | GMEM_ZEROINIT, 6);
    if (!f) return;
    f[0] = off, f[4] = TYPE_POS, f[5] = '0';
    queue_frame(f, 5 + off);
}
static volatile int refused; // Windows did not let us place the pointer: a program with more rights is in front (an administrator's)
static DWORD cursor_thread(LPVOID a) {
    (void)a;
    HCURSOR last = NULL;
    int sent = -1, refresh = 0, away = 0, off = 0; // away: another desktop is on the screen; off: we cannot place the pointer
    DWORD told = GetTickCount() - 1000;
    for (int n = 0;; n++) {
        POINT at;
        if (n % 4 == 0 && away == our_desktop()) away = !away, sent = -1;
        if (n % 4 == 0 && !away && refused && GetCursorPos(&at) && SetCursorPos(at.x, at.y)) refused = 0; // where it is already
        // At once when it changes, or the Mac waits for a pointer that stays put; and every second, in case it fell back to nudging.
        if (off != (away || refused) || GetTickCount() - told >= 1000) {
            off = away || refused;
            told = GetTickCount();
            send_hello(off);
        }
        if (away) {
            Sleep(16);
            continue;
        }
        // The host may have restored or reopened COM2 while the handle stayed the same.
        if (++refresh == 188) refresh = 0, sent = -1;
        CURSORINFO ci;
        memset(&ci, 0, sizeof ci);
        ci.cbSize = sizeof ci;
        if (GetCursorInfo(&ci)) {
            int vis = ci.hCursor && (ci.flags & CURSOR_SHOWING) && !(ci.flags & CURSOR_SUPPRESSED);
            if (vis) {
                if (ci.hCursor != last || sent != 1) {
                    u16 w, h, hx, hy;
                    if (extract_cursor(ci.hCursor, &w, &h, &hx, &hy) && send_cursor(w, h, hx, hy)) {
                        last = ci.hCursor, sent = 1;
                    }
                }
            } else {
                if (sent != 0 && send_cursor(0, 0, 0, 0)) {
                    sent = 0;
                }
                last = NULL;
            }
        }
        Sleep(16);
    }
    return 0;
}
static DWORD hello_thread(LPVOID a) { // "I take pictures from the shared folder", every second
    (void)a;
    for (;;) {
        char *f = GlobalAlloc(GMEM_FIXED | GMEM_ZEROINIT, 5);
        if (f) {
            f[4] = TYPE_IMGSHARE;
            queue_frame(f, 5);
        }
        Sleep(1000);
    }
}
static HGLOBAL read_image(WCHAR *path, int bmp) {
    HANDLE f = CreateFileW(path, GENERIC_READ, 1, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    int64_t size;
    DWORD got, n = 0;
    u8 head[14];
    HGLOBAL h = NULL;
    if (!GetFileSizeEx(f, &size) || size < (bmp ? 54 : 8) || size > MAXIMG) goto done;
    if (bmp) {
        if (!ReadFile(f, head, 14, &got, NULL) || got != 14 || head[0] != 'B' || head[1] != 'M') goto done;
        u32 off = head[10] | head[11] << 8 | head[12] << 16 | (u32)head[13] << 24;
        if (off < 54 || off > size) goto done;
        size -= 14;
    }
    h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, size);
    u8 *p = h ? GlobalLock(h) : NULL;
    if (p) {
        while (n < size && ReadFile(f, p + n, (DWORD)size - n, &got, NULL) && got)
            n += got;
        if (!bmp && n == size && !same_bytes(p, (const u8 *)"\211PNG\r\n\032\n", 8)) n = 0;
        GlobalUnlock(h);
    }
    if (h && n != size) GlobalFree(h), h = NULL;
done:
    CloseHandle(f);
    return h;
}
static DWORD image_thread(LPVOID a) {
    struct Incoming *in = a;
    if (in->generation != *(volatile DWORD *)&generation) { // a newer image or text came while this one waited: skip the reads
        note("image (superseded)", 0);
        send_done(in->utf8);
        GlobalFree(in->utf8);
        GlobalFree(in);
        return 0;
    }
    WCHAR path[] = L"\\\\10.0.2.2\\DavWWWRoot\\_drop\\b000000\\image.png";
    int len = wlen(path);
    for (int i = 0; i < 7; i++) path[len - 17 + i] = in->utf8[i];
    in->png = read_image(path, 0);
    for (int i = 0; !in->png && i < 20 && in->generation == *(volatile DWORD *)&generation; i++) {
        DWORD e = GetLastError(); // 53/67: the WebDAV client is not started yet (Explorer starts it on demand; plain CreateFile does not)
        if (e != 53 && e != 67 && e != 2 && e != 3)
            break;
        ensure_z(); // mapping Z: starts the WebClient service
        Sleep(500);
        in->png = read_image(path, 0);
    }
    if (!in->png) note("reading image.png from the share", GetLastError());
    memcpy(path + len - 3, L"bmp", 6);
    if (in->png && in->generation == *(volatile DWORD *)&generation) {
        in->dib = read_image(path, 1);
        if (!in->dib) note("reading image.bmp from the share", GetLastError());
    }
    send_done(in->utf8);
    if (!in->dib || !PostMessageW(win, WM_APP + 5, 0, (LPARAM)in)) {
        if (in->png) GlobalFree(in->png);
        if (in->dib) GlobalFree(in->dib);
        GlobalFree(in->utf8);
        GlobalFree(in);
    }
    return 0;
}
static DWORD drop_thread(LPVOID a) {
    if (CoInitializeEx(NULL, COINIT_APARTMENTTHREADED) >= 0) {
        open_dropped(a);
        CoUninitialize();
    } else { // no COM, no copy: still tell the Mac the batch is finished, or it leaks staged
        char *p = a;
        int x, y;
        if (coordinate(&p, ' ', &x) && coordinate(&p, '\n', &y))
            send_done(p);
    }
    GlobalFree(a);
    return 0;
}

/* The reader thread's parser: the same framing, a byte at a time. */
enum { HDR, PAY, SKIP };
static u8 hdr[5], hgot, type, state;
static u8 *pay;
static u32 paycap, paylen, pgot, skip;
static void set_clock(const u8 *p) {
    u64 want = 0;
    for (int i = 0; i < 8; i++)
        want |= (u64)p[i] << (8 * i);
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    u64 now = ((((u64)ft.hi << 32) | ft.lo) / 10000) - 11644473600000ull;
    u64 diff = now > want ? now - want : want - now;
    if (diff <= 2000)
        return;
    if (want > 253402300799999ull) return; // through year 9999, before multiplying
    u64 ticks = (want + 11644473600000ull) * 10000;
    ft.lo = (DWORD)ticks, ft.hi = (DWORD)(ticks >> 32);
    SYSTEMTIME st;
    if (FileTimeToSystemTime(&ft, &st)) SetSystemTime(&st);
}
static void deliver(void) {
    if (type == TYPE_OPEN && paylen > 1 && pay[0] == 1) { folder_changed(pay + 1, paylen - 1); return; }
    if (type == TYPE_OPEN) { open_share(pay, paylen); return; }
    if (type == TYPE_FILES && paylen == 1) { PostMessageW(win, WM_APP + 8, pay[0] == '1', 0); return; }
    if (type == TYPE_DRAG && (!paylen || paylen == 8)) {
        LPARAM id = 0;
        if (paylen) memcpy(&id, pay, 8);
        PostMessageW(win, WM_APP + 9, 0, id);
        return;
    }
    if (type == TYPE_TIME) {
        if (paylen == 8)
            set_clock(pay);
        return;
    }
    if (type == TYPE_SIZE) { // "W H": the Mac's window size; after the replug has had its chance, set it if Windows did not
        int v[2] = {0, 0}, k = 0;
        for (u32 i = 0; i < paylen && k < 2; i++) {
            char c = pay[i];
            if (c >= '0' && c <= '9') v[k] = v[k] * 10 + (c - '0');
            else if (c == ' ') k++;
        }
        if (k == 1 && v[0] >= 640 && v[0] <= 8192 && v[1] >= 480 && v[1] <= 8192) {
            __atomic_store_n(&want_size, v[0] | v[1] << 16, __ATOMIC_RELEASE);
            PostMessageW(win, WM_APP + 10, 0, 0);
        }
        return;
    }
    if (type == TYPE_POS) { // "X Y" in screen pixels: the Mac's pointer is here, put Windows' there
        int v[2] = {0, 0}, k = 0, neg = 0;
        for (u32 i = 0; i < paylen && k < 2; i++) {
            char c = pay[i];
            if (c == '-') neg = 1;
            else if (c >= '0' && c <= '9') v[k] = v[k] * 10 + (c - '0');
            else if (c == ' ') { if (neg) v[k] = -v[k]; neg = 0, k++; }
        }
        if (k == 1) {
            if (neg) v[1] = -v[1];
            if (!SetCursorPos(v[0], v[1])) refused = 1;
        }
        return;
    }
    if (type == TYPE_SHARE && paylen == 1 && pay[0] == '1') {
        if (__atomic_exchange_n(&mapping, 1, __ATOMIC_RELAXED)) return;
        HANDLE t = CreateThread(NULL, 0, z_thread, NULL, 0, NULL);
        if (t) CloseHandle(t);
        else __atomic_store_n(&mapping, 0, __ATOMIC_RELAXED);
        return;
    }
    if (type == TYPE_IMGSHARE) {
        if (paylen != 17 || pay[0] != 'b' || !same_bytes(pay + 7, (const u8 *)"\nimage.png", 10)) return;
        for (int i = 1; i < 7; i++)
            if (!(pay[i] >= '0' && pay[i] <= '9') && !((pay[i] | 32) >= 'a' && (pay[i] | 32) <= 'z')) return;
    }
    if (type == TYPE_DROP || type == TYPE_CLIPFILES || type == TYPE_IMGSHARE) {
        if (!win)
            return;
        char *u = GlobalAlloc(GMEM_FIXED, paylen + 1);
        struct Incoming *in = GlobalAlloc(GMEM_FIXED | GMEM_ZEROINIT, sizeof *in);
        if (!u || !in) {
            if (type == TYPE_IMGSHARE) send_done((char *)pay);
            if (u)
                GlobalFree(u);
            if (in)
                GlobalFree(in);
            return;
        }
        if (paylen)
            memcpy(u, pay, paylen);
        u[paylen] = 0;
        in->wide = in->dib = NULL, in->utf8 = u;
        if (!PostMessageW(win, type == TYPE_DROP ? WM_APP + 2 : type == TYPE_IMGSHARE ? WM_APP + 4 : WM_APP + 3, 0, (LPARAM)in)) {
            if (type == TYPE_IMGSHARE) send_done(u);
            GlobalFree(u);
            GlobalFree(in);
        }
        return;
    }
    if (type == TYPE_CLIPIMG) { // a BMP file from the Mac: CF_DIB is the same bytes without its 14-byte header
        if (!win || paylen < 54 || pay[0] != 'B' || pay[1] != 'M')
            return;
        u32 off = pay[10] | pay[11] << 8 | pay[12] << 16 | (u32)pay[13] << 24;
        if (off < 54 || off > paylen)
            return;
        HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, paylen - 14);
        struct Incoming *in = GlobalAlloc(GMEM_FIXED | GMEM_ZEROINIT, sizeof *in);
        u8 *dib = h ? GlobalLock(h) : NULL;
        if (!dib || !in) {
            if (dib)
                GlobalUnlock(h);
            if (h)
                GlobalFree(h);
            if (in)
                GlobalFree(in);
            return;
        }
        memcpy(dib, pay + 14, paylen - 14);
        GlobalUnlock(h);
        in->wide = NULL, in->dib = h, in->utf8 = NULL;
        if (!PostMessageW(win, WM_APP + 1, 0, (LPARAM)in)) {
            GlobalFree(h);
            GlobalFree(in);
        }
        return;
    }
    if (type != TYPE_CLIP || !win)
        return;
    int need = paylen ? MultiByteToWideChar(CP_UTF8, 0, (char *)pay, (int)paylen, NULL, 0) : 1;
    if (need <= 0)
        return;
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, (need + 1) * sizeof(WCHAR));
    char *u = GlobalAlloc(GMEM_FIXED, paylen + 1);
    struct Incoming *in = GlobalAlloc(GMEM_FIXED | GMEM_ZEROINIT, sizeof *in);
    WCHAR *w = h ? GlobalLock(h) : NULL;
    if (!w || !u || !in) {
        if (w)
            GlobalUnlock(h);
        if (h)
            GlobalFree(h);
        if (u)
            GlobalFree(u);
        if (in)
            GlobalFree(in);
        return;
    }
    if (paylen) // an empty frame has no pay buffer at all
        MultiByteToWideChar(CP_UTF8, 0, (char *)pay, (int)paylen, w, need);
    w[need] = 0;
    GlobalUnlock(h);
    if (paylen)
        memcpy(u, pay, paylen);
    u[paylen] = 0;
    in->wide = h, in->dib = NULL, in->utf8 = u;
    if (!PostMessageW(win, WM_APP + 1, 0, (LPARAM)in)) {
        GlobalFree(h);
        GlobalFree(u);
        GlobalFree(in);
    }
}
static void parser_reset(void) {
    memset(hdr, 0, sizeof hdr);
    hgot = type = state = paylen = pgot = skip = 0;
}
static void feed(u8 c) {
    if (state == SKIP) {
        if (skip && !--skip)
            state = HDR;
    } else if (state == PAY) {
        pay[pgot++] = c;
        if (pgot == paylen) {
            deliver();
            state = HDR;
        }
    } else {
        hdr[hgot++] = c;
        if (hgot == 5) {
            paylen = hdr[0] | hdr[1] << 8 | hdr[2] << 16 | (u32)hdr[3] << 24;
            type = hdr[4], hgot = 0;
            if (paylen > (type == TYPE_CLIPIMG ? MAXIMG : MAXTEXT))
                skip = paylen, state = SKIP;
            else if (!paylen)
                deliver();
            else if (paycap < paylen + 1) {
                u8 *p = GlobalAlloc(GMEM_FIXED, paylen + 1);
                if (!p)
                    skip = paylen, state = SKIP;
                else {
                    if (pay)
                        GlobalFree(pay);
                    pay = p, paycap = paylen + 1, pgot = 0, state = PAY;
                }
            } else
                pgot = 0, state = PAY;
        }
    }
}
static HANDLE open_com(void) {
    for (;;) {
        HANDLE h = CreateFileW(L"\\\\.\\COM2", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, 0);
        if (h != INVALID_HANDLE_VALUE) {
            DCB d;
            COMMTIMEOUTS t;
            memset(&d, 0, sizeof d);
            memset(&t, 0, sizeof t);
            t.ri = 0xFFFFFFFFu; // overlapped reads complete on the first bytes, writes do not wait on reads
            t.rm = 0xFFFFFFFFu, t.rc = 200, t.wc = 5000; // with ri = MAXDWORD: a read returns as soon as a byte is there
            int big = SetupComm(h, 1 << 20, 1 << 16); // a 1 MiB receive buffer: an image frame streams without stalling the host
            if (!big)
                note("SetupComm", GetLastError());
            if (GetCommState(h, &d)) {
                d.len = sizeof d, d.baud = 115200, d.bytesize = 8, d.parity = 0, d.stopbits = 0;
                // fBinary, DTR on, RTS handshake: Windows lowers RTS while its buffer is nearly full, and the host
                // holds its bytes until RTS is up again, so nothing is dropped. DTR on tells the host we do this
                // (older tools leave DTR off and get the old behaviour).
                d.flags = 0x1 | 0x10 | 0x2000;
                d.xonlim = big ? 4096 : 512, d.xofflim = big ? 16384 : 1024; // limits must fit the buffer we really got
                if (!SetCommState(h, &d))
                    note("SetCommState", GetLastError());
            }
            SetCommTimeouts(h, &t);
            PurgeComm(h, PURGE_TX);
            return h;
        }
        Sleep(2000);
    }
}
static void reopen_com(void) { // the reader thread alone: close the dead handle, resync the parser
    lockm(com_mu);
    HANDLE old = com;
    com = INVALID_HANDLE_VALUE;
    unlockm(com_mu);
    if (old && old != INVALID_HANDLE_VALUE) {
        while (WaitForSingleObject(wr_mu, 50)) // the writer may start a write after a cancel: keep cancelling
            if (pCancelIoEx) pCancelIoEx(old, NULL); // until it is out of write_all_ov and no longer uses old
        CloseHandle(old);
        unlockm(wr_mu);
    }
    parser_reset();
    HANDLE h = open_com();
    lockm(com_mu);
    com = h;
    unlockm(com_mu);
    com_dead = 0;
}
static DWORD reader(LPVOID a) { // owns ov_rx and the parser; waits in slices so a writer death cancels it
    (void)a;
    static u8 buf[65536];
    DWORD last = GetTickCount();
    parser_reset();
    for (;;) {
        HANDLE h = com_now();
        if ((state != HDR || hgot) && GetTickCount() - last > 5000) { // a frame stalled midway: bytes were lost. Reopening
            note("a frame stalled; bytes of it read", state == PAY ? (DWORD)pgot : hgot); // the port resets the 16550, which makes
            com_dead = 1;                                                           // the host drop the rest of its frame:
            last = GetTickCount();                                                  // both sides start again at a header
            continue;
        }
        if (com_dead || !h || h == INVALID_HANDLE_VALUE) {
            reopen_com();
            continue;
        }
        memset(&ov_rx, 0, sizeof ov_rx);
        ov_rx.event = ev_rx;
        ResetEvent(ev_rx);
        DWORD n = 0;
        BOOL ok = ReadFile(h, buf, sizeof buf, &n, &ov_rx);
        if (!ok && GetLastError() == ERROR_IO_PENDING) {
            for (;;) {
                if (WaitForSingleObject(ev_rx, 50) == WAIT_OBJECT_0) {
                    ok = GetOverlappedResult(h, &ov_rx, &n, FALSE);
                    break;
                }
                if (com_dead) {
                    CancelIo(h); // this thread's only
                    ok = GetOverlappedResult(h, &ov_rx, &n, TRUE);
                    break;
                }
            }
        }
        if (!ok) {
            com_dead = 1;
            continue;
        }
        for (DWORD i = 0; i < n; i++)
            feed(buf[i]);
        if (n) // after feeding: a slow deliver() of a big frame does not count as a stall
            last = GetTickCount();
    }
    return 0;
}
i32 OleInitialize(void *);
i32 RegisterDragDrop(HWND, Com *);
void ReleaseStgMedium(void *);
BOOL ShowWindow(HWND, int);
BOOL DestroyWindow(HWND);
BOOL SetWindowPos(HWND, HWND, int, int, int, int, UINT);
BOOL SetLayeredWindowAttributes(HWND, DWORD, u8, DWORD);
short GetAsyncKeyState(int);
BOOL KillTimer(HWND, uintptr_t);
uintptr_t SetTimer(HWND, uintptr_t, UINT, void *);

static HWND edge;
static char armed[9];
static i32 target_query(Com *self, const GUID *g, Com **out) {
    *out = NULL;
    if ((g->a && g->a != 0x122) || !same_bytes((u8 *)g + 4, (u8 *)&webApp + 4, 12)) return 0x80004002;
    *out = self;
    return 0;
}
static u32 target_ref(Com *self) { return 1; }
static int edge_ticks, edge_entered; // since the button came up; a drag is over the edge
static i32 target_enter(Com *self, Com *data, DWORD keys, POINT pt, DWORD *effect) {
    *effect = 0, edge_entered = 1;
    if (armed[0] && (keys & 1)) {
        struct { u16 format; void *device; DWORD aspect; LONG index; DWORD medium; } fmt = {CF_HDROP, NULL, 1, -1, 1};
        struct { DWORD medium; HANDLE data; Com *owner; } st = {0};
        if (!METHOD(data, 3, void *, void *)(data, &fmt, &st)) {
            if (st.medium == 1 && export_files(st.data, 0, armed)) armed[0] = 0;
            ReleaseStgMedium(&st);
        }
    }
    return 0;
}
static i32 target_over(Com *self, DWORD keys, POINT pt, DWORD *effect) { *effect = 0; return 0; }
static i32 target_leave(Com *self) { PostMessageW(win, WM_APP + 9, 1, 0); return 0; } // with no drop effect, release comes here, not to Drop
static i32 target_drop(Com *self, Com *data, DWORD keys, POINT pt, DWORD *effect) { // released: the Mac has the drag now
    *effect = 0;
    PostMessageW(win, WM_APP + 9, 1, 0); // hide the edge at once, not at the next 100 ms tick
    return 0;
}
static void *target_vt[] = {target_query, target_ref, target_ref, target_enter, target_over, target_leave, target_drop};
static Com target = {target_vt};
static int left_down(void) { return GetAsyncKeyState(GetSystemMetrics(23) ? 2 : 1) & 0x8000; } // SM_SWAPBUTTON: logical left is then VK_RBUTTON
// The button's state changes before the program that drags has seen the release. With the edge gone by then, the release fell
// on what is below it, and Explorer copied the file to the desktop too. So the edge stays until the drag has left it (over), for
// 5 s at most, or for half a second when no drag came to it.
static void arm_edge(HINSTANCE inst, LPCWSTR cls, LPARAM id, int over) {
    if (!id || !left_down()) {
        armed[0] = 0;
        if (edge && !over && !left_down() && IsWindowVisible(edge) && ++edge_ticks < (edge_entered ? 50 : 6)) return; // the timer comes back here
        if (edge) KillTimer(edge, 1), ShowWindow(edge, 0);
        return;
    }
    if (!edge) {
        HWND h = CreateWindowExW(pCancelIoEx ? 0x08080088 : 0x08000088, cls, L"", 0x80000000, 0, 0, 1, 1, NULL, NULL, inst, NULL);
        if (!h) return;
        if ((pCancelIoEx && !SetLayeredWindowAttributes(h, 0, 1, 2)) || RegisterDragDrop(h, &target)) {
            DestroyWindow(h); // not left behind for each later try
            return;
        }
        edge = h;
    }
    memcpy(armed, &id, 8);
    edge_ticks = edge_entered = 0;
    // every monitor, not only the primary (SM_XVIRTUALSCREEN, SM_YVIRTUALSCREEN, SM_CXVIRTUALSCREEN, SM_CYVIRTUALSCREEN).
    // Known limit: tools started elevated cannot take an OLE drag from a normal Explorer (UIPI); the setup runs them unelevated.
    POINT pt = {0, 0};
    int at = GetCursorPos(&pt);
    if (pCancelIoEx) SetWindowPos(edge, (HWND)(intptr_t)-1, GetSystemMetrics(76), GetSystemMetrics(77), GetSystemMetrics(78), GetSystemMetrics(79), 0x50);
    else SetWindowPos(edge, (HWND)(intptr_t)-1, pt.x - 1, pt.y - 1, 3, 3, 0x50); // Windows XP finds no window so close to transparent under the pointer: a small one that is not
    SetTimer(edge, 1, 100, NULL);
    if (at) {
        if (!pCancelIoEx) SetCursorPos(pt.x ? pt.x - 1 : 1, pt.y); // Windows XP: only a real move counts
        SetCursorPos(pt.x, pt.y);
    }
}
static LRESULT wndproc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    (void)wp;
    switch (m) {
    case WM_APP + 8: // drag-out and file copies (4 and 5 are the image paste)
        files_enabled = (int)wp;
        return 0;
    case WM_APP + 9:
        arm_edge(GetModuleHandleW(NULL), L"SuperfastSftools", lp, (int)wp);
        return 0;
    case WM_APP + 10:
        size_tries = 0;
        SetTimer(win, 7, 300, NULL); // soon: Windows 10 never follows a later replug by itself; Windows 11 has usually switched already
        return 0;
    case 0x113:
        if (h == win && wp == 7) {
            if (apply_size() || ++size_tries >= 15) // the new size shows up once the replug is through; give up after ~4.5 s
                KillTimer(win, 7);
            return 0;
        }
        if (h == win && wp == 8) { // Windows XP
            static DWORD seq;
            DWORD now = GetClipboardSequenceNumber();
            if (now != seq) seq = now, send_clip();
            return 0;
        }
        if (h == edge && IsWindowVisible(edge) && !left_down())
            arm_edge(NULL, NULL, 0, 0);
        return 0;
    case WM_CLIPBOARDUPDATE:
        send_clip();
        return 0;
    case WM_APP + 4: {
        struct Incoming *in = (struct Incoming *)(intptr_t)lp;
        in->seq = GetClipboardSequenceNumber();
        in->generation = ++generation;
        HANDLE t = CreateThread(NULL, 0, image_thread, in, 0, NULL);
        if (t)
            CloseHandle(t);
        else {
            send_done(in->utf8);
            GlobalFree(in->utf8);
            GlobalFree(in);
        }
        return 0;
    }
    case WM_APP + 1:
        generation++;
        // fall through
    case WM_APP + 5:
        set_clip((struct Incoming *)(intptr_t)lp);
        return 0;
    case WM_APP + 2: {
        struct Incoming *in = (struct Incoming *)(intptr_t)lp;
        HANDLE t = CreateThread(NULL, 0, drop_thread, in->utf8, 0, NULL);
        if (t)
            CloseHandle(t);
        else
            GlobalFree(in->utf8);
        GlobalFree(in);
        return 0;
    }
    case WM_APP + 3:
        generation++;
        set_clipfiles((struct Incoming *)(intptr_t)lp);
        return 0;
    case WM_DESTROY:
        if (h != win) return 0; // the drag edge shares the class: only the main window's end quits
        if (have_pending) {
            send_done(pending_id);
            have_pending = 0;
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}
// Started at sign-in from HKLM Run as %ProgramFiles%\Superfast\sftools.exe (setup.cmd). If that copy is gone
// (something in Windows deleted it once, 2026-12-20, and copy/paste and drag died silently), the tools started
// from anywhere else, such as the tools disc, put a copy in %LOCALAPPDATA%\Superfast and start it at this user's
// sign-in (HKCU Run, no administrator needed). Once setup.cmd puts the Program Files copy back, that user copy
// stands down and removes its Run entry, so an older copy never wins over the installed one.
#define RUN_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
static int wcat(WCHAR *d, int cap, const WCHAR *s) { // append; 0 if it does not fit
    int n = 0;
    while (d[n]) n++;
    while (*s) { if (n + 1 >= cap) return 0; d[n++] = *s++; }
    d[n] = 0;
    return 1;
}
static int wsame(const WCHAR *a, const WCHAR *b) { return lstrcmpiW(a, b) == 0; }
static WCHAR self[520], pf[520], dir[520], user[520], cmd[540]; // static: once, before any thread; no __chkstk with /nodefaultlib
static int install_paths(void) {
    DWORD n = GetModuleFileNameW(NULL, self, 519);
    if (!n || n >= 519) return 0;
    n = GetEnvironmentVariableW(L"ProgramFiles", pf, 400);
    if (!n || n >= 400 || !wcat(pf, 520, L"\\Superfast\\sftools.exe")) return 0;
    n = GetEnvironmentVariableW(L"LOCALAPPDATA", dir, 400);
    if (!n) // Windows XP
        n = SHGetFolderPathW(NULL, 0x1c /* CSIDL_LOCAL_APPDATA */, NULL, 0, dir) ? 0 : 1;
    if (!n || n >= 400 || !wcat(dir, 520, L"\\Superfast")) return 0;
    return wcat(user, 520, dir) && wcat(user, 520, L"\\sftools.exe");
}
#define HKCU ((HANDLE)(intptr_t)(i32)0x80000001u) // sign-extended, as winreg.h has it
static int stale_user_copy(void) { // before the single-instance mutex: the installed copy is back, so this one stands down
    if (!install_paths() || GetFileAttributesW(pf) == 0xFFFFFFFFu || !wsame(self, user)) return 0;
    HANDLE k;
    if (!RegCreateKeyExW(HKCU, RUN_KEY, 0, NULL, 0, 2 /* KEY_SET_VALUE */, NULL, &k, NULL))
        RegDeleteValueW(k, L"SuperfastClipboard"), RegCloseKey(k);
    return 1;
}
static void self_install(void) { // holding the mutex: copy ourselves for this user and start at sign-in
    if (!*user || GetFileAttributesW(pf) != 0xFFFFFFFFu) return;
    if (!wsame(self, user)) {
        CreateDirectoryW(dir, NULL);
        SetFileAttributesW(user, 0x80); // an older copy: read-only if it came from a disc
        if (!CopyFileW(self, user, FALSE)) { note("CopyFile", GetLastError()); return; }
    }
    if (!wcat(cmd, 540, L"\"") || !wcat(cmd, 540, user) || !wcat(cmd, 540, L"\"")) return;
    DWORD bytes = 0;
    while (cmd[bytes]) bytes++;
    HANDLE k;
    i32 r = RegCreateKeyExW(HKCU, RUN_KEY, 0, NULL, 0, 2 /* KEY_SET_VALUE */, NULL, &k, NULL);
    if (!r) r = RegSetValueExW(k, L"SuperfastClipboard", 0, 1 /* REG_SZ */, cmd, (bytes + 1) * 2), RegCloseKey(k);
    if (r) note("RegSetValueEx", (DWORD)r);
}
static void find_new(void) {
    HINSTANCE k = GetModuleHandleW(L"kernel32.dll"), u = GetModuleHandleW(L"user32.dll");
    pCancelIoEx = GetProcAddress(k, "CancelIoEx");
    pAddClipboardFormatListener = GetProcAddress(u, "AddClipboardFormatListener");
    pRemoveClipboardFormatListener = GetProcAddress(u, "RemoveClipboardFormatListener");
    pSetProcessDPIAware = GetProcAddress(u, "SetProcessDPIAware");
}
static int sf_main(HINSTANCE inst) {
    find_new();
    if (stale_user_copy())
        return 0;
    HANDLE one = CreateMutexW(NULL, TRUE, L"SuperfastSftools");
    if (one && GetLastError() == 183) // already running
        return 0;
    self_install();
    if (pSetProcessDPIAware) pSetProcessDPIAware();
    // Windows XP: a pointer with a shadow is one it draws into the picture, which trails behind the Mac's; without one our driver
    // (drv/xp) takes it. For this session only: the setting stays as the user has it.
    if (!pCancelIoEx) SystemParametersInfoW(0x101b, 0, NULL, 0); // SPI_SETCURSORSHADOW
    OleInitialize(NULL);
    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.proc = wndproc, wc.inst = inst, wc.cls = L"SuperfastSftools";
    if (!RegisterClassW(&wc))
        return 1;
    win = CreateWindowExW(0, wc.cls, L"", 0, 0, 0, 0, 0, (HWND)(intptr_t)-3, NULL, inst, NULL); // HWND_MESSAGE
    if (!win)
        return 1;
    ev_rx = CreateEventW(NULL, TRUE, FALSE, NULL);
    ev_tx = CreateEventW(NULL, TRUE, FALSE, NULL);
    q_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    com_mu = CreateMutexW(NULL, FALSE, NULL);
    q_mu = CreateMutexW(NULL, FALSE, NULL);
    wr_mu = CreateMutexW(NULL, FALSE, NULL);
    z_mu = CreateMutexW(NULL, FALSE, NULL);
    if (!z_mu || !ev_rx || !ev_tx || !q_ev || !com_mu || !q_mu || !wr_mu)
        return 1;
    com = open_com();
    CloseHandle(CreateThread(NULL, 0, reader, NULL, 0, NULL));
    CloseHandle(CreateThread(NULL, 0, writer, NULL, 0, NULL));
    CloseHandle(CreateThread(NULL, 0, hello_thread, NULL, 0, NULL));
    CloseHandle(CreateThread(NULL, 0, cursor_thread, NULL, 0, NULL));
    // DAV is also up without SHARE. Only map Z: if the host confirms a share.
    char *query = GlobalAlloc(GMEM_FIXED, 5);
    if (query) {
        memset(query, 0, 5);
        query[4] = TYPE_SHARE;
        queue_frame(query, 5);
    }
    if (pAddClipboardFormatListener) pAddClipboardFormatListener(win);
    else SetTimer(win, 8, 300, NULL);
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0)
        DispatchMessageW(&msg);
    if (pRemoveClipboardFormatListener) pRemoveClipboardFormatListener(win);
    CloseHandle(com_now());
    return 0;
}
// With /nodefaultlib the loader hands the entry point the PEB, not a WinMain command line:
// take the image base from the loader and leave through ExitProcess (the threads run on).
void WinMainCRTStartup(void) {
    ExitProcess((UINT)sf_main(GetModuleHandleW(NULL)));
}
