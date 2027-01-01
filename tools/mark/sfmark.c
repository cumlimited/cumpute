// SPDX-License-Identifier: GPL-3.0-only
// "Hide Test Mode Text.exe" on the tools disc: hides the "Test Mode" text on the desktop (mark.c does that; the DLL is in here as
// a resource). Opened by a person, it asks, then puts itself into %LOCALAPPDATA%\Superfast and starts from there at this user's
// sign-in. Opened again, it offers to bring the text back. No administrator is needed.
//   sfmark.exe /run   hides the text until told to stop (the sign-in entry)
//   sfmark.exe /on    what Yes does, without the question
//   sfmark.exe /off   brings the text back and removes the sign-in entry (remove.cmd)
#include <windows.h>
#define RUN L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define VALUE L"SuperfastHideText"
#define STOP L"Local\\SfMarkStop"
static WCHAR self[MAX_PATH], dir[MAX_PATH], exe[MAX_PATH + 32], dll[MAX_PATH + 32], find[MAX_PATH + 32], cmd[MAX_PATH + 64];

static const BYTE *bytes; static DWORD size; // the DLL
static int paths(void) {
    DWORD n = GetModuleFileNameW(0, self, MAX_PATH); if (!n || n >= MAX_PATH) return 0;
    n = GetEnvironmentVariableW(L"LOCALAPPDATA", dir, 200); if (!n || n >= 200) return 0;
    lstrcatW(dir, L"\\Superfast");
    HRSRC r = FindResourceW(0, L"MARK", MAKEINTRESOURCEW(10)); HGLOBAL g = r ? LoadResource(0, r) : 0; if (!g) return 0;
    bytes = LockResource(g), size = SizeofResource(0, r);
    DWORD sum = 2166136261u; for (DWORD i = 0; i < size; i++) sum = (sum ^ bytes[i]) * 16777619u;
    wsprintfW(exe, L"%s\\sfmark.exe", dir), wsprintfW(dll, L"%s\\sfmark-%08x.dll", dir, sum), wsprintfW(find, L"%s\\sfmark-*.dll", dir);
    wsprintfW(cmd, L"\"%s\" /run", exe);
    return 1;
}
static int is_on(void) { return !RegGetValueW(HKEY_CURRENT_USER, RUN, VALUE, RRF_RT_REG_SZ, 0, 0, 0); }
static void forget(void) { RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN, VALUE); }
// Explorer keeps the DLL until the next sign-in. So each version has a name of its own: under the old name Explorer would take the one
// it has, and the hook would call into the wrong place.
static void clean(int later) { // deletes the DLLs that are not in use; later: and the others when Windows restarts, which only an administrator may ask for
    WIN32_FIND_DATAW d; WCHAR f[MAX_PATH * 2]; HANDLE h = FindFirstFileW(find, &d); if (h == INVALID_HANDLE_VALUE) return;
    do { wsprintfW(f, L"%s\\%s", dir, d.cFileName); if (!DeleteFileW(f) && later) MoveFileExW(f, 0, MOVEFILE_DELAY_UNTIL_REBOOT); } while (FindNextFileW(h, &d));
    FindClose(h);
}
static int write_dll(void) {
    DWORD w = 0; clean(0);
    HANDLE h = CreateFileW(dll, GENERIC_WRITE, 0, 0, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, 0);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_EXISTS; // this very version, in use
    BOOL ok = WriteFile(h, bytes, size, &w, 0); CloseHandle(h);
    return ok && w == size;
}
static int turn_off(void) { // waits for the one that runs to put everything back
    forget();
    for (int i = 0; i < 100; i++) {
        HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, STOP); if (!e) return GetLastError() == ERROR_FILE_NOT_FOUND;
        SetEvent(e), CloseHandle(e), Sleep(100);
    }
    return 0;
}
static int can(void) { // Explorer draws the text in Windows 10 and 11. In Windows 7 the system does, where this cannot reach: shell32.dll has no such text there
    WCHAR t[16]; HMODULE h = LoadLibraryExW(L"shell32.dll", 0, LOAD_LIBRARY_AS_DATAFILE);
    return h && LoadStringW(h, 33088, t, 16) > 2;
}
static int turn_on(void) {
    if (!can() || !turn_off()) return 0;
    CreateDirectoryW(dir, 0);
    if (lstrcmpiW(self, exe)) { SetFileAttributesW(exe, FILE_ATTRIBUTE_NORMAL);
        for (int i = 0; !CopyFileW(self, exe, FALSE); i++) { if (i == 20 || GetLastError() != ERROR_SHARING_VIOLATION) return 0; Sleep(100); } // the one that ran is just going
        SetFileAttributesW(exe, FILE_ATTRIBUTE_NORMAL); // read-only from the disc
    }
    if (!write_dll()) return 0;
    if (RegSetKeyValueW(HKEY_CURRENT_USER, RUN, VALUE, REG_SZ, cmd, (lstrlenW(cmd) + 1) * 2)) return 0;
    STARTUPINFOW s; SecureZeroMemory(&s, sizeof s); s.cb = sizeof s; PROCESS_INFORMATION p;
    if (!CreateProcessW(exe, cmd, 0, 0, FALSE, 0, 0, dir, &s, &p)) { forget(); return 0; }
    CloseHandle(p.hThread), CloseHandle(p.hProcess); return 1;
}
static int tell(HWND desk, DWORD thread, const WCHAR *what) { // the hook only carries the message: the DLL stays by itself
    static HMODULE d; static HOOKPROC f; DWORD_PTR r = 0;
    if (!d) d = LoadLibraryW(dll), f = d ? (HOOKPROC)GetProcAddress(d, "hook") : 0;
    HHOOK h = f ? SetWindowsHookExW(WH_CALLWNDPROC, f, d, thread) : 0; if (!h) return 0;
    LRESULT ok = SendMessageTimeoutW(desk, RegisterWindowMessageW(what), 0, 0, SMTO_ABORTIFHUNG, 5000, &r);
    UnhookWindowsHookEx(h);
    // The text is part of the picture that Explorer keeps. This makes it draw that again and leaves the wallpaper's settings alone
    // (WM_SETTINGCHANGE does not draw it again in 26300).
    SendMessageTimeoutW(desk, WM_SYSCOLORCHANGE, 0, 0, SMTO_ABORTIFHUNG, 5000, &r);
    return ok != 0;
}
static void run(void) {
    HANDLE stop = CreateEventW(0, TRUE, FALSE, STOP); if (!stop || GetLastError() == ERROR_ALREADY_EXISTS) return;
    DWORD was = 0, in = 0; ULONGLONG at = 0; int ends = 0; // the desktop's thread, and the one that we are in
    do { // Explorer may not be there yet, or start again
        HWND desk = FindWindowW(L"Progman", 0); DWORD now = desk ? GetWindowThreadProcessId(desk, 0) : 0;
        if (now != was) {
            // Explorer ended soon after we went in, twice: it may be our doing, in a Windows we do not know. Leave it alone for good.
            if (was && GetTickCount64() - at < 30000 && ++ends == 2) { forget(); return; }
            was = now, at = GetTickCount64(); // before tell(), where it would happen
        }
        if (now && in != now && tell(desk, now, L"SfMarkOn")) in = now;
    } while (WaitForSingleObject(stop, 2000) == WAIT_TIMEOUT);
    HWND desk = FindWindowW(L"Progman", 0);
    if (in && desk && GetWindowThreadProcessId(desk, 0) == in) tell(desk, in, L"SfMarkOff");
}
static int ask(const WCHAR *t, UINT f) { return MessageBoxW(0, t, L"Essplode", f | MB_SETFOREGROUND); }
static UINT go(void) {
    WCHAR *c = GetCommandLineW(); int n = lstrlenW(c);
    if (!paths()) return 1;
    if (n > 5 && !lstrcmpiW(c + n - 5, L" /run")) { run(); return 0; }
    if (n > 4 && !lstrcmpiW(c + n - 4, L" /on")) return !turn_on();
    if (n > 5 && !lstrcmpiW(c + n - 5, L" /off")) {
        int ok = turn_off(); clean(1); return !ok;
    }
    if (is_on()) {
        if (ask(L"The Test Mode text is hidden.\n\nShow it again?", MB_YESNO | MB_ICONQUESTION) == IDYES && !turn_off())
            ask(L"The text could not be brought back now. It is back after you restart Windows.", MB_ICONWARNING);
    } else if (!can()) ask(L"This works in Windows 10 and 11. This Windows draws the Test Mode text in another way, so it stays.", MB_ICONINFORMATION);
    else if (ask(L"Hide the Test Mode text in the corner of the desktop?\n\nWindows stays in Test Mode: only the text goes. To bring it back, open this again.", MB_YESNO | MB_ICONQUESTION) == IDYES && !turn_on())
        ask(L"The text could not be hidden. Nothing was changed.", MB_ICONWARNING);
    return 0;
}
void start(void) { ExitProcess(go()); }
