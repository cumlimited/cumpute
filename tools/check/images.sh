#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# images.sh NAME SYSTEM ISO [DISK]: installs a test machine from an installer disc, with Essplode's own code and no window, e.g.
#   images.sh win11 "Windows 11" ~/Downloads/Win11.iso        images.sh ubuntu Ubuntu ~/Downloads/ubuntu.iso 40g
# EDITION=Core installs Windows 10 or 11 Home from a disc that also has Pro.
# images.sh keep NAME [IMAGE]: copies the shut-down machine to $SF/keep/IMAGE.img and .fd, where the checks look for it.
# The machine is $SF/install/Machines/NAME; its ctl takes the commands of docs/CONTROL.md ("shot FILE" shows the screen).
# Ubuntu and Fedora install and shut down by themselves (they fetch packages). Windows ends at its desktop: shut it down there.
# Haiku's Installer has to be clicked through. Nothing here touches the machines in Essplode.
set -eu
SF=${SF:-$HOME/Library/Caches/superfast-test}; case $SF in /*) ;; *) SF=$PWD/$SF;; esac
R=$(cd "$(dirname "$0")/../.." && pwd)
usage() { sed -n '2,8s/^# //p' "$0" >&2; exit 2; }
plain() { case $1 in ''|*/*|.*) echo "a name without / and no . in front: $1" >&2; exit 2;; esac; }
if [ "${1:-}" = keep ]; then
    [ $# -ge 2 ] || usage
    plain "$2"; plain "${3:-$2}"
    m=$SF/install/Machines/$2; k=$SF/keep/${3:-$2}; mkdir -p "$SF/keep"
    [ -f "$m/disk.img" ] && [ -f "$m/vars.fd" ] || { echo "no machine $m" >&2; exit 1; }
    ! lsof "$m/disk.img" > /dev/null 2>&1 || { echo "$2 is still running" >&2; exit 1; }
    cp -c "$m/disk.img" "$k.img.new"; cp "$m/vars.fd" "$k.fd"; mv -f "$k.img.new" "$k.img"; echo "$k.img"; exit 0
fi
[ $# -ge 3 ] || usage
plain "$1"
if ps -axo args= | grep -qE '^(win|win11)/superfast |^/([^ ]| [^-])*\.app/Contents/MacOS/superfast '; then
    echo "A machine of yours is running: not starting a test VM" >&2; exit 1
fi
# The app's code looks for all of these beside the program. They are renamed into place: other installs may be using the old ones.
b=$SF/bin; mkdir -p "$b"
put() { [ -f "$1" ] || { echo "$1 is missing: make it first" >&2; exit 1; }; cmp -s "$1" "$2" || { cp "$1" "$2.$$" && mv -f "$2.$$" "$2"; }; }
put "$R/build/edk2-x86_64-code-cumpute.fd" "$b/edk2-x86_64-code.fd"
put "$R/build/superfast" "$b/superfast"
(cd "$R" && [ -x "$b/install" ] && [ -z "$(find app/ClassicLook.swift app/OldName.swift app/Models.swift app/ShaCrypt.swift app/HaikuDisk.swift app/WindowsDisc.swift app/Live.swift app/Store.swift app/Backup.swift tools/check/images/main.swift -newer "$b/install")" ]) || {
    (cd "$R" && swiftc -O -module-cache-path build/ModuleCache -disable-sandbox -swift-version 5 -target arm64-apple-macos14.0 \
        app/ClassicLook.swift app/OldName.swift app/Models.swift app/ShaCrypt.swift app/HaikuDisk.swift app/WindowsDisc.swift app/Live.swift app/Store.swift app/Backup.swift tools/check/images/main.swift \
        -framework ServiceManagement -framework IOKit -o "$b/install.$$") && mv -f "$b/install.$$" "$b/install"
}
[ -f "$SF/bench.iso" ] || hdiutil makehybrid -quiet -iso -joliet -default-volume-name BENCH -o "$SF/bench.iso" "$R/tools/perf/apps-cd" # the CD the checks put in
case $3 in /*) iso=$3;; *) iso=$PWD/$3;; esac
export CUM_PUTE_SUPPORT="$SF/install" CUM_PUTE_REPO="$R"
HEADLESS=1 HDA_MUTE=1 SF_PASTEBOARD="sfimages-$1" exec "$b/install" "$1" "$2" "$iso" ${4:+"$4"}
