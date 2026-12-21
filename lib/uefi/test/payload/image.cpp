// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include "payload.h"

// What the loader has to get right before the entry point runs. The objects
// here are volatile so that the compiler reads them from the image instead of
// knowing what they hold.

namespace {

volatile uint32_t g_target = 0x600dc0de;
// These hold an address, which is only right once the loader has applied the
// image's base relocations. One is in writable data and one in read only.
volatile uint32_t *volatile g_data_pointer = &g_target;
volatile uint32_t *const volatile kConstPointer = &g_target;

volatile uint32_t g_initialized[] = {0x11111111, 0x22222222, 0x33333333};
volatile uint32_t g_zeroed[1024];

// UEFI spec §2.3.6 (AArch64) requires at least 128 KiB of stack. Leave 16 KiB
// headroom for efi_main() and caller frames, and touch a byte in every 4 KiB
// page of the rest.
constexpr size_t kUefiMinStackSize = 128 * 1024;
constexpr size_t kStackHeadroom = 16 * 1024;
constexpr size_t kStackUse = kUefiMinStackSize - kStackHeadroom;
[[gnu::noinline]] uint64_t touch_stack() {
  volatile uint8_t stack[kStackUse];
  for (size_t i = 0; i < kStackUse; i += 4096) {
    stack[i] = static_cast<uint8_t>(i / 4096);
  }
  uint64_t sum = 0;
  for (size_t i = 0; i < kStackUse; i += 4096) {
    sum += stack[i];
  }
  return sum;
}

uint32_t read_u32(const uint8_t *from) {
  uint32_t value;
  memcpy(&value, from, sizeof(value));
  return value;
}

}  // namespace

uint32_t image_size() {
  constexpr size_t kPeOffset = 0x3c;  // e_lfanew in the DOS header
  constexpr size_t kSizeOfImage = 4 + 20 + 56;  // past signature, file header
  return read_u32(&__ImageBase + read_u32(&__ImageBase + kPeOffset) +
                  kSizeOfImage);
}

void test_image() {
  ASSERT_TRUE(g_image != nullptr);

  // The headers are part of the image in memory, where a debugger and the
  // application itself look for them.
  ASSERT_EQ('M', (&__ImageBase)[0]);
  ASSERT_EQ('Z', (&__ImageBase)[1]);
  ASSERT_TRUE(reinterpret_cast<uintptr_t>(&g_zeroed[1023]) -
                  reinterpret_cast<uintptr_t>(&__ImageBase) <
              image_size());

  ASSERT_EQ(&g_target, g_data_pointer);
  ASSERT_EQ(&g_target, kConstPointer);
  ASSERT_EQ(0x600dc0de, *g_data_pointer);

  ASSERT_EQ(0x11111111, g_initialized[0]);
  ASSERT_EQ(0x33333333, g_initialized[2]);
  uint32_t nonzero = 0;
  for (size_t i = 0; i < sizeof(g_zeroed) / sizeof(g_zeroed[0]); i++) {
    nonzero |= g_zeroed[i];
  }
  ASSERT_EQ(0, nonzero);
  g_zeroed[1023] = 0x5a5a5a5a;
  DEFER { g_zeroed[1023] = 0; };
  ASSERT_EQ(0x5a5a5a5a, g_zeroed[1023]);

  ASSERT_EQ(0, reinterpret_cast<uintptr_t>(__builtin_frame_address(0)) % 16);
  uint64_t expected = 0;
  for (size_t i = 0; i < kStackUse; i += 4096) {
    expected += i / 4096;
  }
  ASSERT_EQ(expected, touch_stack());
}
