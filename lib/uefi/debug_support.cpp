/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include "debug_support.h"

#include <lib/cksum.h>
#include <stdio.h>
#include <string.h>
#include <uefi/boot_service.h>
#include <uefi/protocols/loaded_image_protocol.h>
#include <uefi/types.h>

#include "uefi_platform.h"

namespace {
  struct EfiSystemTablePointer *efi_systab_pointer = nullptr;
}

struct EfiDebugImageInfoTableHeader efi_m_debug_info_table_header = {
  0,
  0,
  nullptr
};

EfiStatus efi_initialize_system_table_pointer(struct EfiSystemTable *system_table) {
  uint32_t crc = 0;
  constexpr auto EFI_SYSTEM_TABLE_SIGNATURE =
    static_cast<u64>(0x5453595320494249ULL);

  /* Allocate efi_system_table_pointer structure with 4MB alignment. */
  efi_systab_pointer = reinterpret_cast<EfiSystemTablePointer *>(alloc_page(sizeof(struct EfiSystemTablePointer), 22));

  if (!efi_systab_pointer) {
    printf("Installing EFI system table pointer failed\n");
    return EFI_STATUS_OUT_OF_RESOURCES;
  }

  memset(efi_systab_pointer, 0, sizeof(struct EfiSystemTablePointer));

  efi_systab_pointer->signature = EFI_SYSTEM_TABLE_SIGNATURE;
  efi_systab_pointer->system_table_base = system_table;

  crc = crc32(crc,
	      (uint8_t *)efi_systab_pointer,
	      sizeof(struct EfiSystemTablePointer));

  efi_systab_pointer->crc32 = crc;

  return EFI_STATUS_SUCCESS;
}

void efi_uninitialize_system_table_pointer() {
  if (efi_systab_pointer != nullptr) {
    free_pages(efi_systab_pointer, 1);
    efi_systab_pointer = nullptr;
  }
}

static uint32_t efi_m_max_table_entries;

static constexpr size_t EFI_DEBUG_TABLE_ENTRY_SIZE = (sizeof(union EfiDebugImageInfo));

EfiStatus efi_core_new_debug_image_info_entry(uint32_t image_info_type,
					      EfiLoadedImageProtocol *loaded_image,
					      EfiHandle image_handle) {
  /* Set the flag indicating that we're in the process of updating
   * the table.
   */
  efi_m_debug_info_table_header.update_status |=
    EFI_DEBUG_IMAGE_INFO_UPDATE_IN_PROGRESS;

  union EfiDebugImageInfo *table;
  table = efi_m_debug_info_table_header.efi_debug_image_info_table;

  if (efi_m_debug_info_table_header.table_size >= efi_m_max_table_entries) {
    /* table is full, re-allocate the buffer increasing the size
     * by 4 KiB.
     */
    uint32_t table_size = efi_m_max_table_entries * EFI_DEBUG_TABLE_ENTRY_SIZE;
    union EfiDebugImageInfo *new_table;
    allocate_pool(EFI_MEMORY_TYPE_BOOT_SERVICES_DATA,
		  table_size + PAGE_SIZE,
		  reinterpret_cast<void **>(&new_table));

    if (!new_table) {
      efi_m_debug_info_table_header.update_status &=
	~EFI_DEBUG_IMAGE_INFO_UPDATE_IN_PROGRESS;
      return EFI_STATUS_OUT_OF_RESOURCES;
    }

    memset(new_table, 0, table_size + PAGE_SIZE);

    /* Copy the old table into the new one. */
    memcpy(new_table, table, table_size);
    /* Free the old table. */
    free_pool(table);
    /* Update the table header. */
    table = new_table;
    efi_m_debug_info_table_header.efi_debug_image_info_table =
      new_table;

    /* Enlarge the max table entries and set the first empty
     * entry index to be the original max table entries.
     */
    efi_m_max_table_entries +=
      PAGE_SIZE / EFI_DEBUG_TABLE_ENTRY_SIZE;
  }

  /* We always put the next entry at the end of the currently consumed
   * table (i.e. first free entry)
   */
  uint32_t index = efi_m_debug_info_table_header.table_size;

  /* Allocate data for new entry. */
  allocate_pool(EFI_MEMORY_TYPE_BOOT_SERVICES_DATA,
		      sizeof(struct EfiDebugImageInfoNormal),
		      reinterpret_cast<void **>(&table[index].normal_image));
  if (table[index].normal_image) {
    /* Update the entry. */
    table[index].normal_image->image_info_type = image_info_type;
    table[index].normal_image->loaded_image_protocol_instance =
      loaded_image;
    table[index].normal_image->image_handle = image_handle;

    /* Increase the number of EFI_DEBUG_IMAGE_INFO elements and
     * set the efi_m_debug_info_table_header in modified status.
     */
    efi_m_debug_info_table_header.table_size++;
    efi_m_debug_info_table_header.update_status |=
      EFI_DEBUG_IMAGE_INFO_TABLE_MODIFIED;
  } else {
    return EFI_STATUS_OUT_OF_RESOURCES;
  }

  efi_m_debug_info_table_header.update_status &=
    ~EFI_DEBUG_IMAGE_INFO_UPDATE_IN_PROGRESS;

  return EFI_STATUS_SUCCESS;
}

