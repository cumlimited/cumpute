# Essplode. make app builds the Mac app, make build/superfast the emulator alone, make test runs every check.
# docs/DEVELOPMENT.md has the rest.
CC = clang
# The oldest macOS that Superfast has run on, as in app/Info.plist (macOS 26 has the 4 KiB granule, 15 x86 memory order).
export MACOSX_DEPLOYMENT_TARGET = 27.2
CFLAGS = -O2 -g -Wall -Wno-unused-function -Wno-initializer-overrides -Wno-misleading-indentation -Wno-unknown-pragmas
ENT = src/hv.entitlements
USB = -framework GameController -framework IOUSBHost -framework IOKit -framework CoreFoundation
METAL = -framework Foundation -framework Metal -framework QuartzCore
OBJ = build/vm.o build/vmfault.o build/vmx87.o build/decode.o build/interp.o build/mmu.o build/jit.o build/hv.o build/pc.o build/q35.o build/hda.o build/audio.o build/net.o build/dav.o build/xhci.o build/uhci.o build/vgpu.o build/usbhost.o build/pad.o build/gpu.o build/metal.o build/render.o build/sm4.o build/sm3.o build/guest.o build/drop.o build/snap.o build/aml.o build/acpi.o build/battery.o # vm.o first: it starts the __vmrt section
all: build/superfast build/check_jit build/check_interp build/oracle
build:
	mkdir -p build
build/vm.o: src/vm.S | build
	$(CC) -c $< -o $@
build/interp.o build/vmfault.o build/vmfault_test.o: src/pcmpstr.h
build/interp.o: src/avx.h
build/jit.o build/jit_test.o: src/avxjit.h src/x87run.h
build/vmfault_test.o: CFLAGS += -DCHECK_JIT
build/vmfault.o build/vmfault_test.o: src/vmfault.c src/cpu.h src/mmu.h src/link.h src/space.h | build
	$(CC) $(CFLAGS) -ffreestanding -fno-stack-protector -mgeneral-regs-only -fno-jump-tables -c $< -o $@
	@! nm -u $@ | grep . || { echo "vmfault.c must not call anything"; rm $@; exit 1; }
build/vmx87.o: src/vmx87.c src/fpu.h src/cpu.h | build
	$(CC) $(CFLAGS) -ffreestanding -fno-stack-protector -mgeneral-regs-only -fno-jump-tables -c $< -o $@
	@! nm -u $@ | grep . || { echo "vmx87.c must not call anything"; rm $@; exit 1; }
build/%.o: src/%.c src/cpu.h src/mmu.h src/link.h src/store.h src/revive.h src/space.h src/arm.h src/neon.h src/fpu.h src/pc.h src/q35.h src/snap.h | build
	$(CC) $(CFLAGS) -c $< -o $@
build/q35.o build/net.o: src/net.h
build/q35.o build/xhci.o build/uhci.o build/check_xhci: src/xhci.h
build/q35.o build/q35_test.o build/vgpu.o build/check_vgpu: src/vgpu.h
build/q35.o build/q35_test.o: src/vgatext.h src/ide.h
build/q35.o build/q35_test.o build/control.o build/xhci.o build/uhci.o build/check_xhci: src/usb.h
build/q35.o build/q35_test.o build/uhci.o: src/uhci.h src/snap.h
build/usbhost.o build/pad.o: build/%.o: src/%.m src/usb.h | build
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@
build/control.o build/window.o build/guest.o build/guest_test.o build/guest_fuzz.o: src/dav.h
build/net.o build/dav.o build/check_dav build/dav_serve: src/dav.h
build/q35.o build/hda.o build/audio.o build/control.o: src/hda.h
build/control.o: src/suspend.h
build/pad.o build/window.o build/control.o build/check_xhci: src/pads.h src/xhci.h
build/hda.o build/audio.o: src/snap.h
build/check_hda: tests/check_hda.c build/hda.o build/audio.o build/snap.o
	$(CC) $(CFLAGS) $^ -framework AudioToolbox -framework CoreAudio -o $@
build/check_hda_pace: tests/check_hda_pace.c build/hda.o build/audio.o build/snap.o
	$(CC) $(CFLAGS) $^ -framework AudioToolbox -framework CoreAudio -o $@
