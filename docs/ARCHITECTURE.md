# Architecture

One page per subsystem, written from the source. The files named at the top of each
section are the ones to read; function names are in backticks. **Data flow** is how guest
work gets from one side to the other, **threads** lists every thread that touches the
subsystem, and **locks** says what protects shared state and in what order. Snapshot
semantics are covered once under Suspend; each section notes what it saves.

The process is `build/superfast`. `src/main.c` parses the options, maps RAM and the
Hypervisor VM through `hv_init()`, loads Linux or a bare Mach-O image (or lets
`q35_init()` map firmware, variables and disks), starts `pc_init()` and `q35_init()`,
and then runs `pc_run()` on core 0's thread plus `core_thread()` on one thread per
additional core. `suspend_init()` attempts `-r FILE` after all cores are ready. Without
`-w` the current thread is machine core 0; with `-w` a `machine_thread` runs the machine
and the main thread runs the AppKit window (`window_run`). A `control` or `reader` thread
reads stdin for control commands or kernel serial input. There is no single machine
lock: the vCPU threads run guest code in parallel, `pc_lock` protects the device state,
`sh_mu` protects translated code, and each thread-local CPU/engine belongs to one core.

## x86-64 JIT in the Hypervisor VM

Files: `src/jit.c` (translator and host execution loop), `src/hv.c` (Hypervisor.framework
setup and exits), `src/vm.S` (in-VM runtime, entry/exit and helpers), `src/vmfault.c`
(in-VM fault handler and miss/link helpers), `src/mmu.c`/`src/space.h` (mirror),
`src/link.h` (shared tables and code patching), `src/store.h` (currently disabled with
`#if 0` in `jit.c`), `src/arm.h`, `src/neon.h`.

**Main data flow.** Each core has a 32 MiB engine mapping at the same virtual address in
its VM (`EV + id << 32`), holding its `CPU` at offset 0, the runtime copy of `__vmrt`
(`vm.S` plus `vmfault.c`, copied into each of the four code areas `S_RT(k)`) and the
stage-1 tables. A 2 GiB shared cache (`SHV` in stage 1, `sh_mem` on the host) holds the
translated blocks, links, maps, hash chains, chunk lists and the table of code pages.
ARM guest registers stay pinned: x0-x15 are the GPRs, v0-v15 the XMMs, SP points at the
`CPU` struct, x26/x27 carry lazy PF/AF bits, x25 the context (ASID and privilege), x28
the jump cache, x29 the shadow return stack. NZCV carries SF/ZF/!CF/OF; inside a block
the carry polarity is tracked at translation time (`cinv`).

Guest RIP is looked up in the shared hash (`lookup_lockfree()`); a miss (after
`cpu_fetch()` walks the mirror) calls `translate()`, which decodes up to 96
instructions (`decode.c`), works out flag liveness backwards, and `emit_block()`
writes ARM64 directly (`arm.h`/`neon.h`) with a `Map` per instruction start so a fault
can recover the guest RIP and flags. User-mode cold pages use `translate_batch()`:
the entry block and up to eight reachable blocks in the same page are emitted and
published together. Blocks end in patched branches, return through the shadow stack,
or exit. A link is a `Link` in the shared cache; patching it writes a branch in the
shared code (`link_to()`, `link_fresh()`, in-VM `_vm_link`/`link.h`); a target more
than ±128 MiB away or in the non-global upper half stays unlinked or goes through a
per-bucket kernel link list. Indirect jumps go through a per-core 131072-entry jump
cache (`E_JC`, key `va ^ ctx`); a miss enters `vm_miss()` in the VM, which validates
the target, finds or translates a block, fills the cache and returns. Returns miss
`_vm_ret_miss` (pop one shadow entry, then jump).

Normal code leaves the VM only on a BRK exit (`EX_LINK`, `EX_MISS`, `EX_INTERP`,
`EX_IRQ`, `EX_FAULT`, `EX_SAVE`, `EX_STALE`, `EX_IO`, `EX_HALT_`). `jit_run()` loops
on `hv_enter()` and handles each exit: finishes a link or jump-cache fill, runs
`interpret()` for an instruction the JIT does not translate, calls `pc_run`'s device
I/O callback, or lets `recover()` reconstruct the guest state before interpreting a
faulting instruction. `vm.S` also implements the hot in-VM paths: SYSCALL/SYSRET,
IRETQ between the fast segments, PUSHF/POPF, FXSAVE/FXRSTOR, INVLPG, MOV CR3, RDMSR/
WRMSR for FS/GS/KGS bases, IN 4 (PM timer), REP MOVS/STOS/CMPS and PCMPISTRI helpers.
`vm_fault()` handles stage-1 translation and access-flag faults inside the VM: it walks
the guest tables with `x86_walk()`, installs an entry with `mirror_map()`, invalidates
the TLB (`tlbi vaae1`/`vmalle1`), and can deliver a guest `#PF` with `deliver_pf()`
without leaving the VM when the IDT frame and handler stack are usable. Stage-2 MMIO
exits are handled in `hv_enter()`: a complete syndrome calls `c->mmio()` and completes
the load in place; otherwise `vm_save` stores all registers and returns `EX_SAVE`.

Self-modifying code is caught by write-protecting code granules in stage 2
(`gmask` bitmask per granule, `hv_wp`, `hv_vm_protect`). The first write faults into
`on_write()`/`write_page()`: other cores are told through their `Core` mailboxes
(`evict()`) and must stop running before `own_write()` kills overlapping blocks with
`kill_block()` (restoring links, writing `BRK #2` to the first word, dropping the block
from the hash/page lists). `heat` counts writes; after `HOT` the granule is unprotected
and hot blocks check their source bytes with `_vm_check` and exit `EX_STALE` if they
differ. `cool_down()` protects such a granule again after 2 seconds, and after four times as
long each time it soon gets hot again (`cooled`, up to 512 seconds). A write to a protected page leaves the VM as `EX_SAVE`, is retried by the
interpreter, and reaches `mmu_on_write`/`on_write()` through `ram_write()`. A CR3 switch (`space_switch`) or INVPCID/INVLPG that affects code calls
`mmu_on_flush`/`mmu_on_invlpg`: kernel translations and links are cleared with
`kernel_moved()`, the affected per-core jump cache and shadow stack are cleared, or
`flush_locked()` wipes and renumbers the whole code cache when tables run out. Code
areas are bounded (four 128 MiB areas, `MAXBLOCKS`, `MAXLINKS`, `MAXMAPS`); when a
limit is reached `translate_reserve()` flushes everything under `sh_mu`, bumps
`sh_epoch`, wakes all cores and waits until each core's `Core.run` is clear before
resetting the tables and jump caches.

**Threads.** One thread per virtual CPU runs `pc_run()`/`jit_run()` and owns its
`CPU`, engine stage-1 tables, jump cache and shadow stack. No host thread enters the
shared cache except through `sh_lock()`; `jit_out()` sets the calling core's `Core.run`
to 0 before an exclusive section and `jit_in()` sets it again after draining pending
messages/flushes. There is no JIT thread besides the vCPU threads.

**Locks.** `sh_mu` serialises all publication, lookup-table mutation, flushes, block
kills and link-list changes; `sh_lock()`/`sh_unlock()` also handle the flush protocol
(`sh_flushing`, `sh_epoch`, waiting for other cores) and clear this core's jump
cache/shadow state if another core flushed. `gmu` protects the granule write-protect
mask and the `hv_vm_protect` transitions (`protect()`, `give_up()`, `unprotect()`);
`sh_mu` may be held while taking `gmu`. Each `core[k].mu` guards that core's message
queue/done counter; evictors set `pend` and `cpus[k]->irq`, and a core handles its
mailbox in `messages()` after leaving the VM. Link patching locks a block (`in_lock`)
and upper-half kernel-link buckets (`klink_lock`); the hash chain lookup itself is
lock-free with acquire/release atomics. `jit_in()`/`jit_out()` ensure a core that is
not running never holds or needs these locks, and `pc_lock` also wraps itself in
`jit_out()`/`jit_in()`.

