// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <uefi/protocols/gbl_efi_avb_protocol.h>
#include <uefi/protocols/gbl_efi_avf_protocol.h>
#include <uefi/protocols/gbl_efi_boot_control_protocol.h>
#include <uefi/protocols/gbl_efi_debug_protocol.h>
#include <uefi/protocols/gbl_efi_fastboot_protocol.h>
#include <uefi/protocols/gbl_efi_fastboot_transport_protocol.h>

#include "payload.h"

namespace {

bool is_lower_ascii(uint32_t ch) { return ch >= 'a' && ch <= 'z'; }

bool is_valid_boot_mode(GblEfiOneShotBootMode mode) {
  return mode == GBL_EFI_ONE_SHOT_BOOT_MODE_NONE ||
         mode == GBL_EFI_ONE_SHOT_BOOT_MODE_BOOTLOADER ||
         mode == GBL_EFI_ONE_SHOT_BOOT_MODE_RECOVERY;
}

constexpr GblEfiAvbDeviceStatus kKnownDeviceStatusFlags =
    GBL_EFI_AVB_DEVICE_STATUS_UNLOCKED |
    GBL_EFI_AVB_DEVICE_STATUS_DM_VERITY_FAILED |
    GBL_EFI_AVB_DEVICE_STATUS_UNLOCKED_CRITICAL |
    GBL_EFI_AVB_DEVICE_STATUS_UNLOCKABLE;

bool is_valid_key_validation(GblEfiAvbKeyValidationStatus status) {
  return status == GBL_EFI_AVB_KEY_VALIDATION_STATUS_INVALID ||
         status == GBL_EFI_AVB_KEY_VALIDATION_STATUS_VALID_CUSTOM_KEY ||
         status == GBL_EFI_AVB_KEY_VALIDATION_STATUS_VALID;
}

}  // namespace

void test_gbl_boot_control() {
  EfiHandle handle = nullptr;
  auto *boot_control = try_open_protocol<GblEfiBootControlProtocol>(
      GBL_EFI_BOOT_CONTROL_PROTOCOL_GUID, &handle);
  if (boot_control == nullptr) {
    return;
  }
  DEFER {
    KNOWN_GAP_EQ(EFI_STATUS_SUCCESS,
                 bs()->close_protocol(handle,
                                      &GBL_EFI_BOOT_CONTROL_PROTOCOL_GUID,
                                      g_image, nullptr));
  };

  // GBL requires major revision 1 (backwards-compatible minor bumps allowed).
  ASSERT_EQ(1, GBL_PROTOCOL_MAJOR_REV(boot_control->revision));
  ASSERT_TRUE(boot_control->get_slot_count != nullptr);
  ASSERT_TRUE(boot_control->get_slot_info != nullptr);
  ASSERT_TRUE(boot_control->get_current_slot != nullptr);
  ASSERT_TRUE(boot_control->set_active_slot != nullptr);
  ASSERT_TRUE(boot_control->get_one_shot_boot_mode != nullptr);
  ASSERT_TRUE(boot_control->handle_loaded_os != nullptr);

  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            boot_control->get_slot_count(boot_control, nullptr));
  uint8_t slot_count = 0;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            boot_control->get_slot_count(boot_control, &slot_count));
  ASSERT_TRUE(slot_count >= 1);

  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            boot_control->get_slot_info(boot_control, 0, nullptr));
  GblEfiSlotInfo current = {};
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            boot_control->get_current_slot(boot_control, nullptr));
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            boot_control->get_current_slot(boot_control, &current));
  ASSERT_TRUE(is_lower_ascii(current.suffix));
  ASSERT_TRUE(current.successful <= 1);

  bool found_current = false;
  for (size_t i = 0; i < slot_count; i++) {
    GblEfiSlotInfo info = {};
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              boot_control->get_slot_info(boot_control, static_cast<uint8_t>(i),
                                          &info));
    ASSERT_TRUE(is_lower_ascii(info.suffix));
    ASSERT_TRUE(info.successful <= 1);
    if (info.suffix == current.suffix) {
      found_current = true;
    }
  }
  ASSERT_TRUE(found_current);

  // Spec: invalid slot index returns EFI_INVALID_PARAMETER. Default lib/uefi
  // returns EFI_NOT_FOUND.
  if (slot_count < UINT8_MAX) {
    GblEfiSlotInfo oob = {};
    const EfiStatus oob_status =
        boot_control->get_slot_info(boot_control, slot_count, &oob);
    ASSERT_TRUE(oob_status != EFI_STATUS_SUCCESS);
    KNOWN_GAP_EQ(EFI_STATUS_INVALID_PARAMETER, oob_status);

    // Probe set_active_slot with an out-of-range index so we never mutate
    // persistent slot metadata on platforms that implement it.
    const EfiStatus set_status =
        boot_control->set_active_slot(boot_control, slot_count);
    if (set_status != EFI_STATUS_UNSUPPORTED) {
      ASSERT_TRUE(set_status == EFI_STATUS_INVALID_PARAMETER ||
                  set_status == EFI_STATUS_ACCESS_DENIED);
    }
  }

  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            boot_control->get_one_shot_boot_mode(boot_control, nullptr));
  GblEfiOneShotBootMode mode = GBL_EFI_ONE_SHOT_BOOT_MODE_RECOVERY;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            boot_control->get_one_shot_boot_mode(boot_control, &mode));
  ASSERT_TRUE(is_valid_boot_mode(mode));

  // HandleLoadedOs(os != NULL) may override HLOS handoff and never return, so
  // only probe the spec's NULL-parameter check (default lib/uefi ignores os).
  const EfiStatus handle_status =
      boot_control->handle_loaded_os(boot_control, nullptr);
  if (handle_status != EFI_STATUS_UNSUPPORTED) {
    KNOWN_GAP_EQ(EFI_STATUS_INVALID_PARAMETER, handle_status);
  }
}

