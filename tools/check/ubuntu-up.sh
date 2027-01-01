# SPDX-License-Identifier: GPL-3.0-only
# Sourced by desk.sh, extra.sh and suspend-disk.sh. ubuntu_up FILE: waits until Ubuntu shows its desktop, up to two minutes. The guest
# tools connect before that, and on a busy Mac long before: what is typed then goes to the sign-in screen. Needs c() and uses FILE.
ubuntu_up() {
  t=0
  while [ $t -lt 40 ]; do
    rm -f "$1"; c "shot $1" 2
    python3 - "$1" 2> /dev/null <<'PY' && { rm -f "$1"; sleep 8; return 0; }
import sys # the wallpaper has colour where the sign-in screen and the start are grey or black
h, b = open(sys.argv[1], 'rb').read().split(b'\n', 1)
w, n = map(int, h.split()[1:3])
p = [b[(y * w + x) * 3:][:3] for x, y in ((w - 30, 60), (w - 30, n // 2), (90, 60), (90, n - 20))]
sys.exit(sum(max(q) - min(q) > 25 for q in p) < 2)
PY
    sleep 1; t=$((t+1))
  done
  echo "note: Ubuntu's desktop did not show up"; return 1
}