build/check_usbhost: tests/check_usbhost.m src/usbhost.m src/usb.h | build
	$(CC) $(CFLAGS) -fobjc-arc $< $(USB) -framework Foundation -o $@
build/check_usbmenu: tests/check_usbmenu.m src/usbmenu.h src/usb.h | build
	$(CC) $(CFLAGS) -fobjc-arc $< -framework Cocoa -o $@
build/check_uhci: tests/check_uhci.c src/uhci.c src/uhci.h src/xhci.c src/xhci.h src/usb.h src/snap.c | build
	$(CC) $(CFLAGS) $(SAN) tests/check_uhci.c src/uhci.c src/xhci.c src/snap.c -o $@
build/check_xhci: tests/check_xhci.c build/xhci.o build/snap.o
	$(CC) $(CFLAGS) tests/check_xhci.c build/xhci.o build/snap.o -o $@
build/check_vgpu: tests/check_vgpu.c src/vgpu.c src/vgpu.h src/snap.c src/snap.h | build
	$(CC) $(CFLAGS) $(SAN) tests/check_vgpu.c src/vgpu.c src/snap.c -lpthread -o $@
build/check_window: tests/check_window.c src/screen_diff.h src/q35.h | build
	$(CC) $(CFLAGS) $(SAN) tests/check_window.c -o $@
build/q35.o build/q35_test.o build/pc.o: src/guest.h
build/guest.o: src/guest.c src/guest.h | build
	$(CC) $(CFLAGS) -c $< -o $@
build/guest_test.o: src/guest.c src/guest.h tests/fake_realloc.h | build
	$(CC) $(CFLAGS) -DGUEST_TEST -Drealloc=sf_realloc_fail -include tests/fake_realloc.h -c src/guest.c -o $@
build/check_guest: tests/check_guest.c src/cliphash.h build/guest_test.o build/drop.o src/dav.c src/snap.c src/snap.h | build
	$(CC) $(CFLAGS) tests/check_guest.c build/guest_test.o build/drop.o src/dav.c src/snap.c -lpthread -o $@
build/check_clipimg: tests/check_clipimg.m src/cliphash.h src/guest.h src/clipbmp.h src/cpu.h | build
	$(CC) $(CFLAGS) -fobjc-arc $< -framework Cocoa -o $@
build/check_sfagent: tests/check_sfagent.c tools/linux/sfagent.c src/guest.h build/guest.o build/drop.o src/dav.c build/snap.o | build
	$(CC) $(CFLAGS) $< build/guest.o build/drop.o src/dav.c build/snap.o -lcompression -lpthread -o $@
build/check_drop: tests/check_drop.c build/drop.o | build
	$(CC) $(CFLAGS) $^ -lpthread -o $@
build/tsan:
	mkdir -p build/tsan
build/tsan/%.o: src/%.c src/cpu.h src/pc.h src/snap.h src/drop.h | build/tsan
	$(CC) $(CFLAGS) -fsanitize=thread -c $< -o $@
build/tsan/guest_test.o: src/guest.c src/guest.h tests/fake_realloc.h | build/tsan
	$(CC) $(CFLAGS) -fsanitize=thread -DGUEST_TEST -Drealloc=sf_realloc_fail -include tests/fake_realloc.h -c $< -o $@
build/tsan/check_net: tests/check_net.c src/net.c src/dav.c src/snap.c build/tsan/drop.o | build/tsan
	$(CC) $(CFLAGS) -fsanitize=thread -DNET_TEST tests/check_net.c src/net.c src/dav.c src/snap.c build/tsan/drop.o -lresolv -lpthread -o $@
build/tsan/check_hda: tests/check_hda.c build/tsan/hda.o build/tsan/audio.o src/snap.c | build/tsan
	$(CC) $(CFLAGS) -fsanitize=thread tests/check_hda.c build/tsan/hda.o build/tsan/audio.o src/snap.c -framework AudioToolbox -framework CoreAudio -o $@
