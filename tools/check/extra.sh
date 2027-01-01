#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# extra.sh win10|win11|win7|ubuntu|fedora|haiku BINARY: what the main checklists leave out, on a disposable copy of the same
# image: pictures and files on the clipboard both ways, a file dragged out of the window, the shared folder read many times
# and an open Explorer or Files window following it (Windows and Linux), a sound Windows plays, and suspend and resume. About five minutes; prints a line per step.
# CHECK_NAME=NAME (default ex-SYSTEM) names the copy, so two can run at once. IMG and VARS name another image.
SF=${SF:-$HOME/Library/Caches/superfast-test}; case $SF in /*) ;; *) SF=$PWD/$SF;; esac
D=$(cd "$(dirname "$0")" && pwd)
usage() { echo "usage: extra.sh win10|win11|win7|ubuntu|fedora|haiku BINARY" >&2; exit 2; }
[ $# = 2 ] || usage
os=$1; B=$2; case $B in /*) ;; *) B=$PWD/$B;; esac
case $os in win10) k=w10d6;; win11) k=w11s;; win7) k=w7base;; ubuntu|fedora|haiku) k=$os;; *) usage;; esac
case $os in win*) win=1;; *) win=;; esac
IMG=${IMG:-$SF/keep/$k.img}; VARS=${VARS:-$SF/keep/$k.fd}; N=${CHECK_NAME:-ex-$os}
cd "$SF" || exit 1
C=build/$N.ctl; L=build/$N.txt; H=$PWD/build/$N.share; tap=$PWD/build/$N.tap; X=$PWD/build/$N.x; pb=sfextra-$N; vp=
tree() { for q in $(pgrep -P "$1"); do tree "$q"; done; kill -9 "$1" 2>/dev/null; } # a process and what it started
tidy() { rm -rf "$H" "$tap" "$X" build/$N.suspend; }
cleanup() { trap - EXIT; [ -z "$vp" ] || tree $vp; tidy; [ -n "$KEEP" ] || rm -f win/$N.img win/$N.fd; }
trap cleanup EXIT; trap 'exit 130' INT; trap 'exit 143' TERM HUP
pkill -9 -f -- "-d win/$N\.img( |\$)"
tidy; rm -f build/$N.raw build/$N.exit build/$N.late[1-3].txt $L; mkdir -p build "$H" "$X/cd" "$X/out" "$X/Folder B"
cp "$D/extra-guest.sh" "$D/ubuntu-welcome.sh" "$H/"; cp -R "$D/../linux" "$H/linux"; cp "$D/extra-guest.sh" "$D/extra-haiku.cpp" "$D/extra.ps1" "$X/cd/"
hdiutil makehybrid -iso -joliet -default-volume-name SFEXTRA -o "$X/cd.iso" "$X/cd" > /dev/null 2>&1 || exit 1
printf 'from the Mac' > "$X/Mac file é.txt"; printf 'inner mac' > "$X/Folder B/inner.txt"
python3 - "$X/mac.png" <<'PY'
import struct, sys, zlib
c = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
open(sys.argv[1], 'wb').write(b'\x89PNG\r\n\x1a\n' + c(b'IHDR', struct.pack('>IIBBBBB', 640, 400, 8, 2, 0, 0, 0))
    + c(b'IDAT', zlib.compress((b'\0' + bytes((200, 90, 30)) * 640) * 400)) + c(b'IEND', b''))
PY
cat > "$X/pb.js" <<'JS'
ObjC.import('AppKit');
function run(a) {
    var pb = $.NSPasteboard.pasteboardWithName(a[0]), S = $.NSPasteboardTypeString;
    if (a[1] === 'text') { pb.clearContents; pb.setStringForType($(a[2]), S); return; }
    if (a[1] === 'png') { pb.clearContents; pb.setDataForType($.NSData.dataWithContentsOfFile($(a[2])), $.NSPasteboardTypePNG); return; }
    if (a[1] === 'files') {
        var l = $.NSMutableArray.array;
        for (var i = 2; i < a.length; i++) l.addObject($.NSURL.fileURLWithPath($(a[i])));
        pb.clearContents; pb.writeObjects(l); return;
    }
    var out = [], s = pb.stringForType(S), u = pb.readObjectsForClassesOptions($.NSArray.arrayWithObject($.NSURL), $());
    if (!s.isNil()) out.push('text ' + ObjC.unwrap(s));
    if (!u.isNil()) for (var i = 0; i < u.count; i++) out.push('path ' + ObjC.unwrap(u.objectAtIndex(i).path));
    var d = pb.dataForType($.NSPasteboardTypePNG); if (d.isNil()) d = pb.dataForType($.NSPasteboardTypeTIFF);
    if (!d.isNil()) {
        var r = $.NSBitmapImageRep.imageRepWithData(d), c = r.colorAtXY(5, 5);
        out.push('image ' + r.pixelsWide + 'x' + r.pixelsHigh + ' ' + [c.redComponent, c.greenComponent, c.blueComponent].map(function(v) { return Math.round(v * 255); }).join(' '));
    }
    return out.join('\n');
}
JS
mac() { osascript -l JavaScript "$X/pb.js" "$pb" "$@"; }
mac text empty
E="SHARE=$H HDA_TAP=$tap SF_PASTEBOARD=$pb $EXTRA"; [ -n "$win" ] || E="VGPU=1 XHCI=1 $E"
boot() { CD=$X/cd.iso EXTRA=$E W='-w -a -n' M=${M:-8192} IMG=$IMG VARS=$VARS sh "$D/run.sh" "$N" "$B" "$@" > /dev/null 2>&1 & vp=$!; }
REUSE=0 boot
ok=1; r() { echo "$1: $2"; [ "$2" = PASS ] || ok=0; }
c() { [ -p "$C" ] && [ ! -s build/$N.exit ] && printf '%s\n' "$1" 1<> "$C"; sleep "${2:-0.6}"; }
rep() { { if [ -n "$win" ] || [ $os = haiku ]; then tr -d '\r' < build/$N.raw; else cat "$H/out.txt"; fi; } 2>/dev/null; }
cnt() { rep | grep -ac "$1"; }
case $os in
  win*) run='%x%'; keyall=;;
  haiku) run="sh /SFEXTRA/extra-guest.sh" tail=" /dev/ports/pc_serial0 /SFEXTRA";;
  *) run="sh /mnt/Mac/extra-guest.sh" tail=" /mnt/Mac/out.txt /mnt/Mac";;
esac
begin() { was=$(rep | wc -l); ends=$(cnt "x-$1 end"); c "type $run $1$tail" 1; c "key 1c" 0.3; } # types a step
ended() { i=0; while [ $i -lt "$2" ] && [ "$(cnt "x-$1 end")" -le "$ends" ]; do sleep 1; i=$((i+1)); done; ans=$(rep | tail -n +$((was+1)) | sed -n "s/^x-$1 //p"); }
step() { begin "$1"; ended "$1" "${2:-40}"; }
says() { printf '%s\n' "$ans" | grep -aqF -- "$1"; }
sum() { md5 -q "$1"; }
# Asks the guest for its clipboard until it holds what is wanted ($1: a line to find)
arrives() { v=FAIL; for t in 1 2 3 4 5; do sleep 2; step show; says "$1" && { v=PASS; break; }; done; }
# Waits until the Mac's side holds a line that matches
macgets() { v=FAIL; for t in $(seq 1 "${2:-15}"); do m=$(mac); printf '%s\n' "$m" | grep -q "$1" && { v=PASS; break; }; sleep 1; done; }

i=0; while [ $i -lt 150 ] && ! grep -aq "guest tools: connected" $L 2>/dev/null && [ ! -s build/$N.exit ]; do sleep 1; i=$((i+1)); done
[ ! -s build/$N.exit ] && [ -p "$C" ] || { echo "the machine is not running (see $SF/$L)"; echo "SOMETHING FAILED"; exit 1; }
if [ -n "$win" ] && ! grep -aq "guest tools: connected" $L; then echo "note: the guest tools did not start by themselves"; fi
if [ $os = ubuntu ]; then . "$D/ubuntu-up.sh"; ubuntu_up "$X/up.ppm"; else sleep 25; fi
if [ -n "$win" ]; then # the tools of this tree, not those in the image
  T=${TOOLS_ISO:-$D/../../build/driver.iso}
  c "key +15b 13 -15b" 5; c "type cmd.exe" 1; c "key 1c" 6
  if [ -f "$T" ]; then
    c "cd insert $T" 12; c "key 01" 2; c 'type taskkill /f /im sftools.exe&copy /y d:\sftools.exe %TEMP%\sftools.exe&&start %TEMP%\sftools.exe&&echo from-disc>COM1' 1; c "key 1c" 12
    t=0; while [ $t -lt 3 ] && [ ! -s build/$N.exit ] && ! LC_ALL=C grep -aq from-disc build/$N.raw; do # a busy Windows can take longer over a new disc
      t=$((t+1)); echo "note: the guest tools did not start from the disc, try $((t+1))"; cp $L build/$N.late$t.txt
      [ $t = 1 ] || { c "key 01" 1; c "key +15b 13 -15b" 5; c "type cmd.exe" 1; c "key 1c" 6; } # the first window may never have opened
      c 'type copy /y d:\sftools.exe %TEMP%\sftools.exe&&start %TEMP%\sftools.exe&&echo from-disc>COM1' 1; c "key 1c" 12
    done
    c "cd insert $X/cd.iso" 12; c "key 01" 2
  fi
  c 'type copy /y d:\extra.ps1 %TEMP%\extra.ps1' 1; c "key 1c" 3
  c 'type set x=powershell -sta -ExecutionPolicy Bypass -File "%TEMP%\extra.ps1"' 1; c "key 1c" 1
else
  for try in 1 2 3; do
    case $os in
      ubuntu) c "key +1d +38 14 -38 -1d" 6;;
      haiku) c "key +38 +15b 14 -15b -38" 5; c "type mountvolume SFEXTRA" 1; c "key 1c" 4;;
      fedora) [ $try = 1 ] || c "key 15b" 3; c "type terminal" 4; c "key 1c" 7;;
    esac
    step net 45; [ -n "$ans" ] && break; c "key 01" 2
  done
  if [ $os != haiku ]; then # the tools of this tree, not those in the image; needs sudo without a password
    for try in 1 2; do step tools 120; says installed && break; done
    says installed || { echo "the guest tools of this tree could not be installed: FAIL"; echo "SOMETHING FAILED"; exit 1; } # the old ones in the image prove nothing
    sleep 8
  fi
fi
for try in 1 2 3; do step net; says 200 && break; sleep 5; done # the share may still be coming back after the tools were installed
says 200 && r "steps run in the guest" PASS || { r "steps run in the guest" FAIL; c "shot $PWD/build/$N.ppm" 2; echo "SOMETHING FAILED"; exit 1; }

mac png "$X/mac.png"; arrives "image 640x400"
if [ $v = PASS ] && printf '%s\n' "$ans" | grep -q '^pixel ' && ! says "pixel 200 90 30"; then v=FAIL; fi
r "picture, Mac to guest ($(printf '%s\n' "$ans" | grep -aE '^(image|pixel)' | tr '\n' ' '))" $v
mac files "$X/Mac file é.txt" "$X/Folder B"; arrives "$(sum "$X/Mac file é.txt")"; says "Folder B/inner.txt $(sum "$X/Folder B/inner.txt")" || v=FAIL
r "file and folder, Mac to guest" $v; [ $v = PASS ] || printf '%s\n' "$ans" | sed 's/^/    /'
if [ $os = ubuntu ] || [ $os = fedora ]; then step settext; macgets '^text same again$'; first=$v; fi
step setimg; macgets '^image 320x200 40 160 220$'
r "picture, guest to Mac" $v; [ $v = PASS ] || printf '%s\n' "$m" | sed 's/^/    the Mac has: /'
if [ $os = ubuntu ] || [ $os = fedora ]; then
  step settext; macgets '^text same again$'; [ $first = PASS ] || v=FAIL
  r "text, guest to Mac, and the same text again after a picture" $v; [ $v = PASS ] || printf '%s\n' "$m" | sed 's/^/    the Mac has: /'
fi
step setfiles; macgets '^path .*/Report 2026.txt$' 30
f=$(printf '%s\n' "$m" | sed -n 's/^path \(.*\/Report 2026.txt\)$/\1/p'); g=$(printf '%s\n' "$m" | sed -n 's/^path \(.*\/Folder A\)$/\1/p')
[ "$(cat "$f" 2>/dev/null)" = guestfile ] && [ "$(cat "$g/inner.txt" 2>/dev/null)" = inner ] || v=FAIL
r "file and folder, guest to Mac" $v; [ $v = PASS ] || printf '%s\n' "$m" | sed 's/^/    the Mac has: /'

