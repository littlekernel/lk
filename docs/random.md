# Random Numbers

LK has two random number generators, both in `lib/libc/rand.c`:

- a fast one that is predictable to anybody who sees enough of its output, behind `rand()`
- a cryptographic one that is not, behind `arc4random()` and `getentropy()`

All of the functions can be called from any context, interrupt handlers included, and on any cpu.
None of them allocate or block. An image that calls none of them has none of the code in it.

## Which one to use

| For | C | C++ | Rust |
| --- | --- | --- | --- |
| Tests, benchmarks, jitter, spreading load | `rand()` | `std::rand()`, an engine from `<random>` | `Arc4Random`, or a crate |
| A sequence that repeats for a seed | `srand()` + `rand()`, `rand_r()` | an engine from `<random>` | a crate |
| Values a network peer should not guess: sequence numbers, ports, ids, MAC addresses | `arc4random()`, `arc4random_buf()`, `arc4random_uniform()` | `std::random_device` | `Arc4Random` |
| Keys | `getentropy()`, and handle the failure | `getentropy()` | `SysRng`, and handle the failure |

`arc4random_uniform(n)` rather than `arc4random() % n`, which favors small values.

### C

`<stdlib.h>` declares, through `<rand.h>`:

- `rand()`, `srand()`, `RAND_MAX`: the C standard's. The range is 0 to 0x7fffffff.
- `random()`, `srandom()`: POSIX names for the same generator and the same state.
- `rand_r(&state)`: keeps its state in the caller's variable.
- `arc4random()`, `arc4random_buf()`, `arc4random_uniform()`: as in the BSDs and glibc.

`<unistd.h>` declares POSIX `getentropy()`, for up to `GETENTROPY_MAX` (256) bytes at a time.

`rand()` differs from the C standard in one way: until something calls `srand()` it does not act as
if `srand(1)` had been called, but takes a seed from the cryptographic generator. After `srand()`
the sequence depends on the seed and nothing else. The state is global, so a caller that needs its
own repeatable sequence is better off with `rand_r()` or an engine from `<random>`. Don't call
`srand()` with a timestamp to randomize things; that makes the sequence easier to guess.

### C++

`<random>` in `lib/libcpp` is a subset of the standard's: `random_device`, the `minstd_rand` and
`mt19937` engines, `uniform_int_distribution`, `uniform_real_distribution`,
`bernoulli_distribution` and `generate_canonical()`. `<algorithm>` has `shuffle()` and `<cstdlib>`
has `std::rand()` and `std::srand()`. The comment at the top of the header lists what is left out.

- An `mt19937` is 2.5KB, too much for a kernel stack. `minstd_rand` is 4 bytes.
- The parts that use floating point need it enabled in the file that calls them
  (`MODULE_FLOAT_SRCS`, or `MODULE_OPTIONS := float`).

### Rust

`lk::rand` has two generators for the [`rand_core`](https://docs.rs/rand_core) traits, which is what
crates that need randomness take. `SysRng` implements `TryCryptoRng` and fails while the system is
not seeded. `Arc4Random` implements `Rng`, which cannot fail, and is not marked as a `CryptoRng` for
that reason.

## Entropy

The cryptographic generator is no better than what it was seeded with, so it keeps track of whether
it ever had a good seed. `rand_is_seeded()` returns that, `getentropy()` fails with `ENOSYS` without
one, and `std::random_device::entropy()` is 0. `arc4random()` does not look at it.

A platform or driver with entropy to offer calls one of two functions. Which one depends on the
source, not on how much of it there is:

- `rand_add_seed(buf, len)` is for sources that are good for cryptographic use. A call with at least
  `RAND_SEED_SIZE` (32) bytes counts as a seed. Collect that much and pass it in one call: output
  generated between small ones could be used to guess them one at a time.
- `rand_add_entropy(buf, len)` is for anything else that differs between boots or devices, such as a
  serial number, a MAC address or a timestamp. It makes two devices behave differently, but it never
  counts as a seed.

Neither can make the generator worse, so there is no reason to hold back data of doubtful quality,
only to use the right function for it. Both work as soon as `platform_early_init()`.

| Source | Where | Counts as a seed |
| --- | --- | --- |
| x86 `RDSEED`, `RDRAND` | `arch_random_seed()` | yes |
| arm64 `RNDRRS` (FEAT_RNG) | `arch_random_seed()` | yes |
| riscv `seed` csr (Zkr) | `arch_random_seed()` | yes |
| Device tree `/chosen/rng-seed` | `fdtwalk_setup_rng_seed()`: QEMU virt on arm and riscv, U-Boot on some boards | yes |
| m68k bootinfo, MIPS `rngseed` environment variable | QEMU platforms | yes |
| virtio-rng | `dev/virtio/rng` | yes |
| stm32f7 random number generator | `platform/stm32f7xx`, with `STM32_SEED_RAND_FROM_HWRNG=1` defined | yes |
| stm32f7 unique id, zynq SPI flash OTP | platform code | no |
| Time and cycle counter | every 32 bytes of output | no |

The cpu instructions need no setup. They are found when the generator is first used, and one word
from them goes into every 32 bytes of output on top of the seed. A cpu that returns the same value
over and over is not counted. On arm64 and riscv they are only used if every cpu that is started has
them.

A seed is used once. `fdtwalk_setup_rng_seed()` overwrites the property in the device tree with new
random bytes, so that a UEFI payload that is given the device tree has a seed too, and not the one LK
used. The seed in the m68k bootinfo is cleared.

A system with none of the seeds above has only the time at which random numbers are asked for to
tell one boot from the next. The output still looks random, but somebody who knows the hardware
could work out a short list of what it might be. Give such a platform at least its serial number,
with `rand_add_entropy()`.

### Adding a cpu instruction

An arch with an instruction for this adds `ARCH_HAS_RANDOM_SEED=1` to `GLOBAL_DEFINES` in its
`rules.mk` and implements `status_t arch_random_seed(ulong *out)` from `arch/random.h`. It returns
`ERR_NOT_SUPPORTED` if this particular cpu doesn't have it and `ERR_NOT_READY` if it has nothing to
give after a few attempts, and is called with interrupts off.

## How it works

The cryptographic generator is ChaCha20 with fast key erasure. The state is a 256 bit key. A block
of 64 bytes is generated from it, half of which becomes the next key and the other half output, so
the state at any time says nothing about earlier output. The nonce is a word from the cpu
instruction, the time and the cycle count. It may repeat, as it does when the clock hasn't moved
since the last block, because every block has a new key. Entropy is XORed into the key 32 bytes at a
time, with a block generated after each.

`rand()` is xoshiro128++, which has 16 bytes of state and uses only shifts, adds and XORs. It takes a
seed from the cryptographic generator on first use and again whenever entropy arrives, unless
`srand()` was called.

A spinlock with interrupts off protects both. However much output is asked for, it is held for no
more than a few blocks at a time. `rand_add_seed()` and `rand_add_entropy()` hold it for one block per
32 bytes they are given, so don't feed them a large buffer.

On a Cortex-M3, `rand()` and everything it needs is about 700 bytes of code, 100 bytes of RAM and
250 bytes of stack. All of the C functions together are 1.2KB. Most calls to `rand()` don't touch
the cryptographic generator, only the first and the first after new entropy.