## Interpreter (and decoder)

Files: `src/decode.c`, `src/interp.c`, `src/fpu.h`, `src/cpu.h`.

**Main data flow.** `x86_decode_mode()` turns up to 15 bytes into an `Insn` for
64-bit, flat 32-bit or 16-bit code (REX, VEX/0F38/0F3A prefixes, ModRM/SIB, legacy
prefixes; returns 0 when more bytes are needed, -1 for an overlong instruction). Both
the JIT and the interpreter use the same decoder. `interp_step()` sets up a `Trap`
with `_setjmp`/`longjmp`, fetches up to 15 bytes with `cpu_fetch()` (translating the
two possible pages through the current MMU tables), decodes, and calls `exec()`, the
large switch that implements every `O_*` operation with the flags in `CPU.fl` and
`CPU.sfl`. Memory accesses go through `xlate()`/`mem()`/`phys()`: RAM is read/written
with `ram_copy()`/`ram_write()`, ROM is read-only, MMIO goes to `c->mmio()`, and
access faults call `trap()` with the vector and error code. `cpu_exception()` builds
an x86 frame (interrupt gate, privilege and stack switches, segment loads, `iret`
state); `sys()` implements SYSCALL/SYSRET, CPUID, MSRs, privileged state, far
transfers and port I/O (`c->io()`); `sse()` and `mmx()` implement SSE/MMX; `x87()`
and `fpu.h` implement the x87 80-bit arithmetic in integers (host doubles only for
transcendentals). `fpu.h` is included by `interp.c` and has the exact rounding/precision
modes and NaN rules used in the comparison tests. A `#PF` from the interpreter can be
delivered directly; a faulting instruction is restarted with its memory state intact.

Locked operations set `c->lock`; a read records the old value in `c->lock_pa`/
`c->lock_v` and the following write uses `__atomic_compare_exchange_n` on the aligned
RAM value, trapping `V_AGAIN` and retrying the whole instruction if another core
changed it. `cmpxchg16b` uses a 16-byte atomic compare-exchange. The interpreter also
provides the fallback path the JIT calls for rare or privileged instructions: before
calling `interp_step()`, `interpret()` converts lazy flags (`flags_to_x86()`), updates
the host MXCSR if needed, and converts back (`flags_to_arm()`) after one or a few
instructions. JIT history (`JIT_HIST`) records which opcodes still end up interpreted.

**Threads.** Each vCPU thread may use its own interpreter; there is no interpreter
worker thread. `interp_step()` runs on the vCPU thread with the core's `CPU` and
`Trap` state. The interpreter is the reference mode (`-i`) and the only engine for
16-bit and non-flat 32-bit code.

**Locks.** `CPU` state, trap and decoder locals are thread-local to the core. Guest
RAM changes use C11 atomics for locked operations and `__atomic_thread_fence(SEQ_CST)`
around a step to model x86 ordering. MMU table reads/writes are synchronized by the
A/D compare-exchanges in `x86_walk()` (`mmu.h`). Device I/O reaches `q35_io()`/
`q35_mmio()`, which take `pc_lock`; the APIC MMIO path is the exception and is local to
the core. The only statistic mutex is the optional `PORTS=1` histogram (a private
`mu` in `interp.c`).

## MMU mirror (guest x86 tables into ARM stage-1)

Files: `src/mmu.h`, `src/mmu.c`, `src/space.h`, `src/vmfault.c`, `src/jit.c` callbacks.

**Main data flow.** `x86_walk()` (in `mmu.h`, shared by host and the in-VM fault
handler) walks the guest's PML4/PDPT/PD/PT from `cr3`, checks canonical addresses,
present, NX (if `EFER.NXE`), user/supervisor, writable and `CR0.WP`, sets A/D bits with
compare-exchanges, and returns the guest physical address and attributes in a `Walk`
(size 4 KiB or 2 MiB; 1 GiB pages are handled as 2 MiB entries). Each core keeps a
`CPU`-embedded mirror of the guest's page tables in its engine: 32 address-space slots
(`slots[32]`) with 28-bit ASIDs, one lower-half table tree per PCID/CR3 and one shared
upper-half tree for kernel mappings. The upper half is global across address spaces;
non-global upper-half pages are tracked per core and dropped on a CR3 write by
`local_moved()`. `set_ctx()`/`activate()` select TTBR0 and `ctx` (ASID and privilege)
for the current CPL; CPL 3 runs at EL0 and CPL 0 at EL1, so the hardware enforces user/
supervisor separation. `mmu_translate()` serves the interpreter and host callers: it
walks directly, returns non-canonical as `0x200`, records code fetches in `Recs`
(`rec_add`), and reports `host #PF`/`0x400` table-outside-RAM errors.

To avoid software TLB management, the mirror is populated lazily. A translated block's
load/store stage-1 miss enters `vm_fault()`, which walks the guest tables, calls
`mirror_map()` to allocate leaf tables from the engine's table pool (`tab_next`,
free-list reuse through `pool_free`) and writes the stage-1 entry with `A_LEAF`/`AF`/
`RO`/`EL0`/`NG` attributes, emits the needed `tlbi` (`vaae1` for one page, `vmalle1`
when a block was split) and returns `eret` to the same instruction. A `#PF` that can
be delivered without leaving the VM returns `2` from `vm_fault()`, and `sync` in
`vm.S` enters the guest handler at EL1 using the saved frame. On a CR3 write,
`space_switch()` switches slots: each address space keeps a `Regs` list
of the 2 MiB regions in which it has translations. `reg_check()` compares the mirror's
own leaf entries there with the guest's entries, in groups of 8 pages, and clears those
that the guest's tables no longer give (`same_groups()` compares a whole group with vector
instructions). When all of a region was right, it keeps a hash of the guest's entries, and
while they hash to the same (`hash_groups()`) the mirror is not read at the next switch;
`mirror_map()` clears the hash when it enters a translation. There is no limit on pages, but an address space
with more than 256 MiB in use starts again, because checking would take longer than
entering its pages anew. Pages that code came from also have a record with their last PTE
and attributes in `Recs`: `rec_check()` returns whether code moved. If the upper half's
lists are full or the ASIDs run out it falls back to `mmu_reset()` (flush everything on
this core). `tests/check_mirror.c` checks all this with random tables. `mmu_invlpg()` clears one leaf
and queues up to 32 `tlbi` VA operands (else full flush); `INVPCID` drops the matching
slot/PCID state.

**Threads.** Every vCPU thread owns its mirror (`CPU.root[2]`, `slots`, `Recs`, table
pool, TTBR/TLB state and `tlbi[]`) and mutates it only from that core's thread (or
from its interpreter/fault handler). Other cores learn of mirror changes through the
JIT callbacks: `mmu_on_flush` (kind 0 other lower-half contexts, 1 also upper half,
2 full context reuse, 3 per-core local, 4 renumber ASIDs), `mmu_on_invlpg`,
`mmu_on_write`/`mmu_written` (host writes to guest RAM), and `mmu_code_at()`/
`mmu_new_context()`.

