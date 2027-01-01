# Development

Developer notes for Essplode and `superfast`, the emulator inside it. For high-level design and CLI usage see [EMULATOR.md](EMULATOR.md); for subsystem internals, threads and locks see [ARCHITECTURE.md](ARCHITECTURE.md); for the host test suite see [TESTING.md](TESTING.md); for guest checklists see [tools/check/README.md](../tools/check/README.md); for benchmarks see [BENCH.md](BENCH.md).

Topic-specific docs: [3d.md](3d.md), [AVX.md](AVX.md), [COMPAT.md](COMPAT.md), [CONTROL.md](CONTROL.md), [DESIGN-NOTES.md](DESIGN-NOTES.md), [LINUX.md](LINUX.md), [SUSPEND.md](SUSPEND.md), [USB.md](USB.md), [win7-3d.md](win7-3d.md), [vista-3d.md](vista-3d.md), [XP.md](XP.md).

## Building

### Emulator and firmware

```sh
make build/superfast    # emulator binary (signed ad hoc with src/hv.entitlements)
make                    # build/superfast, check_jit, check_interp, oracle
make ovmf               # build Essplode's OVMF (tools/fw/build-ovmf.sh) -> build/ovmf-x86_64-code.fd
```

- `make` with no target builds only `all`; name the exact binary you are about to test or time. A copied source file can keep the same-second mtime, so `touch` it before `make`.
- `make ovmf` builds edk2-stable202505 with `tools/fw/ovmf.patch` (restores the VbeShim Int 10h handler and page-0 reservation needed to boot Windows 7 and Vista). Without it, the Makefile falls back to `FIRMWARE/edk2-x86_64-code.fd` (default `/opt/homebrew/share/qemu/edk2-x86_64-code.fd`) and patches the boot logo into `build/edk2-x86_64-code-cumpute.fd`.
- For experimental Windows XP x64 support, build SeaBIOS with `tools/seabios/build.sh` into `build/seabios` before `make app`.

### Essplode app

```sh
make app                # build/Essplode.app (SwiftUI + AppKit via swiftc, app/build.sh)
make dmg                # build/Essplode.dmg (requires build/driver.iso)
SIGN_ID=... make app    # sign with a Developer ID and hardened runtime
```

`app/build.sh` compiles the Swift sources directly with `swiftc` (no Xcode project or Swift packages), bundles `build/superfast` and `build/edk2-x86_64-code-cumpute.fd`, and includes `build/driver.iso`, `build/seabios`, and `build/sparkle` (`tools/sparkle.sh`) when present. `make app` fails rather than falling back to an unbranded firmware image.

### 3D driver and guest tools

The Windows driver and tools cross-compile on macOS with Homebrew LLVM (`llvm@22`, `lld@22`) and a Windows WDK/SDK tree under `wdk/`:

- **Windows 10/11 kernel & user-mode drivers**: `D=sfkm sh drv/build.sh` and `sh drv/buildum.sh` (outputs to `drv/out/`).
- **Windows 7 / Vista drivers**: `sh drv/build7.sh`, `W7=1 sh drv/buildum.sh`, then `sh drv/cd7.sh`; for Vista, `VISTA=1` before each of the three (instead of `W7=1`) (generates SHA-1 signed packages and catalogs via `drv/mkcat7.py` without needing Windows).
- **Windows XP 2D driver**: `sh drv/xp/build.sh`.
- **Windows guest tools (`sftools.exe`)**: `sh tools/guest/build.sh`.
- **Hide Test Mode Text (`sfmark.exe`)**: `sh tools/mark/build.sh`. Without it the disc has no such option. `MARK_LOG=1` builds one that logs what Windows draws.
- **OpenGL for Windows guests**: `sh drv/gl/build.sh mesa-26.3.3.tar.xz` on Linux with podman or docker, then `sfgl.dll`, `sfgl32.dll` and `Mesa-License.txt` in `drv/out/gl/` ([drv/gl/README.md](../drv/gl/README.md)). Without them the disc has no OpenGL.
- **Guest Tools ISO (`build/driver.iso`)**: `sh drv/cd.sh` (bundles the Windows drivers, `sftools.exe`, `tools/linux/`, and `tools/haiku/`). Never commit `drv/key/`.
- **Windows 10/11 catalog (`sfkm.cat`)**: needs `makecat.exe` (x64 Windows SDK) inside a Windows guest. Put `makecat`, `sfkm.inf`, `sfkm.sys`, `sfum.dll`, `sfum32.dll`, and a CDF naming those four into a `SHARE` folder, fetch them from `http://10.0.2.2/`, run `makecat -v`, upload the resulting `sfkm.cat` back, place the files in `drv/out/cat/`, and run `drv/cd.sh`.

