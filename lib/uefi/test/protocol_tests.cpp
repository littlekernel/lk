// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <lib/bio.h>
#include <lib/unittest.h>
#include <stdatomic.h>
#include <uefi/boot_service.h>
#include <uefi/guids.h>
#include <uefi/protocol_table.h>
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
#include "../protocol_table_priv.h"
#include "../uefi_platform.h"

// Protocols of the tests' own, each with a row from lib/uefi and one from the
// platform. The names say which of the two is written first, since a search
// that took the first match would get one of them right.
constexpr EfiGuid UEFI_TEST_DEFAULT_FIRST_GUID = {
    0x5e33a67e,
    0x2cd3,
    0x4ea0,
    {0xac, 0x91, 0x04, 0xb1, 0x65, 0x8a, 0xa4, 0xb6}};
constexpr EfiGuid UEFI_TEST_PLATFORM_FIRST_GUID = {
    0x385a8278,
    0x9cae,
    0x40cc,
    {0x9a, 0xde, 0xc3, 0xb7, 0xe6, 0x55, 0x9f, 0x39}};
constexpr EfiGuid UEFI_TEST_WITHHELD_GUID = {
    0x03af5be8,
    0x6cd4,
    0x4a43,
    {0x8a, 0xad, 0x75, 0x59, 0xaf, 0x9e, 0x84, 0x0b}};

namespace {

const int default_interface = 0;
const int platform_interface = 0;

EfiStatus get_default_interface(const void **intf) {
  *intf = &default_interface;
  return EFI_STATUS_SUCCESS;
}

EfiStatus get_platform_interface(const void **intf) {
  *intf = &platform_interface;
  return EFI_STATUS_SUCCESS;
}

}  // namespace

UEFI_DEFAULT_PROTOCOL(UEFI_TEST_DEFAULT_FIRST_GUID,
                      .get_instance = get_default_interface);
UEFI_PROTOCOL(UEFI_TEST_DEFAULT_FIRST_GUID,
              .get_instance = get_platform_interface);

UEFI_PROTOCOL(UEFI_TEST_PLATFORM_FIRST_GUID,
              .get_instance = get_platform_interface);
UEFI_DEFAULT_PROTOCOL(UEFI_TEST_PLATFORM_FIRST_GUID,
                      .get_instance = get_default_interface);

UEFI_DEFAULT_PROTOCOL(UEFI_TEST_WITHHELD_GUID,
                      .get_instance = get_default_interface);
UEFI_PROTOCOL(UEFI_TEST_WITHHELD_GUID);

namespace {

constexpr auto kLocateByProtocol = EFI_LOCATE_HANDLE_SEARCH_TYPE_BY_PROTOCOL;
constexpr auto kTestProtocol = EFI_OPEN_PROTOCOL_ATTRIBUTE_TEST_PROTOCOL;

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
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              services.close_protocol(handle, protocol.guid, nullptr, nullptr));
    ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
              services.open_protocol(kAnyHandle, protocol.guid, &opened,
                                     nullptr, nullptr, 0));
    ASSERT_EQ(EFI_STATUS_NOT_FOUND,
              services.close_protocol(kAnyHandle, protocol.guid, nullptr,
                                      nullptr));
  }
  END_TEST;
}

bool dt_fixup_protocol() {
  BEGIN_TEST;
  const auto *fixup = locate<EfiDtFixupProtocol>(EFI_DT_FIXUP_PROTOCOL_GUID);
  ASSERT_NONNULL(fixup);
  ASSERT_EQ(EFI_DT_FIXUP_PROTOCOL_REVISION, fixup->revision);
  ASSERT_TRUE(fixup->fixup == efi_dt_fixup);
  ASSERT_TRUE(locate<EfiDtFixupProtocol>(EFI_DT_FIXUP_PROTOCOL_GUID) == fixup,
              "DT fixup returns a single static interface");

  const EfiBootService services = boot_services();
  EfiHandle handle = nullptr;
  size_t size = sizeof(handle);
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.locate_handle(kLocateByProtocol,
                                   &EFI_DT_FIXUP_PROTOCOL_GUID, nullptr, &size,
                                   &handle));
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.close_protocol(handle, &EFI_DT_FIXUP_PROTOCOL_GUID,
                                    nullptr, nullptr));
  ASSERT_EQ(EFI_STATUS_NOT_FOUND,
            services.close_protocol(kAnyHandle, &EFI_DT_FIXUP_PROTOCOL_GUID,
                                    nullptr, nullptr));
  END_TEST;
}

