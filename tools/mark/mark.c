// SPDX-License-Identifier: GPL-3.0-only
// Hides the "Test Mode" text that Windows draws in the corner of the desktop, with the edition and build lines under it.
// Windows stays in test mode: only the text goes. sfmark.exe hooks the desktop's own thread, which loads this DLL into Explorer.
// There the text functions that shell32.dll and uxtheme.dll import are pointed at p0() to p5(), which leave out those lines
// (build 26100 uses ExtTextOutW from shell32.dll). No file or setting of Windows changes: "sfmark.exe off" puts the imports back.
// How Windows draws it was learned from the notes of FPNDev/no-test-mode-wm and wrstt/wd11 (both MIT); none of their code is here.
#include <windows.h>
#define NF 6
static const char *const name[NF] = {"DrawTextW", "DrawTextExW", "ExtTextOutW", "DrawThemeTextEx", "DrawThemeText", "DrawShadowText"};
static const WCHAR *const home[NF] = {L"user32.dll", L"user32.dll", L"gdi32.dll", L"uxtheme.dll", L"uxtheme.dll", L"comctl32.dll"};
static void *real[NF]; static struct { void **at, *was; int f; } slots[256]; static int ns;
static WCHAR mode[128], num[32], lab[128]; // lab: Windows 10 19045 and 11 26300 draw the number of the version they grew out of
static LONG state; // 1: in place
static DWORD desk; // the desktop's thread: other windows of Explorer keep all their text
#ifdef MARK_LOG // for tests: MARK_LOG=1 sh build.sh, and an empty log.txt beside the DLL
static WCHAR logp[MAX_PATH];
static void log_(const WCHAR *t, int n, UINT f, int hid) {
    if (!logp[0] || GetFileAttributesW(logp) == INVALID_FILE_ATTRIBUTES) return;
    HANDLE h = CreateFileW(logp, FILE_APPEND_DATA, 3, 0, OPEN_EXISTING, 0, 0); if (h == INVALID_HANDLE_VALUE) return;
    WCHAR b[400]; char u[1200]; DWORD w; int k = wsprintfW(b, L"%d by %x thread %d ", hid, f, GetCurrentThreadId());
    for (int i = 0; i < n && k < 390; i++) b[k++] = t[i]; b[k++] = '\r', b[k++] = '\n';
    k = WideCharToMultiByte(CP_UTF8, 0, b, k, u, sizeof u, 0, 0); WriteFile(h, u, k, &w, 0); CloseHandle(h);
}
#define NOTE(t, v) log_(t, lstrlenW(t), (UINT)(v), 9)
#else
#define NOTE(t, v)
#define log_(t, n, f, hid)
#endif
static int same(const WCHAR *a, int n, const WCHAR *b) { return n && lstrlenW(b) == n && CompareStringOrdinal(a, n, b, n, FALSE) == CSTR_EQUAL; }
static int has(const WCHAR *a, int n, const WCHAR *b) { int m = lstrlenW(b); if (m < 4) return 0; for (int i = 0; i + m <= n; i++) if (same(a + i, m, b)) return 1; return 0; }
static int mark(const WCHAR *t, int n, int who) {
    // The lines are drawn one after the other: "Test Mode", the edition, the build. The last two could be anybody's text
    // (the name of a file, say), so they are left out only right after the first.
    static ULONGLONG at; static int line;
    int len = !t ? 0 : n < 0 ? lstrlenW(t) : n, hide = 0;
    if (!len || GetCurrentThreadId() != desk) return 0;
    if (same(t, len, mode)) hide = line = 1, at = GetTickCount64();
    else if (line) {
        hide = GetTickCount64() - at < 500 && (line == 1 || has(t, len, num) || has(t, len, lab));
        line = hide && line == 1 ? 2 : 0;
    }
    log_(t, len, who, hide); return hide;
}
static int WINAPI p0(HDC dc, LPCWSTR t, int n, LPRECT r, UINT f) {
    int (WINAPI *go)(HDC, LPCWSTR, int, LPRECT, UINT) = real[0];
    RECT c; // a line that is left out is still measured, for the height the caller wants back
    if (!r || (f & DT_CALCRECT) || !mark(t, n, 0)) return go(dc, t, n, r, f);
    CopyRect(&c, r); return go(dc, t, n, &c, (f | DT_CALCRECT) & ~DT_MODIFYSTRING);
}
static int WINAPI p1(HDC dc, LPWSTR t, int n, LPRECT r, UINT f, void *x) {
    int (WINAPI *go)(HDC, LPWSTR, int, LPRECT, UINT, void *) = real[1];
    RECT c;
    if (!r || (f & DT_CALCRECT) || !mark(t, n, 1)) return go(dc, t, n, r, f, x);
    CopyRect(&c, r); return go(dc, t, n, &c, (f | DT_CALCRECT) & ~DT_MODIFYSTRING, x);
}
static BOOL WINAPI p2(HDC dc, int x, int y, UINT o, const RECT *r, LPCWSTR t, UINT n, const INT *d) {
    BOOL (WINAPI *go)(HDC, int, int, UINT, const RECT *, LPCWSTR, UINT, const INT *) = real[2];
    return !(o & ETO_GLYPH_INDEX) && mark(t, n, 2) ? TRUE : go(dc, x, y, o, r, t, n, d);
}
static HRESULT WINAPI p3(HANDLE th, HDC dc, int a, int b, LPCWSTR t, int n, DWORD f, LPRECT r, const void *o) {
    HRESULT (WINAPI *go)(HANDLE, HDC, int, int, LPCWSTR, int, DWORD, LPRECT, const void *) = real[3];
    int measure = (f & DT_CALCRECT) || (o && ((const DWORD *)o)[1] & 0x200); // DTTOPTS.dwFlags, DTT_CALCRECT
    return !measure && mark(t, n, 3) ? S_OK : go(th, dc, a, b, t, n, f, r, o);
}
static HRESULT WINAPI p4(HANDLE th, HDC dc, int a, int b, LPCWSTR t, int n, DWORD f, DWORD g, const RECT *r) {
    HRESULT (WINAPI *go)(HANDLE, HDC, int, int, LPCWSTR, int, DWORD, DWORD, const RECT *) = real[4];
    return mark(t, n, 4) ? S_OK : go(th, dc, a, b, t, n, f, g, r);
}
static int WINAPI p5(HDC dc, LPCWSTR t, UINT n, RECT *r, DWORD f, COLORREF c, COLORREF s, int x, int y) {
    int (WINAPI *go)(HDC, LPCWSTR, UINT, RECT *, DWORD, COLORREF, COLORREF, int, int) = real[5];
    RECT q;
    if (!r || (f & DT_CALCRECT) || !mark(t, n, 5)) return go(dc, t, n, r, f, c, s, x, y);
    CopyRect(&q, r); return go(dc, t, n, &q, f | DT_CALCRECT, c, s, x, y);
}
static void *const mine[NF] = {p0, p1, p2, p3, p4, p5};
static void set(void **at, void *v) { DWORD o; if (VirtualProtect(at, sizeof *at, PAGE_READWRITE, &o)) { InterlockedExchangePointer(at, v); VirtualProtect(at, sizeof *at, o, &o); } }
static void put(int on) { for (int i = 0; i < ns; i++) set(slots[i].at, on ? mine[slots[i].f] : slots[i].was); }
static void take(void **at, int f) { if (ns < 256) slots[ns].at = at, slots[ns].was = *at, slots[ns++].f = f; }
static void module(const WCHAR *m) {
    BYTE *b = (BYTE *)GetModuleHandleW(m); int was = ns; if (!b) return;
    IMAGE_DATA_DIRECTORY *dir = ((IMAGE_NT_HEADERS *)(b + ((IMAGE_DOS_HEADER *)b)->e_lfanew))->OptionalHeader.DataDirectory;
    if (dir[1].VirtualAddress) for (IMAGE_IMPORT_DESCRIPTOR *d = (void *)(b + dir[1].VirtualAddress); d->Name; d++)
        for (void **p = (void **)(b + d->FirstThunk); *p; p++) for (int f = 0; f < NF; f++) if (real[f] && *p == real[f]) take(p, f);
    // imports that are looked up at their first use hold a helper's address until then: go by name
    if (dir[13].VirtualAddress) for (IMAGE_DELAYLOAD_DESCRIPTOR *d = (void *)(b + dir[13].VirtualAddress); d->DllNameRVA; d++) {
        void **p = (void **)(b + d->ImportAddressTableRVA); ULONGLONG *q = (void *)(b + d->ImportNameTableRVA);
        for (; *q; q++, p++) if (!(*q >> 63)) for (int f = 0; f < NF; f++) if (real[f] && !lstrcmpA((char *)b + *q + 2, name[f])) take(p, f);
    }
    NOTE(m, ns - was);
}
static void start(void) {
    HMODULE sh = GetModuleHandleW(L"shell32.dll"), keep;
    for (int f = 0; f < NF; f++) { HMODULE h = GetModuleHandleW(home[f]); real[f] = h ? GetProcAddress(h, name[f]) : 0; }
    if (!sh || LoadStringW(sh, 33088, mode, 128) < 3) return;
    DWORD z = sizeof num; if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"CurrentBuildNumber", RRF_RT_REG_SZ, 0, num, &z)) num[0] = 0;
    z = sizeof lab; if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"BuildLab", RRF_RT_REG_SZ, 0, lab, &z)) lab[0] = 0;
    for (int i = 0; lab[i]; i++) if (lab[i] == '.') lab[i] = 0; // "26100.ge_release...": the number
    module(L"shell32.dll"); module(L"uxtheme.dll"); // not comctl32.dll: it draws the names of icons
    if (!ns) return;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)p0, &keep); // a draw may be under way when the hook goes
    put(1);
}
__declspec(dllexport) LRESULT CALLBACK hook(int c, WPARAM w, LPARAM l) {
    if (c >= 0) { CWPSTRUCT *m = (void *)l; static UINT on, off;
        if (!on) on = RegisterWindowMessageW(L"SfMarkOn"), off = RegisterWindowMessageW(L"SfMarkOff");
        if (m->message == on) desk = GetCurrentThreadId();
        if (m->message == on && InterlockedCompareExchange(&state, 1, 0) == 0) { if (ns) put(1); else start(); }
        if (m->message == off && InterlockedCompareExchange(&state, 0, 1) == 1 && ns) put(0);
    }
    return CallNextHookEx(0, c, w, l);
}
BOOL WINAPI _DllMainCRTStartup(HINSTANCE h, DWORD why, void *x) {
    if (why == 1) {
        DisableThreadLibraryCalls(h);
#ifdef MARK_LOG
        int n = GetModuleFileNameW(h, logp, MAX_PATH); while (n && logp[n - 1] != '\\') n--; logp[n] = 0; if (n && n < 240) lstrcatW(logp, L"log.txt");
#endif
    }
    return TRUE;
}
