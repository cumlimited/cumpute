#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# desk.sh ubuntu|fedora|haiku BINARY: the checklist for Linux (GNOME) and Haiku desktops, on a disposable copy of
# $SF/keep/NAME.img and .fd (or IMG and VARS). The image must sign in by itself and have the current guest tools.
# CHECK_NAME=NAME (default dk-SYSTEM) names the copy. Prints a line per step, then ALL PASS or SOMETHING FAILED.
SF=${SF:-$HOME/Library/Caches/superfast-test}; case $SF in /*) ;; *) SF=$PWD/$SF;; esac
D=$(cd "$(dirname "$0")" && pwd)
[ $# = 2 ] || { echo "usage: desk.sh ubuntu|fedora|haiku BINARY" >&2; exit 2; }
os=$1; B=$2; case $B in /*) ;; *) B=$PWD/$B;; esac
case $os in ubuntu|fedora|haiku) ;; *) echo "desk.sh: unknown system $os" >&2; exit 2;; esac
IMG=${IMG:-$SF/keep/$os.img}; VARS=${VARS:-$SF/keep/$os.fd}; N=${CHECK_NAME:-dk-$os}
cd "$SF" || exit 1
C=build/$N.ctl; L=build/$N.txt; H=$PWD/build/$N.share; tap=$PWD/build/$N.tap; pb=sfdesk-$N; vp=
tree() { for q in $(pgrep -P "$1"); do tree "$q"; done; kill -9 "$1" 2>/dev/null; } # a process and what it started
tidy() { rm -rf "$H" "$tap" build/$N.cd build/$N.cd.iso build/$N.pb.js build/$N-drop.txt build/$N.p0.ppm build/$N.p1.ppm; }
cleanup() { trap - EXIT; [ -z "$vp" ] || tree $vp; tidy; }
trap cleanup EXIT; trap 'exit 130' INT; trap 'exit 143' TERM HUP
pkill -9 -f -- "-d win/$N\.img( |\$)"
tidy; rm -f build/$N.raw build/$N.exit build/$N.txt build/$N.ppm
mkdir -p build "$H" build/$N.cd
head -c 20000000 /dev/urandom > "$H/frommac.bin"
cp "$D/desk-guest.sh" "$H/dk.sh"; cp "$D/ubuntu-welcome.sh" "$H/"; cp "$D/desk-guest.sh" build/$N.cd/dk.sh
hdiutil makehybrid -iso -joliet -default-volume-name SFDESK -o build/$N.cd.iso build/$N.cd > /dev/null 2>&1 || exit 1
cat > build/$N.pb.js <<'JS'
ObjC.import('AppKit');
function run(a) {
    var pb = $.NSPasteboard.pasteboardWithName(a[0]);
    if (a.length > 1) { pb.clearContents; pb.setStringForType($(a[1]), $.NSPasteboardTypeString); return; }
    var s = pb.stringForType($.NSPasteboardTypeString);
    return s.isNil() ? '' : ObjC.unwrap(s);
}
JS
clip() { osascript -l JavaScript build/$N.pb.js "$pb" "$@"; }
clip empty
CD=$PWD/build/$N.cd.iso EXTRA="VGPU=1 XHCI=1 HDA_TAP=$tap SHARE=$H SF_PASTEBOARD=$pb $EXTRA" REUSE=0 W='-w -a -n' M=${M:-8192} \
  IMG=$IMG VARS=$VARS sh "$D/run.sh" "$N" "$B" > /dev/null 2>&1 &
vp=$!
ok=1; r() { echo "$1: $2"; [ "$2" = PASS ] || ok=0; }
# Opened for reading too, so that it cannot hang when the machine has just gone.
c() { [ -p "$C" ] && [ ! -s build/$N.exit ] && printf '%s\n' "$1" 1<> "$C"; sleep "${2:-0.6}"; }
if [ $os = haiku ]; then out=/dev/ports/pc_serial0 run="sh /SFDESK/dk.sh" share=; else out=/mnt/Mac/out.txt run="sh /mnt/Mac/dk.sh" share=/mnt/Mac; fi
rep() { if [ $os = haiku ]; then tr -d '\r' < build/$N.raw; else cat "$H/out.txt"; fi 2>/dev/null; }
got() { rep | grep -a "$1" | tail -1; }
until_got() { i=0; while [ $i -lt "$2" ]; do rep | grep -aq "$1" && return 0; [ -s build/$N.exit ] && return 1; sleep 1; i=$((i+1)); done; return 1; }

i=0; while [ $i -lt 120 ] && ! grep -aq "guest tools: connected" $L 2>/dev/null && [ ! -s build/$N.exit ]; do sleep 1; i=$((i+1)); done
grep -aq "guest tools: connected" $L 2>/dev/null && r "boot, and the guest tools connect ($i s)" PASS || r "boot, and the guest tools connect" FAIL
[ ! -s build/$N.exit ] && [ -p "$C" ] || { echo "the machine is not running (see $SF/$L)"; echo "SOMETHING FAILED"; exit 1; }
if [ $os = ubuntu ]; then . "$D/ubuntu-up.sh"; ubuntu_up "$PWD/build/$N.up.ppm"; else sleep 10; fi
# A terminal, and the first command in it. Fedora signs in with its overview open, where Super would close it: the first try
# types at once, the next ones press Super first.
k=FAIL
for try in 1 2 3; do
  case $os in
    ubuntu) c "key +1d +38 14 -38 -1d" 6;;
    haiku) c "key +38 +15b 14 -15b -38" 5; c "type mountvolume SFDESK" 1; c "key 1c" 4;;
    fedora) [ $try = 1 ] || c "key 15b" 3; c "type terminal" 4; c "key 1c" 7;;
  esac
  c "type $run main $out $share" 1.5; c "key 1c" 1
  until_got dk-go 12 && { k=PASS; break; }
  c "key 01" 2
done
r "keyboard (a typed command runs in the terminal)" $k
[ $k = PASS ] || { rm -f build/$N.keys.ppm; c "shot $PWD/build/$N.keys.ppm" 2; echo "  the screen then: $PWD/build/$N.keys.ppm"; } # is the terminal open?
until_got dk-done 90
n=$(got '^dk-net' | cut -d' ' -f2); [ "${n:-0}" = 10 ] && r "network (10 of 10 web fetches)" PASS || r "network (${n:-0} of 10 web fetches)" FAIL
if [ -n "$share" ]; then
  s=FAIL; i=0 # the last bytes may still be on their way when the guest's cp returns
  while [ $i -lt 10 ]; do g=$(got '^dk-sum' | cut -d' ' -f2); [ ${#g} = 32 ] && [ "$g" = "$(md5 -q "$H/fromguest.bin" 2>/dev/null)" ] && { s=PASS; break; }; sleep 1; i=$((i+1)); done
  [ "$(got '^dk-read' | cut -d' ' -f2)" = "$(md5 -q "$H/frommac.bin")" ] || s=FAIL
  r "shared folder (20 MB each way, same checksums)" $s
  u=$(got '^dk-units asked' | sed 's/^dk-units asked *//; s/ *$//')
  if [ -z "$(got '^dk-units asked')" ]; then r "services (no answer)" FAIL
  elif [ -n "$u" ]; then r "services (failed: $u)" FAIL
  else r "services (none failed)" PASS; fi
