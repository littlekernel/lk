# Testing LK

[AGENTS.md](../AGENTS.md) has the rules for writing a test. This document covers running
them: the boot test runner and its architecture variants, driving a target with
`lk.autorun`, and the benchmarks and operator tools that sit beside the unit tests.

## Unit tests

`lib/unittest` is the unit test framework. Tests are auto-discovered and run with `ut all`
on the command line shell, or at boot via the `lk.autorun` kernel command line variable.
Each lives next to the code it exercises, in a `test/` submodule:

- `kernel/test/` covers the thread, mutex, semaphore, event and port primitives, cross cpu
  timer cancellation and event clearing, plus the platform clock invariants.
- `arch/test/` covers MMU and FPU context switching.
- `arch/arm/arm-m` is covered by the `platform/mps2` targets, which run the suite on a
  Cortex-M3, M4, M7, M33 and M55 under QEMU. The other cortex-m projects in the tree are
  build-only: they have no way to run a script at boot or to exit the emulator afterwards.

## Running the suite under QEMU

`scripts/run-qemu-boot-tests.py` builds a project, boots it with `ut all` as its autorun
script and checks the result:

```bash
# Run all unit tests for ARM64 architecture
./scripts/run-qemu-boot-tests.py --arch arm64

# For all architectures
./scripts/run-qemu-boot-tests.py

# The cortex-m targets are per core generation rather than per architecture:
# arm-m3, arm-m4, arm-m7, arm-m33 and arm-m55, running on the MPS2/MPS3 boards
./scripts/run-qemu-boot-tests.py --arch arm-m55

# x86 has machine/firmware/cpu variants alongside the default q35 ones: x86-i440fx,
# x86-64-i440fx, x86-64-uefi, x86-64-xapic (no x2apic) and x86-legacy (the CPU=legacy
# build on an ISA-only 486). m68k is also covered. See --help for the full list.
./scripts/run-qemu-boot-tests.py --arch x86-64-uefi

# The other page table geometries: arm64 with 16K and 64K pages, riscv64 with sv39,
# riscv32 in supervisor mode with sv32 (qemu-virt-riscv32-supervisor-test)
./scripts/run-qemu-boot-tests.py --arch arm64-16k --arch arm64-64k --arch riscv64-sv39 --arch riscv32-sv32

# arm64 on a GICv3 with the virtio devices on PCI (the default arm64 runs are GICv2 with
# virtio-mmio), which is the configuration that exercises redistributors and PCI MSI
./scripts/run-qemu-boot-tests.py --arch arm64-gicv3

# Raise the per-architecture timeout for longer suites. The defaults (90s, 120s for
# x86-64-uefi) are hang detectors, not performance targets; see the table in the script.
./scripts/run-qemu-boot-tests.py --arch arm64 --timeout 600

# Build with UBSAN=1 and fail if the run reports any undefined behavior.
# This is what .github/workflows/github-ci-ubsan.yml does for the qemu projects;
# UBSAN is a runtime sanitizer, so compiling with it and never booting finds nothing.
./scripts/run-qemu-boot-tests.py --arch arm64 --ubsan
```

## Running a script at boot (`lk.autorun`)

If `app/shell` is in the build, the shell app looks for an `lk.autorun` kernel command line
variable and runs its value as a shell script before dropping into the interactive shell.
This is the preferred way to drive a target from a host script: start QEMU and tell it what
to run, rather than adding a new command line variable per scenario.

```bash
# spaces encoded as '+', which avoids needing to quote anything along the way
scripts/do-qemuarm -6 -A 'lk.autorun=sleep+5;ut+all;poweroff'

# real spaces work too: the do-qemu* wrappers quote the value and lib/cmdline unquotes it
# (don't add the quotes yourself, they'd end up quoted a second time)
scripts/do-qemuarm -6 -A 'lk.autorun=sleep 5; ut all; poweroff'
```

- `+` decodes to a space in both forms, `++` decodes to a literal `+`.
- Commands are separated with `;` or newlines (`\n` in the quoted form), same as any other
  console script.