**Locks.** There is no lock around a core's mirror; it belongs to that core. Cross-core
coordination happens by calling into `jit.c`: `on_flush()` takes `sh_lock()` for
`flush_locked()`/`kernel_moved()`, `on_invlpg()` takes it for kernel code, and
`on_write()` marks the core's `writing` flag and evicts/joins via `write_page()` and
`sh_lock()`; the `CPU` A/D updates use atomic compare-exchanges on guest RAM. The
host-side write hooks are installed by `jit_init()` and are NULL until then.

## Devices: pc.c (chipset, timers, APIC, serial)

Files: `src/pc.c`, `src/pc.h`, `src/vp.h`.

**Main data flow.** `pc_init()` initialises the chipset and starts the timer thread.
The model supplies the two 8259 PICs (master/slave, edge/level, EOI, cascade to core
0 or local APIC LVT), the I/O APIC (24 redirection entries, selector window, level
assertion, EOI), one local APIC per core (`aps[]`: ID, TPR/PPR, ISR/TMR/IRR, six LVTs,
timer, TSC-deadline MSR, INIT/SIPI/NMI messages), three 8254 PIT channels, the RTC/
CMOS (wall clock from `gmtime_r`/`gettimeofday`, periodic interrupt 8, NMI register),
two 16550 UARTs (COM1 at 3F8 IRQ4, COM2 at 2F8 IRQ3, 4 KiB RX ring, THRE/line
status, loopback/purge), ACPI PM1 status/enable/control (SCI on GSI 9, fixed power
and sleep buttons, PM timer 3,579,545 Hz derived from `mach_absolute_time` with
`pm_offset`), and ports `0xcf9`/`0x64` resets. It also implements the Hyper-V
enlightenments: partition reference TSC page, synthetic timers STIMER0-3 in the
per-VP SynIC, message/auto-EOI SVIs, VP index MSRs and posted timer messages
(`pc_hv_msr()`, `synthetic_timers()`).

A core in `pc_run()` repeatedly clears its `irq`, runs `timers(c)` (local APIC
timer, then on core 0 the device timers under `pc_lock`, calling `pc_poll()` for
q35/HDA/network/GPU work, then Hyper-V synthetic timers), looks at `pending(c)`
(local APIC IRR above PPR or the 8259 path), handles NMI/INIT/SIPI/halt, and either
sleeps on `cv_cpu` until a deadline or enters `jit_run()`/`interp_step()`. With
`SF_CPU_LIMIT=10..100` (default 100), `hv_throttle()` in `src/hv.c` caps each vCPU
thread to that share of wall time in 10 ms windows and registers the wake-up with
`pc_limit_due()`. The timer thread wakes a sleeping core whose deadline arrived by
setting `irq` and signalling `cv_cpu`; other threads request work with
`pc_kick()`/`wake()`. A core
that is halted sleeps; a core with interrupts disabled waits (`intwait`/`tprwait`,
STI shadow) until `IF` is set. Interrupt delivery calls `cpu_exception()` on
that core; the APIC/LVT/8259 acknowledge path records ISR/EOI.

**Threads.** `timer_thread` (own thread, waiting on `cv_timer`) turns due deadlines
into `irq` flags; `guest.c`'s sender and the audio/network HDA threads call
`pc_serial_in()`/`pc_serial2_in()`, `pc_kick()`, and device locks as needed. Firmware
cores run `pc_run()` on their own threads. The control thread calls the button/stop
helpers and `pc_reset()`.

**Locks.** `dev_mu` (`pc_lock`/`pc_unlock`) protects all chipset device registers:
PIC, I/O APIC, PIT, RTC/CMOS, PM, UART registers and the `q35`/device state reached
from `pc_io`/`pc_mmio`; `pc_lock()` sets `jit_out()` first and `pc_unlock()` calls
`jit_in()` so a thread touching device DMA is not inside translated code. Local APIC
state is per core; other cores set `irr`/`tmr` bits with atomics and call `wake()`,
and the owner's `ap_wr` updates its registers. `mu` guards the timer-thread condvar
and deadline/sleeping/woken/`limit_due` arrays; `freeze_mu`/`thaw` park cores for suspend.
Each UART's `ua_mu[i]` guards its RX ring write/read pointers and `gen` against
feeder threads; `ua_feed()` waits for ring space with the lock released, aborts if a
reset/purge changes `gen`, and calls `pc_kick()` after the bytes are queued.
`pc_serial_pause()` takes both UART mutexes while the device is quieted for suspend.
The local-APIC side (SynIC timers) is owned by the VP thread; Hyper-V partition pages
are shared under `pc_lock`. `pc_save()`/`pc_load()` snapshot the PIC, IOAPIC, APIC,
PIT, RTC, PM, UART and Hyper-V partition/SynIC state; timers are rebased by
`snap_clock - saved.now`.

## Devices: q35.c (PCI, firmware flash, fw_cfg, AHCI, display, PS/2)

Files: `src/q35.c`, `src/q35.h`, `src/acpi.c`, `src/aml.c`, `src/keys.h`,
`src/render.h`, `src/hda.h`, `src/net.h`, `src/gpu.h`.

**Main data flow.** `q35_init()` calls `render_init()`, maps the firmware code ROM
(read-only), the writable firmware variables (`vars.fd`, shadowed in `vars[]` and
written through on flash programming), optional RAM above 4 GiB, disk/CD image fds
(`map_file` takes an exclusive `flock` on the disk; the extra disks `DISK2`/`DISK3`
land on AHCI ports 3/4 and a second CD `CD2` on port 2), builds the fw_cfg files (`e820`,
ACPI tables from `acpi_build_tables()` in `src/acpi.c`, AML built with `src/aml.c`,
`etc/system-states`) and installs the
MMIO and port dispatch callbacks (`q35_mmio`, `q35_io`). `q35_reset()` constructs the
Q35 PCI devices: host bridge (00:00), Bochs VGA (00:01, BAR0 4 MiB framebuffer, BAR2
register window), LPC (00:1f), AHCI (00:1f.2, ABAR BAR5), optional GPU SF3D device
(00:02, BAR0), HDA (00:1b.0), NIC 82574L (00:03.0). `pci_cfg()` implements config
space through ECAM (`e820` base) and CF8/CFC, including MSI capability decoding,
INTx routing to the I/O APIC, BAR relocation, and the special GPU/display state
transitions. `mmio()` dispatches ECAM, GPU BAR, HDA BAR, NIC BAR0/BAR3, AHCI ABAR
(32-bit registers, looping over byte accesses), VGA VBE/Bochs registers and the custom
display/render window (0x600-0x680), firmware vars and `pc_mmio()`; `io()` handles
PS/2 0x60/0x64, port 0x92, PCI CF8/CFC, fw_cfg ports 0x510/0x511/0x514/0x518
(with DMA transfer in `fw_run()`), FW log 0x402, VBE index/data 0x1ce/0x1cf, NIC I/O
BAR2 and `pc_io()`.

