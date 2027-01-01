#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Runs inside Linux or Haiku for extra.sh: extra-guest.sh STEP OUT DIR. Each answer is a line in OUT; DIR holds extra-haiku.cpp.
step=$1 out=$2 dir=$3; w=/tmp/sfx; mkdir -p $w
say() { echo "x-$step $*" >> "$out"; }
hash() { if command -v md5sum > /dev/null; then md5sum < "$1" | cut -c1-32; else python3 -c 'import hashlib,sys; print(hashlib.md5(open(sys.argv[1],"rb").read()).hexdigest())' "$1"; fi; }
files() { mkdir -p "$w/Folder A"; printf guestfile > "$w/Report 2026.txt"; printf inner > "$w/Folder A/inner.txt"; }
list() { # names and checksums of the files on the clipboard, a path per line on stdin
  while IFS= read -r f; do
    if [ -d "$f" ]; then for g in "$f"/*; do say "file $(basename "$f")/$(basename "$g") $(hash "$g")"; done
    elif [ -f "$f" ]; then say "file $(basename "$f") $(hash "$f")"; fi
  done
}
png() { python3 -c '
import struct, sys, zlib
c = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
open(sys.argv[1], "wb").write(b"\x89PNG\r\n\x1a\n" + c(b"IHDR", struct.pack(">IIBBBBB", 320, 200, 8, 2, 0, 0, 0))
  + c(b"IDAT", zlib.compress((b"\0" + bytes((40, 160, 220)) * 320) * 200)) + c(b"IEND", b""))' "$1"; }
if [ "$(uname)" = Haiku ]; then
  t=$w/tool; [ -x $t ] || g++ -O1 "$dir/extra-haiku.cpp" -lbe -o $t || say "error no tool"
  case $step in
    show) $t show > $w/show; grep -v '^path ' $w/show | while IFS= read -r l; do say "$l"; done; sed -n 's/^path //p' $w/show | list;;
    setimg) $t setimg;;
    setfiles) files; $t setfiles "$w/Report 2026.txt" "$w/Folder A";;
    dragwin) files; say "at 500 350"; $t dragwin "$w/Report 2026.txt";;
  esac
else
  [ "$step" = net ] && . "$dir/ubuntu-welcome.sh"
  x="xclip -selection clipboard"
  case $step in
    tools) cp -R "$dir/linux" $w/linux && sudo -n sh $w/linux/install.sh "$(id -un)" > $w/log 2>&1 && say installed;;
    show)
      timeout 5 $x -o -t TARGETS > $w/targets 2>/dev/null; say "formats $(tr '\n' ',' < $w/targets)"
      if grep -q '^image/png$' $w/targets; then
        timeout 5 $x -o -t image/png > $w/i.png
        say "image $(python3 -c 'import struct; d=open("/tmp/sfx/i.png","rb").read(); print("%dx%d" % struct.unpack(">II", d[16:24]))')"
      fi
      if grep -q gnome-copied-files $w/targets; then
        timeout 5 $x -o -t x-special/gnome-copied-files | python3 -c '
import sys, urllib.parse as u
for l in sys.stdin.read().split("\n")[1:]:
    if l.startswith("file://"): print(u.unquote(l[7:].strip()))' | list
      elif grep -q '^UTF8_STRING$' $w/targets; then say "text $(timeout 5 $x -o -t UTF8_STRING | head -1)"; fi;;
    settext) printf 'same again' | $x -i > /dev/null 2>&1;;
    setimg) png $w/o.png; $x -i -t image/png < $w/o.png > /dev/null 2>&1;;
    setfiles) files; printf 'copy\nfile:///tmp/sfx/Report%%202026.txt\nfile:///tmp/sfx/Folder%%20A' | $x -i -t x-special/gnome-copied-files > /dev/null 2>&1;;
    dragwin) # Files in front, over the whole screen, on a folder with one file
      files; mkdir -p $w/drag; mv "$w/Report 2026.txt" $w/drag/
      nautilus --new-window $w/drag > /dev/null 2>&1 & sleep 6; say open;;
    refresh) nautilus --new-window /mnt/Mac/live > /dev/null 2>&1 & sleep 6; say open;;
    closewin) nautilus -q > /dev/null 2>&1; sleep 1;;
  esac
fi
[ "$step" = net ] && say "$(python3 -c 'import urllib.request as u; print(u.urlopen("http://www.msftconnecttest.com/connecttest.txt", timeout=8).status)' 2> /dev/null || echo error)"
say end
