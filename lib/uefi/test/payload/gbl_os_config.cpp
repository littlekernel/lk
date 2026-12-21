// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <uefi/protocols/gbl_efi_os_configuration_protocol.h>
#include <uefi/protocols/random_number_generator_protocol.h>

#include "payload.h"

namespace {

size_t cstr_len(const char *s) {
  size_t len = 0;
  while (s[len] != 0) {
    len++;
  }
  return len;
}

bool has_nul(const uint8_t *buf, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (buf[i] == 0) {
      return true;
    }
  }
  return false;
}

// Minimal valid v17 FDT (root node "/" only, 72 bytes, 8-byte aligned).
alignas(8) constexpr uint8_t kMinimalFdt[72] = {
    // Header (40 bytes)
    0xd0, 0x0d, 0xfe, 0xed,  // magic
    0x00, 0x00, 0x00, 0x48,  // totalsize = 72
    0x00, 0x00, 0x00, 0x38,  // off_dt_struct = 56
    0x00, 0x00, 0x00, 0x48,  // off_dt_strings = 72
    0x00, 0x00, 0x00, 0x28,  // off_mem_rsvmap = 40
    0x00, 0x00, 0x00, 0x11,  // version = 17
    0x00, 0x00, 0x00, 0x10,  // last_comp_version = 16
    0x00, 0x00, 0x00, 0x00,  // boot_cpuid_phys = 0
    0x00, 0x00, 0x00, 0x00,  // size_dt_strings = 0
    0x00, 0x00, 0x00, 0x10,  // size_dt_struct = 16
    // Memory reservation map terminator (16 bytes)
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    // Structure block (16 bytes): BEGIN_NODE "", END_NODE, END
    0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x09,
};

using FixupMethod = EfiStatus (*)(GblEfiOsConfigurationProtocol *self,
                                  size_t in_size, const EfiChar8 *in_buf,
                                  size_t *out_size, EfiChar8 *out_buf);

// Probes required size with a 1-byte buffer and validates the spec contract:
// UNSUPPORTED skips, SUCCESS fits in `tiny` without NUL bytes, and
// BUFFER_TOO_SMALL reports the required size for a second call.
void check_fixup_buffer(GblEfiOsConfigurationProtocol *os_config,
                        FixupMethod method, const char *input) {
  const size_t input_len = cstr_len(input);
  const auto *input_bytes = reinterpret_cast<const EfiChar8 *>(input);
  uint8_t tiny[1] = {};
  size_t required = sizeof(tiny);
  const EfiStatus probe =
      method(os_config, input_len, input_bytes, &required, tiny);
  if (probe == EFI_STATUS_UNSUPPORTED) {
    return;
  }
  if (probe == EFI_STATUS_SUCCESS) {
    ASSERT_TRUE(required <= sizeof(tiny));
    ASSERT_TRUE(!has_nul(tiny, required));
    return;
  }
  ASSERT_EQ(EFI_STATUS_BUFFER_TOO_SMALL, probe);
  ASSERT_TRUE(required > sizeof(tiny));

  void *buf = nullptr;
  const size_t capacity = required + 16;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            bs()->allocate_pool(EFI_MEMORY_TYPE_LOADER_DATA, capacity, &buf));
  DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->free_pool(buf)); };

  size_t out_size = capacity;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            method(os_config, input_len, input_bytes, &out_size,
                   static_cast<EfiChar8 *>(buf)));
  ASSERT_TRUE(out_size <= capacity);
  ASSERT_EQ(required, out_size);
  ASSERT_TRUE(!has_nul(static_cast<const uint8_t *>(buf), out_size));
}

}  // namespace

