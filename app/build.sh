#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Builds build/Essplode.app, a small SwiftUI + AppKit front end for Superfast. --dmg also adds the
# firmware's variables, insists on build/driver.iso and wraps the app in build/Essplode.dmg.
set -eu
cd "$(dirname "$0")/.."
[ -x build/superfast ] || make -s build/superfast
DMG=
[ "${1:-}" = --dmg ] && DMG=1
APP=build/Essplode.app
ICONSET=build/AppIcon.iconset
rm -rf "$APP" "$ICONSET"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" "$ICONSET"
# Sparkle installs updates of the app (tools/sparkle.sh fetches it). Without it, or without the public key in Info.plist, there are none.
SPARKLE=; [ ! -d build/sparkle/Sparkle.framework ] || SPARKLE=build/sparkle
swiftc ${SPARKLE:+-F $SPARKLE -framework Sparkle -Xlinker -rpath -Xlinker @executable_path/../Frameworks} ${UPDATE_TEST:+-D UPDATE_TEST} \
    -module-cache-path build/ModuleCache -disable-sandbox -O -swift-version 5 -target arm64-apple-macos27.2 app/*.swift \
    -framework AppKit -framework SwiftUI -framework UniformTypeIdentifiers -framework ServiceManagement -framework IOKit -framework AVFoundation \
    -o "$APP/Contents/MacOS/Essplode"
# The app as it looked under its earlier name (app/ClassicLook.swift): the same code but for the window.
shared=$(ls app/*.swift | grep -vE '^app/(Leak|Panels|Screens|Shatter[A-Za-z]*|Views|main)\.swift$')
[ -n "${UPDATE_TEST:-}" ] || swiftc ${SPARKLE:+-F $SPARKLE -framework Sparkle -Xlinker -rpath -Xlinker @executable_path/../Frameworks} \
    -module-cache-path build/ModuleCache -disable-sandbox -O -swift-version 5 -target arm64-apple-macos27.2 app/classic/*.swift $shared \
    -framework AppKit -framework SwiftUI -framework UniformTypeIdentifiers -framework ServiceManagement -framework IOKit -framework AVFoundation \
    -Xlinker -sectcreate -Xlinker __DATA -Xlinker __mark -Xlinker app/classic.png \
    -o "$APP/Contents/MacOS/EssplodeView" # with the pearl C of the earlier look inside
cp build/superfast "$APP/Contents/MacOS/superfast"
strip -S "$APP/Contents/MacOS/superfast" 2>/dev/null # debug information names the folders of the Mac that built it
cp app/Info.plist "$APP/Contents/Info.plist"
# Updates are compared by CFBundleVersion, which has to grow: the number of commits does.
build=$(git rev-list --count HEAD 2>/dev/null) && /usr/libexec/PlistBuddy -c "Set :CFBundleVersion $build" "$APP/Contents/Info.plist"
sips -z 512 512 app/icon.png --out "$APP/Contents/Resources/icon.png" >/dev/null # the art for the sidebar and the empty screen card
cp app/mark.png "$APP/Contents/Resources/mark.png" # the chrome star without a background
cp app/wordmark.svg "$APP/Contents/Resources/wordmark.svg" # the name in the logo's lettering
# The icon is app/AppIcon.icon (Icon Composer). macOS 26 and later draw it in the style the user chose: light, dark, clear or tinted;
# older ones get flat pictures of the light look, which actool adds. actool comes with Xcode, not with the command line tools; without
# it every macOS shows app/icon.png, the dark look.
# Full paths: actool leaves a helper running that resolves short ones against the folder it was first started in.
rm -f build/actool.log
if ! xcrun -f actool >/dev/null 2>&1 || ! xcrun actool "$PWD/app/AppIcon.icon" --compile "$PWD/$APP/Contents/Resources" --platform macosx \
    --minimum-deployment-target 27.2 --app-icon AppIcon --output-partial-info-plist "$PWD/build/icon.plist" >build/actool.log 2>&1 ||
    ! [ -f "$APP/Contents/Resources/Assets.car" ] || ! [ -f "$APP/Contents/Resources/AppIcon.icns" ]; then
echo "app/AppIcon.icon was not compiled (needs Xcode 26 or later; build/actool.log has any error): the icon has one look" >&2
rm -f "$APP/Contents/Resources/Assets.car" "$APP/Contents/Resources/AppIcon.icns"
/usr/libexec/PlistBuddy -c 'Delete :CFBundleIconName' "$APP/Contents/Info.plist"
for s in 16 32 128 256 512; do
    sips -z "$s" "$s" app/icon.png --out "$ICONSET/icon_${s}x${s}.png" >/dev/null
    d=$((s * 2))
    sips -z "$d" "$d" app/icon.png --out "$ICONSET/icon_${s}x${s}@2x.png" >/dev/null
done
icon="$APP/Contents/Resources/AppIcon.icns"
if ! iconutil -c icns "$ICONSET" -o "$icon" 2>/dev/null; then
    # iconutil can reject valid iconsets in a sandbox. Wrap the same PNGs in ICNS chunks.
    python3 - "$ICONSET" "$icon" <<'PYICON'
from pathlib import Path
from struct import pack
import sys

def chunk(kind, data):
    return pack(">4sI", kind, len(data) + 8) + data

icons = bytearray()
for size, normal, retina in [(16, b"icp4", b"ic11"), (32, b"icp5", b"ic12"),
                             (128, b"ic07", b"ic13"), (256, b"ic08", b"ic14"),
                             (512, b"ic09", b"ic10")]:
    for suffix, kind in [("", normal), ("@2x", retina)]:
        png = Path(sys.argv[1], f"icon_{size}x{size}{suffix}.png")
        icons.extend(chunk(kind, png.read_bytes()))
Path(sys.argv[2]).write_bytes(chunk(b"icns", icons))
PYICON
fi
fi
FW=${FIRMWARE:-/opt/homebrew/share/qemu}
code=build/edk2-x86_64-code-cumpute.fd
# Always the Essplode-branded firmware (make build/edk2-x86_64-code-cumpute.fd): never the stock TianoCore boot logo.
[ -f "$code" ] || { echo "missing $code: run make build/edk2-x86_64-code-cumpute.fd (or make app)" >&2; exit 1; }
cp "$code" "$APP/Contents/Resources/edk2-x86_64-code.fd"
[ ! -f build/ovmf-classic.fd ] || cp build/ovmf-classic.fd "$APP/Contents/Resources/edk2-x86_64-code-b.fd" # the earlier look's boot logo (make ovmf)
cp LICENSE THIRD-PARTY.md TRADEMARKS.md "$APP/Contents/Resources/" # the GPL asks that its text comes with the program
cp tools/fw/edk2-License.txt "$APP/Contents/Resources/edk2-License.txt" # BSD-2-Clause-Patent: its conditions travel with the binary
# SeaBIOS starts 64-bit Windows XP. It is a program of its own (LGPL): its licence and source travel with it, or it stays out.
sea=build/seabios
if [ -f $sea/seabios.bin ] && [ -f $sea/vgabios.bin ] && [ -f $sea/COPYING ] && [ -f $sea/COPYING.LESSER ] && [ -f $sea/seabios-source.tar.gz ]; then
    mkdir "$APP/Contents/Resources/seabios"
    cp $sea/seabios.bin $sea/vgabios.bin $sea/COPYING $sea/COPYING.LESSER $sea/seabios-source.tar.gz "$APP/Contents/Resources/seabios/"
else
    echo "no complete $sea (see tools/seabios/build.sh): this app cannot run Windows XP" >&2
fi
if [ -n "$DMG" ]; then
    # The vars template is optional (Homebrew's qemu no longer ships it): bundle a copy if there is
    # one, else a blank 540672-byte store; superfast makes the same store from a missing/empty -v file.
    FIRMWARE=$FW sh tools/make-vars.sh "$APP/Contents/Resources/edk2-i386-vars.fd" || exit 1
fi
# What new machines are made from (Paths.setupFiles in app/Models.swift), in the source tree's layout. The drivers come from the guest
# tools disc itself, so a new machine and Install Guest Tools always get the same ones.
if [ -f build/driver.iso ]; then
    cp build/driver.iso "$APP/Contents/Resources/driver.iso"
    set="$APP/Contents/Resources/setup"
    mkdir -p "$set/drv/out/cd" "$set/drv/cd" "$set/tools/linux"
    tar -xf build/driver.iso -C "$set/drv/out/cd"
    cp drv/cd/setup.cmd drv/cd/remove.cmd "$set/drv/cd/"
    for d in win11 win7 vista; do mkdir "$set/tools/$d"; cp tools/$d/autounattend.xml "$set/tools/$d/"; done
    cp tools/win11/startup.nsh "$set/tools/win11/"
    cp -R tools/linux/autoinstall tools/linux/kickstart "$set/tools/linux/"
    for f in install.sh sfagent.c sfagent.service sfresize sfresize-gnome README.md; do cp "tools/linux/$f" "$set/tools/linux/"; done
    chmod -R u+rwX,go+rX "$set"
    rm -f "$set/drv/out/cd/sfgl.dll" "$set/drv/out/cd/sfgl32.dll" # big, and in driver.iso already: createMachine takes them from there
    for f in sfkm.inf win7/setup7.cmd vista/setup6.cmd; do
        [ -f "$set/drv/out/cd/$f" ] || { echo "build/driver.iso has no $f (see drv/cd.sh)" >&2; [ -z "$DMG" ] || exit 1; }
    done
else
    echo "no build/driver.iso (see drv/cd.sh): this app makes new machines only from a source tree in ~/Documents/Superfast" >&2
    [ -z "$DMG" ] || exit 1
fi
# SIGN_ID names a code signing identity (security find-identity -v -p codesigning). Without one the app is signed ad hoc, and
# macOS then takes every build for a new app and asks again for access to folders such as Documents. With one it also gets the
# hardened runtime, which notarization needs. No exception for generated code: it runs in the virtual machine, not in this process.
sign() { f=$1; shift; codesign --force --sign "${SIGN_ID:--}" ${SIGN_ID:+--options runtime} --entitlements src/hv.entitlements "$@" "$f"; }
if [ -n "$SPARKLE" ]; then
    mkdir "$APP/Contents/Frameworks"
    cp -R $SPARKLE/Sparkle.framework "$APP/Contents/Frameworks/"
    cp $SPARKLE/LICENSE "$APP/Contents/Resources/Sparkle-License.txt" # MIT: its notice travels with it
    f="$APP/Contents/Frameworks/Sparkle.framework"
    rm -rf "$f/XPCServices" "$f/Versions/B/XPCServices" # only sandboxed apps need them
    for part in "$f/Versions/B/Autoupdate" "$f/Versions/B/Updater.app" "$f"; do
        codesign --force --sign "${SIGN_ID:--}" ${SIGN_ID:+--options runtime} "$part"
    done
fi
sign "$APP/Contents/MacOS/superfast"
[ ! -f "$APP/Contents/MacOS/EssplodeView" ] || # with the app's own identifier: macOS then gives both looks the same permissions
    sign "$APP/Contents/MacOS/EssplodeView" --identifier "$(/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "$APP/Contents/Info.plist")"
sign "$APP"
codesign --verify --deep --strict "$APP"
if [ -n "$DMG" ]; then
    vol=
    unmount() { [ -z "$vol" ] || hdiutil detach -quiet "$vol" || { sleep 3; hdiutil detach -quiet -force "$vol"; }; vol=; }
    clean() { unmount; rm -rf build/dmg build/Essplode-rw.dmg build/Essplode-new.dmg build/dmg1x.png; }
    trap clean EXIT; trap 'exit 130' INT; trap 'exit 143' TERM HUP
    clean; rm -f build/Essplode.dmg
    mkdir -p build/dmg
    cp -R "$APP" build/dmg/Essplode.app
    ln -s /Applications build/dmg/Applications
    # The window: the picture for ordinary and Retina screens, and the layout, which has to be written on the volume itself.
    mkdir build/dmg/.background
    sips -z 512 768 app/dmg-background.png --out build/dmg1x.png >/dev/null
    osascript -l JavaScript - "$PWD" <<'JS' >/dev/null # tiffutil loses the 144 dpi that mark the second one as Retina
ObjC.import('AppKit');
function run(a) {
    var reps = $.NSMutableArray.array;
    ['build/dmg1x.png', 'app/dmg-background.png'].forEach(function(f) {
        var r = $.NSBitmapImageRep.imageRepWithData($.NSData.dataWithContentsOfFile($(a[0] + '/' + f)));
        r.size = $.NSMakeSize(768, 512);
        reps.addObject(r);
    });
    var t = $.NSBitmapImageRep.TIFFRepresentationOfImageRepsInArrayUsingCompressionFactor(reps, $.NSTIFFCompressionLZW, 0);
    if (!t.writeToFileAtomically($(a[0] + '/build/dmg/.background/background.tiff'), true)) throw 'no background.tiff';
}
JS
    hdiutil create -quiet -volname Essplode -fs HFS+ -srcfolder build/dmg -ov -format UDRW build/Essplode-rw.dmg
    vol=$(hdiutil attach -nobrowse -noautoopen build/Essplode-rw.dmg | sed -n 's|.*\(/Volumes/.*\)|\1|p' | head -1)
    [ -n "$vol" ] || { echo "could not mount build/Essplode-rw.dmg" >&2; exit 1; }
    python3 app/dmg-window.py "$vol"
    unmount
    hdiutil convert -quiet build/Essplode-rw.dmg -format UDZO -o build/Essplode-new.dmg
    [ -z "${SIGN_ID:-}" ] || codesign --force --sign "$SIGN_ID" build/Essplode-new.dmg
    mv build/Essplode-new.dmg build/Essplode.dmg
fi