### Third-party code

The project is under the GNU General Public License, version 3 ([LICENSE](../LICENSE)). Each source file says so in its first lines
(`SPDX-License-Identifier: GPL-3.0-only`), and a new one should too. Do not copy code from other
emulators, such as QEMU, whatever their license: parts of them are under version 2 only, which does not fit version 3, and
the project's own code should stay its own. Reading them for ideas is fine. Anything by others that does go in needs a
license that fits version 3, its notice kept, and a row in [THIRD-PARTY.md](../THIRD-PARTY.md).

## Which tests to run

Run host tests (`make test`) before booting any guest VM. See [TESTING.md](TESTING.md) for every Makefile test target and [tools/check/README.md](../tools/check/README.md) for the guest checklists (`all.sh`, `check.sh`, `extra.sh`, `desk.sh`). Test VMs always run muted (`HDA_MUTE=1`) on disposable disk copies.

- **JIT, decoder, interpreter, MMU**:
  1. `make test` (must stay at 0 mismatches; includes `check_interp`, `x87`, `check_jit`, `BATCH=1 check_jit`, `CODE1_MB=1` eviction, `check_paging32`, `check_avx`, `check_xsave`, `sys.x86`).
  2. `build/check_jit 20000`, `build/check_jit 20000 7`, and `M32=1 build/check_jit 20000`.
  3. 4-core SMP test (`make test` does not run it): `make build/smp.x86 && build/superfast -p 4 build/smp.x86` (also with `CODE1_MB=4`).
  4. For AVX changes: `sh tools/check/avx.sh build/superfast` and `sh tools/check/avxapps.sh "win11 win10 ubuntu fedora" build/superfast`.
  5. Guest regression pass: `sh tools/check/all.sh build/superfast`.
- **Devices, networking, WebDAV, audio, USB, suspend**:
  1. `make test` (covers `check_dev`, `check_aml`, `check_hda`, `check_hda_pace`, `check_audio`, `check_tone`, `check_net`, `check_net_fuzz`, `check_dav`, `check_dav_fuzz`, `check_guest`, `fuzz_guest`, `check_drop`, `check_xhci`, `check_uhci`, `check_vgpu`, `check_usbhost`, `check_snap`, `check_snap_asan`, `fuzz_snap`, `check_resume.py`).
  2. `make check_tsan` for thread-safety checks on `net`, `hda`, `guest`, and `drop`.
  3. Anything touching ACPI tables (`src/acpi.c`, `src/aml.c`) needs a full guest boot test.
  4. Changes to `src/dav.c`, `src/net.c`, `src/window.m`, `src/suspend.c`, or guest tools: run `sh tools/check/all.sh --more build/superfast` (runs `extra.sh`: image/file clipboard, drag-out, shared folder, sound, suspend/resume). For suspend with a second disk, run `sh tools/check/suspend-disk.sh build/superfast`.
  5. Changes to Haiku `sfshare`: `tests/sfshare/check.sh` (Linux only, not in `make test`).
