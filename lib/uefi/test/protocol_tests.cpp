// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <lib/bio.h>
#include <lib/unittest.h>
#include <uefi/boot_service.h>
#include <uefi/guids.h>
#include <uefi/protocols/block_io2_protocol.h>
#include <uefi/protocols/block_io_protocol.h>
#include <uefi/protocols/device_path_protocol.h>
#include <uefi/protocols/dt_fixup_protocol.h>
#include <uefi/protocols/erase_block_protocol.h>
#include <uefi/protocols/gbl_efi_avb_protocol.h>
#include <uefi/protocols/gbl_efi_boot_control_protocol.h>
#include <uefi/protocols/gbl_efi_boot_memory_protocol.h>
#include <uefi/protocols/gbl_efi_os_configuration_protocol.h>
#include <uefi/protocols/loaded_image_protocol.h>
#include <uefi/protocols/random_number_generator_protocol.h>
#include <uefi/protocols/timestamp.h>
#include <uefi/types.h>

#include "../blockio_protocols.h"
#include "../boot_service_provider.h"
#include "../defer.h"
#include "../memory_protocols.h"
#include "../uefi_platform.h"

namespace {

constexpr auto kLocateByProtocol = EFI_LOCATE_HANDLE_SEARCH_TYPE_BY_PROTOCOL;

// A protocol nothing in the build has heard of.
constexpr EfiGuid kUnknownProtocolGuid = {
    0x99ad53b7,
    0x358f,
    0x4781,
    {0xb9, 0x7c, 0xda, 0x70, 0xd5, 0xa6, 0xed, 0xe6}};

// For the protocols that do not look at the handle they are opened on.
const EfiHandle kAnyHandle = &kUnknownProtocolGuid;

// The tests ask for protocols the way an application does, through the boot
// services table.
EfiBootService boot_services() {
  EfiBootService services{};
  setup_boot_service_table(&services);
  return services;
}

// LocateProtocol(), for the tests that only look at the interface.
template <typename Interface>
const Interface *locate(const EfiGuid &guid) {
  void *intf = nullptr;
  if (boot_services().locate_protocol(&guid, nullptr, &intf) !=
      EFI_STATUS_SUCCESS) {
    return nullptr;
  }
  return static_cast<const Interface *>(intf);
}

// A block device of the test's own, so that the result does not depend on the
// disks of the machine it runs on.
struct TestDisk {
  static constexpr size_t kBlockCount = 128;

  TestDisk() {
    bio_initialize_bdev(&dev, "uefi-protocol-test", 512, kBlockCount, 0,
                        nullptr, BIO_FLAGS_NONE);
    bio_register_device(&dev);
  }
  ~TestDisk() {
    if (handle() == nullptr) {
      return;  // bio_register_device() turned down a device without a name
    }
    close_tracked_bdevs();
    bio_unregister_device(&dev);
  }
  EfiHandle handle() const { return dev.name; }

  bdev_t dev{};
};

// A protocol without a provider is turned down the same way whether lib/uefi
// has a name for it, as it has for TCG2, or not.
bool protocol_without_provider() {
  BEGIN_TEST;
  const EfiBootService services = boot_services();
  const EfiGuid *const guids[] = {&kUnknownProtocolGuid,
                                  &EFI_TCG2_PROTOCOL_GUID};
  for (const EfiGuid *guid : guids) {
    void *located = nullptr;
    ASSERT_EQ(EFI_STATUS_NOT_FOUND,
              services.locate_protocol(guid, nullptr, &located));
    EfiHandle handle = nullptr;
    size_t size = sizeof(handle);
    ASSERT_EQ(EFI_STATUS_NOT_FOUND,
              services.locate_handle(kLocateByProtocol, guid, nullptr, &size,
                                     &handle));
    const void *opened = nullptr;
    ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
              services.open_protocol(kAnyHandle, guid, &opened, nullptr,
                                     nullptr, 0));
    ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
              services.close_protocol(kAnyHandle, guid, nullptr, nullptr));
  }
  END_TEST;
}

