#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Builds drv/out/sftools.exe (also copied to drv/out/cd/sftools.exe, where drv/cd.sh's
# staging area is) with the Windows kits in ../../wdk/, as drv/build.sh and
# drv/buildum.sh do. sftools.c declares what it uses itself (kernel32, user32,
# gdi32, shell32, mpr and ole32), so when the kit's import libraries are not there they are made here
# from the function lists below: the exe is the same either way.
cd "$(dirname "$0")"; set -e
W=../../wdk/microsoft.windows.wdk.x64/c; S=../../wdk/microsoft.windows.sdk.cpp/c; L=../../wdk/microsoft.windows.sdk.cpp.x64/c; V=10.0.26100.0
LLVM=/opt/homebrew/opt/llvm@22/bin; LD=/opt/homebrew/opt/lld@22/bin/lld-link
mkdir -p ../../drv/out/cd ../../drv/out
INCS=""
[ -d "$S/Include/$V/um" ] && INCS="-imsvc $W/Include/$V/um -imsvc $S/Include/$V/shared -imsvc $W/Include/$V/shared -imsvc $S/Include/$V/um"
$LLVM/clang-cl --target=x86_64-pc-windows-msvc /c /O2 /W3 /GS- /Zl -Wno-everything \
  -Werror=incompatible-function-pointer-types -Werror=implicit-function-declaration -Werror=return-type \
  /D_AMD64_ /D_WIN64 /DAMD64 /DWIN32_LEAN_AND_MEAN /DNTDDI_VERSION=0x0A000000 /D_WIN32_WINNT=0x0A00 /DWINVER=0x0A00 $INCS \
  sftools.c /Fo../../drv/out/sftools.obj
if [ -f "$L/um/x64/kernel32.lib" ] && [ -f "$L/um/x64/user32.lib" ] && [ -f "$L/um/x64/gdi32.lib" ]; then
  LIBS="/libpath:$L/um/x64 kernel32.lib user32.lib gdi32.lib shell32.lib mpr.lib ole32.lib winhttp.lib advapi32.lib"
