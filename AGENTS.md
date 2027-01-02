# LK Kernel Development Guide

LK is a small, SMP-aware embedded OS kernel designed for supervisor mode on diverse 32/64-bit architectures. It's used extensively in embedded systems, including Android bootloaders. Written primarily in C and assembly, with a limited C++ subset: `lib/libcpp` provides a curated portion of the C++17 standard library (see `lib/libcpp/include/` for the authoritative list), built with no exceptions, no RTTI, and no dynamic containers. `lib/lktl` is LK's own header-only C++ library (namespace `lk`: the intrusive list, `auto_call`, `function`, `function_ref`, `ref_ptr`); `lk/cpp.h` holds the `DISALLOW_*` macros.

## Architecture Overview

### Hierarchical Build System

LK uses a 4-layer modular build system:

1. **Project** (`project/*.mk`) - Top-level configuration defining which modules to include
   - Example: `project/qemu-virt-arm64-test.mk` lists `app/shell` and `lib/uefi`, then pulls in
     the shared `project/virtual/{test,fs,minip}.mk` fragments and the board's `project/target/*.mk`
   - Projects include other project fragments: `include project/virtual/test.mk`

2. **Target** (`target/<board>/rules.mk`) - Board-specific configuration combining platform + hardware details
   - Defines memory layout: `MEMBASE`, `MEMSIZE`, `KERNEL_BASE`
   - GPIO configs, peripheral addresses for specific boards

3. **Platform** (`platform/*/`) - SOC/system-level support (qemu-virt, mps2, stm32f4xx, etc.)
   - Hardware initialization, device tree handling, platform-specific drivers

4. **Architecture** (`arch/*/`) - CPU-specific low-level code (arm64, riscv, x86, etc.)
   - MMU setup, exception handling, context switching, spinlocks

### Module System Pattern

Every component is a module with a `rules.mk` file:

```make
LOCAL_DIR := $(GET_LOCAL_DIR)
MODULE := $(LOCAL_DIR)

MODULE_SRCS += \
    $(LOCAL_DIR)/foo.c \
    $(LOCAL_DIR)/bar.c

MODULE_DEPS += \
    lib/libc \
    kernel

MODULE_OPTIONS := extra_warnings  # Enables stricter compiler flags

include make/module.mk
```

**Key points:**

- `MODULE := $(LOCAL_DIR)` is required - sets module name to directory path
- `MODULE_DEPS` creates dependency tree, automatically included in build
- `MODULE_WEAK_DEPS` lists modules whose headers this one uses only under `#if WITH_<MODULE>`
  (e.g. `lib/bio` uses `lib/partition` only when it is in the build). It records the
  dependency without pulling the module in; a module may not appear in both lists.
- `MODULE_OPTIONS`: `extra_warnings` adds strict checks; `float` compiles the module with FPU
  codegen and defines `LK_FLOAT_TU=1` (headers key off it); `test` adds `<module>/test` as a
  submodule when `WITH_TESTS` is true
- Module include paths auto-added: `$(MODULE)/include/` becomes available globally
- Always use `$(LOCAL_DIR)` prefix for source paths
- Must `include make/module.mk` at end of `rules.mk` to finalize the module definition
- All MODULE_* variables are cleared after inclusion, preventing leakage between modules
- A module may also have a `late.mk`, which `engine.mk` includes once every module's
  `rules.mk` has been parsed, for acting on a variable other modules add to whatever order
  they were parsed in (`lib/gfx/late.mk` turns `GFX_FORMATS` into `GFX_FORMAT_ENABLE_*`
  defines). It is not a module definition: no `MODULE_*` variables, no
  `include make/module.mk`. See `docs/source_tree_structure.md`.
- Modules are built as separate ELF .o files and linked into the final kernel image
- Modules that include any `std::` header must declare `MODULE_DEPS += lib/libcpp` (see `dev/bus/pci/rules.mk`)
- Modules commonly export their include name space that matches the name of the module.
  - i.e. `lib/foo` exports the include path `lib/foo.h` with any additional headers under `lib/foo/`.

