/*
 * Copyright (C) 2024 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 */

#include "configuration_table.h"

#include <libfdt.h>
#include <string.h>
#include <uefi/guids.h>
#include <uefi/system_table.h>

#include "debug_support.h"
#include "platform.h"
#include "uefi_platform.h"

EfiStatus setup_configuration_table(EfiSystemTable *system_table,
                                    EfiConfigurationTable *configuration_table) {
  if (system_table == nullptr || configuration_table == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }

  auto *rng_seed = reinterpret_cast<linux_efi_random_seed *>(
      uefi_malloc(sizeof(linux_efi_random_seed) + 512));
  if (rng_seed == nullptr) {
    return EFI_STATUS_OUT_OF_RESOURCES;
  }
  rng_seed->size = 512;
  memset(&rng_seed->bits, 0, rng_seed->size);
  auto &rng = configuration_table[system_table->number_of_table_entries++];
  rng.vendor_guid = LINUX_EFI_RANDOM_SEED_TABLE_GUID;
  rng.vendor_table = rng_seed;

  const void *fdt = get_fdt();
  if (fdt != nullptr) {
    const auto fdt_size = fdt_totalsize(fdt);
    auto *vendor_table = uefi_malloc(fdt_size);
    if (vendor_table == nullptr) {
      return EFI_STATUS_OUT_OF_RESOURCES;
    }
    memcpy(vendor_table, fdt, fdt_size);
    auto &dtb = configuration_table[system_table->number_of_table_entries++];
    dtb.vendor_guid = DEVICE_TREE_GUID;
    dtb.vendor_table = vendor_table;
  }

  auto &debug_image_info_table =
      configuration_table[system_table->number_of_table_entries++];
  debug_image_info_table.vendor_guid = EFI_DEBUG_IMAGE_INFO_TABLE_GUID;
  debug_image_info_table.vendor_table = debug_image_info_table_header();
  return EFI_STATUS_SUCCESS;
}