- **3D driver and Metal renderer (`src/render.m`, `src/sm4.c`, `src/sm3.c`, `src/expand.h`, `src/geo.h`, `drv/`)**:
  1. `make check_sm3 check_geo check_nine check_fences check_fmt` (all run in `make test`; `check_geo` also tests `SF_SWAP=now`).
  2. Rebuild `build/driver.iso` (`drv/cd.sh`) whenever `drv/` or `tools/guest/` changes, and test host + guest changes together.
  3. Guest 3D checks: `sh tools/check/all.sh --gfx build/superfast` (Solitaire and Lil Gator) and `tests/win/cbhandles.c` in Windows for D3D11 object-handle release.
- **Essplode app (`app/`)**:
  1. `make app && sh tests/check_app.sh` (included in `make test`; compares `--print-command` against `windows.sh` and tests settings, disks, and locks headlessly).
  2. After changes to `app/HaikuDisk.swift`, install Haiku from an ISO into a newly created machine and boot it without the ISO (`all.sh` only boots an already-installed image).
- **Benchmarks**: `sh tools/perf/bench.sh` (Mac-side medians, appends `perf/history.csv`), `sh tools/bench/run.sh`, `sh tools/perf/web.sh`, and `python3 tools/perf/vs.py` (see [BENCH.md](BENCH.md)). Always compare two builds in alternating runs; sequential runs on a busy Mac can vary by more than 5%.

## Diagnostics switches

### CPU, JIT and profiling

- `-s`: print exit, translation, longest hash-chain, and `mincore` RAM/table residency statistics on exit.
- `JIT_HIST=1`: print the top interpreted instructions every 20 s (`src/jit.c`).
- `X87STAT=1`: print x87 run statistics (`src/jit.c`).
- `PROF=<delay s>`: 1 ms sampling profiler starting after `<delay>` seconds (a delay, not a duration; `src/hv.c`). Summarize `PROFPC` lines with `python3 tools/perf/prof.py LOG [MODULES]`.
- `TRACE=1|2`: dump translated blocks (`tools/dis.sh` disassembles them). `TRACEPROC=name` and `TRACEPAGE=hex` filter dumps to a process or page (`src/main.c`, `src/jit.c`).
- `EXC_LOG=1|2|3`: log guest exceptions (1: all but `#PF`, 2: all, 3: 32-bit; `src/interp.c`).
- `MMUDBG=N`: MMU mirror debug logging (`src/mmu.c`).
- `PORTS=1`: count I/O port accesses (`src/interp.c`).
- `RTCLOG=1`: count CMOS/RTC register accesses (`src/pc.c`).
- `NO_BATCH=1`, `NO_REVIVE=1`, `NO32=1`, `CODE1_MB=N`, `RELOC=...`: disable batch translation, disable JIT revival, interpret 32-bit code, cap code-area size in MiB, or control relocatable blocks (`src/jit.c`).
- `BIGPAGES=1`: use 2 MiB pages throughout on bare metal (`src/main.c`).
- `HV_MMAP=1`, `GRANULE16=1`: fall back to `mmap` instead of `hv_vm_allocate`, or 16 KiB IPA granule (`src/hv.c`).
- `SF_AVX=0|1|2`, `SF_SHA=0`, `SF_NOAFP=1`: choose AVX/XSAVE (`0`: none; `1`: XSAVE in CPUID; `2`, the default: AVX/AVX2/FMA/F16C in CPUID, for 64-bit code), disable SHA-NI, or force no `FEAT_AFP` (`src/interp.c`).

### Devices, suspend and window

- `SF_LOG=1`: general emulator logging, including per-phase suspend/restore timings in ms (`src/suspend.c`).
- `PC_LOG=N`, `Q35_LOG=1|2`, `FW_LOG=1`, `DISKLOG=1`, `XHCI_LOG=1`, `VGPU_LOG=N`: per-device trace logs (`Q35_LOG=2` logs every AHCI/ATAPI command).
- `HVLOG=1`, `HYPERV=0`, `HPET=1`: trace or disable Hyper-V enlightenments; enable the HPET at `0xfed00000` (`src/pc.c`).
- `SLEEPLOG=1`, `RTWAKE=0`, `SF_CRASHDUMP=path`: log vCPU sleeps, disable real-time wakeups, or write crash dumps (`src/pc.c`).
- `VGPU_STAT=1`, `SF_FRAMESTAT=1`, `SF_DRAWSTAT=1`: frame and draw timing stats (`src/vgpu.c`, `src/window.m`).