## Critical Build Patterns

### Building Projects

```bash
# Build specific project (creates build-<project>/ directory)
make qemu-virt-arm64-test

# Or just use project name as target
make PROJECT=qemu-virt-arm64-test

# Override heap implementation
make qemu-virt-arm64-test LK_HEAP_IMPLEMENTATION=cmpctmalloc

# Debug builds (default LK_DEBUG=2, set to 0 for release). LK_DEBUG must be 0-3 and also
# works from the environment, so through every script (LK_DEBUG=0 scripts/do-qemuarm).
# Code sees it as LK_DEBUGLEVEL. A bare DEBUG is rejected on the command line or in a
# makefile and ignored with a warning in the environment, since the name is common for
# other tools.
make qemu-virt-arm64-test LK_DEBUG=0

# Build with Clang compiler
make qemu-virt-arm64-test TOOLCHAIN=clang

# Build with Clang compiler and LLVM LLD linker. Target tools are LK_CC, LK_LD, LK_OBJDUMP,
# LK_OBJCOPY, LK_CXXFILT, LK_SIZE, LK_NM and LK_STRIP; bare CC, LD etc. are ignored in the
# environment and rejected on the command line or in a makefile.
make qemu-virt-arm64-test TOOLCHAIN=clang LK_LD=ld.lld

# Build with Clang + LTO (thin or full; requires ld.lld, which is picked by default)
make qemu-virt-arm64-test TOOLCHAIN=clang LTO_MODE=thin
make qemu-virt-arm64-test TOOLCHAIN=clang LTO_MODE=full

# Clean specific project.
# Add a 'clean' target to the end of the command line.
# Either select the project name or use the PROJECT variable.
make qemu-virt-arm64-test clean

# Clean everything
make spotless

# Build all projects (for CI/verification)
scripts/buildall -q -e -r  # quiet, warnings-as-errors, release builds
scripts/buildall -c -q     # build all with Clang
scripts/buildall -l -q     # build all with Clang + LLD
scripts/buildall -e -d     # also fail on undeclared module header deps (what CI runs)
scripts/buildall -D 0 -u   # build one specific config: LK_DEBUG=0 with UBSAN=1
```

Output will be written to buildall.log. To run the build with full output during the build, omit the -q flag.

Note `buildall` assigns `LK_DEBUG` and `UBSAN` itself, so setting them in the environment
has no effect on it. Select the configuration with flags instead: `-D <level>` builds exactly
that debug level (repeatable), `-r` adds a `LK_DEBUG=0` pass on top of the default one, and
`-u` turns on UBSAN. Build directories are suffixed accordingly (`-release`, `-ubsan`),
so several configurations can coexist in one tree.

The file local.mk is silently included if it exists in the root directory. Additional variables can be defined in this file to customize the build instead of needing to pass them on the command line.

Because the inclusion is silent, it applies to test runs too, and nothing on the command
line hints that it is in play. A `local.mk` setting `TOOLCHAIN`, `WERROR`, `LK_DEBUG` or
`LK_HEAP_IMPLEMENTATION` changes what `scripts/buildall` and
`scripts/run-qemu-boot-tests.py` actually exercise, which is a common reason a local result
disagrees with CI. The customary `?=` form only wins where nothing else sets the variable,
so a single file can affect one pass and not another: `buildall` sets `TOOLCHAIN=gcc` in
the environment for its gcc pass, which a `TOOLCHAIN ?= clang` in `local.mk` yields to
(a `:=` there would not), while its clang pass keeps whatever else the file sets.

Set `IGNORE_LOCAL_MK=1` to skip the file entirely, either on the command line or in the
environment, so a build depends only on the arguments it was given:

```bash
make qemu-virt-arm64-test IGNORE_LOCAL_MK=1
IGNORE_LOCAL_MK=1 ./scripts/run-qemu-boot-tests.py --arch arm64
IGNORE_LOCAL_MK=1 scripts/buildall -q -e
```

