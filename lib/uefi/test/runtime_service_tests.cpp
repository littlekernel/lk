// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <kernel/vm.h>
#include <lib/unittest.h>
#include <lk/err.h>
#include <platform.h>
#include <stdint.h>
#include <string.h>
#include <uefi/guids.h>
#include <uefi/types.h>

#include "../charset.h"
#include "../configuration_table.h"
#include "../defer.h"
#include "../runtime_service_provider.h"
#include "../text_protocol.h"
#include "../variable_mem.h"

namespace {

constexpr EfiGuid kTestVarGuid = {
    0x7e6d5c4b,
    0x3a29,
    0x4817,
    {0x90, 0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0xf6, 0x07}};

bool reset_type_mapping() {
  BEGIN_TEST;
  ASSERT_EQ(HALT_ACTION_SHUTDOWN,
            efi_reset_type_to_halt_action(EFI_RESET_TYPE_SHUTDOWN));
  ASSERT_EQ(HALT_ACTION_REBOOT,
            efi_reset_type_to_halt_action(EFI_RESET_TYPE_COLD));
  ASSERT_EQ(HALT_ACTION_REBOOT,
            efi_reset_type_to_halt_action(EFI_RESET_TYPE_WARM));
  ASSERT_EQ(HALT_ACTION_REBOOT,
            efi_reset_type_to_halt_action(EFI_RESET_TYPE_PLATFORM_SPECIFIC));
  ASSERT_EQ(HALT_ACTION_REBOOT,
            efi_reset_type_to_halt_action(static_cast<EfiResetType>(99)));
  END_TEST;
}

bool variable_store_bounds_and_oom() {
  BEGIN_TEST;
  static constexpr char16_t kName[] = u"LkVarSafetyTest";
  DEFER {
    efi_set_variable(kName, &kTestVarGuid, EFI_VARIABLE_BOOTSERVICE_ACCESS,
                     nullptr, 0);
  };

  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            efi_set_variable(nullptr, &kTestVarGuid,
                             EFI_VARIABLE_BOOTSERVICE_ACCESS, "a", 1));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            efi_set_variable(u"", &kTestVarGuid,
                             EFI_VARIABLE_BOOTSERVICE_ACCESS, "a", 1));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            efi_set_variable(kName, &kTestVarGuid,
                             EFI_VARIABLE_BOOTSERVICE_ACCESS, nullptr, 1));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            efi_get_variable(nullptr, &kTestVarGuid, nullptr, nullptr,
                             nullptr));

  ASSERT_EQ(EFI_STATUS_SUCCESS,
            efi_set_variable(kName, &kTestVarGuid,
                             EFI_VARIABLE_BOOTSERVICE_ACCESS, "abc", 3));
  // Compute a request larger than all physical RAM so malloc() cleanly fails
  // without overflowing 32-bit page counts inside the kernel page allocator.
  size_t total_ram = 0;
  pmm_arena_t *arena = nullptr;
  list_for_every_entry(get_arena_list(), arena, pmm_arena_t, node) {
    total_ram += arena->size;
  }
  const size_t oom_size = total_ram + 64ul * 1024 * 1024;

  // Failed overwrite or overflowing append must return OUT_OF_RESOURCES and
  // preserve the existing value.
  ASSERT_EQ(EFI_STATUS_OUT_OF_RESOURCES,
            efi_set_variable(kName, &kTestVarGuid,
                             EFI_VARIABLE_BOOTSERVICE_ACCESS |
                                 EFI_VARIABLE_APPEND_WRITE,
                             "x", SIZE_MAX));
  ASSERT_EQ(EFI_STATUS_OUT_OF_RESOURCES,
            efi_set_variable(kName, &kTestVarGuid,
                             EFI_VARIABLE_BOOTSERVICE_ACCESS, "x", oom_size));

  char *data = nullptr;
  size_t size = 0;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            efi_get_variable(kName, &kTestVarGuid, nullptr, &data, &size));
  ASSERT_EQ(3u, size);
  ASSERT_NONNULL(data);
  ASSERT_BYTES_EQ(reinterpret_cast<const uint8_t *>("abc"),
                  reinterpret_cast<const uint8_t *>(data), 3);

  // Zero-byte append leaves the variable intact; plain zero-byte write deletes.
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            efi_set_variable(kName, &kTestVarGuid,
                             EFI_VARIABLE_BOOTSERVICE_ACCESS |
                                 EFI_VARIABLE_APPEND_WRITE,
                             nullptr, 0));
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            efi_get_variable(kName, &kTestVarGuid, nullptr, &data, &size));
  ASSERT_EQ(3u, size);
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            efi_set_variable(kName, &kTestVarGuid,
                             EFI_VARIABLE_BOOTSERVICE_ACCESS, nullptr, 0));
  ASSERT_EQ(EFI_STATUS_NOT_FOUND,
            efi_get_variable(kName, &kTestVarGuid, nullptr, &data, &size));
  END_TEST;
}