bool os_configuration_protocol() {
  BEGIN_TEST;
  const auto *config = locate<GblEfiOsConfigurationProtocol>(
      GBL_EFI_OS_CONFIGURATION_PROTOCOL_GUID);
  ASSERT_NONNULL(config);
  ASSERT_EQ(GBL_EFI_OS_CONFIGURATION_PROTOCOL_REVISION, config->revision);
  ASSERT_TRUE(config->fixup_bootconfig == fixup_bootconfig);
  ASSERT_TRUE(config->select_device_trees == select_device_trees);
  ASSERT_TRUE(config->select_fit_configuration == select_fit_configuration);
  ASSERT_TRUE(config->fixup_kernel_commandline == fixup_kernel_commandline);
  ASSERT_TRUE(locate<GblEfiOsConfigurationProtocol>(
                  GBL_EFI_OS_CONFIGURATION_PROTOCOL_GUID) == config,
              "OS configuration returns a single static interface");
  END_TEST;
}

bool timestamp_protocol() {
  BEGIN_TEST;
  const auto *timestamp =
      locate<EfiTimestampProtocol>(EFI_TIMESTAMP_PROTOCOL_GUID);
  ASSERT_NONNULL(timestamp);
  ASSERT_TRUE(timestamp->get_timestamp == get_timestamp);
  ASSERT_TRUE(timestamp->get_properties == get_timestamp_properties);
  ASSERT_TRUE(locate<EfiTimestampProtocol>(EFI_TIMESTAMP_PROTOCOL_GUID) ==
                  timestamp,
              "timestamp returns a single static interface");
  END_TEST;
}

// An image that is loaded has one EFI_LOADED_IMAGE_PROTOCOL, which
// OpenProtocol() and HandleProtocol() both give out for its handle.
bool loaded_image_protocol() {
  BEGIN_TEST;
  setup_heap();
  DEFER { reset_heap(); };
  const EfiBootService services = boot_services();
  const EfiGuid *guid = &EFI_LOADED_IMAGE_PROTOCOL_GUID;
  // Stands in for the image, of which only the address is used.
  const void *image_base = &services;
  constexpr uint64_t kImageSize = 0x3000;
  EfiSystemTable table{};
  LoadedImage *image =
      create_loaded_image(&table, image_base, kImageSize, "uefi-test");
  ASSERT_NONNULL(image);
  DEFER { destroy_loaded_image(image); };
  const EfiLoadedImageProtocol *loaded_image = &image->protocol;
  ASSERT_EQ(EFI_LOADED_IMAGE_PROTOCOL_REVISION, loaded_image->revision);
  ASSERT_NULL(loaded_image->parent_handle);
  ASSERT_TRUE(loaded_image->system_table == &table);
  ASSERT_TRUE(loaded_image->image_base == image_base);
  ASSERT_EQ(kImageSize, loaded_image->image_size);
  ASSERT_EQ(EFI_MEMORY_TYPE_LOADER_CODE, loaded_image->image_code_type);
  ASSERT_EQ(EFI_MEMORY_TYPE_LOADER_DATA, loaded_image->image_data_type);
  ASSERT_NULL(create_loaded_image(&table, image_base, kImageSize, nullptr));

  // The path a debugger names the image by: a file path node with the name
  // in it as UTF-16, and the node that ends a path.
  constexpr uint8_t kMediaSubTypeFilePath = 0x04;
  const char16_t name[] = u"uefi-test";
  const EfiDevicePathProtocol *node = loaded_image->file_path;
  ASSERT_NONNULL(node);
  ASSERT_EQ(EFI_DEVICE_PATH_TYPE_MEDIA_DEVICE_PATH, node->type);
  ASSERT_EQ(kMediaSubTypeFilePath, node->sub_type);
  const size_t node_size = node->length[0] + 256 * node->length[1];
  ASSERT_EQ(sizeof(*node) + sizeof(name), node_size);
  ASSERT_BYTES_EQ(reinterpret_cast<const uint8_t *>(name),
                  reinterpret_cast<const uint8_t *>(node + 1), sizeof(name));
  const auto *end = reinterpret_cast<const EfiDevicePathProtocol *>(
      reinterpret_cast<const uint8_t *>(node) + node_size);
  ASSERT_EQ(EFI_DEVICE_PATH_TYPE_END_OF_HARDWARE_DEVICE_PATH, end->type);
  ASSERT_EQ(EFI_END_OF_HARDWARE_DEVICE_PATH_SUB_TYPE_END_ENTIRE_DEVICE_PATH,
            end->sub_type);
  ASSERT_EQ(sizeof(*end), end->length[0] + 256u * end->length[1]);

  // The handle of the image is its LoadedImage.
  const EfiHandle handle = image;
  const void *opened = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.open_protocol(handle, guid, &opened, nullptr, nullptr, 0));
  ASSERT_TRUE(opened == loaded_image);
  void *handled = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.handle_protocol(handle, guid, &handled));
  ASSERT_TRUE(handled == loaded_image);
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.close_protocol(handle, guid, nullptr, nullptr));
  // A handle that has another protocol does not have this one.
  EfiHandle other = nullptr;
  size_t size = sizeof(other);
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.locate_handle(kLocateByProtocol,
                                   &UEFI_TEST_PLATFORM_FIRST_GUID, nullptr,
                                   &size, &other));
  ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
            services.open_protocol(other, guid, &opened, nullptr, nullptr, 0));
  ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
            services.handle_protocol(other, guid, &handled));
  // A null handle is an invalid parameter rather than a handle without the
  // protocol.
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            services.open_protocol(nullptr, guid, &opened, nullptr, nullptr,
                                   0));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            services.handle_protocol(nullptr, guid, &handled));
  END_TEST;
}