AHCI is synchronous host-file I/O in the guest's command path: `ahci_wr()` parses
command headers/FIS, `packet()` handles ATA/ATAPI packets, `identify()`, PRDT DMA
through the `dma()` helper (copying guest RAM pages with `ram_write`/`memcpy`), sense
and media-change events. CD paths can be swapped live by `q35_cd()` (called from the
window menu or control `cd`), under `pc_lock`. `q35_flush()` fsyncs the disk and
variables. TRIM: IDENTIFY reports DATA SET MANAGEMENT/TRIM and no moving parts, so
Windows treats the disk as an SSD; command 0x06 punches each range, rounded inward to
whole 4096-byte blocks, out of the image with `F_PUNCHHOLE` (`trim_range()`; COUNT 0 or
above 8 aborts). Verified 2026-12-19 in a test Windows 11: 207 TRIM commands, 7 GB
punched, 0 failures in one boot. A manual retrim needs an elevated
`Optimize-Volume -DriveLetter C -ReTrim` (the Run box is not elevated).
The VGA/display side provides the Bochs VBE registers, a 4 MiB framebuffer,
`q35_screen()` for the 2D window fallback, the display extension registers for our
Windows display driver (`disp`: vsync, refresh Hz, `R_NATIVE` packed width/height and
`R_CHANGES`, pointer position/size/offset/serial, vsync interrupt), and `q35_pointer()`.
`q35_native()` clamps and publishes the window size atomically;
`q35_point()`/`q35_mouse()` feed a small steering state machine (`steer_locked()`)
that either asks guest tools to place the pointer over COM2 (`guest_pos`) or nudges
Windows' PS/2 mouse with learned acceleration. PS/2 keyboard and mouse queues live
under `kmu`, with scan-code set 1 translation and wheel packets. `q35_poll()` runs on
core 0 from `pc_poll()` and services the display tick (`tick_poll()`), GPU, HDA,
network (`net_poll()`), PS/2 and pointer timing.

**Threads.** The vCPU threads call `q35_mmio`/`q35_io` under `pc_lock`. Core 0's
`q35_poll()` runs device polling under `pc_lock`. The display `tick_thread` waits on
`tick_cv` and calls `render_vsync()`/sets `tick_due` at the configured Hz, waking
core 0. The control thread, window main thread and tick thread call `q35_key`,
`q35_mouse`, `q35_point`, `q35_cd`, `q35_native`; the network worker (`net.c`) and
audio DMA thread (`hda.c`) touch their devices under `pc_lock` as described in their
sections.

**Locks.** `pc_lock` protects most Q35 device state (PCI config, AHCI, VGA, fw_cfg,
firmware flash, network/HDA device registers). `kmu` protects PS/2 queues, keyboard
controller state, mouse accumulators, pointer target/steering state; `tick_mu`
protects the display state (`disp`, vsync flag, tick thread wait, `disp_wh`,
changes) and is taken by `q35_native`, `disp_reg`, `tick_thread`, `tick_poll`.
`q35_pause()` takes `kmu` then `tick_mu` for suspend. `q35_key`/`q35_mouse`/
`q35_point` take `kmu`, release it, then `pc_kick()`. Firmware flash writes through
to `vars_fd`; `q35_save()`/`q35_load()` save and restore PCI config (only
guest-writable bits), flash, fw_cfg files, AHCI, VGA/Bochs, display and PS/2 state,
with hostile-input sanitisation in the load path (BAR placement, ring indices and
sizes are bounded).

## Devices: HDA and audio output

Files: `src/hda.c`, `src/hda.h`, `src/audio.c`, `drv/cd`/`drv/sf*` not involved.

**Main data flow.** `hda_reset()` creates an Intel HDA controller with the 192-byte
register file (`r[]`), one codec (root node 0, function group 1, DAC 2, pin 3;
`param()`/`verb_()` answers vendor/format/amp/jack queries) and two streams: IN
(capture/record, stream 0) and OUT (playback, stream 1). Guest MMIO writes go through
`hda_mmio()`/`write_byte()` and `stream_write()`; commands in the CORB ring are
executed in `commands()` and replies written to the RIRB with DMA (`dma()`), while
`ICIS`/`ICII`/`ICOI` handle immediate commands. `irq()` computes INTSTS/INTCTL and
calls `hda_irq()` (Q35 INTx/MSI). `hda_poll()` advances the controller DMA under
`pc_lock`: `tick(0)` consumes the IN stream's buffer descriptors (recording from
`mic_read()` when `--mic` / `hda_mic` is on and the 48 kHz ADC/pin/tag match, else
silence into guest memory), `tick(1)` reads the OUT stream's BDL entries from guest RAM,
handles formats (the codec offers 16-bit stereo 48 kHz only, so Windows resamples
well; a forced guest rate goes through the windowed-sinc resampler in `tick()`),
applies codec amp/gain and mute, and queues a `Block` of 240
frames (5 ms) into a 16-entry ring with `due = ++done + 8` (40 ms lead). Playback
only starts once the DAC/pin/tag/format match. `hda_render(out)` is called by the Mac
audio callback: it trylocks `output_mu` (silent while paused), reads the ring using
atomic `ticks`/`head`/`tail`/`generation`, copies the block due at the tick if its
generation matches (late blocks are dropped and counted), logs dropouts/stalls, and
signals the DMA semaphore or calls `pc_kick()`.

`audio_start()` starts the HDA DMA thread (`dma_thread` waits on `dma_go` and calls
`hda_poll()` under `pc_lock`) and creates the host output: a default-output
AudioUnit with a 5 ms buffer and render callback (unless `AQ=1`), falling back to an
AudioQueue with six 5 ms buffers; `HDA_DUMP=file` diverts blocks to a writer thread,
and `HDA_MUTE=1` sets volume zero for tests. `audio.c`'s `block()` records the last
60 s in a ring (for the `sound FILE` control command via `audio_save()`), optionally
taps raw samples to `HDA_TAP`, and logs holes/repeated blocks (`HDA_STAT=1` prints
counters). `hda_save()`/`hda_load()` snapshot the register file, codec, stream
descriptors/phases, ring queue and counters; `audio_reset()` empties the host-side
leftover and ring on restore, and `hda_pause_output()` holds `output_mu` across
suspend.

**Threads.** The Mac AudioUnit callback thread runs `audio.c`'s `render()` (or the
AudioQueue callback runs `fill()`, or the dump thread) → `block()` → `hda_render()`.
The HDA `dma_thread` runs `hda_poll()` whenever a block is consumed; core 0 also
runs `hda_poll()` from `q35_poll()` (under `pc_lock`). The UI/control thread calls
`audio_save()` and pause helpers.

**Locks.** `pc_lock` protects all HDA register/stream/DMA state and guest RAM access
from `hda_mmio()`/`hda_poll()`. The real-time callback does not take `pc_lock`; it
uses atomic ring counters/ticks/generation to consume blocks made by `hda_poll()`.
`output_mu` is held across suspend (`hda_pause_output`) and trylocked by `hda_render`
so the callback returns silence rather than reading mid-pause. `dma_go` is a
dispatch semaphore; `audio.c`'s lock-free recording buffers are written by the audio
callback (and read by `audio_save`).

## Devices: net and WebDAV

Files: `src/net.c`, `src/net.h`, `src/dav.c`, `src/dav.h`, `src/drop.c`,
`src/drop.h`.