build/tsan/check_hda_pace: tests/check_hda_pace.c build/tsan/hda.o build/tsan/audio.o src/snap.c | build/tsan
	$(CC) $(CFLAGS) -fsanitize=thread tests/check_hda_pace.c build/tsan/hda.o build/tsan/audio.o src/snap.c -framework AudioToolbox -framework CoreAudio -o $@
build/tsan/check_guest: tests/check_guest.c src/cliphash.h build/tsan/guest_test.o build/tsan/drop.o src/dav.c src/snap.c | build/tsan
	$(CC) $(CFLAGS) -fsanitize=thread tests/check_guest.c build/tsan/guest_test.o build/tsan/drop.o src/dav.c src/snap.c -lpthread -o $@
build/tsan/check_drop: tests/check_drop.c build/tsan/drop.o | build/tsan
	$(CC) $(CFLAGS) -fsanitize=thread tests/check_drop.c build/tsan/drop.o -lpthread -o $@
.PHONY: check_tsan
check_tsan: build/tsan/check_net build/tsan/check_hda build/tsan/check_hda_pace build/tsan/check_guest build/tsan/check_drop
	build/tsan/check_net
	build/tsan/check_hda
	build/tsan/check_hda_pace
	build/tsan/check_guest
	build/tsan/check_drop
build/guest_fuzz.o: src/guest.c src/guest.h src/drop.h | build
	$(CC) $(CFLAGS) -DGUEST_TEST -fsanitize=address,undefined -fno-sanitize-recover=all -c src/guest.c -o $@
build/drop_fuzz.o: src/drop.c src/drop.h | build
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -c src/drop.c -o $@
build/fuzz_guest: tests/fuzz_guest.c build/guest_fuzz.o build/drop_fuzz.o src/dav.c src/snap.c src/snap.h | build
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all tests/fuzz_guest.c build/guest_fuzz.o build/drop_fuzz.o src/dav.c src/snap.c -lpthread -o $@
build/drop.o build/guest.o build/guest_test.o build/dav.o build/control.o: src/drop.h
SAN = -fsanitize=address,undefined -fno-sanitize-recover=all
build/q35_test.o: src/q35.c src/cpu.h src/mmu.h src/link.h src/store.h src/space.h src/arm.h src/neon.h src/fpu.h src/pc.h src/q35.h src/snap.h src/net.h src/xhci.h src/hda.h src/gpu.h src/render.h drv/sfgpu.h src/sm4.h | build
	$(CC) $(CFLAGS) $(SAN) -DQ35_TEST -c $< -o $@
build/aml.o: src/aml.h
build/acpi.o: src/acpi.h src/aml.h src/battery.h
build/battery.o build/q35.o build/q35_test.o: src/acpi.h src/aml.h src/battery.h
build/pc_test.o: src/pc.c src/cpu.h src/mmu.h src/link.h src/store.h src/space.h src/arm.h src/neon.h src/fpu.h src/pc.h src/q35.h src/snap.h src/vp.h | build
	$(CC) $(CFLAGS) $(SAN) -DPC_TEST -c $< -o $@
build/check_dev: tests/check_dev.c build/q35_test.o build/pc_test.o build/guest.o build/drop.o src/dav.c build/aml.o build/acpi.o build/battery.o build/snap.o build/xhci.o build/uhci.o build/vgpu.o build/usbhost.o | build
	$(CC) $(CFLAGS) $(SAN) $^ $(USB) -framework Foundation -lpthread -o $@
build/check_snap: tests/check_snap.c src/snap.c src/snap.h src/suspend.h | build
	$(CC) $(CFLAGS) tests/check_snap.c src/snap.c -o $@
build/snapinfo: tools/snapinfo.c src/snap.c src/snap.h src/suspend.h | build
	$(CC) $(CFLAGS) tools/snapinfo.c src/snap.c -o $@

build/check_memory: tests/check_memory.c build/suspend.o build/snap.o src/suspend.h src/snap.h | build
	$(CC) $(CFLAGS) $(SNAP_OPT) tests/check_memory.c build/suspend.o build/snap.o -lcompression -lpthread -o $@
build/check_snap_asan: tests/check_snap.c src/snap.c src/snap.h src/suspend.h | build
	$(CC) $(CFLAGS) -fsanitize=address -fno-sanitize-recover=all tests/check_snap.c src/snap.c -o $@