### Sound

- `HDA_STAT=1`, `HDA_LOG=1`: print pacing correction, timer fallback, and short-period acknowledgement counters, or verbose HDA logs (`src/hda.c`).
- `HDA_TAP=file`: record exact audio samples sent to CoreAudio (`src/audio.c`).
- `HDA_DUMP=file`: divert audio blocks to a file instead of CoreAudio (`src/audio.c`).
- `HDA_MUTE=1`: mute host playback (used by tests).
- `AQ=1`: use AudioQueue (six 5 ms buffers) instead of the default output AudioUnit (`src/audio.c`).
- `MIC_FILE=file`: feed a PCM file into the virtual microphone input (`src/audio.c`).
- **Always on (stderr)**: 5 ms sound dropouts and HDA stalls (`hda_log_stall` in `src/hda.c`), late CoreAudio callbacks ("the Mac asked for more") and 2–200 ms silence holes sent by Windows (`src/audio.c`), and GPU submissions over 250 ms (`src/render.m`). `echo 'sound out.wav' > ctl` saves the last 60 s of audio (`audio_save()`). `python3 tools/perf/logsum.py LOG` summarizes a session log.

### 3D renderer

- `GPU_LOG=1|2|3`: renderer trace logging (level 3 logs every resource create/destroy).
- `GPU_STATS=1`: print fence-wait reasons (`private_draw` in `src/render.m`) and renderer statistics.
- `GPU_COLD=1`, `GPU_NO_PREFLIGHT=1`: bypass shader/pipeline caches or background pre-compilation (`src/render.m`).
- `GPU_LATE=1`, `GPU_LEAD=N`: adjust submission pacing (`src/render.m`).
- `SF_SHADERSTAT=1`: count shader compiles and longest submission stalls (`src/render.m`).
- `SF_NO_DYNLIB=1`, `SF_SWAP=0|now`: disable the shared Metal helper library, or disable/force background inlined pixel-shader swaps (`src/render.m`).
- `TESS_SPLIT=N`, `TESS_COMPUTE`, `TESS_INLINE`, `TESS_WALK`, `TESS_FULL`: tessellation debugging and tuning (`src/expand.h`, `src/sm4.c`).

For runtime feature switches (`VGPU`, `XHCI`, `SF_TABLET`, `UHCI`, `USB_CAPTURE`, `SF_IPV6`, `SF_BATTERY`, `SF_DISKLIGHT`, `SF_RETINA`, `SF_INTEGER_SCALE`, `SF_FULLSCREEN`, `SF_KEYS`, `SF_RELEASE`, `SF_CPU_LIMIT`, `SF_CLIPBOARD`, `SF_DROP`, `SHARE`, `FWD`, `DISK2`/`DISK3`, `CD2`–`CD4`, `HZ`, `NIC`), run `build/superfast -h` or see [CONTROL.md](CONTROL.md).

## Current state and known open problems

### Technical state

