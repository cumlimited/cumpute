#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Runs inside Linux or Haiku for desk.sh, which puts it on a CD and in the shared folder.
# desk-guest.sh main|share|sound OUT [SHARE]: writes what it finds to OUT, a line each.
what=$1 out=$2 share=${3:-}
say() { echo "$*" >> "$out"; }
sums() { # 20 MB each way
  head -c 20000000 /dev/urandom > /tmp/dk.bin
  cp /tmp/dk.bin "$share/fromguest.bin"
  say "dk-read $(md5sum < "$share/frommac.bin" | cut -c1-32)"
  say "dk-sum $(md5sum < /tmp/dk.bin | cut -c1-32)"
}
if [ "$what" = share ]; then sums; exit; fi
if [ "$what" = main ]; then
  say "dk-go"
  [ -z "$share" ] || . "$share/ubuntu-welcome.sh"
  say "dk-os $(uname -srm)"
  say "dk-net $(python3 -c '
import signal, urllib.request as u
signal.alarm(40) # ends it even inside a name lookup, so that the terminal is free for the steps after this one
n = 0
for i in range(10):
    try: n += u.urlopen("http://www.msftconnecttest.com/connecttest.txt", timeout=8).status == 200
    except Exception: pass
    print(n, flush=True)' 2> /dev/null | tail -1)"
  [ -z "$share" ] || sums
  if command -v systemctl > /dev/null; then
    f=$(systemctl --failed --no-legend --plain) && say "dk-units asked $(echo "$f" | cut -d' ' -f1 | tr '\n' ' ')"
  fi
  say "dk-done"
else
  python3 -c '
import math, struct, wave
w = wave.open("/tmp/dk.wav", "wb")
w.setnchannels(2), w.setsampwidth(2), w.setframerate(48000)
for i in range(96000): w.writeframesraw(struct.pack("<hh", *[int(28000 * math.sin(i * 440 * 2 * math.pi / 48000))] * 2))
w.close()'
  for p in pw-play paplay aplay; do command -v $p > /dev/null && { $p /tmp/dk.wav; say "dk-played $p"; exit; }; done
  open /tmp/dk.wav; sleep 6; say "dk-played open" # Haiku: MediaPlayer
fi