.PHONY: check_snap_asan
check_snap_asan: build/check_snap_asan
	build/check_snap_asan
build/fuzz_snap: tests/fuzz_snap.c src/snap.c src/snap.h src/suspend.h | build
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all tests/fuzz_snap.c src/snap.c -o $@
.PHONY: fuzz-snap
fuzz-snap: build/fuzz_snap
	build/fuzz_snap 30 987654321
build/check_keys: tests/check_keys.c src/keys.h src/type_keys.h | build
	$(CC) $(CFLAGS) tests/check_keys.c -o $@
build/check_aml: tests/check_aml.c build/aml.o build/acpi.o | build
	$(CC) $(CFLAGS) $^ -o $@
build/check_vex: tests/check_vex.c src/decode.c src/cpu.h | build
	$(CC) $(CFLAGS) tests/check_vex.c src/decode.c -o $@
build/control.o: src/type_keys.h
build/check_audio: tests/check_audio.c src/audio.c build/hda.o build/snap.o | build
	$(CC) $(CFLAGS) $< build/hda.o build/snap.o -framework AudioToolbox -framework CoreAudio -o $@
build/check_tone: tests/check_tone.c src/audio.c build/hda.o build/snap.o | build
	$(CC) $(CFLAGS) $< build/hda.o build/snap.o -framework AudioToolbox -framework CoreAudio -o $@
build/check_sm4: tests/check_sm4.m build/sm4.o
	$(CC) $(CFLAGS) -fobjc-arc $^ -framework Metal -framework Foundation -o $@
build/jit_test.o: src/jit.c tests/evict.h build/jit.o
	$(CC) $(CFLAGS) -DCHECK_JIT -c $< -o $@
JIT_TEST_OBJ = $(subst build/jit.o,build/jit_test.o,$(OBJ:build/vmfault.o=build/vmfault_test.o))
build/check_jit: tests/check_jit.c tests/gen.h tests/edge.h $(JIT_TEST_OBJ)
	$(CC) $(CFLAGS) $(JIT_TEST_OBJ) tests/check_jit.c -lresolv -framework AudioToolbox -framework CoreAudio -framework Hypervisor $(USB) $(METAL) -o $@ && codesign -s - --entitlements $(ENT) -f $@ 2>/dev/null
build/check_net: tests/check_net.c src/net.c src/net.h src/pc.h src/cpu.h src/dav.c src/dav.h src/snap.c src/snap.h build/drop.o | build
	$(CC) $(CFLAGS) -DNET_TEST tests/check_net.c src/net.c src/dav.c src/snap.c build/drop.o -lresolv -o $@
build/check_net_fuzz: tests/check_net_fuzz.c src/net.c src/net.h src/pc.h src/cpu.h src/dav.c src/dav.h src/snap.c src/snap.h build/drop_fuzz.o | build
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -DNET_TEST tests/check_net_fuzz.c src/net.c src/dav.c src/snap.c build/drop_fuzz.o -lresolv -o $@
build/check_dav: tests/check_dav.c src/dav.c src/dav.h build/drop.o | build
	$(CC) $(CFLAGS) -Ddrop_out_end=slow_out_end tests/check_dav.c src/dav.c build/drop.o -o $@
build/check_sfdrop: tests/sfshare/check_sfdrop.cpp tools/haiku/sfdrop.h tools/haiku/sfshare_dav.h src/dav.c src/dav.h build/drop.o | build
	$(CC) $(CFLAGS) -c src/dav.c -o build/dav_sfdrop.o
	$(CXX) -std=c++17 -g -O1 -Wall -Wextra tests/sfshare/check_sfdrop.cpp build/dav_sfdrop.o build/drop.o -o $@
build/check_dav_fuzz: tests/check_dav_fuzz.c src/dav.c src/dav.h build/drop_fuzz.o | build
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all tests/check_dav_fuzz.c src/dav.c build/drop_fuzz.o -o $@
build/dav_serve: tests/dav_serve.c src/dav.c src/dav.h build/drop.o | build
	$(CC) $(CFLAGS) tests/dav_serve.c src/dav.c build/drop.o -o $@
