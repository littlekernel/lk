// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <arch/defines.h>
#include <kernel/vm.h>
#include <lib/cksum.h>
#include <lib/unittest.h>
#include <stdlib.h>
#include <string.h>
#include <uefi/guids.h>
#include <uefi/protocols/device_path_protocol.h>
#include <uefi/protocols/loaded_image_protocol.h>
#include <uefi/system_table.h>
#include <uefi/types.h>

#include "../boot_service_provider.h"
#include "../configuration_table.h"
#include "../debug_support.h"
#include "../defer.h"
#include "../memory_protocols.h"
#include "../uefi_platform.h"

namespace {

constexpr uint64_t kEfiSystemTableSignature = 0x5453595320494249ULL;
constexpr size_t kSystemTablePointerAlign = 1ULL << 22;  // 4 MiB per UEFI spec.
constexpr uint8_t kMediaSubTypeFilePath = 0x04;

size_t free_page_count() {
  size_t count = 0;
  pmm_arena_t *arena;
  list_for_every_entry(get_arena_list(), arena, pmm_arena_t, node) {
    count += arena->free_count;
  }
  return count;
}

// Simulates an external debugger (UEFI Spec 18.4.2) scanning every 4 MiB
// physical boundary across all RAM arenas for a valid EfiSystemTablePointer.
size_t scan_system_table_pointers(EfiSystemTable **found_table,
                                  paddr_t *found_pa) {
  size_t matches = 0;
  pmm_arena_t *arena;
  list_for_every_entry(get_arena_list(), arena, pmm_arena_t, node) {
    const paddr_t start = ROUNDUP(arena->base, kSystemTablePointerAlign);
    const paddr_t end = arena->base + arena->size;
    for (paddr_t pa = start;
         pa <= end && end - pa >= sizeof(EfiSystemTablePointer);
         pa += kSystemTablePointerAlign) {
      const auto *ptr =
          static_cast<const EfiSystemTablePointer *>(paddr_to_kvaddr(pa));
      if (ptr == nullptr || ptr->signature != kEfiSystemTableSignature) {
        continue;
      }
      EfiSystemTablePointer copy;
      memcpy(&copy, ptr, sizeof(copy));
      const uint32_t expected_crc = copy.crc32;
      copy.crc32 = 0;
      const uint32_t computed_crc =
          crc32(0, reinterpret_cast<const uint8_t *>(&copy), sizeof(copy));
      if (computed_crc != expected_crc) {
        continue;
      }
      matches++;
      if (found_table != nullptr) {
        *found_table = ptr->system_table_base;
      }
      if (found_pa != nullptr) {
        *found_pa = pa;
      }
    }
  }
  return matches;
}

bool simulated_debugger_full_walk() {
  BEGIN_TEST;

  reset_heap();
  const size_t before = free_page_count();
  ASSERT_EQ(0u, scan_system_table_pointers(nullptr, nullptr),
            "no stale system table pointer before init");

  {
    setup_heap();
    DEFER { reset_heap(); };

    auto *table = static_cast<EfiSystemTable *>(alloc_page(PAGE_SIZE));
    ASSERT_NONNULL(table, "allocate EfiSystemTable");
    DEFER { free_pages(table, 1); };
    memset(table, 0, sizeof(*table));

    auto *config_table =
        static_cast<EfiConfigurationTable *>(alloc_page(PAGE_SIZE));
    ASSERT_NONNULL(config_table, "allocate EfiConfigurationTable");
    DEFER { free_pages(config_table, 1); };
    memset(config_table, 0, PAGE_SIZE);

    table->header.signature = kEfiSystemTableSignature;
    table->header.revision = 2u << 16;
    table->header.header_size = sizeof(*table);
    table->configuration_table = config_table;
    setup_configuration_table(table, config_table);
    table->header.crc32 = 0;
    table->header.crc32 = crc32(0, reinterpret_cast<const uint8_t *>(table),
                                sizeof(*table));

    ASSERT_EQ(EFI_STATUS_SUCCESS, efi_initialize_system_table_pointer(table),
              "install 4 MiB-aligned system table pointer");
    DEFER { efi_uninitialize_system_table_pointer(); };

    static uint8_t fake_image[64];
    constexpr char kTestName[] = "uefi-debug-test";
    constexpr char16_t kTestNameUtf16[] = u"uefi-debug-test";
    LoadedImage *loaded =
        create_loaded_image(table, fake_image, sizeof(fake_image), kTestName);
    ASSERT_NONNULL(loaded, "create LoadedImage");
    DEFER { destroy_loaded_image(loaded); };

    ASSERT_EQ(EFI_STATUS_SUCCESS,
              setup_debug_support(&loaded->protocol, loaded),
              "register image in debug image info table");
    DEFER { teardown_debug_support(loaded); };

    // External debugger step 1: scan every 4 MiB RAM boundary for the pointer.
    EfiSystemTable *discovered_st = nullptr;
    paddr_t discovered_pa = 0;
    ASSERT_EQ(1u, scan_system_table_pointers(&discovered_st, &discovered_pa),
              "exactly one valid EfiSystemTablePointer in RAM");
    ASSERT_EQ(0u, discovered_pa % kSystemTablePointerAlign,
              "pointer is 4 MiB aligned");
    ASSERT_EQ(table, discovered_st, "pointer references EfiSystemTable");

    // Step 2: verify EfiSystemTable header signature and CRC32.
    EfiSystemTable st_copy;
    memcpy(&st_copy, discovered_st, sizeof(st_copy));
    const uint32_t st_crc = st_copy.header.crc32;
    st_copy.header.crc32 = 0;
    ASSERT_EQ(kEfiSystemTableSignature, st_copy.header.signature);
    ASSERT_EQ(st_crc,
              crc32(0, reinterpret_cast<const uint8_t *>(&st_copy),
                    sizeof(st_copy)),
              "EfiSystemTable CRC32 matches");

    // Step 3: locate EFI_DEBUG_IMAGE_INFO_TABLE_GUID in ConfigurationTable.
    const EfiDebugImageInfoTableHeader *debug_header = nullptr;
    for (size_t i = 0; i < discovered_st->number_of_table_entries; ++i) {
      const EfiConfigurationTable &entry =
          discovered_st->configuration_table[i];
      if (memcmp(&entry.vendor_guid, &EFI_DEBUG_IMAGE_INFO_TABLE_GUID,
                 sizeof(EfiGuid)) == 0) {
        debug_header = static_cast<const EfiDebugImageInfoTableHeader *>(
            entry.vendor_table);
        break;
      }
    }
    ASSERT_NONNULL(debug_header, "EFI_DEBUG_IMAGE_INFO_TABLE_GUID present");
    ASSERT_EQ(0u,
              debug_header->update_status &
                  EFI_DEBUG_IMAGE_INFO_UPDATE_IN_PROGRESS,
              "update not in progress");
    ASSERT_NE(0u,
              debug_header->update_status & EFI_DEBUG_IMAGE_INFO_TABLE_MODIFIED,
              "table marked modified");
    ASSERT_EQ(1u, debug_header->table_size, "one loaded image recorded");
    ASSERT_NONNULL(debug_header->efi_debug_image_info_table,
                   "debug table allocated");

    // Step 4: resolve image base, size, and file path from the entry.
    const EfiDebugImageInfoNormal *info =
        debug_header->efi_debug_image_info_table[0].normal_image;
    ASSERT_NONNULL(info, "normal image entry present");
    ASSERT_EQ(EFI_DEBUG_IMAGE_INFO_TYPE_NORMAL, info->image_info_type);
    ASSERT_EQ(static_cast<EfiHandle>(loaded), info->image_handle);
    ASSERT_EQ(&loaded->protocol, info->loaded_image_protocol_instance);
    ASSERT_EQ(static_cast<const void *>(fake_image),
              info->loaded_image_protocol_instance->image_base);
    ASSERT_EQ(sizeof(fake_image),
              info->loaded_image_protocol_instance->image_size);

    const EfiDevicePathProtocol *node =
        info->loaded_image_protocol_instance->file_path;
    ASSERT_NONNULL(node, "file_path present for debugger");
    ASSERT_EQ(EFI_DEVICE_PATH_TYPE_MEDIA_DEVICE_PATH, node->type);
    ASSERT_EQ(kMediaSubTypeFilePath, node->sub_type);
    const size_t node_size = node->length[0] + 256u * node->length[1];
    ASSERT_EQ(sizeof(*node) + sizeof(kTestNameUtf16), node_size);
    ASSERT_BYTES_EQ(reinterpret_cast<const uint8_t *>(kTestNameUtf16),
                    reinterpret_cast<const uint8_t *>(node + 1),
                    sizeof(kTestNameUtf16), "UTF-16 file path matches");
  }

  // After teardown, the 4 MiB pointer signature must be wiped and all PMM
  // pages returned.
  ASSERT_EQ(0u, scan_system_table_pointers(nullptr, nullptr),
            "system table pointer wiped on teardown");
  ASSERT_EQ(0u, debug_image_info_table_header()->table_size,
            "debug table empty after teardown");
  ASSERT_NULL(debug_image_info_table_header()->efi_debug_image_info_table,
              "debug table buffer freed after teardown");
  ASSERT_EQ(before, free_page_count(), "no PMM page leak");

  END_TEST;
}

bool debug_table_add_remove_and_compact() {
  BEGIN_TEST;

  reset_heap();
  const size_t before = free_page_count();
  {
    setup_heap();
    DEFER { reset_heap(); };

    EfiDebugImageInfoTableHeader *header = debug_image_info_table_header();
    ASSERT_EQ(0u, header->table_size);
    ASSERT_NULL(header->efi_debug_image_info_table);

    // Removing from an empty table is a safe no-op.
    uint8_t handles[4] = {};
    teardown_debug_support(&handles[3]);
    ASSERT_EQ(0u, header->update_status &
                      EFI_DEBUG_IMAGE_INFO_UPDATE_IN_PROGRESS);
    ASSERT_EQ(0u, header->table_size);

    EfiLoadedImageProtocol loaded[3] = {};
    bool inserted[3] = {};
    DEFER {
      for (size_t i = 0; i < 3; ++i) {
        if (inserted[i]) {
          teardown_debug_support(&handles[i]);
        }
      }
    };

    for (size_t i = 0; i < 3; ++i) {
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                setup_debug_support(&loaded[i], &handles[i]));
      inserted[i] = true;
    }
    ASSERT_EQ(3u, header->table_size);
    ASSERT_EQ(0u, header->update_status &
                      EFI_DEBUG_IMAGE_INFO_UPDATE_IN_PROGRESS);
    ASSERT_NE(0u, header->update_status & EFI_DEBUG_IMAGE_INFO_TABLE_MODIFIED);

    // Removing a missing handle leaves existing entries untouched.
    teardown_debug_support(&handles[3]);
    ASSERT_EQ(3u, header->table_size);

    // Remove middle entry (1) -> remaining order must be [0, 2], slot 2 null.
    teardown_debug_support(&handles[1]);
    inserted[1] = false;
    ASSERT_EQ(2u, header->table_size);
    ASSERT_EQ(static_cast<EfiHandle>(&handles[0]),
              header->efi_debug_image_info_table[0].normal_image->image_handle);
    ASSERT_EQ(static_cast<EfiHandle>(&handles[2]),
              header->efi_debug_image_info_table[1].normal_image->image_handle);
    ASSERT_NULL(header->efi_debug_image_info_table[2].normal_image);

    // Remove head (0) -> remaining order must be [2], slot 1 null.
    teardown_debug_support(&handles[0]);
    inserted[0] = false;
    ASSERT_EQ(1u, header->table_size);
    ASSERT_EQ(static_cast<EfiHandle>(&handles[2]),
              header->efi_debug_image_info_table[0].normal_image->image_handle);
    ASSERT_NULL(header->efi_debug_image_info_table[1].normal_image);

    // Remove last entry (2) -> table freed and pointer cleared.
    teardown_debug_support(&handles[2]);
    inserted[2] = false;
    ASSERT_EQ(0u, header->table_size);
    ASSERT_NULL(header->efi_debug_image_info_table);
    ASSERT_EQ(0u, header->update_status &
                      EFI_DEBUG_IMAGE_INFO_UPDATE_IN_PROGRESS);
  }
  ASSERT_EQ(before, free_page_count(), "no PMM page leak");

