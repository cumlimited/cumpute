#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Makes build/driver.iso: the 3D driver with setup.cmd and remove.cmd for a Windows of one's own. Takes the files that drv/build.sh and
# drv/buildum.sh left in drv/out, with the catalog sfkm.cat that a Windows made of them (makecat; see docs/DEVELOPMENT.md). Nothing secret goes onto it.
# KEY=dir holds sf.key and sf.pem (default drv/key), only read. With cd7.sh's files in out/cd7, the disc also has win7/ for Windows 7 SP1, and vista/ with out/cd6.
set -e; cd "$(dirname "$0")"; KEY=${KEY:-key}; rm -rf out/cd; mkdir -p out/cd ../build
osslsigncode sign -certs "$KEY/sf.pem" -key "$KEY/sf.key" -h sha256 -in out/cat/sfkm.cat -out out/cd/sfkm.cat >/dev/null
cp out/cat/sfkm.sys out/cat/sfkm.inf out/cat/sfum.dll out/cat/sfum32.dll cd/setup.cmd cd/remove.cmd out/cd/
sed 's/$/\r/' ../LICENSE > out/cd/LICENSE.txt # Windows line ends, for Notepad
if [ -f out/sftools.exe ]; then cp out/sftools.exe out/cd/; fi # tools/guest/build.sh
if [ -f out/sfmark.exe ]; then cp out/sfmark.exe "out/cd/Hide Test Mode Text.exe"; fi # tools/mark/build.sh
if [ -f out/gl/sfgl.dll ]; then cp out/gl/sfgl.dll out/gl/sfgl32.dll out/gl/Mesa-License.txt cd/opengl.cmd out/cd/; fi # OpenGL (gl/build.sh)
mkdir out/cd/linux; cp ../tools/linux/README.md ../tools/linux/install.sh ../tools/linux/sfagent.c ../tools/linux/nautilus-superfast.c ../tools/linux/sfagent.service \
  ../tools/linux/sfresize ../tools/linux/sfresize-gnome out/cd/linux/ # Linux: sudo sh install.sh from a copy (docs/LINUX.md)
mkdir out/cd/haiku; cp ../tools/haiku/README.md ../tools/haiku/build.sh ../tools/haiku/sfagent.cpp ../tools/haiku/sfagent.rdef \
  ../tools/haiku/sfagent.launch out/cd/haiku/
for f in sfdrop.h install.sh SHARE.md build-sfshare.sh sfshare-mount.sh sfshare_dav.h sfshare_haiku.cpp; do cp ../tools/haiku/$f out/cd/haiku/; done # Haiku: sh /SUPERFAST/haiku/install.sh (tools/haiku/README.md)
openssl x509 -in "$KEY/sf.pem" -outform der -out out/cd/sf.cer
if [ -f out/cd7/sfkm7.sys ]; then # Windows 7 (cd7.sh), which setup.cmd hands over to
  mkdir out/cd/win7; cp cd7/setup7.cmd cd7/aero.ps1 cd7/user7.cmd out/cd/win7/; for f in sfkm7.inf sfkm7.cat sfkm7.sys sfum7.dll sfum732.dll sfinst7.exe sf.cer; do cp out/cd7/$f out/cd/win7/; done
fi
if [ -f out/cd6/sfkm6.sys ]; then # Windows Vista (VISTA=1 cd7.sh), the same way
  mkdir out/cd/vista; cp cd6/setup6.cmd out/cd/vista/; for f in sfkm6.inf sfkm6.cat sfkm6.sys sfum6.dll sfum632.dll sfinst6.exe sf.cer; do cp out/cd6/$f out/cd/vista/; done
fi
if [ -f out/xp/sfxp.sys ]; then # Windows XP x64 (xp/build.sh): setupxp.exe, run by hand
  mkdir out/cd/xp; for f in setupxp.exe sfxp.inf sfxp.sys; do cp out/xp/$f out/cd/xp/; done
fi
rm -f ../build/driver.iso; hdiutil makehybrid -quiet -iso -joliet -default-volume-name SUPERFAST -o ../build/driver.iso out/cd