build/bench_dav: tests/bench_dav.c src/net.c src/net.h src/pc.h src/cpu.h src/dav.c src/dav.h src/snap.c src/snap.h build/drop.o | build
	$(CC) $(CFLAGS) -DNET_TEST tests/bench_dav.c src/net.c src/dav.c src/snap.c build/drop.o -lresolv -o $@
.PHONY: bench_dav
bench_dav: build/bench_dav
	build/bench_dav
build/bench_davnet: tests/bench_davnet.c src/net.c src/net.h src/pc.h src/cpu.h src/dav.c src/dav.h src/snap.c src/snap.h build/drop.o | build
	$(CC) $(CFLAGS) -DNET_TEST tests/bench_davnet.c src/net.c src/dav.c src/snap.c build/drop.o -lresolv -o $@
.PHONY: bench_davnet
bench_davnet: build/bench_davnet
	build/bench_davnet
build/check_avx: tests/check_avx.c tests/gen.h build/decode.o build/interp.o build/mmu.o
	$(CC) $(CFLAGS) tests/check_avx.c build/decode.o build/interp.o build/mmu.o -o $@
build/check_xsave: tests/check_xsave.c build/decode.o build/interp.o build/mmu.o
	$(CC) $(CFLAGS) tests/check_xsave.c build/decode.o build/interp.o build/mmu.o -o $@
build/oracle_ymm: tests/oracle.c src/decode.c tests/gen.h
	$(CC) -O1 -w -DYMM -target x86_64-apple-macos13 -march=x86-64 -mavx tests/oracle.c src/decode.c -o $@
build/check_interp: tests/check_interp.c tests/gen.h tests/edge.h build/decode.o build/interp.o build/mmu.o
	$(CC) $(CFLAGS) -w tests/check_interp.c build/decode.o build/interp.o build/mmu.o -o $@
build/check_decode: tests/check_decode.c src/decode.c src/cpu.h | build
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer tests/check_decode.c src/decode.c -o $@
build/oracle: tests/oracle.c src/decode.c tests/gen.h
	$(CC) -O1 -w -target x86_64-apple-macos13 -march=x86-64 tests/oracle.c src/decode.c -o $@
build/x87.ros: tests/x87.c src/cpu.h
	$(CC) -O1 -w -target x86_64-apple-macos13 tests/x87.c -o $@
build/x87.arm: tests/x87.c src/interp.c src/fpu.h build/decode.o build/mmu.o
	$(CC) $(CFLAGS) -w tests/x87.c build/decode.o build/mmu.o -o $@
# Our own OVMF (tools/fw/build-ovmf.sh, `make ovmf`) when it has been built: it boots Windows 7; else QEMU's (FIRMWARE=dir picks another).
OVMF_CODE ?= $(if $(FIRMWARE),$(FIRMWARE)/edk2-x86_64-code.fd,$(firstword $(wildcard build/ovmf-x86_64-code.fd) /opt/homebrew/share/qemu/edk2-x86_64-code.fd))
.PHONY: ovmf
ovmf: # then make app: the firmware choice above is made when make reads this file
	sh tools/fw/build-ovmf.sh
	rm -f build/edk2-x86_64-code-cumpute.fd
build/edk2-x86_64-code-cumpute.fd: tools/fw/logo.py tools/fw/logo.bmp $(OVMF_CODE) | build
	if [ "$(OVMF_CODE)" = build/ovmf-x86_64-code.fd ]; then cp "$(OVMF_CODE)" "$@"; else python3 tools/fw/logo.py --source "$(OVMF_CODE)" --output "$@"; fi # our own build has the logo built in

ifneq ($(wildcard $(OVMF_CODE)),)
.PHONY: check_fwlogo
check_fwlogo: build/edk2-x86_64-code-cumpute.fd
	if [ "$(OVMF_CODE)" != build/ovmf-x86_64-code.fd ]; then sh tests/check_fwlogo.sh "$(OVMF_CODE)"; \
	elif [ -f /opt/homebrew/share/qemu/edk2-x86_64-code.fd ]; then python3 tools/fw/logo.py --output build/fwlogo-stock.fd && \
		sh tests/check_fwlogo.sh /opt/homebrew/share/qemu/edk2-x86_64-code.fd build/fwlogo-stock.fd; \
	fi # our own build has the logo built in; the patcher is still tested on stock firmware when it is installed