bool text_and_config_null_guards() {
  BEGIN_TEST;
  EfiSimpleTextOutputProtocol console = get_text_output_protocol();
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            console.output_string(&console, nullptr));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            console.test_string(&console, nullptr));
  uint16_t empty[] = {0};
  ASSERT_EQ(EFI_STATUS_SUCCESS, console.test_string(&console, empty));

  EfiSystemTable st{};
  EfiConfigurationTable cfg{};
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            setup_configuration_table(nullptr, &cfg));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            setup_configuration_table(&st, nullptr));
  END_TEST;
}

bool charset_zero_size_and_null_guards() {
  BEGIN_TEST;
  char16_t u16[4] = {u'X', u'X', u'X', u'X'};
  char u8[4] = {'Y', 'Y', 'Y', 'Y'};

  ASSERT_EQ(0u, utf16_strlen(nullptr));
  ASSERT_EQ(ERR_INVALID_ARGS, utf8_to_utf16(u16, "abc", 0));
  ASSERT_EQ(u'X', u16[0], "zero-size utf8_to_utf16 must not write");
  ASSERT_EQ(ERR_INVALID_ARGS, utf8_to_utf16(nullptr, "abc", 4));
  ASSERT_EQ(ERR_INVALID_ARGS, utf8_to_utf16(u16, nullptr, 4));

  ASSERT_EQ(ERR_INVALID_ARGS, utf16_to_utf8(u8, u"abc", 0));
  ASSERT_EQ('Y', u8[0], "zero-size utf16_to_utf8 must not write");
  ASSERT_EQ(ERR_INVALID_ARGS, utf16_to_utf8(nullptr, u"abc", 4));
  ASSERT_EQ(ERR_INVALID_ARGS, utf16_to_utf8(u8, nullptr, 4));

  ASSERT_EQ(0, utf8_to_utf16(u16, "hello", 1));
  ASSERT_EQ(0, u16[0]);
  ASSERT_EQ(u'X', u16[1]);
  ASSERT_EQ(0, utf8_to_utf16(u16, "hello", 4));
  ASSERT_EQ(u'h', u16[0]);
  ASSERT_EQ(u'e', u16[1]);
  ASSERT_EQ(u'l', u16[2]);
  ASSERT_EQ(0, u16[3]);

  ASSERT_EQ(0, utf16_to_utf8(u8, u"world", 1));
  ASSERT_EQ('\0', u8[0]);
  ASSERT_EQ('Y', u8[1]);
  ASSERT_EQ(0, utf16_to_utf8(u8, u"world", 4));
  ASSERT_EQ(0, strcmp("wor", u8));
  END_TEST;
}

BEGIN_TEST_CASE(uefi_runtime_service_tests)
RUN_TEST(reset_type_mapping)
RUN_TEST(variable_store_bounds_and_oom)
RUN_TEST(text_and_config_null_guards)
RUN_TEST(charset_zero_size_and_null_guards)
END_TEST_CASE(uefi_runtime_service_tests)

}  // namespace