**Main data flow.** `net_init()` sets up an Intel 82574L device state (register
file, NVM/EEPROM, PHY registers including MDIC, two RX and two TX descriptor rings
with DMA through `ram_write`/guest RAM copies, MSI/MSI-X/INTx), a built-in IPv4/IPv6
router (IPv4: 10.0.2.15/24, gateway 10.0.2.2, DNS 10.0.2.3, DHCP responder, ARP,
ICMP echo, IP fragmentation/reassembly; IPv6 on 82574L unless `SF_IPV6=0`: SLAAC on
`fd53:4600::/64`, router `fe80::2`/`fd53:4600::2`, RDNSS `fd53:4600::3`, ICMPv6
ND/DAD/RS/RA/echo, Hop-by-Hop/Routing/Destination Options skipping, and fast TCP RST
or ICMPv6 Destination Unreachable on unreachable destinations), UDP and a single
in-emulator TCP stack shared by both families. Guest TX DMA packets go through
`transmit()`/`output()`/`route()` (and `route6()` for IPv6): DHCP/ARP/ND/RS/local
echo are answered locally, and TCP/UDP/ICMP flows use host nonblocking `AF_INET` or
`AF_INET6` sockets (`lookup()`): DNS is sent to the Mac's resolvers (with failover),
TCP is terminated by the emulator (`tcp()`, `tcp_ready()`, `pump()`, `forward()`,
`flush()`, with advertised windows, options/MSS/window scale, FIN/RST, out-of-order
data and retransmission/keepalive timers), and UDP uses a connected UDP socket. Flows
are capped at 256 and 1 MiB ring buffers; blocked ranges (IPv4: `127/8`, `0/8`,
`224+/3`, `10.0.2.0/24`; IPv6: `::/96` including `::1`, `::ffff:0:0/96`, `fe80::/10`,
`fec0::/10`, `ff00::/8`, `fd53:4600::/64`) are refused. Replies are emitted as
Ethernet/IP/TCP/UDP frames into the guest's RX ring by `receive()` (IPv4 and IPv6
checksum offload and TSO, filters, RSS ring selection, interrupt causes). The worker
probes host IPv6 reachability periodically outside `pc_lock` using an unconnected
UDP `connect()`; when the route appears or disappears it advertises an unsolicited RA
immediately (router lifetime 1800 s when up, 0 when down). `FWD=tcp:HOSTPORT:GUESTPORT,udp:...` (up to 16
rules) adds host listeners on 127.0.0.1 (`setup_fwd()`); the worker polls them with
the flows and `accept_fwd()`/`udp_fwd()` mirror each connection into a flow to the
guest, so host-initiated TCP uses the same emulator TCP stack and UDP is per-client.
Special case: TCP to `10.0.2.2:80` is connected to
a `socketpair()`; the other end is handed to `dav_start()` as a new detached WebDAV
connection thread (`src/dav.c`), with `root = getenv("SHARE")`. If `SHARE` is empty,
only the private staging tree `/_drop` is served read-only; one folder is exposed at
`/` as before, while several (`:`-separated, optional `Name=/path`) are listed as
collections at the virtual root (clashes gain ` 2`). Every request stays inside its
selected share (cross-share MOVE/COPY and symlinks refused) for
GET/HEAD/PROPFIND/PUT/DELETE/MKCOL/MOVE/COPY/LOCK/UNLOCK/PROPPATCH/OPTIONS. The
server is a hand-written HTTP/1.1 + WebDAV XML parser/responder confined to the
selected share, with temp-file renames, path traversal checks, depth/size limits and
a 16-connection cap. `drop.c` maintains the private
`$TMPDIR/sfstage.XXXXXX/_drop` staging root: `drop_stage()` copies dropped
files/folders (renaming collisions, skipping symlinks, boundaries inside the stage)
into a batch directory, returns the batch ID and names; `drop_done()` removes it
after the guest acknowledges.

**Threads.** The network `worker` thread runs `poll()` on all flow fds, the `FWD`
host listeners and a wakeup pipe outside the device lock; when fds are ready it sets `ready`/`events`
and `pc_kick()`s core 0, which runs `net_poll()` under `pc_lock` to read/write DMA
rings, `tcp_ready()`, `timers` and `receive()`. `net_stop()` stops and joins the
worker. Each WebDAV connection has its own detached thread with an 8 MiB stack
(bounded by an atomic active counter); `drop.c` work runs on the control/window
threads or global dispatch queues used by `guest.c`. `net_config()`/`net_reset()`
are called under `pc_lock`.

**Locks.** `pc_lock` protects the NIC registers, flow table, fragment table, DMA
rings and socket state; the worker only holds it while examining or changing state,
and drops it around `poll()` (the `pipes` wakeup is read under `pc_lock` too after
reacquiring). `net_save()`/`net_load()` run under `pc_lock` and store registers,
NVM, PHY/pages, TX buffer state, relative IRQ times, the IPv4/IPv6 TCP flows to RST on
resume (`net.rst` and `net.rst6`), and learned guest IPv6 addresses (`net.ip6`). `dav.c` has no global lock: each connection owns its buffers
and root path; concurrent filesystem operations are isolated by the OS, with
`drop.c`'s mutex protecting staging directory cleanup/copy bookkeeping and guest
atomic flags bounding asynchronous `SHARE` checks and drop cleanups. WebDAV
connections are host sockets and are not preserved across suspend; `net_load()`
schedules RSTs for the guest's old flows.

## Guest tools channel (COM2, clipboard, drag/drop, pointer placement)

Files: `src/guest.c`, `src/guest.h`, `src/pc.c` (UART COM2), `src/q35.c` (pointer
steering), `src/window.m` (clipboard/drop), `src/drop.c`, `src/control.c` (drop
command), `tools/guest/sftools.c` (Windows side).

**Main data flow.** The wire protocol is a 5-byte header (4-byte little-endian payload
length + 1-byte type) then payload, no NUL terminator; payloads over 1 MiB are
skipped. Types: 1 clipboard UTF-8 text both ways; 2 host→guest dropped-file list
(normalized `x y`, batch ID, UTF-8 basenames on separate lines); 3 guest→host batch
done acknowledgement (7-byte ID); 4 host→guest `SHARE` query answered with `"1"` only
when a directory is configured; 8 host→guest `"X Y"` pointer placement in guest
pixels and guest→host empty "hello" every 3 s saying sftools can place it. The guest
writes COM2 THR bytes in `pc.c`'s `ua_io()`; COM2 hands each byte to `guest_rx()`,
which parses under `rxmu` and on a complete frame delivers it: clipboard calls the
registered callback (`window.m`'s `clip_from_guest`, which coalesces one pending text
and hops to the main queue); type 8 empty sets `pos_ok` for the steering code;
type 4 empty schedules `check_share()` on a global dispatch queue (stat `SHARE`, then
`guest_send("1")`); type 3 schedules `drop_done()` on a serial dispatch queue (bounded
by 64 busy drops). Host→guest text is queued as a whole frame by `guest_send()`
(`guest_clip_set`, `guest_drop_set`), or as a coalesced latest pointer position
(`guest_pos`, type 8, sent ahead of queued frames while pending). The `sender` thread
pops complete frames in 4 KiB chunks and calls `pc_serial2_in()` → `ua_feed(1,...)` →
COM2's 4 KiB RX ring, so callers never block on the guest; `guest_pause_tx(1)` waits
for an in-flight frame to finish and blocks new sends during suspend. `ua_feed`
handles purge/reset via the UART `gen` counter; `guest_purge_tx()` invalidates the
frame in flight and the parser resets on guest purge. `SF_CLIPBOARD=0` (or
`--no-clipboard`) turns clipboard sync off and `SF_DROP=0` (or `--no-drop`,
`drop_off()` in `drop.c`) refuses window and control `drop` (the guest DONE frame
is then ignored too). Otherwise `window.m` polls the Mac
pasteboard every 250 ms (`NSPasteboard` change count) and sends its string via
`guest_clip_set`; guest clipboard text is written back to the pasteboard on the main
thread. Drag and drop enters `window.m`'s `performDragOperation`: it converts dropped
paths and the normalized window location, runs `drop_stage()` on a global queue, and
sends the resulting list with `guest_drop_set`; without `SHARE`, the guest still
gets the staged `/_drop/` list (sftools copies from `http://10.0.2.2/_drop/...`).
Pointer placement: `q35_point()` calls `guest_pos(x,y)` while `guest_pos_ok()` and
falls back to PS/2 steering if the guest does not follow after 60 frames or says
`pos_off`.