void test_gbl_avb() {
  EfiHandle handle = nullptr;
  auto *avb =
      try_open_protocol<GblEfiAvbProtocol>(GBL_EFI_AVB_PROTOCOL_GUID, &handle);
  if (avb != nullptr) {
    DEFER {
      KNOWN_GAP_EQ(EFI_STATUS_SUCCESS,
                   bs()->close_protocol(handle, &GBL_EFI_AVB_PROTOCOL_GUID,
                                        g_image, nullptr));
    };
    ASSERT_EQ(1, GBL_PROTOCOL_MAJOR_REV(avb->revision));
    // Every entry must be populated; unimplemented methods return
    // EFI_STATUS_UNSUPPORTED rather than leaving a NULL function pointer.
    ASSERT_TRUE(avb->read_partition_attributes != nullptr);
    ASSERT_TRUE(avb->read_device_status != nullptr);
    ASSERT_TRUE(avb->validate_vbmeta_public_key != nullptr);
    ASSERT_TRUE(avb->read_rollback_index != nullptr);
    ASSERT_TRUE(avb->write_rollback_index != nullptr);
    ASSERT_TRUE(avb->read_persistent_value != nullptr);
    ASSERT_TRUE(avb->write_persistent_value != nullptr);
    ASSERT_TRUE(avb->handle_verification_result != nullptr);
    ASSERT_TRUE(avb->write_lock_state != nullptr);
    ASSERT_TRUE(avb->factory_data_reset != nullptr);

    // Exercise read-only methods: skip when UNSUPPORTED, check spec contracts
    // when implemented. Destructive/mutating methods (write_rollback_index,
    // write_persistent_value, handle_verification_result, write_lock_state,
    // factory_data_reset) are only checked for non-null pointers above.
    size_t num_partitions = 0;
    const EfiStatus attr_status =
        avb->read_partition_attributes(avb, &num_partitions, nullptr);
    if (attr_status == EFI_STATUS_SUCCESS) {
      ASSERT_EQ(0, num_partitions);
    } else if (attr_status == EFI_STATUS_BUFFER_TOO_SMALL) {
      ASSERT_TRUE(num_partitions > 0);
    } else {
      ASSERT_EQ(EFI_STATUS_UNSUPPORTED, attr_status);
    }

    GblEfiAvbDeviceStatus status_flags = 0;
    const EfiStatus dev_status = avb->read_device_status(avb, &status_flags);
    if (dev_status != EFI_STATUS_UNSUPPORTED) {
      ASSERT_EQ(EFI_STATUS_SUCCESS, dev_status);
      ASSERT_EQ(0, status_flags & ~kKnownDeviceStatusFlags);
    }

    const uint8_t key[4] = {1, 2, 3, 4};
    GblEfiAvbKeyValidationStatus validation =
        GBL_EFI_AVB_KEY_VALIDATION_STATUS_INVALID;
    const EfiStatus key_status = avb->validate_vbmeta_public_key(
        avb, sizeof(key), key, 0, nullptr, &validation);
    if (key_status != EFI_STATUS_UNSUPPORTED) {
      ASSERT_EQ(EFI_STATUS_SUCCESS, key_status);
      ASSERT_TRUE(is_valid_key_validation(validation));
    }

    uint64_t rollback = 0;
    const EfiStatus rb_status = avb->read_rollback_index(avb, 0, &rollback);
    if (rb_status != EFI_STATUS_UNSUPPORTED &&
        rb_status != EFI_STATUS_NOT_FOUND) {
      ASSERT_EQ(EFI_STATUS_SUCCESS, rb_status);
    }

    uint8_t persistent[8] = {};
    size_t persistent_size = sizeof(persistent);
    const auto *name = reinterpret_cast<const EfiChar8 *>("avb.test");
    const EfiStatus pv_status =
        avb->read_persistent_value(avb, name, &persistent_size, persistent);
    if (pv_status != EFI_STATUS_UNSUPPORTED &&
        pv_status != EFI_STATUS_NOT_FOUND) {
      ASSERT_TRUE(pv_status == EFI_STATUS_SUCCESS ||
                  pv_status == EFI_STATUS_BUFFER_TOO_SMALL);
    }
  }

  // Optional GBL protocols: skip when not provided; if a platform exposes one,
  // verify it opens cleanly and reports major revision 1.
  const EfiGuid *const optional_protocols[] = {
      &GBL_EFI_AVF_PROTOCOL_GUID,
      &GBL_EFI_FASTBOOT_PROTOCOL_GUID,
      &GBL_EFI_FASTBOOT_TRANSPORT_PROTOCOL_GUID,
      &GBL_EFI_DEBUG_PROTOCOL_GUID,
  };
  for (const EfiGuid *guid : optional_protocols) {
    EfiHandle opt_handle = nullptr;
    auto *revision = try_open_protocol<uint64_t>(*guid, &opt_handle);
    if (revision != nullptr) {
      DEFER {
        KNOWN_GAP_EQ(EFI_STATUS_SUCCESS,
                     bs()->close_protocol(opt_handle, guid, g_image, nullptr));
      };
      ASSERT_EQ(1, GBL_PROTOCOL_MAJOR_REV(*revision));
    }
  }
}