// Images that are loaded side by side each have a handle and a protocol of
// their own, and a handle is good for as long as its image stays.
bool loaded_images_by_handle() {
  BEGIN_TEST;
  setup_heap();
  DEFER { reset_heap(); };
  const EfiBootService services = boot_services();
  const EfiGuid *guid = &EFI_LOADED_IMAGE_PROTOCOL_GUID;
  // Stand-ins for the images, of which only the addresses are used.
  const char images[2] = {};
  EfiSystemTable table{};
  LoadedImage *staying =
      create_loaded_image(&table, &images[0], PAGE_SIZE, "staying");
  ASSERT_NONNULL(staying);
  DEFER { destroy_loaded_image(staying); };
  const void *opened = nullptr;
  EfiHandle left = nullptr;
  {
    LoadedImage *leaving =
        create_loaded_image(&table, &images[1], PAGE_SIZE, "leaving");
    ASSERT_NONNULL(leaving);
    DEFER { destroy_loaded_image(leaving); };
    left = leaving;
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              services.open_protocol(staying, guid, &opened, nullptr,
                                     nullptr, 0));
    ASSERT_TRUE(opened == &staying->protocol);
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              services.open_protocol(leaving, guid, &opened, nullptr,
                                     nullptr, 0));
    ASSERT_TRUE(opened == &leaving->protocol);
  }
  // The handle of an image that is gone finds no protocol. The specification
  // does not name the status for a handle that is no longer one.
  ASSERT_TRUE(services.open_protocol(left, guid, &opened, nullptr, nullptr,
                                     0) != EFI_STATUS_SUCCESS);
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.open_protocol(staying, guid, &opened, nullptr, nullptr,
                                   0));
  ASSERT_TRUE(opened == &staying->protocol);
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

  const int references =
      atomic_load_explicit(&disk.dev.ref, memory_order_relaxed);
  const void *intf = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.open_protocol(disk.handle(), &EFI_BLOCK_IO_PROTOCOL_GUID,
                                   &intf, nullptr, nullptr, 0));
  const auto *block_io = static_cast<const EfiBlockIoProtocol *>(intf);
  ASSERT_TRUE(block_io->media->media_present);
  ASSERT_EQ(TestDisk::kBlockCount - 1, block_io->media->last_block);
  ASSERT_EQ(references + 1,
            atomic_load_explicit(&disk.dev.ref, memory_order_relaxed),
            "an open holds the device");
  const void *reopened = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.open_protocol(disk.handle(), &EFI_BLOCK_IO_PROTOCOL_GUID,
                                   &reopened, nullptr, nullptr, 0));
  ASSERT_TRUE(reopened == intf, "reopening reuses the tracked interface");
  ASSERT_EQ(references + 1,
            atomic_load_explicit(&disk.dev.ref, memory_order_relaxed),
            "reopening shares the bio reference");
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.close_protocol(disk.handle(), &EFI_BLOCK_IO_PROTOCOL_GUID,
                                    nullptr, nullptr));
  ASSERT_EQ(references + 1,
            atomic_load_explicit(&disk.dev.ref, memory_order_relaxed),
            "closing one open leaves the second holding the device");
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.close_protocol(disk.handle(), &EFI_BLOCK_IO_PROTOCOL_GUID,
                                    nullptr, nullptr));
  ASSERT_EQ(references,
            atomic_load_explicit(&disk.dev.ref, memory_order_relaxed),
            "the last close releases it");
  END_TEST;
}