Use it before reproducing a CI failure, bisecting a build break, or concluding that a
project builds clean. The scripts do not set it themselves, because `local.mk` is also
where a toolchain prefix may live and skipping it would break a tree that depends on one;
pass such settings explicitly alongside it. When reporting a build or test result, say
which toolchain and flags actually applied rather than which ones were typed.

### Rust support (`USE_RUST=1`)

Rust is opt-in per project. Projects that support it (`qemu-virt-riscv64-test` is one) take
`USE_RUST=1` on the make command line, or in the environment of a do-qemu* script, and link
the crates under `rust/` into the kernel. `docs/rust.md` lists the projects, the toolchain
it needs and the per-architecture target spec.

### Build output

Output goes to `build-<project>/`: `lk.elf` and `lk.bin`, the generated `config.h`, the
disassembly in `lk.elf.lst`, `lk.elf.sym`, `lk.elf.map`, `compile_commands.json`, and one
`<module>.mod.o` per module under the module's source path. `docs/getting_started.md` lists
every artifact.

`BUILDROOT` moves those directories somewhere else, such as a local disk when the tree
lives on a network share. Set it in the environment and every script follows it
(`BUILDROOT=/scratch/lkbuild scripts/buildall -q -e`). The scripts read it only from the
environment: a `BUILDROOT` on the make command line, or set with `:=` in `local.mk`, moves
make's output but not where the scripts look for it. The launchers, `.exp` drivers and
flashing scripts also honor an exported `BUILDDIR_SUFFIX`, the same way make does; `buildall`
sets its own per pass, and `check-module-deps.py` scans every `build-*` directory.

### Running under QEMU

Scripts in `scripts/` launch QEMU with appropriate flags:

```bash
# ARM64 (4KB pages)
scripts/do-qemuarm -6

# ARM64 with 64KB pages
scripts/do-qemuarm -6 -P 64k

# ARM64 with KVM/HVF acceleration (only if on ARM64 host)
scripts/do-qemuarm -6 -k

# Cortex-M, on the MPS2/MPS3 boards: an385 (M3), an386 (M4), an500 (M7),
# an505 (M33), an547 (M55). See platform/mps2/README.md.
scripts/do-qemuarm -B an385
scripts/do-qemuarm -B an547

# RISC-V 32-bit in machine mode
scripts/do-qemuriscv

# RISC-V 64-bit in supervisor mode and paging
scripts/do-qemuriscv -6S

# x86-32
scripts/do-qemux86

# x86-64
scripts/do-qemux86 -6

# x86-64 with KVM acceleration (only if on x86-64 host)
scripts/do-qemux86 -6 -k

# With various devices (disk, network, display)
scripts/do-qemux86 -6 -n -d disk.img -g

# With an SD card or an eMMC on a PCI SDHCI controller (x86 and riscv scripts; see docs/sdmmc.md)
scripts/do-qemux86 -6 -D sd.img -E emmc.img
```

The do-qemu* scripts auto-build before launching QEMU, with the platform's default heap
(`dlmalloc` on qemu-virt and pc). `do-qemuarm` and `do-qemuriscv` take `-c` for cmpctmalloc
and `-M` for miniheap; those letters mean other things in the x86 and m68k scripts.

### Running all unit tests

```bash
./scripts/run-qemu-boot-tests.py --arch arm64      # one architecture
./scripts/run-qemu-boot-tests.py                   # all of them
./scripts/run-qemu-boot-tests.py --arch arm-m55    # cortex-m is per core: arm-m3/m4/m7/m33/m55
./scripts/run-qemu-boot-tests.py --arch arm64 --timeout 600   # default 90s is a hang detector
./scripts/run-qemu-boot-tests.py --arch arm64 --ubsan         # UBSAN=1, fail on any report
```

