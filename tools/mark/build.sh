#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Builds drv/out/sfmark.exe (with sfmark.dll inside) with the Windows kits in wdk/, like tools/guest/build.sh. drv/cd.sh puts it
# on the tools disc. MARK_LOG=1: the DLL writes what Windows draws to log.txt beside it, when there is one.
cd "$(dirname "$0")"; set -e
W=../../wdk/microsoft.windows.wdk.x64/c; S=../../wdk/microsoft.windows.sdk.cpp/c; L=../../wdk/microsoft.windows.sdk.cpp.x64/c; V=10.0.26100.0
LLVM=/opt/homebrew/opt/llvm@22/bin; LD=/opt/homebrew/opt/lld@22/bin/lld-link; O=../../drv/out; mkdir -p $O
for f in mark sfmark; do $LLVM/clang-cl --target=x86_64-pc-windows-msvc /c /O2 /clang:-fno-builtin /W3 /GS- /Zl -Wno-everything \
  -Werror=implicit-function-declaration -Werror=incompatible-function-pointer-types -Werror=return-type ${MARK_LOG:+/DMARK_LOG} \
  /D_AMD64_ /D_WIN64 /DWIN32_LEAN_AND_MEAN /DUNICODE /D_WIN32_WINNT=0x0601 \
  -imsvc $W/Include/$V/um -imsvc $S/Include/$V/shared -imsvc $S/Include/$V/um -imsvc $W/Include/$V/km/crt $f.c /Fo$O/$f.obj; done
B="/nologo /machine:x64 /nodefaultlib /release /osversion:6.1 /libpath:$L/um/x64 kernel32.lib user32.lib advapi32.lib"
$LD /dll /subsystem:windows,6.01 /entry:_DllMainCRTStartup /out:$O/sfmark.dll $O/mark.obj $B
$LLVM/llvm-rc /C 65001 /FO $O/sfmark.res sfmark.rc
$LD /subsystem:windows,6.01 /entry:start /manifest:no /out:$O/sfmark.exe $O/sfmark.obj $O/sfmark.res $B
ls -l $O/sfmark.exe