bool block_io2_protocol() {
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
                                          &EFI_BLOCK_IO2_PROTOCOL_GUID, nullptr,
                                          &num_handles, &handles));
  bool listed = false;
  for (size_t i = 0; i < num_handles; i++) {
    listed = listed || handles[i] == disk.handle();
  }
  ASSERT_TRUE(listed, "every block device has a Block IO 2 handle");

  const int references =
      atomic_load_explicit(&disk.dev.ref, memory_order_relaxed);
  const void *intf = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.open_protocol(disk.handle(), &EFI_BLOCK_IO2_PROTOCOL_GUID,
                                   &intf, nullptr, nullptr, 0));
  const auto *block_io2 = static_cast<const EfiBlockIo2Protocol *>(intf);
  ASSERT_TRUE(block_io2->media->media_present);
  ASSERT_FALSE(block_io2->media->logical_partition);
  ASSERT_FALSE(block_io2->media->removable_media);
  ASSERT_FALSE(block_io2->media->read_only);
  ASSERT_EQ(0u, block_io2->media->media_id);
  ASSERT_EQ(TestDisk::kBlockCount - 1, block_io2->media->last_block);
  ASSERT_EQ(references + 1,
            atomic_load_explicit(&disk.dev.ref, memory_order_relaxed),
            "an open holds the device");
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.close_protocol(disk.handle(), &EFI_BLOCK_IO2_PROTOCOL_GUID,
                                    nullptr, nullptr));
  ASSERT_EQ(references,
            atomic_load_explicit(&disk.dev.ref, memory_order_relaxed),
            "the close releases it");
  END_TEST;
}

bool erase_block_protocol() {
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
                                          &EFI_ERASE_BLOCK_PROTOCOL_GUID,
                                          nullptr, &num_handles, &handles));
  bool listed = false;
  for (size_t i = 0; i < num_handles; i++) {
    listed = listed || handles[i] == disk.handle();
  }
  ASSERT_TRUE(listed, "every block device has an Erase Block handle");

  const int references =
      atomic_load_explicit(&disk.dev.ref, memory_order_relaxed);
  const void *intf = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.open_protocol(disk.handle(),
                                   &EFI_ERASE_BLOCK_PROTOCOL_GUID, &intf,
                                   nullptr, nullptr, 0));
  const auto *erase_block = static_cast<const EfiEraseBlockProtocol *>(intf);
  ASSERT_EQ(EFI_ERASE_BLOCK_PROTOCOL_REVISION, erase_block->revision);
  ASSERT_EQ(references + 1,
            atomic_load_explicit(&disk.dev.ref, memory_order_relaxed),
            "an open holds the device");
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.close_protocol(disk.handle(),
                                    &EFI_ERASE_BLOCK_PROTOCOL_GUID, nullptr,
                                    nullptr));
  ASSERT_EQ(references,
            atomic_load_explicit(&disk.dev.ref, memory_order_relaxed),
            "the close releases it");
  END_TEST;
}

// The platform's row for a protocol replaces lib/uefi's, wherever the linker
// put the two.
bool platform_replaces_default() {
  BEGIN_TEST;
  ASSERT_TRUE(locate<int>(UEFI_TEST_DEFAULT_FIRST_GUID) == &platform_interface);
  ASSERT_TRUE(locate<int>(UEFI_TEST_PLATFORM_FIRST_GUID) ==
              &platform_interface);
  END_TEST;
}

