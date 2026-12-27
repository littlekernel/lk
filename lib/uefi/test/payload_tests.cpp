// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <kernel/vm.h>
#include <lib/bio.h>
#include <lib/unittest.h>
#include <lk/compiler.h>
#include <lk/err.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <uefi/gbl_efi_common.h>
#include <uefi/uefi.h>

#include "../defer.h"
#include "../variable_mem.h"
#include "payload/fixture.h"

// The application in payload/ checks lib/uefi's services from where their
// users call them, and returns whether they all held. This side loads it,
// provides what it expects to find, and checks what it leaves behind.
INCFILE(uefi_payload, uefi_payload_size, UEFI_TEST_PAYLOAD);

namespace {

ssize_t read_image(bdev_t *dev, void *buf, off_t offset, size_t len) {
  if (offset < 0 || static_cast<size_t>(offset) >= uefi_payload_size) {
    return 0;
  }
  len = MIN(len, uefi_payload_size - static_cast<size_t>(offset));
  memcpy(buf, uefi_payload + offset, len);
  return static_cast<ssize_t>(len);
}

ssize_t read_disk(bdev_t *dev, void *buf, bnum_t block, uint count) {
  const size_t words_per_block = dev->block_size / sizeof(uint64_t);
  const size_t words = count * words_per_block;
  const uint64_t first = block * words_per_block;
  for (size_t i = 0; i < words; i++) {
    const uint64_t word = fixture_disk_word(first + i);
    memcpy(static_cast<uint8_t *>(buf) + i * sizeof(word), &word, sizeof(word));
  }
  return static_cast<ssize_t>(words * sizeof(uint64_t));
}

struct EraseRecord {
  size_t calls;
  off_t last_offset;
  size_t last_len;
};

EraseRecord g_erase_record = {};

ssize_t erase_disk(bdev_t *dev, off_t offset, size_t len) {
  if (offset < 0 || offset > dev->total_size ||
      len > static_cast<size_t>(dev->total_size - offset)) {
    return ERR_INVALID_ARGS;
  }
  g_erase_record.calls++;
  g_erase_record.last_offset = offset;
  g_erase_record.last_len = len;
  return static_cast<ssize_t>(len);
}

size_t free_pages() {
  size_t count = 0;
  pmm_arena_t *arena;
  list_for_every_entry(get_arena_list(), arena, pmm_arena_t, node) {
    count += arena->free_count;
  }
  return count;
}

void set_variable(const char16_t *name, const EfiGuid &guid,
                  const char *value) {
  efi_set_variable(name, &guid, EFI_VARIABLE_BOOTSERVICE_ACCESS, value,
                   strlen(value));
}

// What a variable held before the test set it. The names the test makes up are
// its own to delete, but gbl_fw_api_level is the platform's.
struct SavedVariable {
  uint32_t attributes;
  char *data;
  size_t size;
};

// Takes a copy, because efi_set_variable() frees what efi_get_variable()
// points to. A variable that is not there is saved as one of no size.
bool save_variable(const char16_t *name, const EfiGuid &guid,
                   SavedVariable *saved) {
  *saved = {};
  char *data = nullptr;
  if (efi_get_variable(name, &guid, &saved->attributes, &data, &saved->size) !=
      EFI_STATUS_SUCCESS) {
    return true;
  }
  saved->data = static_cast<char *>(malloc(saved->size));
  if (saved->data == nullptr) {
    return false;
  }
  memcpy(saved->data, data, saved->size);
  return true;
}

// Writing no data deletes, which is what a variable that was not there needs.
void restore_variable(const char16_t *name, const EfiGuid &guid,
                      const SavedVariable &saved) {
  efi_set_variable(name, &guid, saved.attributes, saved.data, saved.size);
  free(saved.data);
}

bool run_payload() {
  BEGIN_TEST;

  bdev_t image{};
  bio_initialize_bdev(&image, kFixtureImageName, 1, uefi_payload_size, 0,
                      nullptr, BIO_FLAGS_NONE);
  ASSERT_NONNULL(image.name, "device name allocation");
  image.read = read_image;
  bio_register_device(&image);
  DEFER { bio_unregister_device(&image); };

  g_erase_record = {};
  bdev_t disk{};
  bio_initialize_bdev(&disk, "uefi-payload-disk", kFixtureDiskBlockSize,
                      kFixtureDiskBlocks, 0, nullptr, BIO_FLAGS_NONE);
  ASSERT_NONNULL(disk.name, "device name allocation");
  disk.read_block = read_disk;
  disk.erase = erase_disk;
  bio_register_device(&disk);
  DEFER { bio_unregister_device(&disk); };

  SavedVariable fw_api_level;
  ASSERT_TRUE(save_variable(kFixtureFwApiLevelName, GBL_EFI_VENDOR_GUID,
                            &fw_api_level),
              "copy of gbl_fw_api_level");
  set_variable(kFixtureFromKernelName, kFixtureGuid, kFixtureFromKernelValue);
  set_variable(kFixtureFwApiLevelName, GBL_EFI_VENDOR_GUID,
               kFixtureFwApiLevelValue);
  DEFER {
    set_variable(kFixtureFromKernelName, kFixtureGuid, "");
    set_variable(kFixtureFromPayloadName, kFixtureGuid, "");
    restore_variable(kFixtureFwApiLevelName, GBL_EFI_VENDOR_GUID, fw_api_level);
  };

  // The payload prints the checks that fail. The first load can also grow the
  // kernel heap, which keeps its pages, so it is the second that is measured.
  ASSERT_EQ(0, load_pe_blockdev(image.name), "the payload's checks");
  EXPECT_EQ(2u, g_erase_record.calls, "blocking erases reached the bdev");
  EXPECT_EQ(static_cast<off_t>(kFixtureEraseLba * kFixtureDiskBlockSize),
            g_erase_record.last_offset, "erase byte offset");
  EXPECT_EQ(kFixtureEraseBlocks * kFixtureDiskBlockSize,
            g_erase_record.last_len, "erase byte length");
  char *value = nullptr;
  size_t size = 0;
  EXPECT_EQ(EFI_STATUS_SUCCESS,
            efi_get_variable(kFixtureFromPayloadName, &kFixtureGuid, nullptr,
                             &value, &size),
            "the variable the payload leaves");
  EXPECT_EQ(strlen(kFixtureFromPayloadValue), size);
  if (size == strlen(kFixtureFromPayloadValue)) {
    EXPECT_BYTES_EQ(reinterpret_cast<const uint8_t *>(kFixtureFromPayloadValue),
                    reinterpret_cast<const uint8_t *>(value), size,
                    "the variable the payload leaves");
  }

  set_variable(kFixtureRepeatName, kFixtureGuid, "1");
  DEFER { set_variable(kFixtureRepeatName, kFixtureGuid, ""); };
  const size_t before = free_pages();
  EXPECT_EQ(0, load_pe_blockdev(image.name), "a second run");
  EXPECT_EQ(before, free_pages(), "the run leaked PMM pages");
  EXPECT_EQ(4u, g_erase_record.calls, "second run erased twice");
  EXPECT_EQ(1, atomic_load_explicit(&image.ref, memory_order_relaxed),
            "the loader leaked a BIO reference");
  EXPECT_EQ(1, atomic_load_explicit(&disk.ref, memory_order_relaxed),
            "block I/O leaked a BIO reference");

  END_TEST;
}

}  // namespace

BEGIN_TEST_CASE(uefi_payload_tests)
RUN_TEST(run_payload)
END_TEST_CASE(uefi_payload_tests)