// The protocols whose interface is what a weak function of uefi_platform.h
// returns: an application gets that interface, on a handle of its own.
bool protocols_from_platform_functions() {
  BEGIN_TEST;
  const struct {
    const EfiGuid *guid;
    const void *interface;
  } protocols[] = {
      {&GBL_EFI_BOOT_MEMORY_PROTOCOL_GUID, open_boot_memory_protocol()},
      {&GBL_EFI_AVB_PROTOCOL_GUID, open_gbl_efi_avb_protocol()},
      {&GBL_EFI_BOOT_CONTROL_PROTOCOL_GUID,
       open_gbl_efi_boot_control_protocol()},
      {&EFI_RNG_PROTOCOL_GUID, open_efi_rng_protocol()},
  };
  const EfiBootService services = boot_services();
  for (const auto &protocol : protocols) {
    ASSERT_NONNULL(protocol.interface);
    ASSERT_TRUE(locate<void>(*protocol.guid) == protocol.interface,
                "LocateProtocol returns the platform's interface");

    EfiHandle handle = nullptr;
    size_t size = sizeof(handle);
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              services.locate_handle(kLocateByProtocol, protocol.guid, nullptr,
                                     &size, &handle));
    ASSERT_EQ(sizeof(handle), size);
    const void *opened = nullptr;
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              services.open_protocol(handle, protocol.guid, &opened, nullptr,
                                     nullptr, 0));
    ASSERT_TRUE(opened == protocol.interface,
                "OpenProtocol returns the platform's interface");
    ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
              services.close_protocol(handle, protocol.guid, nullptr, nullptr));
  }
  END_TEST;
}

bool dt_fixup_protocol() {
  BEGIN_TEST;
  setup_heap();
  DEFER { reset_heap(); };
  const auto *fixup = locate<EfiDtFixupProtocol>(EFI_DT_FIXUP_PROTOCOL_GUID);
  ASSERT_NONNULL(fixup);
  ASSERT_EQ(EFI_DT_FIXUP_PROTOCOL_REVISION, fixup->revision);
  ASSERT_TRUE(fixup->fixup == efi_dt_fixup);

  // An application may open the protocol without asking for the interface.
  const EfiBootService services = boot_services();
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.open_protocol(kAnyHandle, &EFI_DT_FIXUP_PROTOCOL_GUID,
                                   nullptr, nullptr, nullptr, 0));
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.close_protocol(kAnyHandle, &EFI_DT_FIXUP_PROTOCOL_GUID,
                                    nullptr, nullptr));
  END_TEST;
}

bool os_configuration_protocol() {
  BEGIN_TEST;
  setup_heap();
  DEFER { reset_heap(); };
  const auto *config = locate<GblEfiOsConfigurationProtocol>(
      GBL_EFI_OS_CONFIGURATION_PROTOCOL_GUID);
  ASSERT_NONNULL(config);
  ASSERT_EQ(GBL_EFI_OS_CONFIGURATION_PROTOCOL_REVISION, config->revision);
  ASSERT_TRUE(config->fixup_bootconfig == fixup_bootconfig);
  ASSERT_TRUE(config->select_device_trees == select_device_trees);
  ASSERT_TRUE(config->select_fit_configuration == select_fit_configuration);
  ASSERT_TRUE(config->fixup_kernel_commandline == fixup_kernel_commandline);
  END_TEST;
}

bool timestamp_protocol() {
  BEGIN_TEST;
  setup_heap();
  DEFER { reset_heap(); };
  const auto *timestamp =
      locate<EfiTimestampProtocol>(EFI_TIMESTAMP_PROTOCOL_GUID);
  ASSERT_NONNULL(timestamp);
  ASSERT_TRUE(timestamp->get_timestamp == get_timestamp);
  ASSERT_TRUE(timestamp->get_properties == get_timestamp_properties);
  END_TEST;
}

bool loaded_image_protocol() {
  BEGIN_TEST;
  setup_heap();
  DEFER { reset_heap(); };
  const EfiBootService services = boot_services();
  // The handle of an image is the address it is loaded at.
  const EfiHandle image = &services;
  const void *intf = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.open_protocol(image, &EFI_LOADED_IMAGE_PROTOCOL_GUID,
                                   &intf, nullptr, nullptr, 0));
  const auto *loaded_image = static_cast<const EfiLoadedImageProtocol *>(intf);
  ASSERT_TRUE(loaded_image->image_base == image);
  ASSERT_TRUE(loaded_image->parent_handle == image);
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.close_protocol(image, &EFI_LOADED_IMAGE_PROTOCOL_GUID,
                                    nullptr, nullptr));
  END_TEST;
}

