// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <uefi/system_table.h>
#include <uefi/types.h>

#include "../../defer.h"

// A UEFI application that calls the services of the system table it is handed
// and checks what comes back. It is freestanding: beyond lib/uefi's headers,
// what it uses is declared here and defined in main.cpp.

// The MSVC environment makes every enum an int, which leaves an error status
// compared against its low half. payload.mk builds for one that does not.
static_assert(EFI_STATUS_UNSUPPORTED == (EFI_ERROR_MASK | 3),
              "EFI_STATUS_* must keep their top bit");

// What efi_main() was called with.
extern EfiHandle g_image;
extern EfiSystemTable *g_st;
inline EfiBootService *bs() { return g_st->boot_services; }
inline EfiRuntimeService *rt() { return g_st->runtime_services; }

// The image's first byte, which the linker names, and SizeOfImage from the
// headers there.
extern "C" const uint8_t __ImageBase;
uint32_t image_size();

// The compiler calls these for the copies and fills it does not expand inline.
extern "C" void *memcpy(void *dest, const void *src, size_t count);
extern "C" void *memset(void *dest, int value, size_t count);
extern "C" int memcmp(const void *a, const void *b, size_t count);

// Endian- and alignment-independent big-endian integer helpers.
inline uint32_t read_be32(const uint8_t *from) {
  return (static_cast<uint32_t>(from[0]) << 24) |
         (static_cast<uint32_t>(from[1]) << 16) |
         (static_cast<uint32_t>(from[2]) << 8) | from[3];
}

inline void write_be32(uint8_t *to, uint32_t value) {
  to[0] = static_cast<uint8_t>(value >> 24);
  to[1] = static_cast<uint8_t>(value >> 16);
  to[2] = static_cast<uint8_t>(value >> 8);
  to[3] = static_cast<uint8_t>(value);
}

inline void write_be64(uint8_t *to, uint64_t value) {
  write_be32(to, static_cast<uint32_t>(value >> 32));
  write_be32(to + 4, static_cast<uint32_t>(value));
}

// One function per group of services. main.cpp lists them.
void test_image();
void test_system_table();
void test_configuration_tables();
void test_console();
void test_pool();
void test_pages();
void test_memory_map();
void test_memory_services();
void test_events();
void test_timing();
void test_protocols();
void test_block_io();
void test_variables();
void test_gbl_boot_control();
void test_gbl_avb();
void test_gbl_boot_memory();
void test_gbl_os_configuration();
void test_rng();
void test_dt_fixup();

// Opens a singleton protocol the way GBL's BootServices::find_first_and_open()
// does: LocateHandle(ByProtocol) into a small stack buffer, then OpenProtocol
// with BY_HANDLE_PROTOCOL. Returns nullptr without recording a failure when
// LocateHandle() answers EFI_STATUS_NOT_FOUND (protocol not provided by this
// platform); records a failure on any other error.
void *try_open_protocol_raw(const EfiGuid &guid, EfiHandle *handle_out);
template <typename T>
T *try_open_protocol(const EfiGuid &guid, EfiHandle *handle_out = nullptr) {
  return static_cast<T *>(try_open_protocol_raw(guid, handle_out));
}

// Output, through ConOut.
void print(const char *text);

// A check prints where it failed and makes efi_main() return an error.
// ASSERT_* also leaves the current function; pair it with DEFER for cleanup.
// EXPECT_* is kept for non-void helpers that return a status or pointer.
//
// KNOWN_GAP* is for something the UEFI specification asks for that lib/uefi
// does not do. It is counted and listed without failing the run, so that these
// stay next to the checks and one becomes an ASSERT_* with its fix.
enum class Check { kExpect, kKnownGap };
bool check(Check kind, bool ok, const char *file, int line, const char *what);
bool check_eq(Check kind, uint64_t expected, uint64_t actual, const char *file,
              int line, const char *what);

// What a check compares and prints: integers, enumerators and pointers alike.
template <typename T>
uint64_t as_u64(T value) {
  return static_cast<uint64_t>(value);
}
template <typename T>
uint64_t as_u64(T *pointer) {
  return reinterpret_cast<uint64_t>(pointer);
}
inline uint64_t as_u64(decltype(nullptr)) { return 0; }

#define CHECK_(kind, cond) \
  check(Check::kind, static_cast<bool>(cond), __FILE__, __LINE__, #cond)
#define CHECK_EQ_(kind, expected, actual)                                    \
  check_eq(Check::kind, as_u64(expected), as_u64(actual), __FILE__, __LINE__, \
           #actual " == " #expected)

#define EXPECT_TRUE(cond) CHECK_(kExpect, cond)
#define EXPECT_EQ(expected, actual) CHECK_EQ_(kExpect, expected, actual)
#define ASSERT_TRUE(cond)           \
  do {                              \
    if (!EXPECT_TRUE(cond)) return; \
  } while (0)
#define ASSERT_EQ(expected, actual)           \
  do {                                        \
    if (!EXPECT_EQ(expected, actual)) return; \
  } while (0)
#define KNOWN_GAP(cond) CHECK_(kKnownGap, cond)
#define KNOWN_GAP_EQ(expected, actual) CHECK_EQ_(kKnownGap, expected, actual)