- **Shared code cache**: 4 GiB (`SH_SIZE` in `src/mmu.h`), 8 × 128 MiB code areas (`NAREAS`), 6M blocks (`MAXBLOCKS`), 20M links (`MAXLINKS`), 128M maps (`MAXMAPS` in `src/link.h`), and a 128K-entry per-core jump cache (`E_JC`). Batch translation (`translate_batch`) publishes up to 8 reachable blocks on a cold CPL 3 page; JIT revival (`src/revive.h`) revives unchanged code (~4% fewer translations on a Windows 11 boot). Fast-path device register reads (local APIC, HPET, PCI config, NIC/AHCI reads) avoid stopping vCPUs or taking `pc_lock`, cutting vCPU-stopping accesses on a 4-minute Windows 11 boot from ~3.5M to ~1.1M.
- **ISA extensions**: AES-NI and PCLMULQDQ (legacy SSE forms in `packed_ext`, 6–8× faster in `openssl speed`), SHA-NI (default on, `sha256_fuse` in `src/jit.c`), and AVX/AVX2/FMA/F16C (on by default with `FEAT_AFP`, `SF_AVX=0|1|2`, `src/avx.h`, `src/avxjit.h`; see [AVX.md](AVX.md)).
- **3D driver**: version 2.0.0.9 (`drv/sfkm.inf`; 2.0.0.10 for Windows 7, `drv/sfkm7.inf`), WDDM D3D11.1 and D3D9 (64-bit and 32-bit). Dynamic buffers ≥ 64 KiB use `MEM_WRITE_WATCH` (`drv/sfum.c`) so `Unmap` only scans modified pages. On Windows 10 and 11, a buffer that a program fills most of again and again gets memory that the Mac reads itself instead (`SFC_READ`, `direct_map()` in `drv/sfum.c`), from 2.0.0.13 on. `drv/sfum.c` calls `pfnPerformAmortizedProcessingCb` so D3D11 releases destroyed objects before hitting `OBJ_MAX`. BAR 0 is 128 MiB (`Q35_FB`, 64 MiB on XP and older snapshots), supporting up to 3840×2160 with Retina EDID scaling (`R_SCALE`). Full-screen RGBA/10-bit to BGRA `SFC_COPY` and `SFC_RESOLVE` are converted by `recolour()` (`src/render.m`). Shaders link a shared Metal helper library on first use and compile inlined pixel-shader replacements in the background (`swap_later`/`swap_pipelines`).
- **Guests**: Windows 11, 10, 7 SP1, Vista SP1/2, Windows XP x64 (experimental, SeaBIOS), Ubuntu, Fedora, and Haiku R1/beta6 (with virtio-gpu `VGPU=1`, `sfshare` native userlandfs, audio, clipboard, and drag-and-drop). See [COMPAT.md](COMPAT.md).

### Known open problems

- **MMU / JIT / CPU edge cases**:
  - `vm_invlpg_c()` (`src/vmfault.c`) and `kernel_moved()` (`src/jit.c`) only forget a 4 KiB page on an upper-half `INVLPG`; remapping a 2 MiB kernel code page by another address within it could leave stale translations (the lower half handles this via `Recs.big`).
  - `src/interp.c`: a locked instruction that faults reports a read fault first, then a write fault on retry (translated code reports a write directly).
  - `src/jit.c`: SSE memory operands requiring alignment do not raise `#GP`, `CR4.OSFXSR` is not checked, and packed SSE arithmetic in `sse` does not check `CR0.TS` (`#NM`); checking every access would cost speed.
  - `src/q35.c` `ahci_load()`: resuming a port that was started (`PxCMD.CR`) but had run no commands sets `next` to 1, so slot 1 may run before slot 0 once.
  - Occasional unexplained 32-bit WOW64 crashes (e.g. `OneDrive.exe` in `RtlInitUnicodeStringEx`).
- **3D / Metal**:
  - 16-bit float swap chains are still refused by `recolours()` (`src/render.m`).
  - `check_geo` with `MTL_SHADER_VALIDATION=1` fails with the shared Metal library (with or without `SF_SWAP=0`, cause unknown).
  - `build/check_gpu_pci` in `make test-gpu` fails to link (see [TESTING.md](TESTING.md)).
  - Windows 7 can leave newly grown screen area black after a resize until something draws there.