// lib/uefi has no device paths to hand out, but lets an application close one.
bool device_path_protocol() {
  BEGIN_TEST;
  const EfiBootService services = boot_services();
  const void *intf = nullptr;
  ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
            services.open_protocol(kAnyHandle, &EFI_DEVICE_PATH_PROTOCOL_GUID,
                                   &intf, nullptr, nullptr, 0));
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.close_protocol(kAnyHandle, &EFI_DEVICE_PATH_PROTOCOL_GUID,
                                    nullptr, nullptr));
  END_TEST;
}

bool block_io_protocol() {
  BEGIN_TEST;
  setup_heap();
  DEFER { reset_heap(); };
  TestDisk disk;
  ASSERT_NONNULL(disk.handle());
  const EfiBootService services = boot_services();

  size_t num_handles = 0;
  EfiHandle *handles = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.locate_handle_buffer(kLocateByProtocol,
                                          &EFI_BLOCK_IO_PROTOCOL_GUID, nullptr,
                                          &num_handles, &handles));
  bool listed = false;
  for (size_t i = 0; i < num_handles; i++) {
    listed = listed || handles[i] == disk.handle();
  }
  ASSERT_TRUE(listed, "every block device has a Block IO handle");

  const int references = disk.dev.ref;
  const void *intf = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.open_protocol(disk.handle(), &EFI_BLOCK_IO_PROTOCOL_GUID,
                                   &intf, nullptr, nullptr, 0));
  const auto *block_io = static_cast<const EfiBlockIoProtocol *>(intf);
  ASSERT_EQ(TestDisk::kBlockCount - 1, block_io->media->last_block);
  ASSERT_EQ(references + 1, disk.dev.ref, "an open holds the device");
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.close_protocol(disk.handle(), &EFI_BLOCK_IO_PROTOCOL_GUID,
                                    nullptr, nullptr));
  ASSERT_EQ(references, disk.dev.ref, "the close releases it");
  END_TEST;
}

bool block_io2_protocol() {
  BEGIN_TEST;
  setup_heap();
  DEFER { reset_heap(); };
  TestDisk disk;
  ASSERT_NONNULL(disk.handle());
  const EfiBootService services = boot_services();
  const void *intf = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.open_protocol(disk.handle(), &EFI_BLOCK_IO2_PROTOCOL_GUID,
                                   &intf, nullptr, nullptr, 0));
  const auto *block_io2 = static_cast<const EfiBlockIo2Protocol *>(intf);
  ASSERT_EQ(TestDisk::kBlockCount - 1, block_io2->media->last_block);
  ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
            services.close_protocol(disk.handle(), &EFI_BLOCK_IO2_PROTOCOL_GUID,
                                    nullptr, nullptr));
  END_TEST;
}

bool erase_block_protocol() {
  BEGIN_TEST;
  setup_heap();
  DEFER { reset_heap(); };
  TestDisk disk;
  ASSERT_NONNULL(disk.handle());
  const EfiBootService services = boot_services();
  const void *intf = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.open_protocol(disk.handle(),
                                   &EFI_ERASE_BLOCK_PROTOCOL_GUID, &intf,
                                   nullptr, nullptr, 0));
  const auto *erase_block = static_cast<const EfiEraseBlockProtocol *>(intf);
  ASSERT_EQ(EFI_ERASE_BLOCK_PROTOCOL_REVISION, erase_block->revision);
  ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
            services.close_protocol(disk.handle(),
                                    &EFI_ERASE_BLOCK_PROTOCOL_GUID, nullptr,
                                    nullptr));
  END_TEST;
}

BEGIN_TEST_CASE(uefi_protocol_tests)
RUN_TEST(protocol_without_provider)
RUN_TEST(protocols_from_platform_functions)
RUN_TEST(dt_fixup_protocol)
RUN_TEST(os_configuration_protocol)
RUN_TEST(timestamp_protocol)
RUN_TEST(loaded_image_protocol)
RUN_TEST(device_path_protocol)
RUN_TEST(block_io_protocol)
RUN_TEST(block_io2_protocol)
RUN_TEST(erase_block_protocol)
END_TEST_CASE(uefi_protocol_tests)

}  // namespace