// A platform row that sets nothing takes lib/uefi's protocol away.
bool platform_withholds_default() {
  BEGIN_TEST;
  const EfiBootService services = boot_services();
  void *located = nullptr;
  ASSERT_EQ(EFI_STATUS_NOT_FOUND,
            services.locate_protocol(&UEFI_TEST_WITHHELD_GUID, nullptr,
                                     &located));
  const void *opened = nullptr;
  ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
            services.open_protocol(kAnyHandle, &UEFI_TEST_WITHHELD_GUID,
                                   &opened, nullptr, nullptr, 0));
  END_TEST;
}

// OpenProtocol() returns the interface through `intf`. Only a caller that
// tests for the protocol may leave it out, and the row is asked all the same.
bool open_without_interface_pointer() {
  BEGIN_TEST;
  const EfiBootService services = boot_services();
  EfiHandle handle = nullptr;
  size_t size = sizeof(handle);
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.locate_handle(kLocateByProtocol,
                                   &UEFI_TEST_PLATFORM_FIRST_GUID, nullptr,
                                   &size, &handle));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            services.open_protocol(handle, &UEFI_TEST_PLATFORM_FIRST_GUID,
                                   nullptr, nullptr, nullptr, 0));
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.open_protocol(handle, &UEFI_TEST_PLATFORM_FIRST_GUID,
                                   nullptr, nullptr, nullptr, kTestProtocol));
  ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
            services.open_protocol(kAnyHandle, &UEFI_TEST_PLATFORM_FIRST_GUID,
                                   nullptr, nullptr, nullptr, kTestProtocol));
  ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
            services.open_protocol(kAnyHandle, &UEFI_TEST_WITHHELD_GUID,
                                   nullptr, nullptr, nullptr, kTestProtocol));
  const void *opened = nullptr;
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            services.open_protocol(nullptr, &UEFI_TEST_PLATFORM_FIRST_GUID,
                                   &opened, nullptr, nullptr, 0));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            services.open_protocol(handle, nullptr, &opened, nullptr, nullptr,
                                   0));
  ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
            services.open_protocol(kAnyHandle, &UEFI_TEST_PLATFORM_FIRST_GUID,
                                   &opened, nullptr, nullptr, 0));
  void *handled = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.handle_protocol(handle, &UEFI_TEST_PLATFORM_FIRST_GUID,
                                     &handled));
  ASSERT_TRUE(handled == &platform_interface);
  ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
            services.handle_protocol(kAnyHandle, &UEFI_TEST_PLATFORM_FIRST_GUID,
                                     &handled));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            services.handle_protocol(nullptr, &UEFI_TEST_PLATFORM_FIRST_GUID,
                                     &handled));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            services.handle_protocol(handle, nullptr, &handled));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            services.handle_protocol(handle, &UEFI_TEST_PLATFORM_FIRST_GUID,
                                     nullptr));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            services.close_protocol(nullptr, &UEFI_TEST_PLATFORM_FIRST_GUID,
                                    nullptr, nullptr));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            services.close_protocol(handle, nullptr, nullptr, nullptr));
  ASSERT_EQ(EFI_STATUS_NOT_FOUND,
            services.close_protocol(kAnyHandle, &UEFI_TEST_PLATFORM_FIRST_GUID,
                                    nullptr, nullptr));
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.close_protocol(handle, &UEFI_TEST_PLATFORM_FIRST_GUID,
                                    nullptr, nullptr));
  size = sizeof(handle);
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            services.locate_handle(kLocateByProtocol, nullptr, nullptr, &size,
                                   &handle));
  ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
            services.locate_handle(EFI_LOCATE_HANDLE_SEARCH_TYPE_ALL_HANDLES,
                                   &UEFI_TEST_PLATFORM_FIRST_GUID, nullptr,
                                   &size, &handle));
  END_TEST;
}

