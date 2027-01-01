#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Every Windows API sftools.c declares must be exported by its DLL's list in tools/guest/build.sh.
# sftools.c includes no kit headers (only stdint.h), so its own prototypes are the whole list.
cd "$(dirname "$0")/.." || exit 1
awk '
BEGIN {
    # only what Windows XP x64 has too: sftools.c looks up anything newer with GetProcAddress
    lists["kernel32"] = "GetCurrentThreadId FindFirstFileW FindNextFileW FindClose GetFileSizeEx CreateFileW CloseHandle GetCommState SetCommState GetSystemTimeAsFileTime FileTimeToSystemTime SetSystemTime SetCommTimeouts PurgeComm SetupComm GetTickCount ReadFile WriteFile CreateThread Sleep CreateEventW ResetEvent SetEvent WaitForSingleObject ReleaseMutex GetOverlappedResult CancelIo GetProcAddress SetFileAttributesW ExitProcess GetModuleHandleW CreateMutexW GetLastError GlobalAlloc GlobalLock GlobalUnlock GlobalFree WideCharToMultiByte MultiByteToWideChar GetDriveTypeW GetFileAttributesW lstrcmpiW GlobalSize GetModuleFileNameW GetEnvironmentVariableW CreateDirectoryW CopyFileW"
    lists["user32"] = "OpenInputDesktop GetThreadDesktop GetUserObjectInformationW CloseDesktop ShowWindow DestroyWindow SetWindowPos SetLayeredWindowAttributes GetAsyncKeyState KillTimer SetTimer GetClipboardSequenceNumber RegisterClassW CreateWindowExW DefWindowProcW GetMessageW DispatchMessageW PostMessageW PostQuitMessage OpenClipboard CloseClipboard EmptyClipboard SetClipboardData GetClipboardData IsClipboardFormatAvailable GetCursorInfo GetIconInfo SystemParametersInfoW GetCursorPos GetSystemMetrics WindowFromPoint GetAncestor IsWindowVisible SetCursorPos EnumDisplaySettingsW ChangeDisplaySettingsExW RegisterClipboardFormatW GetClipboardOwner"
    lists["gdi32"] = "CreateCompatibleDC DeleteDC GetDIBits GetObjectW DeleteObject"
    lists["shell32"] = "ShellExecuteW SHChangeNotify DragQueryFileW SHParseDisplayName SHOpenFolderAndSelectItems ILFree ILFindLastID SHGetPathFromIDListW SHGetFolderPathW SHFileOperationW SHFreeNameMappings"
    lists["mpr"] = "WNetAddConnection2W WNetCancelConnection2W"
    lists["advapi32"] = "RegCreateKeyExW RegSetValueExW RegDeleteValueW RegCloseKey"
    lists["ole32"] = "OleInitialize RegisterDragDrop ReleaseStgMedium CoInitializeEx CoUninitialize CoCreateInstance CoTaskMemFree"
    lists["winhttp"] = "WinHttpOpen WinHttpConnect WinHttpOpenRequest WinHttpSendRequest WinHttpWriteData WinHttpReceiveResponse WinHttpQueryHeaders WinHttpCloseHandle"
    for (dll in lists) {
        n = split(lists[dll], a, " ")
        for (i = 1; i <= n; i++)
            api_dll[a[i]] = dll
    }
    fail = 0
}
FILENAME == "tools/guest/build.sh" {
    if ($0 ~ /printf .%s\\n. .*sftools-lib\/[a-z0-9]+\.def/) {
        line = $0
        sub(/.*printf .%s\\n. /, "", line)
        sub(/;.*/, "", line)
        loc = $0
        sub(/.*sftools-lib\//, "", loc)
        sub(/\.def.*/, "", loc)
        n = split(line, a, " ")
        for (i = 1; i <= n; i++)
            exported[loc, a[i]] = 1
    }
    next
}
FILENAME == "tools/guest/sftools.c" {
    if ($0 ~ /^[^ \t]/ && $0 !~ /^(typedef|_Static_assert|static|#|\/\/|\/\*|\*|\}|enum|struct)/) {
        line = $0
        gsub(/__declspec[ \t]*\([^)]*\)/, "", line)
        sub(/[ \t]*\/\/.*$/, "", line) # a trailing comment must not hide a prototype
        if (line ~ /\(/ && line ~ /\);[ \t]*$/) {
            prefix = line
            sub(/\(.*/, "", prefix)
            if (match(prefix, /[A-Za-z_][A-Za-z0-9_]*[ \t]*$/)) {
                api = substr(prefix, RSTART, RLENGTH)
                gsub(/[ \t]/, "", api)
                if (!(api in api_dll)) {
                    print "check_tools_imports: unknown DLL for API " api
                    fail = 1
                } else {
                    declared[api] = 1
                    n_declared++
                    if (!exported[api_dll[api], api]) {
                        print "check_tools_imports: " api " missing from " api_dll[api] ".def"
                        fail = 1
                    }
                }
            }
        }
    }
    next
}
END {
    if (!n_declared) {
        print "check_tools_imports: no API declarations found in sftools.c"
        fail = 1
    }
    if (fail)
        exit 1
    print "tools imports OK"
}
' tools/guest/build.sh tools/guest/sftools.c
