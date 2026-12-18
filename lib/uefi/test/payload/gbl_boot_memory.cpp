// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <uefi/protocols/gbl_efi_boot_memory_protocol.h>

#include "payload.h"

namespace {

struct BootBufferExpectation {
  GblEfiBootBufferType type;
  size_t min_align;
  uint8_t marker;
};

struct ObtainedBuffer {
  uintptr_t start;
  size_t size;
};

}  // namespace

void test_gbl_boot_memory() {
  EfiHandle handle = nullptr;
  auto *boot_memory = try_open_protocol<GblEfiBootMemoryProtocol>(
      GBL_EFI_BOOT_MEMORY_PROTOCOL_GUID, &handle);
  if (boot_memory == nullptr) {
    return;
  }
  DEFER {
    KNOWN_GAP_EQ(EFI_STATUS_SUCCESS,
                 bs()->close_protocol(handle, &GBL_EFI_BOOT_MEMORY_PROTOCOL_GUID,
                                      g_image, nullptr));
  };

  ASSERT_EQ(1, GBL_PROTOCOL_MAJOR_REV(boot_memory->revision));
  ASSERT_TRUE(boot_memory->get_partition_buffer != nullptr);
  ASSERT_TRUE(boot_memory->sync_partition_buffer != nullptr);
  ASSERT_TRUE(boot_memory->get_boot_buffer != nullptr);

  // Partition buffers are optional per partition: NOT_FOUND tells GBL to read
  // from disk; SUCCESS must return unique, non-empty buffers with defined flags.
  const char *const partitions[] = {"boot", "vbmeta"};
  constexpr size_t kPartCount = sizeof(partitions) / sizeof(partitions[0]);
  ObtainedBuffer part_buffers[kPartCount] = {};
  size_t part_count = 0;
  for (const char *name : partitions) {
    size_t size = 0;
    void *addr = nullptr;
    GblEfiPartitionBufferFlag flag = 0;
    const EfiStatus status = boot_memory->get_partition_buffer(
        boot_memory, reinterpret_cast<const EfiChar8 *>(name), &size, &addr,
        &flag);
    if (status == EFI_STATUS_NOT_FOUND || status == EFI_STATUS_UNSUPPORTED) {
      continue;
    }
    ASSERT_EQ(EFI_STATUS_SUCCESS, status);
    ASSERT_TRUE(addr != nullptr);
    ASSERT_TRUE(size > 0);
    ASSERT_EQ(0, flag & ~GBL_EFI_PARTITION_BUFFER_FLAG_PRELOADED);
    const uintptr_t start = reinterpret_cast<uintptr_t>(addr);
    ASSERT_TRUE(start <= UINTPTR_MAX - size);
    for (size_t j = 0; j < part_count; j++) {
      ASSERT_TRUE(start + size <= part_buffers[j].start ||
                  part_buffers[j].start + part_buffers[j].size <= start);
    }
    part_buffers[part_count++] = {start, size};
  }
  constexpr bool kSyncModes[] = {false, true};
  for (bool sync_preloaded : kSyncModes) {
    const EfiStatus sync_status =
        boot_memory->sync_partition_buffer(boot_memory, sync_preloaded);
    if (sync_status != EFI_STATUS_UNSUPPORTED) {
      ASSERT_EQ(EFI_STATUS_SUCCESS, sync_status);
    }
  }

  // Request the dedicated Android boot buffers (omitting GENERAL_LOAD so all
  // reserved buffers fit alongside the 300 MiB UEFI heap in a 512 MiB guest).
  // Any type may return NOT_FOUND (skip), SUCCESS with Addr == NULL and
  // Size > 0 (recommended allocation size), or SUCCESS with a reserved buffer.
  // Spec alignment requirements: 2 MiB for KERNEL, 8 bytes for FDT, hypervisor
  // page size (>= 4 KiB) for PVMFW_DATA.
  constexpr BootBufferExpectation kBuffers[] = {
      {GBL_EFI_BOOT_BUFFER_TYPE_KERNEL, 2u * 1024 * 1024, 0x11},
      {GBL_EFI_BOOT_BUFFER_TYPE_RAMDISK, 1, 0x22},
      {GBL_EFI_BOOT_BUFFER_TYPE_FDT, 8, 0x33},
      {GBL_EFI_BOOT_BUFFER_TYPE_PVMFW_DATA, EFI_PAGE_SIZE, 0x44},
      {GBL_EFI_BOOT_BUFFER_TYPE_FASTBOOT_DOWNLOAD, 1, 0x55},
  };
  constexpr size_t kCount = sizeof(kBuffers) / sizeof(kBuffers[0]);
  ObtainedBuffer obtained[kCount] = {};
  size_t obtained_count = 0;

  for (const BootBufferExpectation &spec : kBuffers) {
    size_t size = 0;
    void *addr = nullptr;
    const EfiStatus status =
        boot_memory->get_boot_buffer(boot_memory, spec.type, &size, &addr);
    if (status == EFI_STATUS_NOT_FOUND || status == EFI_STATUS_UNSUPPORTED) {
      continue;
    }
    ASSERT_EQ(EFI_STATUS_SUCCESS, status);
    ASSERT_TRUE(size > 0);
    if (addr == nullptr) {
      // Spec: Addr == NULL with Size > 0 recommends a size for GBL to allocate.
      continue;
    }
    const uintptr_t start = reinterpret_cast<uintptr_t>(addr);
    ASSERT_EQ(0, start % spec.min_align);
    ASSERT_TRUE(start <= UINTPTR_MAX - size);

    // Every reserved buffer type must be disjoint from the others.
    for (size_t j = 0; j < obtained_count; j++) {
      ASSERT_TRUE(start + size <= obtained[j].start ||
                  obtained[j].start + obtained[j].size <= start);
    }
    obtained[obtained_count++] = {start, size};

    // Both ends of the buffer must be identity-mapped and writable.
    auto *bytes = static_cast<volatile uint8_t *>(addr);
    bytes[0] = spec.marker;
    bytes[size - 1] = static_cast<uint8_t>(spec.marker ^ 0xff);
    ASSERT_EQ(spec.marker, bytes[0]);
    ASSERT_EQ(static_cast<uint8_t>(spec.marker ^ 0xff), bytes[size - 1]);

    // Asking for the same buffer type again returns the same buffer intact.
    size_t repeat_size = 0;
    void *repeat_addr = nullptr;
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              boot_memory->get_boot_buffer(boot_memory, spec.type, &repeat_size,
                                           &repeat_addr));
    ASSERT_EQ(addr, repeat_addr);
    ASSERT_EQ(size, repeat_size);
    ASSERT_EQ(spec.marker, bytes[0]);
    ASSERT_EQ(static_cast<uint8_t>(spec.marker ^ 0xff), bytes[size - 1]);
  }
}