On the Windows side `tools/guest/sftools.c` is a no-CRT x86-64 program started by
`drv/cd/setup.cmd`. It opens `\\.\COM2` overlapped, runs reader and writer threads,
a hidden window with `AddClipboardFormatListener` for the Windows clipboard and a
hello thread sending the type 8 capability every 3 s. On type 2 it opens Explorer at
the drop folder, maps `Z:` to `http://10.0.2.2/` with `WNetAddConnection2W` if
needed, uses the Shell to copy from the WebDAV staging URL to the destination, and
returns a type 3 done frame; type 8 positions the cursor with `SetCursorPos`.

**Flow control.** COM2 uses the RTS handshake. sftools opens the port with DTR on and
`fRtsControl` handshake (1 MiB `SetupComm` receive buffer); Windows lowers RTS while its
buffer is nearly full, and `ua_rx()` in `pc.c` holds COM2's bytes while DTR is on and
RTS is off, so large frames (clipboard images) are not dropped. Older tools leave DTR
off and get the old unthrottled behaviour. Never call `PurgeComm` with `PURGE_RXCLEAR`
on COM2: serial.sys then clears only its own buffer, not the 16550 FIFO, so the host
would go on mid-frame (sftools purges only TX). A frame that stalls midway (more than
5 s without completing) is resolved by closing and reopening COM2: opening the port
resets the UART, the host drops the rest of its frame, and both sides start again at a
header.

**Threads.** The COM2 receiver runs on whatever vCPU thread performs the UART I/O
under `pc_lock` (so delivery must be nonblocking). `sender` is a dedicated pthread
created by `guest_init()`; clipboard/drop/position producers are the window main
thread, control thread, or vCPU threads. On the guest side sftools has its reader,
writer and hello threads plus a window thread.

**Locks.** `guest.c` has `mu` (outgoing frame queue, `txfn`/`clipcb`, pointer state)
and `rxmu` (incoming parser/`pay` buffer); lock order is `rxmu` then `mu` (documented
in the file). `guest_send` and `guest_rx` cooperate through `gen`/`purgegen` and
condition variables `cv`/`idle`; `guest_pos_ok` is atomic. The UART side has `ua_mu[1]`
(per-UART ring/gen) and `rxmu`/`mu` callbacks must not call blocking filesystem or UI
code on the vCPU thread. `guest_save` writes no records; `guest_load` calls
`guest_reset()` (partial frames and queues dropped, pointer placement off). Suspend
pauses both the UART feeder and the sender with `pc_serial_pause(1)` and
`guest_pause_tx(1)`.

## Renderer / 3D

Files: `src/render.m`, `src/gpu.c`, `src/gpu.h`, `src/metal.m`, `src/sm4.c`,
`src/sm3.c`, `drv/sfgpu.h`, `drv/sfdisp.c`, `drv/sfkm.c`, `drv/sfum.c`,
`drv/sfum9.c`, `docs/3d.md`.

**Main data flow.** There are two host rendering paths sharing the Metal device and
the same display extension. The **Windows graphics driver path** is the production
one: `drv/sfdisp.c` (display miniport) exposes `R_ID`/`R_VSYNC`/`R_HZ`/`R_NATIVE`/
`R_CHANGES` and the pointer registers in BAR2 0x600-0x624; `drv/sfkm.c`/`drv/sfum.c`/
`drv/sfum9.c` are the KMD and D3D11/D3D9 UMDs. The UMD packs commands into a guest
ring `SfShared` (256 × 128-byte `SfEntry`s: SUBMIT/PREEMPT/ALLOC/FREE/CONTEXT_END
with fences) at a guest physical address given by `SFR_RING_LO`/`HI`; it rings
`SFR_DOORBELL`, flips with `SFR_FLIP`, and waits for fence completion through the
shared headers and MSI. `src/render.m` is the host half: `render_reg()` gets
`SFR_*` writes through `q35.c`'s display registers (`0x640-0x67c`), stores the ring
pointer, and wakes the GPU thread. `render.m`'s `submit()` copies each submission's
command buffer out of guest RAM before validating and decoding (`SfHead`, refs,
`SFC_*` operations), maintains Metal textures/buffers/views/pipelines/samplers and
shader translation caches (`sm4.c` for DXBC SM4/5 to Metal Shading Language, `sm3.c`
for D3D9 shader models; `nine.h`/`expand.h`/`geo.h`/`tess.h` implement fixed-function
D3D9 emulation, geometry/tessellation and indirect expansion), and records draws into
`MTLCommandBuffer`s. `show()` blits the flipped primary allocation into the display
framebuffer (`render_screen()` gives it `scr.p`, usually the Bochs framebuffer that
`q35_screen()` hands back) so Windows sees primary pixels in CPU-visible segment 3;
the window reads that framebuffer via its 2D path. Every command buffer has a
completion handler; fences are retired in order in `drain()` and published through
`sh->fence`/`sh->preempt` with an interrupt (`irq` atomic + `pc_kick()`), which
`q35_poll()`/`tick_poll()` turns into the device MSI/INTx. `render_vsync()` bumps
`sh->vsync` each display tick. The **bare SF3D device path** (`src/gpu.c` + `metal.m`)
is used by `-g` with a Mach-O guest: `gpu_mmio()` owns PCI BAR0 registers, `gpu_decode()`
validates/expands a 256-slot command batch (`GpuFrame`) and hands it to
`metal_submit()`, whose serial dispatch queue encodes the triangle/rect/sprite Metal
pipeline; completion returns an `MTLTexture` through `gpu_complete()` and
`metal_publish()`, and `window.m` presents it straight through a `CAMetalLayer`
(`metal.display`). Bare `-g` has no Windows driver and uses `metal_snapshot()` for
`shot`.

**Threads.** `render.m`'s `GPU` thread waits on `cv` for doorbell/flip work, drains
the ring, encodes Metal command buffers and runs display flips; Metal's completion
threads mark submissions finished and run `drain()`; a concurrent dispatch queue
compiles Metal pipelines in the background (`Job`, `compile()`, used when shaders are
created); `render_pause()`/`render_drain()` synchronise the GPU thread and ordered
writebacks for suspend. `metal.m` uses a serial `SF3D` queue for bare GPU frames and
the main thread's `CAMetalLayer.nextDrawable` presentation on a global queue
(`metal_display`), with a `metal_latest()` lock for the texture. `gpu.c` has no
worker thread: `gpu_poll()` runs on core 0; up to three `Job` slots hold frames until
completion.

**Locks.** `render.m`'s `mu` protects the ring/context/state/allocations and the
submission/display state (`sh`, `flip_want`/`flip_have`, `irq`, `serial`,
`barrier`, `fifo`); `dmu` serialises completion/drain ordering; `donecv`/`idlecv`/`cv`
are condition variables for waits, and `binding_gen`/`use_store` track per-submission
resource lifetimes. `gpu.c`'s `mu` protects `Job.ready` and `gpu_poll` runs on core 0;
`metal.m`'s `mu` guards `latest`/`made`. Snapshot (`render_save`/`render_load`) runs
only after `render_drain()`/`render_pause()` with the GPU paused, serialises renderer
objects, handles, views, shader state and resource contents, and recreates Metal
objects on restore (host pointers are never saved).

## Window (AppKit front end)

Files: `src/window.m`, `src/keys.h`, `src/main.c` (`window_run`, `-w`).