- Ending the script with `poweroff` makes QEMU exit once the script is done, which is how
  `scripts/run-qemu-boot-tests.py` drives its runs. Note `poweroff` is only registered when
  `LK_DEBUGLEVEL > 1` (i.e. the default `LK_DEBUG=2`).
- The script is capped at 511 bytes. On PC targets `platform/pc` copies the multiboot command
  line into a 256 byte buffer, which caps the *entire* command line there.
- The script runs on the shell app's thread, whose stack size can be overridden with
  `SHELL_STACK_SIZE` (`DEFAULT_STACK_SIZE` by default, ×4 under `UBSAN=1`). Commands like
  `ut all` run close to the default stack size, so keep large buffers in tests on the heap,
  not the stack. This is tightest on cortex-m, where `ARCH_DEFAULT_STACK_SIZE` is 1KB. The bio
  and FAT suites do not fit in that, needing about 2.5KB, so a cortex-m target whose `-test`
  project includes `project/virtual/fs.mk` has to raise `SHELL_STACK_SIZE`, as
  `target/stm32f746g-disco` does.

## Filesystem tests against a real disk image

The image based FAT, ext2 and rofs tests need a disk attached, so each has a host-side
runner (`scripts/run-fat-tests.py`, `run-ext2-tests.py`, `run-rofs-tests.py`) that builds the
images, boots QEMU with one and verifies the result afterwards. See the Tests section of
[fs.md](fs.md).

## TCP stress against a real client

`tcp_tests` runs over loopback and frames that it injects itself. `scripts/run-tcp-stress.py` puts
the TCP stack of the Linux host on the other end: it boots `pc-x86-64-test` under KVM on a tap and
works through short connections, half closes, resets, packet loss, reused ports and hand made
frames against the servers in `app/inetsrv`, then checks that nothing is left behind. It takes
under a minute and does not need root, but does need KVM and unprivileged user namespaces, so
it is not part of CI. Run it after changing `lib/minip` or a network driver.

```bash
./scripts/run-tcp-stress.py                             # everything, on virtio-net
./scripts/run-tcp-stress.py --nic e1000e --nic e1000    # other network cards
./scripts/run-tcp-stress.py --only sequential --scale 20    # one scenario, for longer
```

## Benchmarks and operator tools

These measure cycle counts or need arguments, so they have no pass/fail criterion and are
not unit tests. They are run through the shell.

- `app/tests/` holds `bench`, `cache_tests`, `clock_tests`, `fibo`, `mem_test` and
  `thread_tests`.
- `app/stringtests` is `string bench`, which times the linked libc string routines against the
  portable C in `lib/libc/string`, compiled into the app under `generic_` names so the baseline
  survives an architecture replacing them. Another implementation is one line in its `ops` table.
  Correctness of the linked routines is `ut libc_string_tests` (`lib/libc/test`).
- `gfx bench [w h]` (`lib/gfx`, in any build with a display or not) times the drawing primitives
  on offscreen surfaces of every format. Its clear, scroll and copy columns are mostly
  `memset`/`memmove`, so it also shows string routine changes in a real workload. Correctness is
  `ut gfx_tests`.
- The timer stress tests in `kernel/test/timer_tests.c` run for 100ms each under `ut all` on
  SMP builds. `timer_stress [seconds per test] [wait|sleep|poison|periodic]` runs them for
  longer; their races need real parallelism, so run it under KVM or on bare metal.

## Pixel formats in a test build

`lib/gfx` builds only the pixel formats named in `GFX_FORMATS`, which display drivers add to
in their `rules.mk` (`GFX_FORMATS += RGB_565`); with none named, or `ALL`, it builds every
one. `lib/gfx/test` adds `ALL`, so a build with tests (`WITH_TESTS=true`, which
`project/virtual/test.mk` sets) that has `lib/gfx` in it builds and tests every format, while
a build without tests keeps only its drivers' formats, and with a single one the calls skip
the per-format dispatch. `gfx bench` prints "not built" for the rest.
