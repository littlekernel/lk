# Atomics

LK code uses the standard atomics of each language: C11 `<stdatomic.h>` in C, `std::atomic`
from `lib/libcpp` in C++. Data that is always accessed atomically gets an atomic type, so
the compiler rejects a plain access to it.

## Which form to use

| Data | Form |
| --- | --- |
| C-only data (a `.c` file's statics, a struct only C sees) | `_Atomic(T)` + `atomic_*_explicit()` |
| C++-only data | `std::atomic<T>` and its methods |
| A field in a header that C++ also includes | `_Atomic(T)` + `atomic_*_explicit()` |
| Memory that is not an atomic object: page table entries, bitmaps, memory shared with a device or another agent | `__atomic_*` builtins on the plain type |

## Shared headers

C++17 has no `_Atomic`. `lib/libc/include/stdatomic.h` gives C the compiler's own header and
gives C++ nearly the mapping C++23 standardized: `_Atomic(T)` is a `std::atomic<T>` with its
implicit conversion and operators deleted, and the C free functions and `memory_order` names
are in the global namespace. The deleted operators are seq_cst, and in C the same expression
(`if (f->count == 1)`) is an implicit seq_cst access too, which clang's
`-Watomic-implicit-seq-cst` reports. A header shared with C++ therefore has to stay inside
what both languages accept:

- spell the type `_Atomic(T)`, never the qualifier form `_Atomic T`, and never
  `volatile _Atomic(T)`
- operate on it only with the free functions, preferably the `_explicit` ones; operators
  (`x++`, `x = 1`) mean different things in the two languages
- initialize with `atomic_init()`, or statically with a plain value
  (`_Atomic(int) x = 0` at file scope works in both)
- a struct with an `_Atomic(T)` member cannot be copied in C++
- a C++ file that includes such a header needs `MODULE_DEPS += lib/libcpp`

`std::atomic<T>` has the size and alignment of the C compiler's `_Atomic(T)` on every
architecture LK supports, including m68k, where gcc's `_Atomic` keeps the natural 2-byte alignment
of 4-byte types. `lib/libc/test/stdatomic_cxx_tests.cpp` compares the two layouts of the
same struct at runtime, so a mismatch fails `ut all`.

## Memory ordering

Spell the ordering. The defaults of the non-`_explicit` C functions and the C++ methods are
`memory_order_seq_cst`, which is a full barrier on every weakly ordered architecture and
rarely what kernel code needs. Use relaxed for counters and statistics nobody synchronizes
on, release/acquire pairs to publish data, and `memory_order_acq_rel` on a reference count
decrement that may free the object.

## Atomic pointers

Don't use `atomic_fetch_add()` or `atomic_fetch_sub()` on an `_Atomic(T *)` from C. gcc's
`<stdatomic.h>` adds bytes where C11 (and clang, and `std::atomic<T *>`) add elements, so the
same line moves the pointer by a different amount depending on the compiler. Load, store,
exchange and compare-exchange behave the same everywhere.

## Cores without atomic instructions

The armv6-m cores (Cortex-M0/M0+), the 68000/68010 and the 386 have no atomic
read-modify-write instruction, so the compiler turns those operations into calls to the
`__atomic_*_N` library routines. `lib/atomic_fallback` implements them for 1, 2 and 4 byte
objects by disabling interrupts, which only works on a single cpu; the module refuses to
build with `WITH_SMP`. The arch `rules.mk` of those cores pulls it in.
clang ignores `-march=i386` here and emits `lock xadd` and `lock cmpxchg`, so a kernel for a real
386 has to be built with gcc.

gcc before 13 does not inline 1 and 2 byte atomics on riscv either, and riscv is SMP, so
nothing supplies them: `std::atomic` of those sizes fails to compile in C++ there, and a
read-modify-write of one fails to link in C. Loads and stores of them are inline. CI builds
riscv with gcc 11.3, so an `_Atomic` member in a header C++ can include is 4 bytes wide, even
for a flag.

On the cores that use `lib/atomic_fallback`, `std::atomic<T>` is available for types up to 4
bytes and reports `is_always_lock_free` as false. Anywhere else, `std::atomic<T>` only
instantiates for sizes the compiler inlines, so 64-bit atomics on a 32-bit architecture without
inline 64-bit atomics fail to compile, in C++ and, through the missing `__atomic_*_8` routine,
at link time in C.
