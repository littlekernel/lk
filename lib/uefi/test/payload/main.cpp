// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include "fixture.h"
#include "payload.h"

// Runs the tests in turn and returns EFI_STATUS_SUCCESS if every check held.
// Between them the tests cover the boot services, runtime services, and
// protocols GBL exercises across the Android boot flow (except
// ExitBootServices() and ResetSystem(), which leave a test nowhere to report
// to).

EfiHandle g_image;
EfiSystemTable *g_st;

namespace {

struct Test {
  const char *name;
  void (*run)();
};

const Test kTests[] = {
    {"image", test_image},
    {"system_table", test_system_table},
    {"configuration_tables", test_configuration_tables},
    {"console", test_console},
    {"pool", test_pool},
    {"pages", test_pages},
    {"memory_map", test_memory_map},
    {"memory_services", test_memory_services},
    {"events", test_events},
    {"timing", test_timing},
    {"protocols", test_protocols},
    {"block_io", test_block_io},
    {"variables", test_variables},
    {"gbl_boot_control", test_gbl_boot_control},
    {"gbl_avb", test_gbl_avb},
    {"gbl_boot_memory", test_gbl_boot_memory},
    {"gbl_os_configuration", test_gbl_os_configuration},
    {"rng", test_rng},
    {"dt_fixup", test_dt_fixup},
};

size_t g_checks;
size_t g_failures;
size_t g_known_gaps;
bool g_list_known_gaps;

void print_hex(uint64_t value) {
  char text[2 + 16 + 1] = "0x";
  size_t length = 2;
  for (int shift = 60; shift >= 0; shift -= 4) {
    const unsigned digit = (value >> shift) & 0xf;
    if (digit != 0 || length > 2 || shift == 0) {
      text[length++] = "0123456789abcdef"[digit];
    }
  }
  text[length] = 0;
  print(text);
}

void print_dec(uint64_t value) {
  char text[21];
  size_t start = sizeof(text) - 1;
  text[start] = 0;
  do {
    text[--start] = static_cast<char>('0' + value % 10);
    value /= 10;
  } while (value != 0);
  print(&text[start]);
}

// Counts the result of a check and says whether it starts a line about it.
bool record(Check kind, bool ok, const char *file, int line, const char *what) {
  if (kind == Check::kExpect) {
    g_checks++;
  }
  if (ok) {
    return false;
  }
  if (kind == Check::kKnownGap) {
    g_known_gaps++;
    if (!g_list_known_gaps) {
      return false;
    }
  } else {
    g_failures++;
  }
  print("    ");
  print(file);
  print(":");
  print_dec(static_cast<uint64_t>(line));
  print(kind == Check::kExpect ? ": FAILED " : ": known gap: ");
  print(what);
  return true;
}

}  // namespace

void *try_open_protocol_raw(const EfiGuid &guid, EfiHandle *handle_out) {
  EfiHandle handles[4] = {};
  size_t size = sizeof(handles);
  const EfiStatus locate = bs()->locate_handle(
      EFI_LOCATE_HANDLE_SEARCH_TYPE_BY_PROTOCOL, &guid, nullptr, &size,
      handles);
  if (locate == EFI_STATUS_NOT_FOUND) {
    return nullptr;
  }
  if (!EXPECT_EQ(EFI_STATUS_SUCCESS, locate) ||
      !EXPECT_TRUE(size >= sizeof(EfiHandle)) ||
      !EXPECT_EQ(0, size % sizeof(EfiHandle)) ||
      !EXPECT_TRUE(handles[0] != nullptr)) {
    return nullptr;
  }
  const void *interface = nullptr;
  if (!EXPECT_EQ(
          EFI_STATUS_SUCCESS,
          bs()->open_protocol(handles[0], &guid, &interface, g_image, nullptr,
                              EFI_OPEN_PROTOCOL_ATTRIBUTE_BY_HANDLE_PROTOCOL)) ||
      !EXPECT_TRUE(interface != nullptr)) {
    return nullptr;
  }
  if (handle_out != nullptr) {
    *handle_out = handles[0];
  }
  return const_cast<void *>(interface);
}

void print(const char *text) {
  EfiChar16 buffer[128];
  while (*text != 0) {
    size_t length = 0;
    while (*text != 0 && length < sizeof(buffer) / sizeof(buffer[0]) - 1) {
      buffer[length++] = static_cast<EfiChar16>(*text++);
    }
    buffer[length] = 0;
    g_st->con_out->output_string(g_st->con_out, buffer);
  }
}

bool check(Check kind, bool ok, const char *file, int line, const char *what) {
  if (record(kind, ok, file, line, what)) {
    print("\r\n");
  }
  return ok;
}

bool check_eq(Check kind, uint64_t expected, uint64_t actual, const char *file,
              int line, const char *what) {
  if (record(kind, expected == actual, file, line, what)) {
    print(", it is ");
    print_hex(actual);
    print("\r\n");
  }
  return expected == actual;
}

extern "C" EfiStatus efi_main(EfiHandle image, EfiSystemTable *system_table) {
  g_image = image;
  g_st = system_table;
  // The kernel sets this variable before a repeat run. One that is there
  // answers a read with no room by saying how much it needs.
  size_t size = 0;
  auto *repeat = reinterpret_cast<const EfiChar16 *>(kFixtureRepeatName);
  const EfiStatus status =
      rt()->get_variable(repeat, &kFixtureGuid, nullptr, &size, nullptr);
  g_list_known_gaps = status != EFI_STATUS_BUFFER_TOO_SMALL;
  for (const Test &test : kTests) {
    print("payload: ");
    print(test.name);
    print("\r\n");
    test.run();
  }
  print("payload: ");
  print_dec(g_checks);
  print(" checks, ");
  print_dec(g_failures);
  print(" failed, ");
  print_dec(g_known_gaps);
  print(" known gaps\r\n");
  return g_failures == 0 ? EFI_STATUS_SUCCESS : EFI_STATUS_ABORTED;
}

extern "C" void *memcpy(void *dest, const void *src, size_t count) {
  auto *to = static_cast<uint8_t *>(dest);
  auto *from = static_cast<const uint8_t *>(src);
  while (count-- != 0) {
    *to++ = *from++;
  }
  return dest;
}

extern "C" void *memset(void *dest, int value, size_t count) {
  auto *to = static_cast<uint8_t *>(dest);
  while (count-- != 0) {
    *to++ = static_cast<uint8_t>(value);
  }
  return dest;
}

extern "C" int memcmp(const void *a, const void *b, size_t count) {
  auto *left = static_cast<const uint8_t *>(a);
  auto *right = static_cast<const uint8_t *>(b);
  for (; count != 0; count--, left++, right++) {
    if (*left != *right) {
      return *left < *right ? -1 : 1;
    }
  }
  return 0;
}