else # Haiku: only with its share installed (tools/haiku/SHARE.md), which its image has since 2026-12-22
  c "type sh /SFDESK/dk.sh share $out /Mac" 1; c "key 1c" 1; until_got '^dk-sum' 60; s=FAIL
  g=$(got '^dk-sum' | cut -d' ' -f2); [ ${#g} = 32 ] && [ "$g" = "$(md5 -q "$H/fromguest.bin" 2>/dev/null)" ] && s=PASS
  [ "$(got '^dk-read' | cut -d' ' -f2)" = "$(md5 -q "$H/frommac.bin")" ] || s=FAIL
  r "shared folder (20 MB each way, same checksums)" $s
fi
if [ $os = haiku ]; then all="key +38 1e -38" copy="key +38 2e -38" paste="key +38 2f -38"
else all="key +1d +2a 1e -2a -1d" copy="key +1d +2a 2e -2a -1d" paste="key +1d +2a 2f -2a -1d"; fi
clip "echo dk-paste-é-ok >> $out"; sleep 3; c "$paste" 2; c "key 1c" 1
until_got '^dk-paste-é-ok' 10 && r "paste (text from the Mac)" PASS || r "paste (text from the Mac)" FAIL
c "type clear; echo dk-copy-\$((40+2))" 1; c "key 1c" 1.5; c "$all" 1; c "$copy" 1
s=FAIL; for i in 1 2 3 4 5 6; do clip | grep -q "dk-copy-42" && { s=PASS; break; }; sleep 1; done
r "copy (text to the Mac)" $s
echo "dk-drop-é-ok" > build/$N-drop.txt
c "drop 30000 60000 $PWD/build/$N-drop.txt" 6; c "type cat ~/Desktop/$N-drop.txt >> $out" 1; c "key 1c" 1
until_got '^dk-drop-é-ok' 10 && r "drag from the Mac (a dropped file reaches the Desktop)" PASS || r "drag from the Mac" FAIL
rm -f build/$N-drop.txt
z=PASS; for s in "1600 1000" "1024 768" "1280 800"; do
  c "size $s" 6; rm -f build/$N.ppm; c "shot $PWD/build/$N.ppm" 2
  [ "$(head -c 20 build/$N.ppm 2>/dev/null | tr '\n' ' ' | cut -d' ' -f2,3)" = "$s" ] || z=FAIL
done
r "resize" $z
# Haiku draws its pointer into the picture, so there it is looked for: the picture must change around the place the pointer
# went to and nowhere else but around the one it left.
moved() { python3 - "$@" <<'PY'
import sys
def load(p):
    d = open(p, 'rb').read(); h = d.split(None, 4)
    w, n = int(h[1]), int(h[2]); return w, n, d[len(d) - w * n * 3:]
(w, h, a), (_, _, b) = load(sys.argv[1]), load(sys.argv[2])
ox, oy, x, y = map(int, sys.argv[3:]); here = other = 0
for j in range(h):
    if a[j*w*3:(j+1)*w*3] == b[j*w*3:(j+1)*w*3]: continue
    for i in range(w):
        k = (j * w + i) * 3
        if a[k:k+3] == b[k:k+3]: continue
        if abs(i - x) <= 32 and abs(j - y) <= 32: here += 1
        elif not (abs(i - ox) <= 32 and abs(j - oy) <= 32): other += 1
sys.exit(not (here >= 40 and other < 4000)) # the clock or a blinking cursor may change as well
PY
}
if [ $os = haiku ]; then
  m=PASS; o="700 650"; c "point $o" 1; rm -f build/$N.p0.ppm; c "shot $PWD/build/$N.p0.ppm" 1
  for p in "800 300" "100 600" "900 700"; do
    rm -f build/$N.p1.ppm; c "point $p" 1; c "shot $PWD/build/$N.p1.ppm" 1
    moved build/$N.p0.ppm build/$N.p1.ppm $o $p 2>/dev/null || m=FAIL
    mv build/$N.p1.ppm build/$N.p0.ppm 2>/dev/null; o=$p
  done
  rm -f build/$N.p0.ppm
else m=PASS; for p in "500 300" "100 600" "900 50"; do
 c "point $p" 1; got=FAIL
 for t in 1 2 3 4; do c where 0.6 # a loaded Mac may take longer
  grep -a '^control: pointer' $L | tail -1 | awk -v x="${p% *}" -v y="${p#* }" '{ a=$3-x; b=$4-y; near = NF == 4 && a*a <= 4 && b*b <= 4 } END { exit !near }' && { got=PASS; break; }
 done; [ $got = PASS ] || m=FAIL
done; fi
r "mouse" $m
c "type $run sound $out" 1; c "key 1c" 1; until_got '^dk-played' 25; sleep 1
v=$(python3 -c "import array,sys; d=open(sys.argv[1],'rb').read(); a=array.array('h', d[:len(d)//2*2]); print(sum(abs(x) > 300 for x in a[::7]))" "$tap" 2>/dev/null)
[ "${v:-0}" -gt 5000 ] && r "sound (a tone the guest plays reaches the Mac)" PASS || r "sound (${v:-0} loud samples)" FAIL
rm -f build/$N.ppm; c "shot $PWD/build/$N.ppm" 1
# Ubuntu and Fedora install waiting updates before they shut down, which has taken 98 s.
c power 0; i=0; while [ $i -lt 300 ] && [ ! -s build/$N.exit ]; do sleep 1; i=$((i+1)); done
[ -s build/$N.exit ] || { rm -f build/$N.stuck.ppm; c "shot $PWD/build/$N.stuck.ppm" 2; } # what it hangs on
[ "$(cat build/$N.exit 2>/dev/null)" = 0 ] && r "shut down ($i s)" PASS || r "shut down (exit status $(cat build/$N.exit 2>/dev/null || echo none))" FAIL
[ $ok = 1 ] && echo "ALL PASS" || { echo "SOMETHING FAILED"; exit 1; }
