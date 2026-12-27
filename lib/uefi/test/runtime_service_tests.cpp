// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <lib/unittest.h>
#include <platform.h>
#include <uefi/types.h>

#include "../runtime_service_provider.h"

namespace {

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

BEGIN_TEST_CASE(uefi_runtime_service_tests)
RUN_TEST(reset_type_mapping)
END_TEST_CASE(uefi_runtime_service_tests)

}  // namespace
