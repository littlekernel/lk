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

#include <arch/defines.h>
#include <lib/cksum.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <uefi/boot_service.h>
#include <uefi/protocols/loaded_image_protocol.h>
#include <uefi/types.h>

#include <span>

#include "uefi_platform.h"

namespace {

constexpr uint64_t kEfiSystemTableSignature = 0x5453595320494249ULL;
constexpr size_t kSystemTablePointerAlignLog2 = 22;  // 4 MiB per UEFI spec.

static_assert(sizeof(EfiSystemTablePointer) <= PAGE_SIZE);

EfiSystemTablePointer *efi_systab_pointer = nullptr;

template <typename T>
T *alloc_boot_pool(size_t count = 1) {
  if (count > SIZE_MAX / sizeof(T)) {
    return nullptr;
  }
  void *raw = nullptr;
  if (allocate_pool(EFI_MEMORY_TYPE_BOOT_SERVICES_DATA, count * sizeof(T),
                    &raw) != EFI_STATUS_SUCCESS) {
    return nullptr;
  }
  return static_cast<T *>(raw);
}

class DebugImageInfoTable {
 public:
  EfiDebugImageInfoTableHeader *header() { return &header_; }

  EfiStatus Add(uint32_t image_info_type, EfiLoadedImageProtocol *loaded_image,
                EfiHandle image_handle) {
    UpdateGuard guard(header_);
    if (header_.table_size >= capacity_ && !Grow()) {
      return EFI_STATUS_OUT_OF_RESOURCES;
    }

    auto *entry = alloc_boot_pool<EfiDebugImageInfoNormal>();
    if (entry == nullptr) {
      return EFI_STATUS_OUT_OF_RESOURCES;
    }
    *entry = {};
    entry->image_info_type = image_info_type;
    entry->loaded_image_protocol_instance = loaded_image;
    entry->image_handle = image_handle;

    header_.efi_debug_image_info_table[header_.table_size].normal_image = entry;
    header_.table_size++;
    header_.update_status =
        header_.update_status | EFI_DEBUG_IMAGE_INFO_TABLE_MODIFIED;
    return EFI_STATUS_SUCCESS;
  }

  void Remove(EfiHandle image_handle) {
    UpdateGuard guard(header_);
    std::span<EfiDebugImageInfo> entries(header_.efi_debug_image_info_table,
                                         header_.table_size);
    for (size_t i = 0; i < entries.size(); ++i) {
      if (entries[i].normal_image == nullptr ||
          entries[i].normal_image->image_handle != image_handle) {
        continue;
      }

      free_pool(entries[i].normal_image);
      const size_t tail = entries.size() - i - 1;
      if (tail > 0) {
        memmove(&entries[i], &entries[i + 1], tail * sizeof(EfiDebugImageInfo));
      }
      header_.table_size--;
      header_.efi_debug_image_info_table[header_.table_size].normal_image =
          nullptr;
      header_.update_status =
          header_.update_status | EFI_DEBUG_IMAGE_INFO_TABLE_MODIFIED;
      break;
    }

    if (header_.table_size == 0 &&
        header_.efi_debug_image_info_table != nullptr) {
      free_pool(header_.efi_debug_image_info_table);
      header_.efi_debug_image_info_table = nullptr;
      capacity_ = 0;
    }
  }

 private:
  class UpdateGuard {
   public:
    explicit UpdateGuard(EfiDebugImageInfoTableHeader &header)
        : header_(header) {
      header_.update_status =
          header_.update_status | EFI_DEBUG_IMAGE_INFO_UPDATE_IN_PROGRESS;
    }
    ~UpdateGuard() {
      header_.update_status =
          header_.update_status & ~EFI_DEBUG_IMAGE_INFO_UPDATE_IN_PROGRESS;
    }

    UpdateGuard(const UpdateGuard &) = delete;
    UpdateGuard &operator=(const UpdateGuard &) = delete;

   private:
    EfiDebugImageInfoTableHeader &header_;
  };

  bool Grow() {
    constexpr size_t kEntriesPerPage = PAGE_SIZE / sizeof(EfiDebugImageInfo);
    static_assert(kEntriesPerPage > 0);
    const size_t new_capacity = static_cast<size_t>(capacity_) + kEntriesPerPage;
    if (new_capacity > UINT32_MAX) {
      return false;
    }

    auto *new_table = alloc_boot_pool<EfiDebugImageInfo>(new_capacity);
    if (new_table == nullptr) {
      return false;
    }
    memset(new_table, 0, new_capacity * sizeof(EfiDebugImageInfo));

    if (header_.efi_debug_image_info_table != nullptr) {
      if (header_.table_size > 0) {
        memcpy(new_table, header_.efi_debug_image_info_table,
               static_cast<size_t>(header_.table_size) *
                   sizeof(EfiDebugImageInfo));
      }
      free_pool(header_.efi_debug_image_info_table);
    }

    header_.efi_debug_image_info_table = new_table;
    capacity_ = static_cast<uint32_t>(new_capacity);
    return true;
  }

  EfiDebugImageInfoTableHeader header_{};
  uint32_t capacity_ = 0;
};

DebugImageInfoTable debug_image_info_table;

}  // namespace

EfiStatus efi_initialize_system_table_pointer(EfiSystemTable *system_table) {
  auto *pointer = static_cast<EfiSystemTablePointer *>(
      alloc_page(sizeof(EfiSystemTablePointer), kSystemTablePointerAlignLog2));
  if (pointer == nullptr) {
    printf("Installing EFI system table pointer failed\n");
    return EFI_STATUS_OUT_OF_RESOURCES;
  }

  // Zero the whole struct including trailing alignment padding before CRC32.
  memset(pointer, 0, sizeof(*pointer));
  pointer->signature = kEfiSystemTableSignature;
  pointer->system_table_base = system_table;
  pointer->crc32 = crc32(0, reinterpret_cast<const uint8_t *>(pointer),
                         sizeof(*pointer));

  efi_systab_pointer = pointer;
  return EFI_STATUS_SUCCESS;
}

void efi_uninitialize_system_table_pointer() {
  if (efi_systab_pointer != nullptr) {
    // Wipe the signature so external debuggers scanning 4 MiB boundaries do
    // not match a freed page from an earlier image run.
    memset(efi_systab_pointer, 0, sizeof(*efi_systab_pointer));
    free_pages(efi_systab_pointer, 1);
    efi_systab_pointer = nullptr;
  }
}

EfiStatus setup_debug_support(EfiLoadedImageProtocol *loaded_image,
                              EfiHandle image_handle) {
  return debug_image_info_table.Add(EFI_DEBUG_IMAGE_INFO_TYPE_NORMAL,
                                    loaded_image, image_handle);
}

void teardown_debug_support(EfiHandle image_handle) {
  // The loaded image protocol is the loader's to free.
  debug_image_info_table.Remove(image_handle);
}

EfiDebugImageInfoTableHeader *debug_image_info_table_header() {
  return debug_image_info_table.header();
}
