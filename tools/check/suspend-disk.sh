#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# suspend-disk.sh BINARY: a disposable Ubuntu writes to a second disk (DISK2), is suspended and resumed three times in the
# middle of it, and every file and the filesystem are checked. About two minutes. The image's user needs sudo without a password.
# CHECK_NAME=NAME (default suspend-disk) names the copy, so two can run at once.
SF=${SF:-$HOME/Library/Caches/superfast-test}; case $SF in /*) ;; *) SF=$PWD/$SF;; esac; export SF
D=$(cd "$(dirname "$0")" && pwd); N=${CHECK_NAME:-suspend-disk}
[ $# = 1 ] || { echo "usage: suspend-disk.sh BINARY" >&2; exit 2; }
B=$1; case $B in /*) ;; *) B=$PWD/$B;; esac
cd "$SF" || exit 2
C=build/$N.ctl; H=$PWD/build/$N.share; X=$PWD/win/$N-x.img; vp=
stop() { for q in $(pgrep -P "$1"); do stop "$q"; done; kill -9 "$1" 2>/dev/null; }
cleanup() { trap - EXIT; [ -z "$vp" ] || stop $vp; rm -rf "$H"; rm -f "win/$N.img" "win/$N.fd" "$X" "build/$N.suspend"; }
trap cleanup EXIT; trap 'exit 130' INT; trap 'exit 143' TERM HUP
mkdir -p win build "$H"; rm -f "build/$N.txt"; : > "$H/out.txt"; rm -f "$X"; truncate -s 1g "$X"
cat > "$H/guest.sh" <<'G'
o=/mnt/Mac/out.txt m=/mnt/x2; d=/dev/$(lsblk -bdno NAME,SIZE | awk '$2==1073741824{print $1; exit}')
case $1 in
prep)
  mkfs.ext4 -qF $d && mkdir -p $m && mount $d $m || { echo "no disk" >> $o; exit 1; }
  cat > /tmp/w.sh <<'W'
n=0; while [ ! -e /tmp/stop ]; do
  n=$((n+1)); f=/mnt/x2/f$((n%40)); dd if=/dev/urandom of=$f.t bs=64k count=8 conv=fsync status=none || echo bad >> /tmp/bad
  md5sum < $f.t > $f.sum.t; mv $f.t $f; mv $f.sum.t $f.sum; sync /mnt/x2; echo $n > /tmp/n
done
W
  setsid nohup sh /tmp/w.sh > /dev/null 2>&1 & sleep 4; echo "writing $(cat /tmp/n)" >> $o;;
verify)
  a=$(cat /tmp/n); sleep 6; b=$(cat /tmp/n); touch /tmp/stop; sleep 3; sync; umount $m && fsck.ext4 -fn $d > /dev/null 2>&1; f=$?; mount $d $m
  bad=0 k=0; for i in $(seq 0 39); do [ -f $m/f$i.sum ] || continue; k=$((k+1)); [ "$(md5sum < $m/f$i)" = "$(cat $m/f$i.sum)" ] || bad=$((bad+1)); done
  e=$(cat /tmp/bad 2>/dev/null | wc -l); l=$(dmesg | grep -ciE 'ata[0-9]+.*(exception|timeout|failed command|resett)|I/O error')
  [ $b -gt $a ] && [ $k = 40 ] && [ $bad$e$f$l = 0000 ] && v=PASS || v=FAIL
  echo "end $v: writes $a to $b in 6 s, $k files, $bad wrong, $e write errors, fsck $f, $l disk errors logged" >> $o;;
esac
G
boot() { EXTRA="VGPU=1 XHCI=1 SHARE=$H SF_PASTEBOARD=sf-$N DISK2=$X" W='-w -a -n' M=4096 IMG=$SF/keep/ubuntu.img VARS=$SF/keep/ubuntu.fd sh "$D/run.sh" "$N" "$B" "$@" > /dev/null 2>&1 & vp=$!; }
c() { [ -p "$C" ] && [ ! -s build/$N.exit ] && printf '%s\n' "$1" 1<> "$C"; sleep "${2:-1}"; }
w() { i=0; while [ $i -lt "$2" ] && ! grep -q "$1" "$H/out.txt"; do sleep 1; i=$((i+1)); done; grep -q "$1" "$H/out.txt"; }
fail() { echo "suspend with a second disk ($1): FAIL"; exit 1; }
REUSE=0 boot
i=0; while [ $i -lt 120 ] && ! grep -aq 'guest tools: connected' build/$N.txt 2>/dev/null; do sleep 1; i=$((i+1)); done; . "$D/ubuntu-up.sh"; ubuntu_up "$SF/build/$N.up.ppm"
for try in 1 2 3; do # Ubuntu's welcome window may come up over the terminal and take what is typed
  c 'key +1d +38 14 -38 -1d' 6; c 'type sudo -n sh /mnt/Mac/guest.sh prep'; c 'key 1c'; w 'writing\|no disk' 20 && break
done
grep -q writing "$H/out.txt" || fail "the guest did not start writing"
for k in 1 2 3; do
  sleep 2; rm -f "build/$N.suspend"; c "suspend $PWD/build/$N.suspend" 0; wait $vp
  [ "$(cat build/$N.exit)" = 5 ] || fail "suspend $k"
  REUSE=1 boot -r "$PWD/build/$N.suspend"; sleep 6
done
c 'type sudo -n sh /mnt/Mac/guest.sh verify'; c 'key 1c'; w '^end ' 90 || fail "no answer after the last resume"
c quit 5; wait $vp; vp=
r=$(sed -n 's/^end //p' "$H/out.txt"); echo "suspend with a second disk: $r"; case $r in PASS*) ;; *) exit 1;; esac