`--help` lists every `--arch`. Beyond one per architecture there are x86 machine, firmware
and cpu variants (`x86-64-uefi`, `x86-64-i440fx`, `x86-legacy`, ...), the other page table
geometries (`arm64-16k`, `arm64-64k`, `riscv64-sv39`, `riscv32-sv32`) and `arm64-gicv3` (GICv3
with virtio on PCI). `docs/testing.md` describes what each covers.

The image based filesystem tests have their own runners, which build disk images, boot QEMU
with one attached and verify the result from the host: `scripts/run-fat-tests.py`,
`scripts/run-ext2-tests.py` and `scripts/run-rofs-tests.py`. See the Tests section of
`docs/fs.md`. `scripts/run-tcp-stress.py` runs a real Linux TCP client against `lib/minip` under
KVM; see `docs/testing.md`.

### Running a script at boot (`lk.autorun`)

If `app/shell` is in the build, the shell app runs the value of the `lk.autorun` kernel
command line variable as a shell script before dropping into the interactive shell. This is
the preferred way to drive a target from a host script — start QEMU and tell it what to run,
rather than adding a new command line variable per scenario.

```bash
scripts/do-qemuarm -6 -A 'lk.autorun=sleep 5; ut all; poweroff'
```

- Commands are separated with `;`. The do-qemu* wrappers quote the value, so don't add quotes
  of your own; `+` also decodes to a space and `++` to a literal `+`.
- Ending the script with `poweroff` makes QEMU exit once it is done. `poweroff` is only
  registered when `LK_DEBUGLEVEL > 1` (i.e. the default `LK_DEBUG=2`).
- The script is capped at 511 bytes, and on PC targets the *entire* command line at 256.
- `docs/testing.md` has the rest: the encoding, newlines, and the shell thread's stack size.

## Code Conventions

### Commit Message Style

Commit messages follow Linux kernel style using square-bracket prefixes to identify the affected subsystem(s):

```text
[module][submodule] short description

Optional longer body.
```

Examples from the repository:

- `[lib][fdtwalk] fix unaligned FDT memory reservation`
- `[arch][test] make arch/test follow the unit test pattern`
- `[bio][disktest] extend the test to use multiple blocks`
- `[platform][zynq] Check for CFI buffer allocation failure`

For in-progress (WIP) work on a branch that is intended to be collapsed or merged eventually, a `WIP` prefix is acceptable:

- `WIP [fs][fat]: add mkdir support and tests`

### Keeping documentation current

A change that alters behavior, an API, a build variable, a script flag, a command or where
files live updates the prose that describes it in the same commit. That prose lives in more
places than the obvious one:

- `README.md`, this file, and `docs/*.md`
- per-component READMEs (`lib/uefi/README.md`, `platform/mps2/README.md`,
  `target/*/README.md`, ...)
- header comments, module comments and test descriptions
- `--help`/usage text of the scripts

Search for the old name, flag or path with `rg` across the whole tree rather than trusting
memory of where it is mentioned, and re-read the surrounding text for statements the change
made false; appending a new paragraph is not enough. A new document gets a line in
`docs/index.md`. Finished or abandoned work moves within `docs/todo.md` following the rules
at the top of that file.

Docs and comments describe the code as it is. The story of a change (what was broken, what
it used to do) belongs in the commit message, not in a comment or doc.

Keep this file under 32 KiB (`wc -c AGENTS.md`): some agent harnesses truncate it there.
Rules stay here; longer reference material goes in `docs/` behind a one-line pointer.

### Style enforced by `.clang-format`

- **4 space indentation**, no tabs, no trailing whitespace
- **Pointer alignment right**: `void *ptr` not `void* ptr`
- **K&R braces**: `if (x) {` not `if (x)\n{`
- **Header guards**: Always use `#pragma once` (never `#ifndef` guards)
- Short if/loops allowed: `if (foo) return;` is acceptable
- 100 Column soft limit (line breaks preferred before 100 chars)

### Compiler Warnings

