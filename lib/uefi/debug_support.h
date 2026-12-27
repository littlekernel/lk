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

#pragma once

#include <stdint.h>
#include <uefi/protocols/loaded_image_protocol.h>
#include <uefi/system_table.h>
#include <uefi/types.h>

inline constexpr uint32_t EFI_DEBUG_IMAGE_INFO_UPDATE_IN_PROGRESS = 0x01;
inline constexpr uint32_t EFI_DEBUG_IMAGE_INFO_TABLE_MODIFIED = 0x02;

inline constexpr uint32_t EFI_DEBUG_IMAGE_INFO_TYPE_NORMAL = 0x01;

struct EfiSystemTablePointer {
  uint64_t signature;
  EfiSystemTable *system_table_base;
  uint32_t crc32;
};

struct EfiDebugImageInfoNormal {
  uint32_t image_info_type;
  EfiLoadedImageProtocol *loaded_image_protocol_instance;
  EfiHandle image_handle;
};

union EfiDebugImageInfo {
  uint32_t *image_info_type;
  EfiDebugImageInfoNormal *normal_image;
};

struct EfiDebugImageInfoTableHeader {
  volatile uint32_t update_status;
  uint32_t table_size;
  EfiDebugImageInfo *efi_debug_image_info_table;
};

EfiStatus efi_initialize_system_table_pointer(EfiSystemTable *system_table);
void efi_uninitialize_system_table_pointer();

// Lists the image in the debug image info table. The entry points at
// loaded_image, which has to stay until teardown_debug_support().
EfiStatus setup_debug_support(EfiLoadedImageProtocol *loaded_image,
                              EfiHandle image_handle);
void teardown_debug_support(EfiHandle image_handle);

EfiDebugImageInfoTableHeader *debug_image_info_table_header();