FWLOGO_TEST = check_fwlogo
endif

test: $(FWLOGO_TEST) build/resume.x86 app check_sm3 check_geo check_nine all build/x87.ros build/x87.arm build/check_hda build/check_hda_pace build/check_audio build/check_net build/check_dav build/check_sfdrop build/check_dav_fuzz build/check_dev build/check_guest build/check_clipimg build/check_drop build/check_keys build/check_snap build/snapinfo build/check_tone build/check_aml build/busy.x86 build/gs.x86 build/sys.x86 build/check_memory build/check_snap_asan build/check_xhci build/check_uhci build/check_vgpu build/check_window build/check_usbhost build/check_usbmenu build/check_sfagent build/check_vex build/check_avx build/check_xsave build/fuzz_guest build/check_net_fuzz build/fuzz_snap build/check_decode build/fillrom.bin
	build/check_snap build/check_snap.snap
	sh tests/check_snapinfo.sh
	build/check_memory
	build/check_snap_asan
	build/fuzz_snap 20 20261218
	python3 tests/check_resume.py
	SF_AVX=1 python3 tests/check_resume.py
	SF_AVX=0 python3 tests/check_resume.py
	python3 tests/check_status.py
	if [ -n "$$BIGRESUME" ]; then python3 tests/check_restore.py; fi
	build/check_hda
	build/check_hda_pace
	build/check_xhci
	build/check_xhci tablet
	build/check_xhci both
	build/check_xhci pads
	build/check_uhci
	build/check_vgpu
	build/check_window
	build/check_usbhost
	build/check_usbmenu
	build/check_audio
	build/check_tone
	build/check_net
	build/check_net_fuzz
	build/check_dav
	build/check_sfdrop
	build/check_dav_fuzz
	build/check_dev
	build/check_aml
	build/check_dev --linux
	build/check_guest
	build/check_clipimg
	build/check_sfagent
	sh tests/check_sfresize.sh
	build/fuzz_guest
	build/check_drop
	sh tests/check_cpu_limit.sh
	sh tests/check_help.sh
	sh tests/check_tools_imports.sh
	sh tests/check_jitsum.sh
	build/check_keys
	build/check_vex
	build/check_avx tests/fixtures/avx.bin
	build/check_xsave
	build/x87.ros 1000000 | build/x87.arm 1000000
	build/check_interp build/oracle 200
	build/check_decode
	CHECK_EVICT=1 build/check_jit
	build/check_jit 20000
	BATCH=1 build/check_jit 20000
	CODE1_MB=1 BATCH=1 build/check_jit 20000 7 2>build/evict.log || { cat build/evict.log; exit 1; }
	grep -q '^jit: evicted area 7:' build/evict.log && ! grep -q 'cache full' build/evict.log
	sh tests/check_setup.sh
	sh tests/check_fw.sh
	sh tests/check_app.sh
	sh tests/check_linux.sh
	sh tests/check_vars.sh
	sh tests/check_windows_old.sh
	HPET=1 build/superfast -p 4 build/gs.x86
	build/superfast build/sys.x86
	build/superfast -i build/sys.x86
clean:
	rm -rf build
GCC = $(CC) -target x86_64-apple-macos13 -march=x86-64 -static -nostdlib -ffreestanding -fno-stack-protector -mno-red-zone -Wl,-e,_start -Wl,-pagezero_size,0 -Wl,-image_base,0x100000
build/gpu.o build/q35.o build/control.o: src/gpu.h
build/render.o build/q35.o: src/render.h drv/sfgpu.h src/sm4.h
build/sm4.o: src/sm4.h src/tess.h
build/window.o: src/cliphash.h src/screen_diff.h
build/window.o build/metal.o build/render.o: build/%.o: src/%.m src/cpu.h src/pc.h src/q35.h src/gpu.h src/guest.h src/clipbmp.h src/drop.h src/keys.h src/hda.h src/usb.h | build
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@
build/window.o: src/usb.h src/usbmenu.h
# Darwin ld needs explicit permission for each absent weak import.
SNAP_OPT = $(foreach d,pc q35 hda net guest gpu,-Wl,-U,_$(d)_save -Wl,-U,_$(d)_load) -Wl,-U,_q35_shot
build/suspend.o build/pc.o build/pc_test.o: src/vp.h src/guest.h
build/suspend.o: src/render.h src/net.h
build/suspend.o build/snap.o: src/snap.h src/suspend.h
build/superfast: src/main.c build/suspend.o build/control.o build/window.o $(OBJ)
	$(CC) $(CFLAGS) $(SNAP_OPT) $(OBJ) build/suspend.o build/control.o build/window.o src/main.c -lresolv -lcompression -framework AudioToolbox -framework CoreAudio -framework Hypervisor $(USB) $(METAL) -framework Cocoa -framework UniformTypeIdentifiers -framework IOSurface -o $@ && codesign -s - --entitlements $(ENT) -f $@ 2>/dev/null
