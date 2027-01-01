# SPDX-License-Identifier: GPL-3.0-only
# Sourced inside Linux by the guest parts. Ubuntu's welcome window opens some time after the desktop and takes the keyboard, so that
# typed commands lose letters or never reach the terminal: it must be gone before anything else is typed.
mkdir -p "$HOME/.config"; echo yes > "$HOME/.config/gnome-initial-setup-done"
i=0; while [ $i -lt 15 ] && grep -qi '^ID=ubuntu' /etc/os-release; do
  pkill -f gnome-initial-setup && { sleep 1; break; }
  sleep 1; i=$((i+1))
done