- Base flags: `-Wextra -Wall -Werror=return-type -Wshadow -Wdouble-promotion`
- C-specific: `--std=gnu11 -Werror-implicit-function-declaration -Wstrict-prototypes -Wwrite-strings`
- C++: `--std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics -nostdinc++`
  - `-nostdinc++` keeps the host toolchain's C++ headers out of the build; `std::` headers come from `lib/libcpp` only
- All code compiled with `-ffreestanding` (no hosted environment assumptions)
- `MODULE_OPTIONS := extra_warnings` adds `-Wmissing-declarations -Wredundant-decls`
- When compiling with WERROR=1, all warnings are treated as errors.

### Common Patterns

#### Error codes

- Functions return `status_t` (int) with 0 for success, negative for errors
- If a function needs to return data, it takes an output pointer and returns status: `status_t foo(int arg, int *out)`
- If a function needs to return a positive value on success, it returns that directly and uses negative for errors: `int count = count_items(); if (count < 0) { /* handle error */ }`
- Error codes are defined in `top/include/lk/err.h` (e.g. `ERR_NOT_FOUND`, `ERR_NO_MEMORY`, etc.) and are negative integers.

#### Intrusive lists

`lk/list.h` is the doubly linked list used throughout the kernel: `struct list_node` embedded
in the object, the head is itself a node, `containerof()` gets back to the object. C++ classes
derive from `lk::list_hook<>` and use `lk::list<T>` / `lk::list_view<T>` from `lktl/list.h`
(module `lib/lktl`) instead of embedding a node: `containerof()` is `offsetof()`, which is
undefined for a non-standard-layout class (virtuals, mixed access). `LK_LIST_MEMBER_TRAITS`
covers C structs. See `docs/list.md`.

#### Atomics

C uses `_Atomic(T)` with the `atomic_*_explicit()` functions from `<stdatomic.h>`, C++ uses
`std::atomic<T>`. A header shared with C++ spells the type `_Atomic(T)` and uses only the free
functions; `lib/libc`'s `<stdatomic.h>` maps it onto `std::atomic<T>` for C++, with the same
layout and the implicit seq_cst conversion and operators deleted. Raw `__atomic_*` builtins are
for memory that is not an atomic object (page table entries, bitmaps, device-shared memory).
Always pass the memory order. gcc's C `atomic_fetch_add()` on an atomic pointer counts bytes, not
elements, so don't use it. Cores without atomic instructions (armv6-m, 68000/68010, 386) get the
library routines from `lib/atomic_fallback`. See `docs/atomics.md`.

#### Callbacks in C++

`lk::function_ref<R(Args...)>` (`lktl/function_ref.h`) is the parameter type for a callback the
callee only uses before it returns; it borrows the callable, two words, no size limit.
`lk::function<R(Args...)>` (`lktl/function.h`) owns its callable inline, two words by default, for
a callback that is stored; never store a `function_ref`. Neither touches the heap. A small loop in
the same translation unit stays smaller as a template than through either. `lk::method<&T::m>(obj)`
(`lktl/method.h`) binds a method with its object for either, and `lk::method_cookie_first<&T::m>` /
`lk::method_cookie_last<&T::m>` are the function pointer to hand a C API that takes a `void *cookie`,
with the object as the cookie.

#### Reference counting in C++

`lk::ref_counted<T>` (`lktl/ref_ptr.h`) puts an atomic count in the object and `lk::ref_ptr<T>` holds
one reference in one word. Create with `lk::make_ref<T>(args...)` (nothrow new: check for empty) or
`lk::adopt_ref(p)`; debug builds assert on a double adopt or on counting a dead object. The last
release deletes the `T`, or calls `T::destroy(T *)` when the class declares one, which is how a
hierarchy without virtual functions deletes the concrete type (`lk::static_ref_cast` goes back
down after a kind check).

#### Random numbers

