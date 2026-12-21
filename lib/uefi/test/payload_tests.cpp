// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <kernel/vm.h>
#include <lib/bio.h>
#include <lib/unittest.h>
#include <lk/compiler.h>
#include <string.h>
#include <uefi/uefi.h>

#include "../defer.h"
#include "../variable_mem.h"
#include "payload/fixture.h"

// The application in payload/ checks lib/uefi's services from where their
// users call them, and returns whether they all held. This side loads it
// and checks what it leaves behind.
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

size_t free_pages() {
  size_t count = 0;
  pmm_arena_t *arena;
  list_for_every_entry(get_arena_list(), arena, pmm_arena_t, node) {
    count += arena->free_count;
  }
  return count;
}

void set_variable(const char16_t *name, const char *value) {
  efi_set_variable(name, &kFixtureGuid, EFI_VARIABLE_BOOTSERVICE_ACCESS, value,
                   strlen(value));
}

bool run_payload() {
  BEGIN_TEST;

  bdev_t image{};
  bio_initialize_bdev(&image, "uefi-payload", 1, uefi_payload_size, 0, nullptr,
                      BIO_FLAGS_NONE);
  ASSERT_NONNULL(image.name, "device name allocation");
  image.read = read_image;
  bio_register_device(&image);
  DEFER { bio_unregister_device(&image); };

  // The payload prints the checks that fail. The first load can also grow the
  // kernel heap, which keeps its pages, so it is the second that is measured.
  ASSERT_EQ(0, load_pe_blockdev(image.name), "the payload's checks");

  set_variable(kFixtureRepeatName, "1");
  DEFER { set_variable(kFixtureRepeatName, ""); };
  const size_t before = free_pages();
  EXPECT_EQ(0, load_pe_blockdev(image.name), "a second run");
  EXPECT_EQ(before, free_pages(), "the run leaked PMM pages");
  EXPECT_EQ(1, image.ref, "the loader leaked a BIO reference");

  END_TEST;
}

}  // namespace

BEGIN_TEST_CASE(uefi_payload_tests)
RUN_TEST(run_payload)
END_TEST_CASE(uefi_payload_tests)