**Main data flow.** With `-w`, `main()` starts `machine_thread` and calls
`window_run(m.gpu, retina)` on the main AppKit thread. `window_run()` creates an
`NSApplication`, a resizable 1280×800 `NSWindow` with a layer-backed `View` that
accepts first responder, key/mouse/scroll/drag events, installs the menu (Shut Down,
Suspend, Open Devices for Insert/Eject CD, Turn Off and Quit) and attaches a
`CADisplayLink` `tick:` at the display refresh. `tick:` trylocks `display_mu` and
calls `refreshDisplay`: in the bare 3D path it asks `metal_latest()` for the latest
`MTLTexture` and presents it through a `CAMetalLayer` (`metal_display`), otherwise it
calls `q35_screen()` to read the Bochs framebuffer, diffs it into a `CGImage`, sets
the layer's `contents`, and draws the guest pointer layer via `q35_pointer()`. A
resize/fullscreen/screen change calls `sizeToWindow()` → `q35_native()`; when our
Windows driver is present (`q35_follows()`) the window follows the guest rather than
fixing an aspect ratio. With `-R`/`SF_RETINA=1` the window asks Windows for points ×
the screen's backingScaleFactor (re-asked on a backing-properties change),
`SF_INTEGER_SCALE=1` shows the guest picture at the largest whole-number multiple of
its pixel size that fits the window, centred with nearest-neighbour filtering, and
`-F N`/`SF_FULLSCREEN=N` starts full screen on screen N (View > Enter Full Screen
does the same on the current screen). Keyboard events are translated through `keys.h`
set-1 scan codes (`q35_key`), Caps Lock/Modifier handling and, in the default
`SF_KEYS=mac` mode, Command+key→Control+key emulation (`SF_KEYS=pc` passes Command
through as the Windows key and Option as Alt); mouse clicks capture the pointer
(hide cursor, `CGAssociateMouseAndMouseCursorPosition`)
and send relative motion/buttons through `q35_mouse`; without capture the Mac cursor
is hidden over the window and matches `q35_point()` to Windows' pointer picture.
The `SF_RELEASE` combo (default Control-Option) releases capture; focus loss
releases all keys/buttons. Unless `SF_CLIPBOARD=0`, a 250 ms timer
polls the pasteboard into `guest_clip_set`; `guest_set_clip_cb(clip_from_guest)`
receives guest text (coalesced then dispatched to the main queue to write the
pasteboard without echoing). Unless `SF_DROP=0`, drag and drop of file URLs is handled on a global queue:
`drop_stage()` copies the files into the private WebDAV staging tree and
`guest_drop_set()` sends the type-2 frame. Window close prompts Shut Down (ACPI
power button), Cancel or Turn Off Now (`pc_stop`/`hv_kick`); the Suspend menu calls
`machine_suspend(NULL)`; application termination asks before pulling the plug.

**Threads.** All AppKit/Cocoa/layer state lives on the main thread. `clip_from_guest`
is called on vCPU threads and only takes `clip_mu` and posts to the main queue;
`q35_*` calls take their own device locks (`kmu`, `tick_mu`, `pc_lock`). The
`machine_thread` and vCPU threads run the emulator separately. `metal_display` runs
the Metal presentation on a global queue and uses a semaphore so only one drawable is
in flight.

**Locks.** `display_mu` serialises `tick:` against `window_pause_display()` (held
across suspend; `tick:` uses a trylock so a paused display skips refreshes).
`clip_mu` protects the single pending guest clipboard string; `guest.c` locks are
handled in the guest tools section; `q35_key`/`q35_mouse`/`q35_point` take `kmu`,
`q35_native` takes `tick_mu`, and `metal_latest`/`metal_publish` take `metal.m`'s
`mu`. The main thread never blocks on `pc_lock` while waiting for guest progress;
input is queued into PS/2 rings and kicked.

## Essplode app

Files: `app/main.swift`, `app/Models.swift`, `app/Store.swift`, `app/Views.swift`, `app/Leak.swift` (the glass of the main window),
`app/build.sh`, `app/Info.plist`. `app/classic/` is the window as it looked under the app's earlier name, built as a
second program from the same shared sources (`app/ClassicLook.swift`): a change to what the window can do belongs in both.

**Main data flow.** `app/build.sh` compiles the SwiftUI/AppKit sources with `swiftc`
(no Xcode project/packages), copies `build/superfast` into `Contents/MacOS`, builds
the icon from `app/AppIcon.icon` (Xcode 26 or later; otherwise `app/icon.png`), signs ad hoc with the hypervisor entitlement and
bundles the firmware, `build/driver.iso` and the files new machines are made from (`Contents/Resources/setup`,
found through `Paths.setupFiles`) into `Contents/Resources`. `Models.swift`
defines `MachineSettings` (Codable with tolerant old-key aliases and `normalized()`
clamping cores to the host's performance cores/8 or, with the per-machine experimental
opt-in, physical cores/8, memory to 2 GiB–3/4 RAM, refresh
1–360 Hz, trim share/CD/image paths; the seven settings add port forwards, a second
CD and extra disks, Retina/full-screen/screen, clipboard/drop toggles and a `shares`
list (a legacy single `share` still loads), keyboard/release modes, CPU limit with
only-on-battery, start at login and suspend-on-quit), `Machine`, `Snapshot`, `SnapshotMeta`, and
`Paths` (`~/Library/Application Support/Cumpute/Machines`, `Run` pid files,
`CUM_PUTE_REPO`/UserDefaults/default `~/Documents/Superfast`, bundled or
`/opt/homebrew/share/qemu` firmware). `MachineStore` discovers app-support machine
folders and the repo's `win`/`win11`, loads/saves `machine.json`, builds the exact
emulator launch plan (`launchPlan`: `-a`/`-n`, `-w` unless HEADLESS, `-s`, `-p`,
`-m`, `-f`, `-v`, `-d`, `-c`, `-r <folder>/suspend.sfs` when suspended, env `CD2`,
`DISK2`/`DISK3`, `HZ`, `SF_RETINA`, `SF_INTEGER_SCALE`, `SF_FULLSCREEN`, `SF_BACKGROUND`, `SF_INSIDE`, `SF_KEYS`, `SF_RELEASE`,
`SF_CPU_LIMIT`, `CODE1_MB=64` when `lowMemory` is on, `SF_CLIPBOARD`/`SF_DROP` when off, `FWD` and the `:`-joined `SHARE`
list — share paths containing `:` are refused), checks
running/`flock` state, creates new machine folders (vars copy, sparse disk with
`mkfile`, setup.iso from the answer file and `drv/out/cd` with `hdiutil makehybrid`),
and maintains snapshots by APFS clone (`clonefile`, `cp -c` fallback) into
`MACHINE/snapshots/NAME` with `snapshot.json` (restoring first saves an automatic
"Before restoring …" snapshot and swaps temp files atomically; all snapshot
operations refuse while running or if the disk is locked; restoring also discards
any suspend checkpoint, since the disk has moved, and growing the main disk refuses
while it is locked). Settings are locked while a machine is suspended, so it resumes
on the hardware it was suspended on. `MachineManager` is the
ObservableObject UI state: `@Published` machine list, running IDs, busy IDs and start
times, a 1 s `Timer` refreshing pid/process state, `Process` objects keyed by
machine id. Starting a machine creates/opens the `ctl` FIFO (opened `O_RDWR`,
nonblocking for writes), routes child stdout (COM1) to `serial.txt` and stderr to
`log.txt` (appending an `== started DATE` header), sets the child's cwd to the
machine folder, writes a pid file under `Run`, and clears the one-shot
`installGuestTools` flag after launch. `processEnded` updates `installing` cleanup and
maps exit status 5 to `suspended` (the machine was saved to `suspend.sfs`); a clean 0
clears `suspended` and deletes the checkpoint. A resumed machine that runs 10 s has
its single-use checkpoint deleted and the flag cleared; one that fails within 10 s
with `resume refused`/`cannot restore` in `log.txt` shows that line and offers
Discard Suspended State (also on the machine page; it deletes the file and clears
the flag). Control commands are written to `ctl`: `power` for Shut Down and
`suspend <folder>/suspend.sfs` for `MachineManager.suspend`; Force Stop sends SIGTERM
then SIGKILL after 10 s. Quitting Essplode suspends each running machine opted into
`suspendOnQuit` first (with a Quit Now escape); otherwise machines keep running.
New Machine
writes `key 39` (space) to `ctl` 20 times, one second apart, in a background queue to
pass the firmware prompt. `LogFollower` tails `log.txt` and `serial.txt` (128 KiB
cap, 0.5 s timer on the main run loop) for the Show Log window. CLI modes
`--list` (JSON machine entries including state/uptime/options) and `--print-command`
(JSON argv/env from `launchPlan`) run before `NSApplication.run`.

