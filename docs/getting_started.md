# Getting Started Guide

## Quick Start

1. Clone `lk`

```bash
mkdir -p ~/lk-work && cd ~/lk-work
git clone https://github.com/littlekernel/lk
cd lk
```

2. Download a toolchain. `scripts/fetch-toolchains.py` installs the latest prebuilt one for
   your host into `lk/toolchain/`. With no `--prefix` it fetches every architecture LK
   builds for; `--list` shows what would be fetched.

```bash
scripts/fetch-toolchains.py --prefix riscv64-elf
```

3. Add the toolchain's `bin` directory to your PATH

```bash
export PATH=$PWD/$(ls -d toolchain/riscv64-elf-*/bin | tail -1):$PATH
```

4. List the buildable projects

```bash
make list
```

5. Pick one, for example `qemu-virt-riscv64-test`, and build it. Output goes to
   `build-qemu-virt-riscv64-test/`.

```bash
make qemu-virt-riscv64-test

# Or build using Clang / Clang+LLD
make qemu-virt-riscv64-test TOOLCHAIN=clang
make qemu-virt-riscv64-test TOOLCHAIN=clang LK_LD=ld.lld

# Or build using Clang with link-time optimization (thin or full)
make qemu-virt-riscv64-test TOOLCHAIN=clang LTO_MODE=thin
```

`TOOLCHAIN=clang` uses the `clang` on the PATH and the LLVM tools installed beside it, or
failing that the newest `/usr/lib/llvm-*/bin`. Clang is a cross compiler already, so no
target-specific toolchain is needed. Point `CLANG_BINDIR` at another LLVM install to use
that instead:

```bash
make qemu-virt-riscv64-test TOOLCHAIN=clang LK_LD=ld.lld CLANG_BINDIR=/opt/llvm/bin
```

A single target tool can be overridden with `LK_CC`, `LK_LD`, `LK_OBJDUMP`, `LK_OBJCOPY`,
`LK_CXXFILT`, `LK_SIZE`, `LK_NM` or `LK_STRIP`. The bare `CC`, `LD` and so on usually name
the host toolchain, so the build ignores them in the environment and rejects them on the
command line or in a makefile.

6. Run it under QEMU. The `do-qemu*` scripts rebuild the project first, then boot it;
   `-h` lists their options.

```bash
scripts/do-qemuriscv -6
```

Type `help` at the `]` prompt for the list of commands. `Ctrl-A x` exits QEMU.

## Editor Setup (compile_commands.json)

Every build writes a compilation database for clangd, clang-tidy and similar tools to
`build-<project>/compile_commands.json`. No wrapper such as `bear` is needed. Each project
has its own, since the same file compiles with different flags per architecture. Add the
`compdb` target to point a `compile_commands.json` symlink in the source root at one of
them, and run it again with another project to switch. On its own it compiles the objects
and writes the database but does not link the image:

```bash
make qemu-virt-riscv64-test compdb
```

The compile rules write one entry per object as they build it, so an incremental build
keeps the entries for objects it did not rebuild. An object with no recorded entry is
left out and counted in a warning; `make <project> clean` and a rebuild records it.

With a gcc cross toolchain, if clangd cannot find the compiler's own headers (such as
`<stdarg.h>`), start it with `--query-driver` naming the compiler, for example
`--query-driver=/opt/toolchains/*/bin/*-gcc`.

## Build Output

The build output is written to the `build-<project>/` directory, where `<project>` is the
name of the project being built. It includes object files, libraries, executables and
generated headers:

- srcfiles.txt - list of source files used in the build
- include_paths.txt - list of include paths used in the build
- buildid.h - generated build ID header file
- config.h - generated config header included by all source files in the system.
- lk.bin - flattened kernel binary
- lk.elf - pre-flattened kernel image, ELF format with debugging information
- lk.elf.lst - disassembly of the kernel image
- lk.elf.debug.lst - disassembly of the kernel image with debug information
- lk.elf.map - linker map file
- lk.elf.size - size information for the kernel image
- lk.elf.sym - symbol table for the kernel image
- lk.elf.sym.sorted - symbol table for the kernel image, sorted by address
- lk.elf.dump - equivalent of objdump -x on the lk.elf file
- system-onesegment.ld (or the arch's equivalent) - the preprocessed linker script
- `<module>/module_config.h` - per-module generated header recording its `MODULE_DEPS` and
  `MODULE_WEAK_DEPS`, which `scripts/check-module-deps.py` reads
- lk-symtab-pass1.elf / lk-symtab-pass2.elf - intermediate links when `lib/symtab` is in the
  build (see [backtrace.md](backtrace.md))
- compile_commands.json - compilation database for clangd/clang-tidy, joined from the
  `<object>.o.json` entry each compile rule writes beside its object (see Editor Setup above)

Each module is linked into an ELF intermediate file named `<module>.mod.o` via ld -r.
The module and object file paths follow the same path structure as the source files.

### Moving it with `BUILDROOT`

`BUILDROOT` moves those directories somewhere else, such as a local disk when the tree
lives on a network share. Set it in the environment and every script follows it:
`buildall`, `run-qemu-boot-tests.py` (and the FAT/ext2 runners on top of it), the
`do-qemu*` launchers, the `.exp` test drivers, `check-module-deps.py` and the board
flashing scripts. The launchers, `.exp` drivers and flashing scripts also honor an exported
`BUILDDIR_SUFFIX`, the same way make does; `buildall` sets its own per pass, and
`check-module-deps.py` scans every `build-*` directory under `BUILDROOT`.

```bash
BUILDROOT=/scratch/lkbuild scripts/buildall -q -e
BUILDROOT=/scratch/lkbuild ./scripts/run-qemu-boot-tests.py --arch arm64
BUILDROOT=/scratch/lkbuild scripts/do-qemuarm -6
```

The scripts read it only from the environment. A `BUILDROOT` passed on the make command
line, or set with `:=` in `local.mk`, moves make's output but not where the scripts look
for it. `BUILDROOT ?=` in `local.mk` does nothing, since the top level `makefile` has
already defaulted it to `.` by then. An empty `BUILDROOT` means `.` in make and the
scripts alike.

## Build A Hello App

LK can build modules and projects that live outside its own tree. The outer directory gets
a copy of LK's top level `makefile` and an `lk_inc.mk` that says where everything is; `lk`
itself sits inside it, as a clone, a git submodule or a symlink.

Objects are placed at `BUILDDIR/<source path>`, so `LKROOT` and `LKINC` entries that
climb out of `BUILDDIR` once appended to it, such as `../lk` or `./../lk`, are rejected.
Use the symlink layout below instead.

```text
~/lk-work/
    lk/                    # the clone from the Quick Start
    mylk/
        lk -> ../lk
        makefile           # copied from lk/makefile
        lk_inc.mk          # copied from lk/lk_inc.mk.example
        project/project1.mk
        app/hello/hello.c
        app/hello/rules.mk
```

1. Create the workspace

```bash
cd ~/lk-work
mkdir -p mylk/project mylk/app/hello && cd mylk
ln -s ../lk lk
cp lk/makefile .
cp lk/lk_inc.mk.example lk_inc.mk
```

2. Edit `lk_inc.mk`. Set `LKINC` to `.`, so make searches this directory for modules and
   projects alongside `lk`, and set `DEFAULT_PROJECT`:

```makefile
LKMAKEROOT := .
LKINC := .
LKROOT := lk
BUILDROOT ?= .
DEFAULT_PROJECT ?= project1
```

3. Start a project from an existing one

```bash
cp lk/project/qemu-virt-riscv64-test.mk project/project1.mk
echo 'MODULES += app/hello' >> project/project1.mk
```

4. Write the app: one source file with a console command, and its `rules.mk`

```bash
cat << 'EOF' > app/hello/hello.c
#include <stdio.h>
#include <app.h>
#include <lk/console_cmd.h>

static int hello(int argc, const console_cmd_args *argv) {
    printf("hello world\n");
    return 0;
}

STATIC_COMMAND_START
STATIC_COMMAND("hello", "print a greeting", &hello)
STATIC_COMMAND_END(hello);

APP_START(hello)
APP_END
EOF

cat << 'EOF' > app/hello/rules.mk
LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

MODULE_SRCS += $(LOCAL_DIR)/hello.c

MODULE_DEPS += lib/console

include make/module.mk
EOF
```

5. Build and run it. The PATH from the Quick Start still applies. The scripts build and run
   whatever project `-p` names, from the current directory.

```bash
make project1
lk/scripts/do-qemuriscv -6 -p project1
```

The boot log ends at the shell prompt:

```text
welcome to lk/MP

boot args 0x0 0x87e00000 0x0 0x0
INIT: cpu 0, calling hook 0x8002d848 (version) at level 0x3fff, flags 0x1
version:
	arch:     riscv
	platform: qemu-virt-riscv
	target:   qemu-virt-riscv
	project:  project1
	buildid:  PAO6O_LOCAL
initializing heap
...
initializing platform
...
initializing target
initializing apps
...
starting app shell
entering main console loop
]
```

6. Try the new command

```text
] hello
hello world
```