build/kern.x86: guest/kern.c guest/guest.h
	$(GCC) -O2 -w -mno-sse guest/kern.c -o $@
build/sys.x86: guest/sys.c guest/guest.h
	$(GCC) -O2 -w guest/sys.c -o $@
build/sha.x86: guest/sha.c guest/guest.h | build
	$(GCC) -O2 -w -msha -msse4.1 guest/sha.c -o $@
build/sha_bench.x86: guest/sha.c guest/guest.h | build
	$(GCC) -O2 -w -msha -msse4.1 -DBENCH guest/sha.c -o $@
build/modes.x86: guest/modes.c guest/guest.h
	$(GCC) -O2 -w -mno-sse $(K) guest/modes.c -o $@
build/rom.bin: guest/rom.S tools/flat.py
	$(CC) -target x86_64-elf -c guest/rom.S -o build/rom.o && python3 tools/flat.py -r build/rom.o $@
build/fillrom.bin: guest/fillrom.S tools/flat.py
	$(CC) -target x86_64-elf -c guest/fillrom.S -o build/fillrom.o && python3 tools/flat.py -r build/fillrom.o $@
build/%.flat: build/%.x86 tools/flat.py
	python3 tools/flat.py $< $@
build/bench.x86: bench/bench.c guest/guest.h
	$(GCC) -O2 -w -DBARE bench/bench.c -o $@
build/copy.x86: bench/copy.c guest/guest.h
	$(GCC) -O2 -w bench/copy.c -o $@
build/bench.arm: bench/bench.c
	$(CC) -O2 -ffp-contract=off -w bench/bench.c -o $@
build/bench.ros: bench/bench.c
	$(CC) -O2 -w -target x86_64-apple-macos13 -march=x86-64 bench/bench.c -o $@
bench: build/superfast build/bench.arm build/bench.ros build/bench.flat build/rom.bin
	python3 bench/run.py
build/smp.x86: guest/smp.c guest/guest.h
	$(GCC) -O2 -w -mno-sse guest/smp.c -o $@
build/gs.x86: guest/gs.c guest/guest.h
	$(GCC) -O2 -w -mno-sse guest/gs.c -o $@
build/gs_long.x86: guest/gs.c guest/guest.h
	$(GCC) -O2 -w -mno-sse -DGS_LONG guest/gs.c -o $@
build/busy.x86: guest/busy.c guest/guest.h
	$(GCC) -O2 -w -mno-sse guest/busy.c -o $@

build/tri.x86: guest/tri.c guest/tri.h guest/guest.h | build
	$(GCC) -O2 -Wall -Wno-unused-function guest/tri.c -o $@
build/check_gpu_device: tests/check_gpu.c tests/gpu_test.h guest/tri.h src/gpu.c src/gpu.h src/pc.h src/cpu.h src/snap.c src/snap.h | build
	$(CC) $(CFLAGS) -DGPU_TEST -fsanitize=address,undefined -fno-sanitize-recover=all tests/check_gpu.c src/gpu.c src/snap.c -o $@
build/check_gpu_pci: tests/check_gpu_pci.c guest/tri.h build/q35.o build/gpu.o build/vgpu.o build/snap.o build/aml.o build/acpi.o
	$(CC) $(CFLAGS) tests/check_gpu_pci.c build/q35.o build/gpu.o build/vgpu.o build/snap.o build/aml.o build/acpi.o -o $@