- **Devices, tools and guests**:
  - USB passthrough (`XHCI=1`, [USB.md](USB.md)) is experimental; mass-storage devices and iPhones require `USB_CAPTURE=1` and the `com.apple.vm.device-access` entitlement, which ad-hoc builds lack.
  - Unsigned `sftools.exe` can trigger Windows Defender false positives (`Trojan:Win32/Sabsik.EN.A!ml`); it has version metadata (`tools/guest/sftools.rc`) but no code-signing certificate.
  - With Windows fast user switching, both sessions' `sftools.exe` compete for COM2; `drv/cd/remove.cmd` misses per-user installations.
  - Haiku: `MicThread` (`tools/haiku/sfagent.cpp`) starts the sound input node continuously so `BMediaRecorder` works, keeping the Mac microphone active; Haiku's agent may assume file copy is still active after a resume.
  - Linux: KDE Plasma resize (`kscreen-doctor`) and `wl-copy` clipboard are implemented but untested on a real KDE desktop; GNOME Wayland still drops a few keys at very high rates (~25 keys/s) even with IBus masked; CD tray lock state is not saved in snapshots.
  - `HPET=1` is tested in `make test` only (no full Windows boot checklist run yet).
  - Windows 10 desktop resize is untested (its lock screen did not resize); Windows 11's clock was seen an hour behind without `-n`.
  - Audio: occasional 7–10 ms silence gaps sent by Windows itself remain under investigation. AHCI reads/writes, TRIM, and legacy IDE flushes (`src/ide.h`) still run synchronously under `pc_lock`.

## Measurements and design decisions

- **Memory footprint and host accounting**: `Block` (48 B), `Link` (32 B), and `Map` (4 B) in `src/link.h` are packed and store shared-cache word/page offsets (`BCODE`, `LSLOT`, `BPA1`) instead of host pointers; `may_fault()` (`src/jit.c`) omits fault maps for instructions that cannot fault. `shared_mem()` (`src/hv.c`) uses `hv_vm_allocate` because `mmap` memory mapped into a VM is counted twice in `phys_footprint` (`vmmap -summary` / Activity Monitor), while `footprint` omits guest-only touched `mmap` pages. Reclaiming zeroed guest pages via `madvise` frees nothing immediately, and `mmap(MAP_FIXED)` leaves stale VM mappings; only `hv_vm_unmap`, replacing a whole allocation, and `hv_vm_map` works (would require 2 MiB RAM chunks and device DMA coordination).
- **Hash chains**: `block_hash()` (`src/link.h`) indexes `reloc` blocks by physical address and all others by virtual address too (64-bit user lookups try both), preventing ASLR from piling per-process copies onto one chain.
- **Lazy write-protection release**: a full code-cache flush takes ~1 ms because stage-2 write protection on code pages is released lazily on the next write instead of eagerly (~600 ms for ~30,000 pages). `hv_vm_protect` is O(protected ranges): ~4 µs at 1K ranges, ~70 µs at 50K. Skipping cores out of the VM in `evict()` is safe: x86 allows finishing an already-entered block while another core writes code, and new blocks are only published while the page is protected.
- **Async AHCI flush**: `flush_start()` and `disk_poll()` (`src/q35.c`) run `F_FULLFSYNC` (average 5.2 ms, up to 78 ms) on a per-port thread outside `pc_lock`, keeping command order and letting core 0 post completions.
- **Sound pacing and codec quirks**: HDA produces 5 ms blocks 8 ahead (40 ms lead), paced from the Mac's clock with ±0.5% correction and a 50 ms timer fallback when CoreAudio stops pulling. `small_step()` (`src/hda.c`) aligns steps to half-buffer boundaries when interrupts are under 480 frames apart (e.g. 128-frame WASAPI low-latency buffers), preventing 57%-speed playback. `OUTPAY`/`INPAY` must report link capacity or Windows HDA offers no formats; the CORB read-pointer reset is held until cleared (Intel HDA 1.0a, needed by Haiku).
- **Virtio-GPU and Haiku**: `src/vgpu.c` ignores `VRING_AVAIL_F_NO_INTERRUPT` in MSI-X mode because Haiku's driver sets it while its handler runs and waits for one interrupt per command (honoring it froze the display in ~1 of 4 runs). Haiku's shared folder uses native `userlandfs` (`sfshare`), not FUSE (which hangs or crashes with Tracker open).
- **Speed baselines**:
  - `make bench` geometric mean is ~158–170 ms vs Rosetta 2 ~156–165 ms and native ~111–121 ms (~1.4× native; codegen tweaks move it ~0.5%).
  - Fresh Windows 11 (`w11s`): desktop in 41–44 s (4 cores) / 34–37 s (6 cores); Edge cold 1.4–2.0 s, warm 0.8–1.1 s; 1080p60 VP9 drops ~28–33 of 1500 frames on fresh Edge (fewer in Firefox).
  - Fixed Windows 11 work (`tools/perf/work.sh`, 6 cores): runtime overhead is ~31% of in-VM time, in pieces of at most 5.5%.
  - `bench3d`: ~7M draws/s, limited by the host renderer thread.
  - Parallel LZ4 suspend RAM load (`ram_threads()` in `src/suspend.c`, up to 8 threads): 2 GiB low RAM at 75% nonzero loaded in 72 ms warm vs 280 ms single-threaded.