  END_TEST;
}

bool debug_table_grows_across_page_boundary() {
  BEGIN_TEST;

  // Allocate handle tags before setup_heap() so kernel heap growth cannot
  // split the contiguous RAM range while the 300 MiB UEFI pool is held.
  constexpr size_t kEntriesPerPage = PAGE_SIZE / sizeof(EfiDebugImageInfo);
  constexpr size_t kCount = kEntriesPerPage + 5;
  auto *handles = static_cast<uint8_t *>(malloc(kCount));
  ASSERT_NONNULL(handles, "allocate handle tags");
  DEFER { free(handles); };

  reset_heap();
  const size_t before = free_page_count();
  {
    setup_heap();
    DEFER { reset_heap(); };

    EfiLoadedImageProtocol dummy_loaded{};
    size_t added = 0;
    DEFER {
      for (size_t i = 0; i < added; ++i) {
        teardown_debug_support(&handles[i]);
      }
    };

    for (size_t i = 0; i < kCount; ++i) {
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                setup_debug_support(&dummy_loaded, &handles[i]));
      added++;
    }

    EfiDebugImageInfoTableHeader *header = debug_image_info_table_header();
    ASSERT_EQ(kCount, header->table_size, "all entries present after Grow()");
    ASSERT_EQ(0u, header->update_status &
                      EFI_DEBUG_IMAGE_INFO_UPDATE_IN_PROGRESS);
    for (size_t i = 0; i < kCount; ++i) {
      const EfiDebugImageInfoNormal *info =
          header->efi_debug_image_info_table[i].normal_image;
      ASSERT_NONNULL(info);
      ASSERT_EQ(static_cast<EfiHandle>(&handles[i]), info->image_handle);
      ASSERT_EQ(&dummy_loaded, info->loaded_image_protocol_instance);
    }

    // Remove in reverse order so every entry is cleaned up and the buffer
    // is released when table_size reaches zero.
    while (added > 0) {
      added--;
      teardown_debug_support(&handles[added]);
    }
    ASSERT_EQ(0u, header->table_size);
    ASSERT_NULL(header->efi_debug_image_info_table);
  }
  ASSERT_EQ(before, free_page_count(), "no PMM page leak after Grow()");

  END_TEST;
}

}  // namespace

BEGIN_TEST_CASE(uefi_debug_support_tests)
RUN_TEST(simulated_debugger_full_walk)
RUN_TEST(debug_table_add_remove_and_compact)
RUN_TEST(debug_table_grows_across_page_boundary)
END_TEST_CASE(uefi_debug_support_tests)