build/check_gpu: tests/check_gpu.m tests/gpu_test.h guest/tri.h build/gpu.o build/metal.o build/snap.o
	$(CC) $(CFLAGS) -fobjc-arc tests/check_gpu.m build/gpu.o build/metal.o build/snap.o $(METAL) -o $@
.PHONY: test-gpu
test-gpu: build/check_gpu_device build/check_gpu_pci build/check_gpu build/tri.x86
	build/check_gpu_device
	build/check_gpu_pci off
	build/check_gpu_pci audio
	build/check_gpu_pci gpu
	build/check_gpu_pci
	MTL_DEBUG_LAYER=1 build/check_gpu || test $$? -eq 77

.PHONY: check_geo
build/render.o build/check_geo build/check_nine: src/nine.h src/sm3.h src/expand.h src/geo.h src/tess.h
build/check_geo: tests/check_geo.m src/render.m src/sm4.h src/snap.h build/sm4.o build/sm3.o build/snap.o
	$(CC) $(CFLAGS) -fobjc-arc tests/check_geo.m build/sm4.o build/sm3.o build/snap.o $(METAL) -o $@
check_geo: build/check_geo
	! grep -n "\[cmd commit\]" tests/check_geo.m tests/check_nine.m # send() also commits the work ahead; without it a draw reads a wild count and hangs the Mac
	build/check_geo || test $$? -eq 77
	SF_SWAP=now build/check_geo || test $$? -eq 77 # every pipeline swapped for its inlined version before the first draw

.PHONY: check_sm3
build/sm3.o: src/sm3.h
build/check_sm3: tests/check_sm3.m build/sm3.o
	$(CC) $(CFLAGS) -fobjc-arc $^ $(METAL) -o $@
check_sm3: build/check_sm3
	build/check_sm3 || test $$? -eq 77

.PHONY: check_nine
build/check_nine: tests/check_nine.m src/render.m src/sm4.h src/snap.h build/sm4.o build/sm3.o build/snap.o
	$(CC) $(CFLAGS) -fobjc-arc tests/check_nine.m build/sm4.o build/sm3.o build/snap.o $(METAL) -o $@
check_nine: build/check_nine
	build/check_nine || test $$? -eq 77

test: check_fences
.PHONY: check_fences
build/check_fences: tests/check_fences.m src/render.m drv/sfgpu.h src/nine.h src/expand.h src/snap.h build/sm4.o build/sm3.o build/snap.o
	$(CC) $(CFLAGS) -fobjc-arc tests/check_fences.m build/sm4.o build/sm3.o build/snap.o $(METAL) -o $@
check_fences: build/check_fences
	build/check_fences

test: check_fmt
.PHONY: check_fmt
build/check_fmt: tests/check_fmt.m src/render.m drv/sfgpu.h src/nine.h src/expand.h src/snap.h build/sm4.o build/sm3.o build/snap.o
	$(CC) $(CFLAGS) -fobjc-arc tests/check_fmt.m build/sm4.o build/sm3.o build/snap.o $(METAL) -o $@
check_fmt: build/check_fmt
	build/check_fmt || test $$? -eq 77

.PHONY: app
.PHONY: app dmg
app: build/superfast build/edk2-x86_64-code-cumpute.fd
	sh app/build.sh
dmg: build/superfast build/edk2-x86_64-code-cumpute.fd
	sh app/build.sh --dmg

build/resume.x86: guest/resume.c guest/guest.h | build
	$(GCC) -O2 -w guest/resume.c -o $@

test: check_mirror
.PHONY: check_mirror
build/check_mirror: tests/check_mirror.c build/mmu.o src/mmu.h src/space.h src/cpu.h
	$(CC) $(CFLAGS) tests/check_mirror.c build/mmu.o -o $@
check_mirror: build/check_mirror
	build/check_mirror
test: check_paging32
.PHONY: check_paging32
build/check_paging32: tests/check_paging32.c build/mmu.o src/mmu.h src/cpu.h
	$(CC) $(CFLAGS) tests/check_paging32.c build/mmu.o -o $@
check_paging32: build/check_paging32
	build/check_paging32