else
  mkdir -p ../../drv/out/sftools-lib
  { echo LIBRARY kernel32.dll; echo EXPORTS; printf '%s\n' FindFirstFileW FindNextFileW FindClose GetFileSizeEx lstrcmpiW GetModuleFileNameW GetEnvironmentVariableW CreateDirectoryW CopyFileW SetFileAttributesW CancelIo GetProcAddress CloseHandle GetFileAttributesW CreateEventW CreateFileW CreateMutexW CreateThread GetCurrentThreadId ExitProcess GetCommState GetDriveTypeW FileTimeToSystemTime GetSystemTimeAsFileTime GetLastError GetModuleHandleW GetOverlappedResult GlobalAlloc GlobalFree GlobalLock GlobalSize GlobalUnlock MultiByteToWideChar PurgeComm SetupComm GetTickCount ReadFile ReleaseMutex ResetEvent SetCommState SetCommTimeouts SetEvent SetSystemTime Sleep WaitForSingleObject WideCharToMultiByte WriteFile; } > ../../drv/out/sftools-lib/kernel32.def
  { echo LIBRARY user32.dll; echo EXPORTS; printf '%s\n' ShowWindow DestroyWindow SetWindowPos SetLayeredWindowAttributes GetAsyncKeyState KillTimer SetTimer GetCursorPos GetSystemMetrics WindowFromPoint GetAncestor IsWindowVisible SetCursorPos EnumDisplaySettingsW ChangeDisplaySettingsExW CloseClipboard CreateWindowExW DefWindowProcW DispatchMessageW EmptyClipboard GetClipboardData GetCursorInfo OpenInputDesktop GetThreadDesktop GetUserObjectInformationW CloseDesktop GetIconInfo SystemParametersInfoW GetClipboardSequenceNumber GetMessageW IsClipboardFormatAvailable OpenClipboard PostMessageW PostQuitMessage RegisterClassW SetClipboardData RegisterClipboardFormatW GetClipboardOwner; } > ../../drv/out/sftools-lib/user32.def
  { echo LIBRARY gdi32.dll; echo EXPORTS; printf '%s\n' CreateCompatibleDC DeleteDC GetDIBits GetObjectW DeleteObject; } > ../../drv/out/sftools-lib/gdi32.def
  { echo LIBRARY shell32.dll; echo EXPORTS; printf '%s\n' ShellExecuteW SHChangeNotify DragQueryFileW SHFileOperationW SHFreeNameMappings SHGetFolderPathW SHGetPathFromIDListW ILFindLastID ILFree SHOpenFolderAndSelectItems SHParseDisplayName; } > ../../drv/out/sftools-lib/shell32.def
  { echo LIBRARY mpr.dll; echo EXPORTS; printf '%s\n' WNetAddConnection2W WNetCancelConnection2W; } > ../../drv/out/sftools-lib/mpr.def
  $LLVM/llvm-dlltool -m i386:x86-64 -d ../../drv/out/sftools-lib/kernel32.def -l ../../drv/out/sftools-lib/kernel32.lib
  $LLVM/llvm-dlltool -m i386:x86-64 -d ../../drv/out/sftools-lib/user32.def -l ../../drv/out/sftools-lib/user32.lib
  $LLVM/llvm-dlltool -m i386:x86-64 -d ../../drv/out/sftools-lib/gdi32.def -l ../../drv/out/sftools-lib/gdi32.lib
  $LLVM/llvm-dlltool -m i386:x86-64 -d ../../drv/out/sftools-lib/shell32.def -l ../../drv/out/sftools-lib/shell32.lib
  $LLVM/llvm-dlltool -m i386:x86-64 -d ../../drv/out/sftools-lib/mpr.def -l ../../drv/out/sftools-lib/mpr.lib
  { echo LIBRARY advapi32.dll; echo EXPORTS; printf '%s\n' RegCreateKeyExW RegSetValueExW RegDeleteValueW RegCloseKey; } > ../../drv/out/sftools-lib/advapi32.def
  $LLVM/llvm-dlltool -m i386:x86-64 -d ../../drv/out/sftools-lib/advapi32.def -l ../../drv/out/sftools-lib/advapi32.lib
  { echo LIBRARY ole32.dll; echo EXPORTS; printf '%s\n' OleInitialize RegisterDragDrop ReleaseStgMedium CoCreateInstance CoTaskMemFree CoInitializeEx CoUninitialize; } > ../../drv/out/sftools-lib/ole32.def
  $LLVM/llvm-dlltool -m i386:x86-64 -d ../../drv/out/sftools-lib/ole32.def -l ../../drv/out/sftools-lib/ole32.lib
  { echo LIBRARY winhttp.dll; echo EXPORTS; printf '%s\n' WinHttpOpen WinHttpConnect WinHttpOpenRequest WinHttpSendRequest WinHttpWriteData WinHttpReceiveResponse WinHttpQueryHeaders WinHttpCloseHandle; } > ../../drv/out/sftools-lib/winhttp.def
  $LLVM/llvm-dlltool -m i386:x86-64 -d ../../drv/out/sftools-lib/winhttp.def -l ../../drv/out/sftools-lib/winhttp.lib
  LIBS="../../drv/out/sftools-lib/kernel32.lib ../../drv/out/sftools-lib/user32.lib ../../drv/out/sftools-lib/gdi32.lib ../../drv/out/sftools-lib/shell32.lib ../../drv/out/sftools-lib/mpr.lib ../../drv/out/sftools-lib/ole32.lib ../../drv/out/sftools-lib/winhttp.lib ../../drv/out/sftools-lib/advapi32.lib"
fi
$LLVM/llvm-rc /C 65001 /FO ../../drv/out/sftools.res sftools.rc # name, version and manifest
$LD /nologo /subsystem:windows,5.02 /osversion:5.02 /entry:WinMainCRTStartup /machine:x64 /release /nodefaultlib /out:../../drv/out/sftools.exe ../../drv/out/sftools.obj ../../drv/out/sftools.res /manifest:no $LIBS
cp ../../drv/out/sftools.exe ../../drv/out/cd/sftools.exe
ls -l ../../drv/out/sftools.exe ../../drv/out/cd/sftools.exe
