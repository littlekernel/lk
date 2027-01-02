# LK TODO

One line per item, jot new ones under **Unsorted** and sort later (or never).
Indent notes under an item. Optional tags: `[branch: x]` `[#123]` `[plan]` `[wip]`.
Strike an item with `~~` when done and move it to **Recently landed**; prune that section now and then.

Also: [github issues](https://github.com/littlekernel/lk/issues), [pull requests](https://github.com/littlekernel/lk/pulls).

## Unsorted

- arm-m: current_time() reads 0 until the periodic timer starts, so a spin() in platform_early_init() never returns
- stm32746g-eval2, dartuinoP0: `ut all` likely overruns the 1KB shell stack in the fs suites, which need ~2.5KB; not tried on a board

## In flight (branches with real work)

- Break up thread_lock, per-cpu scheduler, preempt_disable [branch: preempt_disable] [#285]
    - complete, 45 commits, needs rebase (183 behind) + gate + merge
    - also pushed as origin/wip/preempt-disable
- Console output serialization, per-thread line buffers [branch: console-output-serialization] [#485]
    - compiles, never booted, 332 behind, conflicts in kernel/thread.c and top/debug.c
    - its console_ring_wake() poll loop waits on the preempt_disable work
    - its output ring does for all of the console what GFXCONSOLE_DEFERRED does for lib/gfxconsole, which can go then
- nRF54L15 + nrfx 3.14 roll [branch: nrfx-3.14-roll]

## Planned (plan written, no code)

- P550 PCIe root complex (DW core + eic7700 glue) [plan]
- P550 DesignWare GMAC driver [plan]
- virtio-fs FUSE client, no DAX [plan]
    - needs virtiofsd on the test hosts
- Shared page-table walker: traits/geometry split, then x86-64 port, then arm64 [plan]
    - arch_mmu_contract (arch/test/mmu_contract.cpp) is the acceptance test for each port
- Backtrace follow-ups: arm32/cortex-m walker, symtab prefix compression, DWARF CFI [plan]
- Rust on arm32 (incl cortex-m) and x86-32, then a rust riscv uart driver [plan]
- USB host stack: xHCI on PCI, boot HID keyboard/mouse through a new lib/input [plan]
    - starts from the xhci skeleton [branch: origin/wip/usbhost]
    - needs the console input fix under Devices first

## Stale WIP branches (revive or delete)

- x86 5-level paging [branch: la57] (1 WIP commit, 2025-11)
- xhci skeleton [branch: origin/wip/usbhost] (2026-03)
- SPARC sun4m port, mmu started [branch: origin/wip/sparc] (2026-08)
- VAX port [branch: vax] (2019)
- pico SDK 2.1.0 roll [branch: origin/wip/pico-update]
- delete: unique-ptr-cleanup, save (both fully on master), pr-*-orig, pr-*-check
- archive or delete: lk-dynamic, rosco-m68k, riscv-smpwip, riscv-spi, riscv-cpp, build-llvm-cc,
  armi, avr32, debug, dpc, net

## Core kernel

- Ticket lock spinlock?
- arch_in_int_handler for all arches [#368]
    - only arm32 has one (a flag per cpu); arm64 has none
    - then assert blocking apis aren't called in a handler (arch_blocking_disallowed a la fuchsia)
- No resched from irq context before EOI [#528]
- Priority inheritance for mutexes [#300]
- Concurrent thread_join [#477]
- port_write from irq context [#284]
- Loadable module support? (lib/elf loads static PT_LOAD only)
- Use AutoInterruptSave somewhere or drop it (exists, zero users) [#273]

## SMP / VMM

- x86: shootdown should use mp_sync_exec_cpus like riscv, to reach a secondary before it is active (it must have its lapic software enabled to take the IPI)
- x86-32: kernel page directory entries above the first 1GB never reach existing user aspaces
- Split a large page so unmap and protect can take part of one (refused today; arm64 needs break-before-make)
- vmm_protect(): arch_mmu_protect has no caller above the arch yet
- Test that arch_mmu_protect reaches the TLB, on this cpu and another: needs kernel mode fault recovery (only arm and arm64 have a fault handler table, unused)
- Unmap and protect of a mapping that ends at 4GB are untested on arm32 (qemu-virt maps its peripherals there)
- arch_mmu_map/unmap/protect take a uint page count, which cannot span a 64 bit user aspace; vmm.c truncates r->size / PAGE_SIZE into it
- ARCH_MMU_FLAG_WRITE_COMBINING in the spare cache policy value, as zircon has; x86 programs the PAT now
- riscv Svpbmt: every mapping is cached today, UNCACHED included
- Track which cpus have an aspace loaded on x86 and arm32 (arch_aspace_active_cpus() returns 0)
- m68k: arch_mmu_context_switch loads a virtual address into URP (harmless while nothing runs in user mode)
- arm32: ACTLR.SMP is left to firmware on cortex-a15
- vmm_map_physical(), make vmm_alloc_physical closer to sival
- Simple VMO object layer
- Mismatched cache attribute aliases of the same memory [#529]
- Remove USER_ASPACE_BASE/SIZE defaults from vm.h (arm32 and m68k still rely on them)
- Docs: physmap, what paddr_to_kvaddr returns, cached vs uncached

## X86 / PC

- 5 level paging [branch: la57]
- FRED?
- PCID is detected but never enabled
- mtrr.c has its own tlb flush, use the common one
- platform_allocate_interrupts panics for count != 1 (MSI multi-vector)
- Clean up the framebuffer console from multiboot2 (own 9x16 font, 32bpp only), use lib/gfxconsole?
- Legacy PC (CPU=legacy) follow-ups: run on the real 486; floppy writes; PCI in the legacy build for the
  486; NE2000; lazy fnsave x87 switching; ATAPI
    - 16450 (no rx FIFO) drops typed chars while output streams; drain rx while waiting on THRE
    - ide: a master answering for a missing slave with status 0 reports drive 1 "Unknown", not "None"
    - `bench` is meaningless on legacy (arch_cycle_count() is 0) and too big for a 386; time it with the PIT

## ARM64

- Feature detection (read the ID registers, mirror x86/riscv feature.c)
- arm64_elX_to_el1: stay in VHE if already in it? SCR_EL3.NS? CNTHCTL_EL2 / ICC_SRE_EL2?
- Chainload support [#526]
- WITH_KERNEL_VM=0 doesn't link; drop the remaining #if WITH_KERNEL_VM checks (forced on in rules.mk)

## RISC-V

- APLIC + IMSIC support
- CLIC support [#527]
- current_time() off by 2.4% at 32768Hz (divides by rate/1000)
- No way to keep the compiler from using FP registers in kernel code
- MSI: every platform returns ERR_NOT_SUPPORTED
- sifive_u qemu timers [#369]
- RP2350 riscv (hazard3) bring-up
- visionfive2: add a dts + build script; jh7110 reset reg hardcoded; PCI from FDT is #if 0

## Devices

- Move remaining uarts into dev/
    - private 16550s: alterasoc, mediatek mt6735/mt6797, pc/debug.c, qemu-mips, bcm28xx miniuart
    - pc needs a port-I/O accessor in dwc8250; pc/debug.c probes and identifies COM1-4 itself today
    - private pl011: bcm28xx, rp23xx (via pico sdk)
    - goldfish_tty (platform-local in qemu-virt-m68k)
- MSI / MSI-X
    - pci allocate_msi/msix: single vector only; the platform path (x86) leaks the vector on error
    - GICv3 ITS: LPIs all target cpu 0, only the first ITS is used, no requester id aliasing behind a PCIe to PCI bridge
- GICv2 init sets every SPI to edge and nothing applies the FDT trigger type, so level devices (pl011, virtio-mmio) run edge triggered; GICv3 leaves the reset value (level)
- INTx lines cannot be shared on arm_gic / riscv_plic (one handler per vector)
    - a second registration prints a warning and replaces the first
- Console input: pc has a private buffer, qemu-virt-riscv sets no CONSOLE_HAS_INPUT_BUFFER; put both on lib/io's
- SD/MMC (docs/sdmmc.md): card-detect hotplug, erase/TRIM, SDIO, CQE
    - error recovery and the fallback from HS200/HS400 to high speed have only run against the fake host, MSI not at all
    - retune on CRC errors; write protect (CSD bits and the slot's switch) is only noticed when a write fails
    - dwcmshc delay code sweep stops at a window one code wide
    - eMMC: the CMD13 after an HS_TIMING switch goes out at the old host timing, JESD84-B51 wants the new one
    - run the sdhci driver on QEMU card images in CI; only the fake host tests run there
- USB client: more classes? (only cdcserial + bulktest) hid, mass storage, ecm
- Virtio: handle partial transfers (block ignores the used ring len)
- virtio_pci_init counts the devices whose init failed, not the ones that worked
- Virtio-block: "XXX not cache safe"; sg descriptor alloc failure only asserted
- Virtio: parse SHM regions (needed for virtio-fs DAX someday)
- m68k virtio-net never completes a transmit: with `do-qemum68k -n` DHCP fails and every tx descriptor stays pending ("out of virtio tx descriptors"), so m68k has no networking under QEMU
- m68k mmu is 68040 only, rules.mk still selects 68030/68060 [PR #533]

## lib

- bio: bnum_t is 32 bits, which ends at 2TB with 512 byte blocks; widen it through the read_block/write_block hooks
    - virtio-block truncates a larger capacity; ahci and sdmmc refuse the device
- Graphics layer: rethink lib/gfx, lib/gfxconsole and dev/display.h together
    - pc's fb_console is its own 32bpp path beside them; lib/gfx has no indexed (palette) format
    - display.h has no mode setting, no palette and no banked/shadowed framebuffer story
- lib/gfx follow-ups
    - unaligned mono1 copyrect goes a pixel at a time
    - mono1 putpixel is 3-18% slower than before under KVM (it now converts the colour)
- fgetc()/getchar() return bytes from 0x80 up as negative numbers where char is signed, 0xff as EOF; the shell drops them
- lib/bio
    - 64bit block numbers (bnum_t is 32-bit, 2TiB cap)
    - flush and discard hooks (virtio-block already defines the feature bits)
    - range clamping wraps: offset+len (LP64) and block+count
    - async read/write of a zero-length range never calls the callback
- lib/partition
    - extended / logical partitions (EBR walk)
    - scan at probe (only `bio partscan` calls partition_publish today)
    - expose GPT name/type guid; 4K sector devices untested
- Random numbers (docs/random.md)
    - lib/uefi: LINUX_EFI_RANDOM_SEED table is 512 zero bytes, which Linux takes for a real seed; EFI_RNG_PROTOCOL is unsupported by default. Both could use getentropy()
    - TRNG drivers: rp23xx, stm32f4; stm32f7 has one that nothing turns on (STM32_SEED_RAND_FROM_HWRNG), untested
    - arm SMCCC TRNG firmware call (DEN0098), for arm cores without FEAT_RNG
    - interrupt timing as an entropy source for boards with none
- Binary search tree from trusty [#297]
- bits.h: 1UL masks break for bit >= 32 on 32-bit; clz/ctz/ffs macro names collide
- ROUNDUP/ROUNDDOWN truncate 64-bit values when PAGE_SIZE is 1U<<n (arm, mips, m68k)
    - reference: zircon's align.h, https://fuchsia.googlesource.com/fuchsia/+/refs/heads/main/zircon/system/ulib/zircon-internal/include/lib/zircon-internal/align.h
- Add stdckdint.h
- lib/term and app/irc follow-ups
    - the shell's line editor on lib/term (cursor editing, no stray keys, room for tab completion); read_debug_line still keeps its own parser
        - needs a renderer for a prompt on an unknown row (CR, prompt, visible part, erase, move right); asking the terminal for the row would stall 500ms on a pipe or lk.autorun
    - lib/io: a read with a timeout, so a full-screen program (top, a pager) is one loop with no reader threads and can end without a key
    - the terminal's size through the io handle (console, telnet NAWS, serial query); platform_console_size() is global and would answer for the wrong terminal over telnet
    - a key to bytes encoder in lib/term, the inverse of term_keys_feed(), out of pc's kbd_decode.c; for amiga and USB HID keyboards too
    - lib/gfxconsole on term_emu (it has a private one-sequence parser); needs a font call that draws the background as well
    - decode CSI u and modifyOtherKeys (tmux, kitty); term_out calls for insert/delete line, reverse index and scroll by n, which term_emu already draws
    - irc over telnet: a raw output path in app/telnetd [branch: console-output-serialization]
    - irc: nick lists and tab completion, so quits and nick changes land in the right channels; multiple servers; /reconnect; timestamps
    - app/irc with lib/term and their tests is ~64KB on the cortex-m projects that use virtual/minip.mk
    - double width code points count as one column (lineedit, scrollback wrap)
- INCBIN: users must list the files in MODULE_SRCDEPS by hand (fat test lists 2 of 4)
- lib/libc/string: asm memcpy/memmove/memset for arm64, riscv and x86, general registers only (baseline: `string bench`)
    - generic C memcpy/memmove fall back to a byte loop when src and dst are mutually misaligned
    - build check that the string routines use no FP/SIMD/vector registers [branch: stringbench], slim it before landing (.S objects only, or only with ASM_STRING_OPS)

## Filesystems

- FAT: shared cluster extend/shrink helper so dir code can reuse it (file.cpp TODO)
- FAT: remove of a cached file under a different case spelling returns ERR_BUSY
- 9p: v9fs unit test always skips in CI (no -f); v9p_tests is console only
- 9p: optimize buffer creation per transaction
- ext2 tests not in CI
- ext4 read support [PR #303]

## Networking (minip)

- socket-style udp receive (udp_listen is callback-only; dup check / insert race)
- tx checksum offload (rx flags exist; tcp.cpp has `|| true`)
- per-interface dhcp vs static hook (netif_registration_callback "TODO: make this overridable")
- tcp: data in FIN_WAIT_1/2 is dropped, and the FIN taken without a look at its sequence
- tcp: data on the ack that ends a passive handshake is dropped, and comes with the peer's retransmit
- tcp: no SACK; simultaneous open is reset; a SYN on an established connection gets no challenge ack
- tcp: challenge acks are not rate limited; nothing limits how long a peer with a closed window can keep a socket that was closed
- run-tcp-stress.py is x86 only and not in CI
- ipv6 [#289]

## Build system

- Prefix toolchain vars ARCH_CC etc (engine.mk TODO); there is no CXX or AR
- arch/x86/rules.mk cc-option probe runs before LK_CC is set, x86-32 loses -fno-stack-protector
- gcc LTO ($(error) today)
- riscv: no -mgeneral-regs-only equivalent; arm32 relies on the default soft abi
- .cpp -> .cc? (94 .cpp files, .cc rules already exist)
- clang CI never sets WERROR
- Linker tables: registration sections (apps, commands, lk_init, fs_impl) are orphans found via __start_/__stop_, placed by each linker's heuristics
    - put them in `.lk_table.<name>.<key>` input sections, start/end markers as zero length arrays in `.0`/`.9`, one `KEEP(*(SORT_BY_NAME(.lk_table.*)))` rule per arch script (or a shared INCLUDE)
    - new tables need no script edits; lk_init could sort by level at link time
- riscv clang+lld builds with -fPIE for the undef-weak workaround (engine.mk), fixed in LLVM 17; dropping it makes the tables read-only and removes the GOT

## Github / CI

- Fold scripts/uefi_unittest.exp (arm64 uefi_load test, clang workflow only) into the regular boot test run
- run-ext2-tests.py and run-rofs-tests.py not in CI
- github-ci-rust.yml does not build qemu-virt-riscv32-supervisor-test (USE_RUST=1 boots and passes ut all on QEMU 11.1)
- github-ci-clang.yml does not build qemu-virt-riscv32-supervisor-test
- Reproducible builds [#447]
- PGO evaluation [#387]

## Testing

- Split the unit tests into ones that touch the hardware and generic algorithmic ones
    - everything still compiles on every architecture where it makes sense; hardware ones (kernel, arch, atomics, libc string, heap, flash, timing) also run on each unique cpu or board; generic ones (fat, ext2, rofs, partition, cmdline, irc, lib/term, most of libcpp and lktl) only need to run on the big qemu targets
    - keep minip with the hardware ones: its limits scale with the pktbuf pool, so small boards take different paths
    - not keyed on LK_EMBEDDED alone (it also covers zynq); it can pick the default, with a make variable to override
    - module.mk matches `test` with findstring, so an option named e.g. `test_generic` would also turn on `test`
    - open: how to compile the generic ones for small boards whose flash cannot hold them (build without linking, or one big cortex-m project with all of them)
    - on stm32f746g-disco test modules are ~440KB before linking in a 643KB image, fs ones ~130KB; fat_ram needs 2.5KB of shell stack, bio 1.7KB
- lib/norfs/test unreachable
- fibo and mem_test could be unit tests; disktest console only

## Docs

- DEBUG_ASSERT / ASSERT / dprintf levels / LK_DEBUGLEVEL blurb

## Platforms / ports

- Redo the usb device stack (dev/usb, 2008 vintage); what is known to be wrong with it:
    - CLEAR_FEATURE(ENDPOINT_HALT) and a repeated SET_CONFIGURATION are acked without resetting the data toggles, so the next packet can get lost; SET_FEATURE(ENDPOINT_HALT) and endpoint GET_STATUS do nothing. Needs a halt call in dev/usbc.h
    - unknown descriptors are left unanswered, a 5s timeout at the host unless the controller driver stalls them like dwc2 does
    - requests it has answered still go to the class callbacks (SET_CONFIGURATION, GET_STATUS, ...), and cdcserial answers again
    - answers a device qualifier on full speed only controllers, which makes linux warn about the speed
    - cdcserial_read() queues a write; device class 0xff on the stm32f7 targets keeps linux from binding interface drivers
- stm32f7: make stm32f746g-disco the cortex-m test board, with register level drivers in place of the 2015 ST HAL
    - tcp does ~5MB/s each way on a 100Mbit link: 2 segments in flight (TCP_TX_MAX_PKTBUFS) with a 64 pktbuf pool
    - every 4th or so of a burst of connects waits a second for its SYN to be repeated, with an accept backlog of 4
    - run-tcp-stress.py only starts qemu guests: let it run its client scenarios against a board
    - host mode for dev/usb/dwc2, and its high speed side (OTG_HS with the ULPI phy)
    - sd card detect is only looked at on a probe; gpt_publish() and partition_unpublish() take 600 bytes of stack each
    - uart, gpio, rcc, flash, sdram, ltdc off the HAL last; stm32746g-eval2 needs a run on the board
    - code runs from the ITCM flash alias, which bypasses the icache: measure it against the AXI one
- Find an M55 board (mps3 an547 under qemu covers the core)
- VAX / SPARC: roll into mainline or not?
- Cortex-R5 [#516], msm8916 [#405]

## Quickie

- 

## Recently landed

- ~~SD/MMC stack: card core with fake host tests, generic SDHCI driver (PIO, ADMA2, UHS, HS400ES), P550 eMMC and SD slot, `-D`/`-E` card images in do-qemux86 and do-qemuriscv (docs/sdmmc.md)~~
- ~~bio_read/bio_write past 4GB: the block number was computed in 32 bits, so bcache users (FAT, ext2) wrapped to the start of the device~~
- ~~clang LTO on cortex-m; PendSV assert that only fires on real hardware; UP arm64 spin_trylock~~
- ~~tcp server fixes: checked resets, repeated SYNs, SYN in TIME_WAIT [#580], accept queue, window probes, keepalives answered; run-tcp-stress.py with the host's TCP as the client; e1000 ring and virtio-net checksum fixes it turned up~~
- ~~Fail the link when the image outgrows its ROM: `ROMSIZE` check in `arch/arm/system-twosegment.ld` and `arch/riscv/linker-twosegment.ld`~~
- ~~rand() replaced: xoshiro128++ seeded from a ChaCha20 generator (arc4random, getentropy), entropy from RDSEED/RDRAND, FEAT_RNG, Zkr, device tree, virtio-rng; C++ `<random>` subset, rust lk::rand (docs/random.md)~~
- ~~lib/gfx builds only the formats its display drivers name in GFX_FORMATS (every one with tests); one format skips the dispatch and is ~5KB instead of ~13KB on arm64~~
- ~~lib/gfx in C++ behind its C API: per-format ops tables from templates, unit tests, `gfx bench`, copyrect/clip/line/blend fixes, ARGB blend onto any format, gfx_draw_mono_bitmap(); lib/font draws a glyph in one call and gfxconsole flushes once per print~~
- ~~One atomics convention: C11 `_Atomic` in C, `std::atomic` in C++, `<stdatomic.h>` usable from both (docs/atomics.md); legacy arch/atomic.h API removed (its cmpxchg stub with it) [#277]; 68000/386 on lib/atomic_fallback~~
- ~~VGA 256 colour modes and a Tseng ET4000 driver for CPU=legacy (`vga` command, lib/gfx framebuffer, clock measurement); run on a real ET4000~~
- ~~Legacy PC (386/486, CPU=legacy): 386 cpu fixes, x87 with IRQ13, pic/kbd/cmos/serial fixes, ISA probe report, IDE with CHS, ISA DMA, read only floppy; x86-legacy boot test; run on a real 386 (docs/legacy_pc.md)~~
- ~~pc panic shell also on the screen and PS/2 keyboard~~
- ~~libc string unit tests; `string bench` against the generic C~~
- ~~`gic` console command: handler, state and routing of every SGI/PPI/SPI/LPI~~
- ~~GICv3 ITS and LPIs: PCI MSI/MSI-X on a GICv3 (TCG and KVM vgic-its), gic_its unit test, arm64-gicv3 boot config~~
- ~~GICv2m frames in the GIC driver, PCI MSI routed through the device tree msi-map; INTx through interrupt-map with the bridge swizzle; prefetchable PCI windows~~
- ~~origin/wip/msi is superseded by the above; delete it~~
- ~~do-qemum68k -N takes its argument~~
- ~~virtio-pci maps BARs rounded to pages, so 16K/64K page arm64 boots with PCI virtio~~
- ~~MSI-X refuses unassigned or unreachable BARs, masks the table while rewriting it, maps with sub-page BAR alignment~~
- ~~do-qemuriscv -N takes its argument~~
- ~~virtio-net uses the 12 byte header on modern (VERSION_1) transports, so virtio-net-pci works~~
- ~~qemu-virt-arm MSI only with a GICv2m frame from the FDT (GICv3 falls back to INTx), vector bitmap within MAX_INT~~
- ~~MSI-X table/PBA mapped by entry count, with full BIR and table-size masks~~
- ~~merged the lkuser side branch: lk::ref_ptr, kill signal and interruptible waits (arm64/riscv end killed user threads at return to user), lib/fs/rofs + rofs/embed~~
- ~~riscv32 supervisor mode with sv32 paging and user aspaces (qemu-virt-riscv32-supervisor-test); riscv oneshot timer interval multiplied in 64 bits~~

- ~~delete dev/driver.c and lib/libc/test/a.out~~
- ~~fix MOUDLE_OPTIONS typo in lib/fixed_point/rules.mk~~
- ~~drop stale lib/partition include + dep from dev/virtio/block~~
- ~~arm64 WITH_KERNEL_VM := 1~~
- ~~remove stale "LK_DEBUG=0 has no console" workflow comments and fix run-qemu-boot-tests --timeout help text~~

- ~~docs pass: README front page, docs index, getting started out-of-tree build, threading/blocking/VMM docs checked against the code~~
- ~~clang and ld.lld from one LLVM install, LTO stops on a mismatch; riscv .got out of .data so the registration orphans stay in the image~~
- ~~port_tests two_threads_basic flake (second reader opened after the first broadcast write); port reads of a destroyed writer return ERR_CANCELLED, multi-packet writes wake one reader per packet~~
- ~~one arch mmu contract (map/unmap/query/protect) on every arch, arch_mmu_protect, positive R/W/X flags [#356]~~
- ~~x86 frees emptied page tables after the shootdown; arm32 SMP (per-cpu TTBR1, irq flag, user aspace isolation)~~
- ~~backtraces with symbols (lib/backtrace, lib/symtab)~~
- ~~minip rework (pktbuf, netstack thread, tcp queues, dns)~~
- ~~GPT partitions (lib/partition, not lib/ptable) + bio partdump~~
- ~~AHCI + async bio~~
- ~~x86 tlb shootdown; generic IPI cross calls (mp_sync_exec, mp_sync_exec_cpus)~~
- ~~arm64 percpu struct + cycle counter~~
- ~~remove the old DRIVER/DEVICE class model~~
- ~~remove or1k, microblaze~~
- ~~read/write FAT incl. dir growth; m68k 68040 mmu~~
- ~~rust for arm64 / x86-64 / riscv32 / riscv64~~
- ~~do-qemu bash arrays; buildall -u; run-qemu-boot-tests --ubsan + UBSAN workflow~~
- ~~FAT image tests in CI; kernel/init.h; KERNEL_ASPACE_* defaults gone~~
- ~~C++ RAII interrupt guard (AutoInterruptSave)~~
- ~~PC platform_halt reboot/shutdown hooks~~
- ~~x86 on-demand fpu context switching (lazy save removed, always eager now)~~
- ~~HiFive Premier P550; pico2 ARM side; dwc8250 shared uart~~
- ~~clang + LTO; V=1; MODULE_OPTIONS test; actions/* on current majors~~
- ~~user aspaces on arm64/riscv; riscv range walker + large pages + Svvptc~~
- ~~cherry pick ubsan fixes from PR 412~~