**Threads.** SwiftUI/AppKit state, `Process` launch, timers and UI updates run on
the main thread; `MachineManager` serialises mutations through the main thread and
`DispatchQueue.main.async` callbacks. Snapshot/restore/delete file operations and
the New Machine setup/key loop run on global `userInitiated`/background queues, with
`busyMachineIDs` and an immediate `ensureSnapshotAllowed()` check on the main thread
preventing concurrent operations; `LogFollower`'s timers run on the main run loop.
Each running machine is a separate `superfast` process with its own window, so
closing Essplode leaves machines running; `runningIDs` is rebuilt from pid files and
live `Process` objects.

**Locks.** No pthread locks are used in the app; state ownership is the main thread
plus `@Published`/`@State` updates. Cross-process exclusion uses the machine's
`flock` on the disk (checked by `MachineStore.diskInUse`, also held by the emulator)
and pid files under `Paths.runDir`; `ensureNotBusy`/`ensureSnapshotAllowed` reject
operations while running. `machine.json` writes are atomic temp-file writes.

## Suspend / restore

Files: `src/suspend.c`, `src/suspend.h`, `src/snap.c`, `src/snap.h`,
`docs/SUSPEND.md`, device `*_save`/`*_load` hooks.

**Main data flow.** There are two suspend notions: the emulator snapshot described
here (Essplode's Suspend: `suspend <folder>/suspend.sfs` over the FIFO, exit 5 marks
the machine Suspended, the next Start passes `-r` and the checkpoint is single-use)
and Windows' own ACPI S4 hibernate (the `sleep` control command still presses the
ACPI sleep button; Windows writes its hiberfile and the process exits with status
4; Essplode no longer uses this path — its Feature flag, ACPI-sleep and exit-4
handling are removed).
Emulator suspend is `machine_suspend(path)`, called by the control command
`suspend FILE` or the window's Suspend item (default `disk.img.suspend`). It refuses
if another request is active or the destination is not safe (regular file, not one
of the disk/variables/firmware/CD inputs, and an existing file must be a readable
snapshot), and pauses the COM2 sender (`guest_pause_tx(1)`). Then `pc_freeze()` sets
`freezing` and wakes/polls all vCPUs until each is parked at a `pc_run()` safe
boundary (`freeze_mu`/`thaw`). With all cores parked, `quiet(1)` locks
`window_pause_display`, drains the renderer (`render_drain()`), takes `pc_lock`,
locks HDA output, Q35 PS/2/tick, both UARTs and `render_pause(1)`, and drains the
bare GPU jobs (`gpu_drain()`). The freeze instant is recorded as `snap_clock =
host_ns()` and `pm_ticks = mach_absolute_time()`; `q35_flush()` (if firmware) does
`F_FULLFSYNC`/`fsync` on the disk and variables before state is read. `describe()`
captures the machine identity/compatibility fields (RAM sizes, cores, device config
bits, disk path/size/inode/mtime, vars path). `transfer()` writes `machine`, sparse
RAM bitmaps and 16 MiB chunks (`ram.0.N`/`ram.1.N` for RAM below/above 4 GiB,
only nonzero 4 KiB pages), one `cpu.i` record per core with the `Arch` fields
(architectural CPU state, x87/SSE, MTRRs, descriptors, PM timer offset, shadow/
halted/interrupt-wait, plus the APIC/SynIC `VpState`), `test.mmio`, optional
display memory `ram.fb`, then calls the weak device hooks `pc_save`, `q35_save`,
`hda_save`, `net_save`, `guest_save`, `gpu_save`, `render_save` (only for devices the
machine was started with), and writes the final `complete` marker. `snap.c` writes
the `SFSNAP1\n` header and records (NUL-terminated tag ≤ 63 bytes, little-endian u64
length, bytes) into a `.part.XXXXXX` temp file; `snap_close()` fsyncs with
`F_FULLFSYNC`/`fsync`, closes and renames into place. On success the process prints
`suspended to PATH` and exits with status 5. Any failure calls `quiet(0)`,
`pc_thaw()` and resumes the running machine (a post-`snap_create` failure marks the
snapshot bad and leaves no file).

Restore is `superfast ... -r FILE`: `machine()` reaches `suspend_init(..., restore)`
after all cores are created; it pauses the guest sender and devices (`quiet(1)`),
opens the snapshot and checks `describe(&current)` against the saved `machine`
(version, RAM sizes, cores, device support/config, disk path/size/inode/mtime and
vars path must match exactly). `transfer(..., 1)` reads RAM, CPU states, `test.mmio`,
then device records, requiring the final `complete` marker; `pc_vp_set()` restores
APIC/SynIC/partition state, `pc_load()` and every device loader sanitise untrusted
records and rebase clocks by `snap_clock - saved.now` (TSC adjustment and
`pm_offset` are shifted in `suspend.c` by `resumed - frozen` and `resumed_ticks -
saved.pm_ticks`; devices rebase their own host_ns deadlines, and the RTC continues
from wall time). On failure the process prints `cannot restore machine from ...`
and exits 1; on success `quiet(0)`/`guest_pause_tx(0)`/`pc_kick()` resume. The
snapshot file format, record tags, clock rebasing and refusals are documented in
`docs/SUSPEND.md`.

**Threads.** `machine_suspend()` runs on the control or window main thread and
coordinates every other thread by parking vCPUs, holding the device/display/renderer
locks and waiting for device threads (network worker, HDA DMA, audio callback,
renderer completions, GPU jobs) to be quiet; `render_drain()`/`gpu_drain()` poll
until queues are empty, and `guest_pause_tx` waits up to 5 s for an in-flight COM2
frame. Restore runs on core 0's thread in `machine()` while other cores wait at the
`ready`/epoch barrier; `quiet(1)` then stops the device threads before reading
records and `quiet(0)` releases them.

**Locks.** Suspend takes locks in a fixed order: `guest_pause_tx` (guest `mu`),
display `display_mu` (window), `render_drain` (renderer `mu`/completion),
`pc_lock` (devices), HDA `output_mu`, Q35 `kmu` then `tick_mu`, UART `ua_mu[0..1]`,
renderer `render_pause` (`mu`, waiting for encoding), and GPU drain (`gpu.c` job
polling); `pc_freeze` uses `freeze_mu`/`thaw`. All device state is quiescent while
these are held, so save/load hooks need no further device locks. The snapshot file
I/O itself has no concurrent writer except `machine_suspend`'s request mutex
(`request`), and `.part` temp-file writing plus rename ensures a failed save never
replaces a good snapshot. `snap_clock`, the CPU time bases and device deadlines use
the single saved/restored instant so every clock the guest sees agrees.
