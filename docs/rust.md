# Rust Support (`USE_RUST=1`)

Rust is opt-in per project. `qemu-virt-arm64-test`, `pc-x86-64-test`,
`qemu-virt-riscv32-test`, `qemu-virt-riscv32-supervisor-test`, `qemu-virt-riscv64-test` and
`qemu-virt-riscv64-supervisor-test` accept `USE_RUST=1`, which includes
`project/virtual/rust.mk` and builds the rust crates in the tree (`rust/lk`, `rust/lk-sys`,
and anything listed in `RUST_CRATES`) into a single staticlib via `lib/rust_support` that is
linked into the kernel:

```bash
make qemu-virt-riscv64-test USE_RUST=1
USE_RUST=1 scripts/do-qemuriscv -6      # the do-qemu* scripts pick it up from the environment
```

## Toolchain

It needs `cargo`/`rustup`. The nightly is pinned by `lib/rust_support/rust-toolchain.toml.in`
and `core`/`alloc` are built from source (`build-std`), so no rustup target install is
needed.

## Random numbers

`lk::rand` offers the kernel's random number generator through the `rand_core` traits. See
[random.md](random.md).

## Target specs

Each architecture supplies a custom target spec, `arch/<arch>/*-llvm.json`, and sets
`RUST_TARGET` (which must equal the json basename) and `RUST_TARGET_PATH`; optional
`RUST_CFLAGS` are extra rustc flags. arm64 and pc set these in the platform `rules.mk`,
riscv in `arch/riscv/rules.mk` since the spec depends on `SUBARCH` and `RISCV_FPU` (the
float ABI must match the C side, and it can only be set in the json).

## Checking it is in the image

The rust init hook prints `*** INIT: lk init` early in boot, which is the quick check that
the rust code made it into the image. `.github/workflows/github-ci-rust.yml` builds the
rust-enabled projects with clang/lld and boots the qemu ones, all but
`qemu-virt-riscv32-supervisor-test`.