## 32-bit programs and 3D

Measured on Unigine Heaven 4.0 (32-bit Direct3D 11). Always compare alternating whole runs on a quiet Mac; background Windows work or host load easily masks real gains.

- **Driver alignment**: driver 2.0.0.8+ aligns mapped memory to 16 bytes (`get()` in `drv/sfum.c`).
- **In-VM x87 and vertex-stage domain shaders**: moving x87 into the VM (`src/vmx87.c`; m80, environment, and transcendentals still exit) and running domain shaders in the vertex stage (`enqueue_tess` in `src/expand.h`) lifted Heaven from **4.1 to 11.1 fps**.
- **Incremental tessellation scratch retirement**: retiring only the oldest scratch piece instead of waiting for the GPU to go idle (`retire` in `src/expand.h`) lifted it from **11.2 to 12.9 fps** (GPU busy ~53% to ~72%). Under `GPU_STATS=1`, no draw fence is passed early here because `private_draw()` (`src/render.m`) rejects submissions with copies, queries, new resources, or any context that ever had CPU-readable memory.
- **Faster x87 arithmetic**: profiling showed Heaven's main thread spins without `PAUSE` while workers run, and ~70% of non-spin guest work was x87. Optimizing `src/fpu.h` lifted Heaven from **12.9 to 15.3 fps**.
- **Tessellation ahead of drawing and parallel prefix sum**: scheduling tessellation work ahead of drawing (`runs_ahead` in `src/expand.h`) lifted Heaven from **16.2 to 19.7 fps**. Parallelizing `prefix_` (`src/geo.h`, `prefix_threads` in `src/expand.h`, replacing a single GPU thread summing patch counts while the serial encoder waited) lifted it to **26.7 fps**.
- **x87 runs as ARM64 doubles (`src/x87run.h`)**: Heaven runs with 53-bit precision (control word `0x27f`). Translating runs of x87 loads, arithmetic, exchanges, stores, comparisons, `FCOMI`, and `FNSTSW AX` into ARM64 double ops lifted Heaven from **25.3–26.4 to 36.4–37.6 fps** in alternating whole runs.
  - Reading `FPSR` costs ~15 ns, so `src/x87run.h` requires `PE` to already be set and checks exponents instead.
  - Do not load the control and status words with one combined load after storing the status word: it triggers a store-to-load forwarding stall.
  - Extending runs across integer `MOV` and `LEA` (holding results in spare registers) measured **38.2–38.9 vs 38.1–38.5 fps** — no measurable gain, so it was dropped.
  - `TESS_SPLIT=1024` (capping patches per command buffer) was clearly slower; `8192` was not.
- **Next graphics candidate**: running independent compute dispatches side by side in a concurrent Metal encoder.

## Tried and dropped