void test_gbl_os_configuration() {
  EfiHandle handle = nullptr;
  auto *os_config = try_open_protocol<GblEfiOsConfigurationProtocol>(
      GBL_EFI_OS_CONFIGURATION_PROTOCOL_GUID, &handle);
  if (os_config == nullptr) {
    return;
  }
  DEFER {
    KNOWN_GAP_EQ(
        EFI_STATUS_SUCCESS,
        bs()->close_protocol(handle, &GBL_EFI_OS_CONFIGURATION_PROTOCOL_GUID,
                             g_image, nullptr));
  };

  ASSERT_EQ(1, GBL_PROTOCOL_MAJOR_REV(os_config->revision));
  ASSERT_TRUE(os_config->fixup_bootconfig != nullptr);
  ASSERT_TRUE(os_config->select_device_trees != nullptr);
  ASSERT_TRUE(os_config->select_fit_configuration != nullptr);
  const bool has_cmdline_fixup =
      GBL_PROTOCOL_MINOR_REV(os_config->revision) >= 1;
  if (has_cmdline_fixup) {
    ASSERT_TRUE(os_config->fixup_kernel_commandline != nullptr);
  }

  // select_device_trees(): non-empty NULL must fail unless UNSUPPORTED; when
  // supported, selection must obey the spec rules (exactly 1 base DTB and at
  // most 1 pVM DA overlay).
  const EfiStatus null_dt_status =
      os_config->select_device_trees(os_config, 1, nullptr);
  if (null_dt_status != EFI_STATUS_UNSUPPORTED) {
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER, null_dt_status);
  }

  // GBL initializes every component's `selected` flag to false before calling.
  GblEfiVerifiedDeviceTree components[4] = {};
  components[0].metadata.source = GBL_EFI_DEVICE_TREE_SOURCE_DTBO;
  components[0].metadata.type = GBL_EFI_DEVICE_TREE_TYPE_OVERLAY;
  components[0].device_tree = kMinimalFdt;
  components[1].metadata.source = GBL_EFI_DEVICE_TREE_SOURCE_VENDOR_BOOT;
  components[1].metadata.type = GBL_EFI_DEVICE_TREE_TYPE_DEVICE_TREE;
  components[1].device_tree = kMinimalFdt;
  components[2].metadata.source = GBL_EFI_DEVICE_TREE_SOURCE_DTB;
  components[2].metadata.type = GBL_EFI_DEVICE_TREE_TYPE_DEVICE_TREE;
  components[2].device_tree = kMinimalFdt;
  components[3].metadata.source = GBL_EFI_DEVICE_TREE_SOURCE_DTBO;
  components[3].metadata.type = GBL_EFI_DEVICE_TREE_TYPE_OVERLAY;
  components[3].device_tree = kMinimalFdt;
  const EfiStatus select_status =
      os_config->select_device_trees(os_config, 4, components);
  if (select_status != EFI_STATUS_UNSUPPORTED) {
    ASSERT_EQ(EFI_STATUS_SUCCESS, select_status);
    size_t selected_base = 0;
    size_t selected_pvm_da = 0;
    for (const GblEfiVerifiedDeviceTree &c : components) {
      if (!c.selected) {
        continue;
      }
      if (c.metadata.type == GBL_EFI_DEVICE_TREE_TYPE_DEVICE_TREE) {
        selected_base++;
      } else if (c.metadata.type == GBL_EFI_DEVICE_TREE_TYPE_PVM_DA_OVERLAY) {
        selected_pvm_da++;
      }
    }
    ASSERT_EQ(1, selected_base);
    ASSERT_TRUE(selected_pvm_da <= 1);
  }

  // With no base device tree in the list, selection cannot succeed (spec rule
  // 1 requires exactly one base DTB).
  GblEfiVerifiedDeviceTree overlay_only = components[0];
  overlay_only.selected = false;
  ASSERT_TRUE(os_config->select_device_trees(os_config, 1, &overlay_only) !=
              EFI_STATUS_SUCCESS);

  if (has_cmdline_fixup) {
    check_fixup_buffer(os_config, os_config->fixup_kernel_commandline,
                       "androidboot.slot_suffix=_a");
  }
  check_fixup_buffer(os_config, os_config->fixup_bootconfig,
                     "androidboot.verifiedbootstate=orange\n");

  const uint8_t dummy_fit[4] = {0xd0, 0x0d, 0xfe, 0xed};
  size_t fit_offset = 0;
  const EfiStatus fit_status = os_config->select_fit_configuration(
      os_config, sizeof(dummy_fit), dummy_fit, 0, nullptr, &fit_offset);
  if (fit_status != EFI_STATUS_UNSUPPORTED) {
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER, fit_status);
  }
}

void test_rng() {
  EfiHandle handle = nullptr;
  auto *rng = try_open_protocol<EfiRngProtocol>(EFI_RNG_PROTOCOL_GUID, &handle);
  if (rng == nullptr) {
    return;
  }
  DEFER {
    KNOWN_GAP_EQ(EFI_STATUS_SUCCESS,
                 bs()->close_protocol(handle, &EFI_RNG_PROTOCOL_GUID, g_image,
                                      nullptr));
  };
  // GBL does not call GetInfo(); allow platforms to omit it or return
  // UNSUPPORTED, and validate the UEFI spec contract when implemented.
  if (rng->get_info != nullptr) {
    const EfiStatus null_info = rng->get_info(rng, nullptr, nullptr);
    if (null_info != EFI_STATUS_UNSUPPORTED) {
      ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER, null_info);
    }
    size_t list_size = 0;
    const EfiStatus probe = rng->get_info(rng, &list_size, nullptr);
    if (probe == EFI_STATUS_BUFFER_TOO_SMALL) {
      ASSERT_TRUE(list_size > 0);
      ASSERT_EQ(0, list_size % sizeof(EfiRngAlgorithm));
      void *list = nullptr;
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                bs()->allocate_pool(EFI_MEMORY_TYPE_LOADER_DATA, list_size,
                                    &list));
      DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->free_pool(list)); };
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                rng->get_info(rng, &list_size,
                              static_cast<EfiRngAlgorithm *>(list)));
      ASSERT_TRUE(list_size > 0);
      ASSERT_EQ(0, list_size % sizeof(EfiRngAlgorithm));
    } else if (probe != EFI_STATUS_UNSUPPORTED) {
      ASSERT_EQ(EFI_STATUS_SUCCESS, probe);
    }
  }

  ASSERT_TRUE(rng->get_rng != nullptr);
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            rng->get_rng(rng, nullptr, 32, nullptr));

  // GBL's get_random_seed() requests EFI_RNG_ALGORITHM_RAW_GUID first and falls
  // back to the default algorithm (NULL) on UNSUPPORTED or NOT_READY.
  uint8_t bytes[32] = {};
  EfiStatus status =
      rng->get_rng(rng, &EFI_RNG_ALGORITHM_RAW_GUID, sizeof(bytes), bytes);
  if (status == EFI_STATUS_UNSUPPORTED || status == EFI_STATUS_NOT_READY) {
    status = rng->get_rng(rng, nullptr, sizeof(bytes), bytes);
  }
  if (KNOWN_GAP_EQ(EFI_STATUS_SUCCESS, status)) {
    uint8_t bits = 0;
    for (uint8_t b : bytes) {
      bits |= b;
    }
    ASSERT_TRUE(bits != 0);
  }
}