void efi_core_remove_debug_image_info_entry(EfiHandle image_handle)
{
  efi_m_debug_info_table_header.update_status |=
    EFI_DEBUG_IMAGE_INFO_UPDATE_IN_PROGRESS;

  union EfiDebugImageInfo *table;
  table = efi_m_debug_info_table_header.efi_debug_image_info_table;

  for (uint32_t index = 0; index < efi_m_max_table_entries; index++) {
    if (table[index].normal_image &&
	table[index].normal_image->image_handle == image_handle) {
      /* Found a match. Free up the table entry.
       * Move the tail of the table one slot to the front.
       */
      free_pool(table[index].normal_image);

      memmove(&table[index],
	      &table[index + 1],
	      (efi_m_debug_info_table_header.table_size -
	       index - 1) * EFI_DEBUG_TABLE_ENTRY_SIZE);

      /* Decrease the number of EFI_DEBUG_IMAGE_INFO
       * elements and set the efi_m_debug_info_table_header
       * in modified status.
       */
      efi_m_debug_info_table_header.table_size--;
      table[efi_m_debug_info_table_header.table_size].normal_image =
	nullptr;
      efi_m_debug_info_table_header.update_status |=
	EFI_DEBUG_IMAGE_INFO_TABLE_MODIFIED;
      break;
    }
  }

  efi_m_debug_info_table_header.update_status &=
    ~EFI_DEBUG_IMAGE_INFO_UPDATE_IN_PROGRESS;
}

EfiStatus setup_debug_support(EfiLoadedImageProtocol *loaded_image,
			      EfiHandle image_handle) {
  return efi_core_new_debug_image_info_entry(EFI_DEBUG_IMAGE_INFO_TYPE_NORMAL,
					     loaded_image,
					     image_handle);
}

void teardown_debug_support(EfiHandle image_handle) {
  union EfiDebugImageInfo *table = efi_m_debug_info_table_header.efi_debug_image_info_table;

  for (uint32_t index = 0; index < efi_m_debug_info_table_header.table_size; index++) {
    if (table[index].normal_image &&
	table[index].normal_image->image_handle == image_handle) {
      /* Found a match. The loaded image protocol is the loader's to free. */
      efi_core_remove_debug_image_info_entry(image_handle);

      if (efi_m_debug_info_table_header.table_size == 0) {
        free_pool(efi_m_debug_info_table_header.efi_debug_image_info_table);
        efi_m_debug_info_table_header = {};
        efi_m_max_table_entries = 0;
      }

      return;
    }
  }
}