- **Generational code-cache eviction**: worse on YouTube (sound ran late, jump misses tripled).
- **Persistent disk translation cache**: saved ~1%; lock and page-protection overhead cost more.
- **Async AHCI with NCQ (8 workers)**: slower boot and steps; hopping to core 0 for every completion cost more than parallel reads saved. Workers must not write guest RAM directly because `on_write` ignores non-vCPU threads.
- **GPU protocol v2**: slower `bench3d` (3.51M vs 3.66M draws/s); the guest D3D11 runtime + UMD under emulation was the bottleneck, not command transport, and it broke older drivers.
- **GPU overlap / 3 swap-chain buffers**: no gain on `bench3d`; the host renderer thread was ~98% busy (~37% Objective-C retain/release, ~30% Metal driver).
- **Tightening D3D11 `check_ms` multisample reporting**: dropping 8x for RGBA32 and counting `MULTISAMPLE_LOAD`-only formats caused Windows code 43 (`CM_PROB_FAILED_POST_START`) because formats in a family must agree.
- **Launch round 2**: in-VM `MOV CR4` (PGE toggle), `INVLPG`, `CPUID`/`RDMSR`, and WOW64 far-jump paths gave no gain (and the first `vm_cr4_c` froze display and COM1).
- **Boot-idle AHCI/COMRESET and Hyper-V frequency MSR tweaks**: no measurable boot change; Windows waits on its own 15.6 ms clock vectors.
- **Hyper-V APIC MSRs, cluster IPIs, and VP assist page**: booted, but no gain (MMIO exits simply became MSR exits).
- **Enabling PCID**: Windows leaves PCIDs off without Meltdown shadowing (`INVPCID` stays implemented).
- **4× larger jump cache (512K entries)**: cut in-VM jump misses by 27% but changed neither Edge launch nor game load time.
- **Speculative block prefetch (`src/store.h`, `PULL`)**: `#if 0`'d out in `src/jit.c`; made no measurable improvement.
- **Link after `sh_unlock`, software ITLB in `vm_miss`, skipping cross-block liveness**: either regressed CPU benchmarks (~1–3%) or gave negligible gain.
- **Skipping `evict()`/cross-core messages in shared cache**: no fewer blocks, caused 720 ms flushes.
- **Guest ACPI S4 hibernate as Essplode's Suspend**: Windows 11 refused to resume its own image (`0xC0000225`) and malformed `_S4_` AML caused Automatic Repair; replaced by emulator-level snapshots ([SUSPEND.md](SUSPEND.md)).
- **Elevated `sftools.exe` scheduled task (`-RunLevel Highest`)**: broke UAC split-token `Z:` visibility and Explorer COM automation; kept in `HKLM\...\Run` (clock sync runs only when the user has `SeSystemtimePrivilege`).
- **Haiku FUSE via `userlandfs`**: hung or crashed with Tracker open; replaced by native `sfshare`.

## Ideas for later

- **3D and video**: concurrent Metal compute encoder for independent dispatches; OpenGL ICD in the Windows driver feeding the existing Metal command stream (no Mesa drop-in); D3D11 video decode / DXVA (H.264, VP9, AV1) backed by VideoToolbox.
- **Emulator speed**: keeping the jump cache across flushes, reducing per-entry `vm_enter` overhead, and cutting CR3 switch record rechecks (~250 kernel + ~1000 slot records).
- **Devices and guest features**: extra AHCI disk hot-plug (empty hot-plug-capable port with `CAP.NP`/`PI`/`PxCMD.HPCP`, safe guest removal and flush before detach); native TPM 2.0 and Secure Boot (Windows 11 currently installs with LabConfig bypasses); bridged networking; reclaiming zeroed guest RAM pages via 2 MiB `hv_vm_allocate` chunks.
- **App and docs**: snapshot timeline, live CPU/memory/disk meter in the sidebar, disk image compactor, machine cloning, per-machine USB device memory, Linux guest guide for additional distros, and benchmarks against Windows 11 ARM in Parallels.