# What is on the screen below the top bar, as a checksum
seen() { rm -f "$X/s.ppm"; c "shot $X/s.ppm" 1.5; python3 -c 'import hashlib, sys
d = open(sys.argv[1], "rb").read(); w = int(d[:30].split()[1]); print(hashlib.md5(d[d.index(b"\n") + 1 + w * 3 * 60:]).hexdigest())' "$X/s.ppm" 2>/dev/null; }
if [ $os = ubuntu ] || [ $os = fedora ]; then
  step dragwin; c "key +15b 148 -15b" 3 # Super+Up fills the screen
  v=FAIL
  for p in "330 140" "300 170" "360 170" "330 200" "400 160" "280 130"; do
    c "dragout $p $X/out" 7; [ "$(cat "$X/out/Report 2026.txt" 2>/dev/null)" = guestfile ] && { v=PASS; break; }
  done
  r "drag out (from $p; $(grep -a 'dragout:' $L | tail -1))" $v
  c "key +1d 11 -1d" 2; mkdir -p "$H/live"; echo one > "$H/live/one.txt"
  step refresh; c "key +15b 148 -15b" 4; a=$(seen); b=$(seen); echo two > "$H/live/added later.txt"; v=FAIL
  [ -n "$a" ] && [ "$a" = "$b" ] && for t in 1 2 3 4 5 6; do sleep 2; b=$(seen); [ -n "$b" ] && [ "$a" != "$b" ] && { v=PASS; break; }; done
  r "an open window follows the shared folder" $v; [ $v = PASS ] || cp "$X/s.ppm" "$PWD/build/$N.follow.ppm" 2>/dev/null
  c "key +1d 11 -1d" 2
else
  begin dragwin; i=0; while [ $i -lt 30 ] && ! rep | tail -n +$((was+1)) | grep -aq '^x-dragwin at '; do sleep 1; i=$((i+1)); done; sleep 2
  p=$(rep | tail -n +$((was+1)) | sed -n 's/^x-dragwin at //p' | head -1)
  [ -n "$p" ] && c "dragout $p $X/out" 12
  ended dragwin 45
  [ "$(cat "$X/out/Report 2026.txt" 2>/dev/null)" = guestfile ] && v=PASS || v=FAIL
  r "drag out (from $p; $(grep -a 'dragout:' $L | tail -1))" $v
fi
if [ -n "$win" ]; then
  step reads 200; a=$(printf '%s\n' "$ans" | sed -n 's/.*slowest \([0-9]*\) ms.*/\1/p')
  says "failed 0," && [ "${a:-9999}" -lt 3000 ] && v=PASS || v=FAIL; r "shared folder, 30 reads ($(printf '%s\n' "$ans" | head -1))" $v
  mkdir -p "$H/many"; for k in $(seq 1 600); do echo "small $k" > "$H/many/$k.txt"; done
  step many 200; a=$(printf '%s\n' "$ans" | sed -n 's/^copied .* \([0-9]*\) s$/\1/p') # 145 s when finished connections kept their places, 12 s since
  says "copied 600, wrong 0," && [ "${a:-999}" -lt 60 ] && v=PASS || v=FAIL; r "shared folder, 600 small files ($(printf '%s\n' "$ans" | head -1))" $v
  begin refresh; i=0; while [ $i -lt 40 ] && ! rep | tail -n +$((was+1)) | grep -aq '^x-refresh open '; do sleep 1; i=$((i+1)); done
  echo later > "$H/added-later.txt"; ended refresh 70
  says "seen never" && v=FAIL || v=PASS; says seen || v=FAIL
  r "an open window follows the shared folder ($(printf '%s\n' "$ans" | grep -a '^open'), $(printf '%s\n' "$ans" | grep -a '^seen') s)" $v
  a=$(stat -f %z "$tap" 2>/dev/null); step sound; sleep 1
  s=$(python3 -c "import array,sys; d=open(sys.argv[1],'rb').read()[int(sys.argv[2])//4*4:]; a=array.array('h', d[:len(d)//2*2]); print(sum(abs(x) > 300 for x in a[::7]))" "$tap" "${a:-0}" 2>/dev/null)
  [ "${s:-0}" -gt 500 ] && v=PASS || v=FAIL; r "sound (chimes reach the Mac, $s loud samples)" $v
fi

# Suspend: the same command window must still be there afterwards, with a variable set in it before
if [ -n "$win" ]; then c 'type set k=kept' 1; else c 'type k=kept' 1; fi; c "key 1c" 1
c "suspend $PWD/build/$N.suspend" 0; i=0; while [ $i -lt 120 ] && [ ! -s build/$N.exit ]; do sleep 1; i=$((i+1)); done
e=$(cat build/$N.exit 2>/dev/null); wait $vp
if [ "$e" = 5 ] && [ -s build/$N.suspend ]; then
  cp build/$N.raw "$X/raw1"; rm -f $L build/$N.exit; : > "$tap"
  REUSE=1 boot -r "$PWD/build/$N.suspend"; sleep 12
  if [ -n "$win" ]; then c 'type echo still-%k%>COM1' 1; elif [ $os = haiku ]; then c 'type echo still-$k > /dev/ports/pc_serial0' 1; else c 'type echo still-$k >> /mnt/Mac/out.txt' 1; fi; c "key 1c" 1
  i=0; while [ $i -lt 20 ] && ! rep | grep -aq still-kept; do sleep 1; i=$((i+1)); done
  rep | grep -aq still-kept && v=PASS || v=FAIL; r "suspend and resume (the open window kept its state)" $v
  ends=0; mac text 'after resume'; arrives "text after resume"; r "clipboard after resume" $v
  step net; says 200 && v=PASS || v=FAIL; r "network after resume" $v
else r "suspend (exit status ${e:-none})" FAIL; fi
rm -f build/$N.ppm; c "shot $PWD/build/$N.ppm" 2; c quit 6
[ $ok = 1 ] && echo "ALL PASS" || { echo "SOMETHING FAILED"; exit 1; }