bool block_protocol_lifecycle() {
  BEGIN_TEST;
  TestDisk disk;
  ASSERT_NONNULL(disk.handle());
  const EfiBootService services = boot_services();
  const int references =
      atomic_load_explicit(&disk.dev.ref, memory_order_relaxed);

  // Closing a device that has never been opened returns NOT_FOUND.
  ASSERT_EQ(EFI_STATUS_NOT_FOUND,
            services.close_protocol(disk.handle(), &EFI_BLOCK_IO_PROTOCOL_GUID,
                                    nullptr, nullptr));
  ASSERT_EQ(references,
            atomic_load_explicit(&disk.dev.ref, memory_order_relaxed));

  const void *io = nullptr;
  const void *io2 = nullptr;
  const void *erase = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.open_protocol(disk.handle(), &EFI_BLOCK_IO_PROTOCOL_GUID,
                                   &io, nullptr, nullptr, 0));
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.open_protocol(disk.handle(), &EFI_BLOCK_IO2_PROTOCOL_GUID,
                                   &io2, nullptr, nullptr, 0));
  // Closing an unopened protocol on an open device returns NOT_FOUND without
  // disturbing other open protocols.
  ASSERT_EQ(EFI_STATUS_NOT_FOUND,
            services.close_protocol(disk.handle(),
                                    &EFI_ERASE_BLOCK_PROTOCOL_GUID, nullptr,
                                    nullptr));
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.open_protocol(disk.handle(),
                                   &EFI_ERASE_BLOCK_PROTOCOL_GUID, &erase,
                                   nullptr, nullptr, 0));
  ASSERT_EQ(references + 1,
            atomic_load_explicit(&disk.dev.ref, memory_order_relaxed),
            "protocols on the same disk share one bio reference");

  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.close_protocol(disk.handle(), &EFI_BLOCK_IO2_PROTOCOL_GUID,
                                    nullptr, nullptr));
  ASSERT_EQ(EFI_STATUS_NOT_FOUND,
            services.close_protocol(disk.handle(), &EFI_BLOCK_IO2_PROTOCOL_GUID,
                                    nullptr, nullptr));
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.close_protocol(disk.handle(),
                                    &EFI_ERASE_BLOCK_PROTOCOL_GUID, nullptr,
                                    nullptr));
  ASSERT_EQ(references + 1,
            atomic_load_explicit(&disk.dev.ref, memory_order_relaxed),
            "closing other protocols leaves BlockIo holding the device");
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            services.close_protocol(disk.handle(), &EFI_BLOCK_IO_PROTOCOL_GUID,
                                    nullptr, nullptr));
  ASSERT_EQ(references,
            atomic_load_explicit(&disk.dev.ref, memory_order_relaxed),
            "closing the last protocol releases the bio reference");
  ASSERT_EQ(EFI_STATUS_NOT_FOUND,
            services.close_protocol(disk.handle(), &EFI_BLOCK_IO_PROTOCOL_GUID,
                                    nullptr, nullptr));
  ASSERT_EQ(references,
            atomic_load_explicit(&disk.dev.ref, memory_order_relaxed));

  // Repeated open/close cycles must release their tracked interfaces cleanly
  // without touching the UEFI pool.
  for (int i = 0; i < 32; ++i) {
    const void *intf = nullptr;
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              services.open_protocol(disk.handle(), &EFI_BLOCK_IO_PROTOCOL_GUID,
                                     &intf, nullptr, nullptr, 0));
    ASSERT_NONNULL(intf);
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              services.close_protocol(disk.handle(),
                                      &EFI_BLOCK_IO_PROTOCOL_GUID, nullptr,
                                      nullptr));
  }
  ASSERT_EQ(references,
            atomic_load_explicit(&disk.dev.ref, memory_order_relaxed));
  END_TEST;
}

BEGIN_TEST_CASE(uefi_protocol_tests)
RUN_TEST(protocol_without_provider)
RUN_TEST(protocols_from_platform_functions)
RUN_TEST(dt_fixup_protocol)
RUN_TEST(os_configuration_protocol)
RUN_TEST(timestamp_protocol)
RUN_TEST(loaded_image_protocol)
RUN_TEST(loaded_images_by_handle)
RUN_TEST(device_path_protocol)
RUN_TEST(block_io_protocol)
RUN_TEST(block_io2_protocol)
RUN_TEST(erase_block_protocol)
RUN_TEST(block_protocol_lifecycle)
RUN_TEST(platform_replaces_default)
RUN_TEST(platform_withholds_default)
RUN_TEST(open_without_interface_pointer)
END_TEST_CASE(uefi_protocol_tests)

}  // namespace
