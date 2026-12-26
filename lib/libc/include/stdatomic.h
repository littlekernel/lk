/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

/*
 * C11 atomics, usable from C and C++.
 *
 * C gets the compiler's own header. C++17 has no _Atomic, so C++ gets nearly
 * the mapping C++23 standardized: _Atomic(T) is a std::atomic<T> (from
 * lib/libcpp, whose layout matches C's) with its implicit seq_cst operators
 * deleted, and the free functions and memory_order names are brought into the
 * global namespace. A header shared with C++ must use the _Atomic(T)
 * spelling, not the _Atomic qualifier, and only the operations both languages
 * have: the _explicit functions and atomic_init.
 *
 *     struct foo {
 *         _Atomic(int) count;
 *     };
 *     atomic_fetch_add_explicit(&f->count, 1, memory_order_relaxed);
 *     int n = atomic_load_explicit(&f->count, memory_order_acquire);
 *
 * See docs/atomics.md for when to use which form.
 */
#ifndef __cplusplus

#include_next <stdatomic.h>

#else

#include <atomic>

namespace lk::internal {

// _Atomic(T) in C++: std::atomic<T> without the implicit conversion and the
// operators. Those are seq_cst, which is rarely what kernel code wants and
// invisible at the call site, and the same expression means something
// different in C. The free functions and the member functions still work.
template <typename T>
struct c_atomic : std::atomic<T> {
    using std::atomic<T>::atomic;
    c_atomic() noexcept = default;

    operator T() const = delete;
    T operator=(T) = delete;
    T operator++() = delete;
    T operator++(int) = delete;
    T operator--() = delete;
    T operator--(int) = delete;
    T operator+=(T) = delete;
    T operator-=(T) = delete;
    T operator&=(T) = delete;
    T operator|=(T) = delete;
    T operator^=(T) = delete;
};

} // namespace lk::internal

#define _Atomic(T) lk::internal::c_atomic<T>

using std::memory_order;
using std::memory_order_relaxed;
using std::memory_order_consume;
using std::memory_order_acquire;
using std::memory_order_release;
using std::memory_order_acq_rel;
using std::memory_order_seq_cst;

using std::atomic_flag;

using std::atomic_bool;
using std::atomic_char;
using std::atomic_schar;
using std::atomic_uchar;
using std::atomic_short;
using std::atomic_ushort;
using std::atomic_int;
using std::atomic_uint;
using std::atomic_long;
using std::atomic_ulong;
using std::atomic_llong;
using std::atomic_ullong;
using std::atomic_int8_t;
using std::atomic_uint8_t;
using std::atomic_int16_t;
using std::atomic_uint16_t;
using std::atomic_int32_t;
using std::atomic_uint32_t;
using std::atomic_int64_t;
using std::atomic_uint64_t;
using std::atomic_size_t;
using std::atomic_ptrdiff_t;
using std::atomic_intptr_t;
using std::atomic_uintptr_t;

using std::atomic_is_lock_free;
using std::atomic_init;
using std::atomic_load;
using std::atomic_load_explicit;
using std::atomic_store;
using std::atomic_store_explicit;
using std::atomic_exchange;
using std::atomic_exchange_explicit;
using std::atomic_compare_exchange_strong;
using std::atomic_compare_exchange_strong_explicit;
using std::atomic_compare_exchange_weak;
using std::atomic_compare_exchange_weak_explicit;
using std::atomic_fetch_add;
using std::atomic_fetch_add_explicit;
using std::atomic_fetch_sub;
using std::atomic_fetch_sub_explicit;
using std::atomic_fetch_and;
using std::atomic_fetch_and_explicit;
using std::atomic_fetch_or;
using std::atomic_fetch_or_explicit;
using std::atomic_fetch_xor;
using std::atomic_fetch_xor_explicit;
using std::atomic_flag_test_and_set;
using std::atomic_flag_test_and_set_explicit;
using std::atomic_flag_clear;
using std::atomic_flag_clear_explicit;
using std::atomic_thread_fence;
using std::atomic_signal_fence;
using std::kill_dependency;

#endif
