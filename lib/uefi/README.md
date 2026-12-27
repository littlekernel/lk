## Build

```
make qemu-virt-arm64-test
```

Note, this may fail if your system does not have `aarch64-elf-gcc` installed. To address, download from [here](https://newos.org/toolchains/aarch64-elf-14.2.0-Linux-x86_64.tar.xz), unzip, and add the extracted dir to PATH.

## Run

```
qemu-system-aarch64 -cpu max -m 512 -smp 1 -machine virt,highmem=off \
	-kernel build-qemu-virt-arm64-test/lk.elf \
	-net none -nographic \
	-drive if=none,file=lib/uefi/helloworld_aa64.efi,id=blk,format=raw \
	-device virtio-blk-device,drive=blk
```


Once you see the main console prompt, enter `uefi_load virtio0` to load the hello world UEFI application.

```
starting app shell
entering main console loop
] uefi_load virtio0
bio_read returns 4096, took 1 msecs (4096000 bytes/sec)
PE header machine type: aa64
Valid UEFI application found.
Entry function located at 0xffff000780067380
Hello World!
```

## Loader regression tests

The loader regressions are part of LK's `ut all` suite in test builds:

```sh
make qemu-virt-arm64-test TOOLCHAIN=clang LK_LD=ld.lld IGNORE_LOCAL_MK=1
qemu-system-aarch64 -cpu max -m 512 -smp 1 -machine virt,highmem=off \
    -kernel build-qemu-virt-arm64-test/lk.elf -net none -nographic \
    -monitor none -append 'lk.autorun=ut+all;poweroff'
```

The `uefi_loader_tests` case embeds the existing Hello World PE and generates
valid layout variants and malformed headers, section ranges, and entry points
in memory. Each fixture is loaded twice through a private read-only BIO device.
After one valid-load warmup for the kernel heap, tests assert the loader's return
status, unchanged PMM free-page count, and BIO reference count directly; they do
not match diagnostic strings. Valid fixtures execute the EFI payload through
the real loader, including unrounded image/raw-data sizes and empty section
placeholders. Malformed layout cases must fail after only the initial header
read, rather than accidentally failing later while loading image data. Truncated fixtures exercise
the read-error cleanup paths. No external disk or Python fixture runner is needed.

Use `ut uefi_loader_tests` in the LK console to run just these tests. The virtio
disk command above remains useful as a hardware-path smoke test. Unlike the old
per-fixture QEMU runner, an unexpected guest crash stops the current suite.

This is bounds/format regression coverage, not image authentication or a sandbox
for executing untrusted UEFI applications. The loader still requires the PE
headers and section table to fit in its initial 4 KiB read.

For compatibility with existing EFI producers, the loader accepts SizeOfImage
and SizeOfRawData that are not padded to their declared alignment, and ignores
zero-address, zero-length placeholder sections. Image allocation is still rounded
to native pages; all nonempty sections remain bounded by SizeOfImage and must not
overlap headers or previous sections.

## Service tests from an application

`uefi_payload_tests` checks the boot and runtime services from the side their
users are on. `lib/uefi/test/payload/` is a UEFI application that the test
loads through the real loader, as the loader tests do with Hello World, and
that calls what the system table it is handed points to:

| File in `test/payload/` | What it checks |
| --- | --- |
| `image.cpp` | relocations, data, BSS and the stack as the loader left them |
| `system_table.cpp` | the table headers, FDT and debug image info configuration tables |
| `console.cpp` | `ConOut->OutputString` |
| `memory.cpp` | pool and page allocation (`LOADER_DATA`), the memory map, `CopyMem`, `SetMem`, `CalculateCrc32` |
| `events.cpp` | TPL, events (`WaitForEvent`, `NOTIFY_SIGNAL`, timer), timestamp protocol, and `Stall` |
| `protocols.cpp` | `OpenProtocol`, `HandleProtocol`, `CloseProtocol`, `LocateHandle`, `LocateHandleBuffer`, and loaded image |
| `block_io.cpp` | block I/O, block I/O 2 (`CheckEvent(NULL)` polling, reads from a notification, flush), and erase block on a fixture device |
| `variables.cpp` | `GetVariable` and `SetVariable`, including `GBL_EFI_VENDOR_GUID` variables |
| `gbl_boot_control.cpp` | `GBL_EFI_BOOT_CONTROL_PROTOCOL`, `GBL_EFI_AVB_PROTOCOL`, and optional GBL protocols |
| `gbl_boot_memory.cpp` | `GBL_EFI_BOOT_MEMORY_PROTOCOL` boot buffers, alignment, idempotency, and partition buffers |
| `gbl_os_config.cpp` | `GBL_EFI_OS_CONFIGURATION_PROTOCOL` and `EFI_RNG_PROTOCOL` |
| `dt_fixup.cpp` | `EFI_DT_FIXUP_PROTOCOL` `/chosen` merge and size checks |

Between them they cover the boot services, runtime services, and protocols that
GBL exercises across the Android boot flow (except `ExitBootServices()` and
`ResetSystem()`, which leave a test nowhere to report to). `uefi_protocol_tests`
covers the protocol table itself and platform overrides. `uefi_events_tests`
covers what an application is not there to see of its events:
`close_all_events()`, which the loader calls when the application returns, and
`cancel_all_timers()`, which `ExitBootServices()` calls. `uefi_debug_support_tests`
covers the 4 MiB-aligned `EfiSystemTablePointer` debugger scan, teardown cleanup,
and `EFI_DEBUG_IMAGE_INFO_TABLE` compaction and growth.

The payload prints each check that does not hold, with its file and line, and
returns `EFI_SUCCESS` only if all of them did. The kernel side,
`test/payload_tests.cpp`, registers a block device and sets a variable for the
payload to find, runs it twice, and checks what a run leaves behind: the
variable the payload sets, and unchanged PMM free-page and BIO reference
counts. Use `ut uefi_payload_tests` in the LK console to run just this test.

Where lib/uefi does not do what the UEFI specification asks for, the payload
says so with `KNOWN_GAP()` in place of `ASSERT_*()`. These do not fail the
test. The first of the two runs lists them as `known gap:` lines, and each run
ends with how many there are. A fix turns its `KNOWN_GAP()` into an
`ASSERT_*()`.

The payload is PE/COFF, which the kernel's toolchain does not produce, so
`test/payload/payload.mk` builds it with `clang` and `lld-link` whatever
compiles the kernel. It takes the two from the first directory that has both:
the kernel's compiler's in a clang build, the one of the `clang` on the path,
then the `/usr/lib/llvm-*/bin` directories, newest first.
`UEFI_PAYLOAD_LLVM_BINDIR` names the directory instead. Where there is none,
or the variable is set to nothing, the build says that it leaves the payload
out, and the test with it.

## Protocols

Each protocol an application can ask the boot services for is a row of one
table, which `LocateProtocol()`, `LocateHandle()`, `OpenProtocol()`,
`HandleProtocol()` and `CloseProtocol()` search by GUID. lib/uefi's rows are
written with `UEFI_DEFAULT_PROTOCOL()` in the file that implements the
protocol:

```cpp
UEFI_DEFAULT_PROTOCOL(EFI_BLOCK_IO_PROTOCOL_GUID, .open = open_block_device,
                      .close = close_block_device,
                      .list_handles = list_block_devices);
```

The linker gathers the rows into the `uefi_protocols` section, so nothing
registers them at run time, and a second row for the same GUID constant does
not link. `<uefi/protocol_table.h>` describes what a row can set. A row that
sets neither `get_instance` nor `open` provides nothing: `protocol_table.cpp`
has such rows for the protocols applications ask for that lib/uefi lacks, which
gives their GUIDs a name in the logs.

### Providing a protocol from a platform

A platform adds a protocol, or replaces lib/uefi's implementation of one, with
a row of its own. It goes in any module of the build that has
`MODULE_DEPS += lib/uefi`:

```cpp
#include <uefi/protocol_table.h>
#include <uefi/protocols/random_number_generator_protocol.h>

static EfiStatus get_rng(const void **intf) {
  *intf = &platform_rng;
  return EFI_STATUS_SUCCESS;
}

UEFI_PROTOCOL(EFI_RNG_PROTOCOL_GUID, .get_instance = get_rng);
```

- The platform's row is the one the boot services use, whatever the link
  order. lib/uefi's row for the protocol stays in the image and is not called.
- A row with nothing after the GUID, `UEFI_PROTOCOL(GBL_EFI_AVB_PROTOCOL_GUID);`,
  withholds lib/uefi's protocol.
- The GUID has to be a named constant: the one in the protocol's header under
  `uefi/protocols/`, one from `<uefi/guids.h>`, or the platform's own for a
  protocol lib/uefi has never heard of.
- The row has to be at global scope. Inside a namespace it does not compile.
- `EfiStatus` and the other EFI enums are integers with unscoped constants in
  every module, `EFI_STATUS_SUCCESS` and not `EfiStatus::EFI_STATUS_SUCCESS`:
  `lib/uefi/rules.mk` defines `GBL_EFI_DISABLE_CPP_ENUMS` for the whole build.

Overriding the weak functions of `uefi_platform.h` still works. lib/uefi's rows
call them, so a platform that overrides `open_efi_rng_protocol()` keeps its
protocol, until it has a row for the protocol, which then wins.

### Finding the code behind a GUID

`uefi_list_protocols` prints every row in the image: the GUID, its constant,
the layer, and the file and line where the row is written.

```
] uefi_list_protocols
964e5b21-6459-11d2-8e39-00a0c969723b EFI_BLOCK_IO_PROTOCOL_GUID default lib/uefi/blockio_protocols.cpp:272
607f766c-7455-42be-930b-e4d76db2720f EFI_TCG2_PROTOCOL_GUID default lib/uefi/protocol_table.cpp:22 (not provided)
3152bca5-eade-433d-862e-c01cdc291f44 EFI_RNG_PROTOCOL_GUID default lib/uefi/uefi_platform.cpp:563 (replaced)
3152bca5-eade-433d-862e-c01cdc291f44 EFI_RNG_PROTOCOL_GUID platform platform/foo/rng.cpp:31
```

`(replaced)` marks a row of lib/uefi that a platform row took the place of, and
`(not provided)` a row that sets neither `get_instance` nor `open`.

The same can be read off a build without booting it:

- lib/uefi's messages name a protocol by the constant of its GUID, and
  `grep -rn 'PROTOCOL(EFI_RNG_PROTOCOL_GUID'` finds the rows written for it.
- `lk.elf.sym` has a symbol for each row in the image:
  `uefi_default_protocol_<constant>` for lib/uefi's and
  `uefi_protocol_<constant>` for the platform's.
- A row of lib/uefi may call a weak function that the platform overrides.
  `lk.elf.sym` flags such a function `w` while lib/uefi's definition is in use
  and `g` once a platform's has replaced it, and `lk.elf.map` lists it under
  the module that defines it.

### Protocol tests

The `uefi_protocol_tests` case is part of `ut all`. It asks for each protocol
lib/uefi provides the way an application does, through `LocateProtocol()`,
`LocateHandle()`, `OpenProtocol()`, `HandleProtocol()` and `CloseProtocol()`,
and checks the interface or the status that comes back. Block devices are
represented by a private BIO device, so the result does not depend on the
machine's disks. Rows of its own check that a platform row replaces or
withholds lib/uefi's.

## Block I/O buffer regression tests

The `uefi_io_buffer_tests` case is part of `ut all`. It covers page offsets,
cross-page aliases, existing kernel VAs, conversion without an active UEFI
address space, unmapped physical addresses, null pointers and overflow. Its
protocol fixture opens both Block I/O protocols and forces the BIO read
consumer into the kernel-only address space. It checks synchronous reads,
native asynchronous reads, the background-thread fallback, empty reads,
surrounding canaries, and identity-mapped completion tokens. The permanent UEFI
I/O stack is allocated during VM initialization so it cannot fragment the
contiguous 300 MiB UEFI pool between repeated test runs.

Non-kernel buffers follow the UEFI boot-services physical/identity address
contract: VA and PA are contiguous and identical. The helper reuses
`paddr_to_kvaddr()` for these RAM buffers, relying on their existing contiguous
kernel direct mapping. Kernel VAs are passed through unchanged; no page-table
walk, bounce buffer or temporary mapping is needed. The caller must retain the
buffer until I/O completes; this conversion does not pin pages. In-flight
`BlockIo2` asynchronous reads are drained (5 s no-progress timeout) on
`FlushBlocksEx()`, `ExitBootServices()` (failing with `EFI_STATUS_DEVICE_ERROR`
on timeout), and UEFI image teardown (panicking on timeout rather than freeing
buffers and events underneath live I/O).

## Image write/execute permissions

Images are loaded RW/NX, then protected after relocation: code is RX, writable
sections are RW/NX, and other image pages are R/NX. Permissions are native-page
granular, so an executable section's tail padding is also RX. Images with W+X
sections or `SectionAlignment` below the native page size are rejected.

In practice, 16 KiB and 64 KiB LK kernels cannot load a 4 KiB-aligned PE,
including lld's default AArch64 UEFI output.

Image mappings use base pages because `arch_mmu_protect()` cannot split block
mappings. `AllocatePages()` code types remain RWX until an executable-memory
transition API is available; data and heap allocations remain RW/NX in UEFI
identity mappings, while the default UEFI stack is allocated from writable,
non-executable kernel pages. `GetMemoryMap()` still reports arena-wide types,
not each allocation's type. These permissions apply to UEFI identity mappings,
not LK's kernel aliases.
On architectures without NX, LK warns and skips image protection. Run
`ut uefi_image_permissions` to test the ARM64 path.