`rand()` is for tests and jitter: 0 to `RAND_MAX`, seeds itself, global state that anybody's `srand()`
resets. Values an attacker should not guess come from `arc4random()`, `arc4random_buf()` or
`arc4random_uniform()`, and keys from `getentropy()` (`<unistd.h>`), which fails when the system has
no entropy. A driver with a hardware random number generator passes at least 32 bytes in one call to
`rand_add_seed()`; anything guessable, such as a serial number, goes to `rand_add_entropy()`. C++ has
a subset of `<random>`, Rust has `lk::rand`. See `docs/random.md`.

#### Registering Console Commands

Commands appear in shell when `app/shell` module is included:

```c
#include <lk/console_cmd.h>

static int my_command(int argc, const console_cmd_args *argv) {
    printf("hello from %s\n", argv[0].str);
    return 0;
}

STATIC_COMMAND_START
STATIC_COMMAND("mytest", "my test command", &my_command)
STATIC_COMMAND_END(mytest);
```

Console commands are placed in linker section `"console_cmds"` and auto-registered at runtime.

**Note:** If `lib/console` not in build, these macros expand to nothing and the code should not be emitted.

**Panic shell.** Platforms that set `PLATFORM_SUPPORTS_PANIC_SHELL` drop into a polled shell on the
debug uart after a panic (on pc also the screen and the PS/2 keyboard, and elsewhere the consoles fed
by a print callback, like `lib/gfxconsole`), running with interrupts off and with whatever locks the
crashed thread held. It only offers commands registered with `STATIC_COMMAND_MASKED(..., CMD_AVAIL_ALWAYS)` (or
`CMD_AVAIL_PANIC` for panic-only ones). Mark a command that way only if it takes no locks, does not
allocate and does not block: a mutex asserts there, and anything reached through ACPI takes one. A
command that normally needs a lock checks `console_in_panic_shell()` to skip it, or to refuse the
subcommands that cannot work there; `threads`, `heap`, `pmm` and `vm` are examples.

#### Defining Applications

Apps start automatically at boot (unless `APP_FLAG_NO_AUTOSTART`):

```c
#include <app.h>

static void my_app_init(const struct app_descriptor *app) {
    // Called during boot, before threads start
}

static void my_app_entry(const struct app_descriptor *app, void *args) {
    // Runs in separate thread
    printf("app %s running\n", app->name);
}

APP_START(myapp)
    .init = my_app_init,
    .entry = my_app_entry,
APP_END
```

Apps are placed in linker section `"apps"` and auto-discovered at runtime.

#### Memory Management Variants

Select heap implementation in project or via make. A platform may pick a default in its
`rules.mk` (`dlmalloc` on qemu-virt and pc); `lib/heap/rules.mk` falls back to `miniheap`
when nothing has.

```make
# In project.mk or command line
LK_HEAP_IMPLEMENTATION ?= miniheap
# LK_HEAP_IMPLEMENTATION ?= dlmalloc      # Doug Lea's allocator
# LK_HEAP_IMPLEMENTATION ?= cmpctmalloc   # compact allocator
```

#### Virtual Memory Usage

Architectures with an MMU turn on `WITH_KERNEL_VM` in `arch/*/rules.mk`. Only arm and riscv use
`?=`, so only there can a project or platform turn it off:

- Enables `kernel/vm` instead of `kernel/novm`
- Requires `KERNEL_ASPACE_BASE/SIZE` and `USER_ASPACE_BASE/SIZE` definitions
- For ARM64 architecture:
  - Page size configurable: `ARM64_PAGE_SIZE` (4096, 16384, 65536) on ARM64 architecture
  - Different projects for different page sizes: `qemu-virt-arm64-64k-test`
- All other architectures use 4KB pages by default.

### Global Defines

Architecture/platform rules set defines via `GLOBAL_DEFINES +=`:

- Goes into `$(BUILDDIR)/config.h` (auto-generated, auto-included)
- Example: `GLOBAL_DEFINES += WITH_SMP=1 SMP_MAX_CPUS=8`
- Common defines: `MEMBASE`, `MEMSIZE`, `KERNEL_BASE`, `IS_64BIT`, `WITH_KERNEL_VM`
- `LK_EMBEDDED` — boolean (0/1), always defined (default in `engine.mk`). Platforms with RAM
  well under ~1MB set `LK_EMBEDDED := 1` in the `rules.mk` layer that decides `MEMSIZE`. Test
  with a bare `#if LK_EMBEDDED`. It is a RAM-budget flag, unrelated to the ISA-level
  `ARCH_ARM_EMBEDDED`/`ARCH_RISCV_EMBEDDED`. For finer thresholds compare `MEMSIZE`
  numerically, as `lib/heap/test/heap_tests.c` does.
- `UBSAN` — boolean (0/1), always defined, set from the `UBSAN=1` make variable. Use a
  bare `#if UBSAN` to compensate for instrumentation, which noticeably inflates stack
  frames; `app/shell/shell.c` uses it to grow the shell thread's stack.

## Common Workflows

### Adding a New Module

1. Create directory under appropriate location (`lib/`, `dev/`, `app/`)
2. Create `rules.mk` with module definition
3. Add source files, set `MODULE_DEPS` for dependencies to other modules from this module
4. Include new module in project/target/platform as needed
5. Headers in `<module>/include/` are globally accessible

Because every module's `include/` lands on one global `-I` list, the compiler will not
catch a missing `MODULE_DEPS` entry: the header resolves as long as *some* other module in
the project pulled its owner in, and the omission only shows up as a link error in a project
where nothing else does. `scripts/check-module-deps.py` finds these after a build by resolving
each module's `#include` lines against the other modules' `include/` dirs and checking the
owner is in the transitive closure of the `MODULE_DEPS` and `MODULE_WEAK_DEPS` recorded in
`build-*/…/module_config.h`. Fix a report with `MODULE_DEPS` when the include is
unconditional and `MODULE_WEAK_DEPS` when it is guarded by `WITH_<MODULE>`:

```bash
scripts/check-module-deps.py build-qemu-virt-arm64-test   # detailed report for one build
scripts/check-module-deps.py --edges                      # every build-* dir, one line per edge
```

It reads existing build output, so run it after `make <project>` or `scripts/buildall`.
`scripts/buildall -d` runs it (with `--strict`) over the build directories it just produced,
and CI passes `-d`, so an undeclared dependency fails the gcc CI matrix.

### Adding Platform Support

1. Create `platform/<name>/` directory
2. Define `platform/<name>/rules.mk` with `PLATFORM := <name>`
3. Implement: `platform_early_init()`, `platform_init()`, `platform_halt()`
4. Create target in `target/<board>/rules.mk` that includes platform
5. Create project in `project/<board>-test.mk`
6. If it provides `display_get_framebuffer()`, name the format it hands out in its
   `rules.mk` (`GFX_FORMATS += RGB_565`), so a build without tests carries only that format's
   drawing code

### Testing

- `lib/unittest` is the unit test framework. Tests are auto-discovered and run with `ut all`
  on the command line shell, or at boot via `lk.autorun` (see above).
- Self-validating tests belong in a unit test, next to the code they exercise (`kernel/test/`,
  `arch/test/`). A library adds a `test/` subdirectory with the test sources and a `rules.mk`
  that defines a module for them, with `MODULE_DEPS` on the library being tested.
  `MODULE_OPTIONS` of the parent module should have `test`, so the tests module is only built
  when `WITH_TESTS` is enabled.
- `ut all` runs at boot in CI under a per-architecture timeout (90s for most targets, set in
  `scripts/run-qemu-boot-tests.py`) on emulated targets, so keep individual tests fast: prefer
  joins and events over fixed sleeps, and keep iteration counts low enough to stay well under
  a second on a slow emulator.
- `ut all` runs on the shell app's thread, close to its default stack size (1KB on cortex-m),
  so keep large buffers in tests on the heap, not the stack.
- `arch/arm/arm-m` is covered by the `platform/mps2` targets, which run the suite on a
  Cortex-M3, M4, M7, M33 and M55 under QEMU. The other cortex-m projects are build-only.
- `lib/gfx/test` adds `ALL` to `GFX_FORMATS`, so a build with tests that has `lib/gfx` in it
  builds and tests every pixel format, while one without tests keeps only its display
  drivers' formats.
- `app/tests/`, `string bench` (`app/stringtests`), `gfx bench` and `timer_stress` are
  benchmarks and operator tools run through the shell. They have no pass/fail criterion and
  are not unit tests; `docs/testing.md` describes them.

### Debugging

- Multiple debug build levels, controlled via the `LK_DEBUG` make variable (command line,
  makefile or environment), which code sees as `LK_DEBUGLEVEL`:
  - `LK_DEBUG=0`: no DEBUG_ASSERT, dprintf only for ALWAYS level
  - `LK_DEBUG=1`: no DEBUG_ASSERT, dprintf at INFO and ALWAYS
  - `LK_DEBUG=2`: DEBUG_ASSERT enabled, dprintf at SPEW, INFO, ALWAYS
  - `LK_DEBUG=3`: DEBUG_ASSERT enabled, dprintf at SPEW, INFO, ALWAYS, some extra runtime checks.
  - `ASSERT` is enabled at every level; a disabled `DEBUG_ASSERT` does not evaluate its argument.
- `LK_DEBUG=2` is the default
- The do-qemu* scripts have no GDB flag (`-s` is the CPU count). Use `-X` to print the QEMU
  command line, then run it by hand with `-s -S` appended to wait for GDB on :1234.
- Print output via `printf()` goes to console (UART or QEMU serial)
- dprintf levels:
  - `dprintf(ALWAYS, "message")` - always printed
  - `dprintf(INFO, "message")` - printed at `LK_DEBUGLEVEL >= 1`
  - `dprintf(SPEW, "message")` - printed at `LK_DEBUGLEVEL >= 2`
- `top/debug.c` provides `hexdump()` and `panic()` (declared in `lk/debug.h`); `ASSERT()` is in
  `assert.h`

### Symbolic backtraces (`lib/backtrace`, `lib/symtab`)

Two independent opt-in modules, both in `project/virtual/test.mk`, so the qemu and pc `-test`
projects have them. `lib/backtrace` walks the frame pointer chain (arm64, x86 and riscv; a
stub elsewhere): faults, `panic()`, `assert_fail()` and the `threads` dump print a trace, and
`bt` prints one on demand. `lib/symtab` embeds an address→name table so traces read
`console_run_script_etc+0x77` rather than bare addresses; `sym <addr>` resolves one by hand.
Both compile out on `LK_EMBEDDED` targets, where traces are symbolized on the host against
`lk.elf.sym`. Linking the table takes three passes, and the build fails if the last one moved
any text. See `docs/backtrace.md`.

## Key Files Reference

- `engine.mk` - Core build engine, processes modules
- `make/module.mk` - Module system implementation
- `arch/*/rules.mk` - Architecture definitions (critical for porting)
- `kernel/thread.c` - Threading and scheduler implementation
- `kernel/vm/` - Virtual memory subsystem (for MMU architectures)
- `lib/libc/` - Minimal C library (string, stdio, stdlib basics)
- `lib/libcpp/` - Freestanding subset of the C++ standard library (headers in `lib/libcpp/include/`)
- `lib/lktl/` - LK's own C++ library, header only, namespace `lk` (headers in `lib/lktl/include/lktl/`)
- `lib/term/` - terminal support: key decoding, escape sequence output and a line editor for
  full-screen console programs (`app/irc`), and the VT100 emulator the pc VGA and framebuffer
  consoles draw through (`docs/term.md`)
- `top/` - Top level module in the system. Contains the kernel's lk_main() system init routines.
   Also contains top level lk/ include headers.

For longer documentation see `docs/index.md`, which indexes the threading/scheduler, blocking
primitives, VMM, filesystem layer, source tree layout, testing, Rust, backtrace, UEFI boot and
QEMU networking guides.
