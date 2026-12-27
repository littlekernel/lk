// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <uefi/guids.h>
#include <uefi/protocols/device_path_protocol.h>
#include <uefi/protocols/loaded_image_protocol.h>

#include "fixture.h"
#include "payload.h"

namespace {

// "IBI SYST", "BOOTSERV" and "RUNTSERV", read as little endian integers.
constexpr uint64_t kSystemTableSignature = 0x5453595320494249;
constexpr uint64_t kBootServicesSignature = 0x56524553544f4f42;
constexpr uint64_t kRuntimeServicesSignature = 0x56524553544e5552;

// A table starts with a header that says which table it is, how long it is,
// and the CRC-32 of that many bytes, taken with the CRC field as zero.
bool header_is_valid(const EfiTableHeader &header, uint64_t signature,
                     size_t size) {
  uint8_t copy[sizeof(EfiBootService)];
  if (header.signature != signature || header.header_size != size ||
      size > sizeof(copy)) {
    return false;
  }
  memcpy(copy, &header, size);
  reinterpret_cast<EfiTableHeader *>(copy)->crc32 = 0;
  uint32_t crc = 0;
  return bs()->calculate_crc32(copy, size, &crc) == EFI_STATUS_SUCCESS &&
         crc == header.crc32;
}

const void *find_table(const EfiGuid &guid) {
  for (size_t i = 0; i < g_st->number_of_table_entries; i++) {
    const EfiConfigurationTable &entry = g_st->configuration_table[i];
    if (memcmp(&entry.vendor_guid, &guid, sizeof(guid)) == 0) {
      return entry.vendor_table;
    }
  }
  return nullptr;
}

// EFI_DEBUG_IMAGE_INFO_TABLE, as the specification lays it out: the list a
// debugger walks to find what is loaded where.
struct DebugImageInfoNormal {
  uint32_t image_info_type;
  const EfiLoadedImageProtocol *loaded_image;
  EfiHandle image_handle;
};
struct DebugImageInfoTableHeader {
  uint32_t update_status;
  uint32_t table_size;
  const DebugImageInfoNormal *const *table;
};
constexpr uint32_t kDebugImageInfoUpdateInProgress = 1;
constexpr uint32_t kDebugImageInfoTableModified = 2;
constexpr uint32_t kDebugImageInfoTypeNormal = 1;
constexpr uint8_t kMediaSubTypeFilePath = 0x04;

}  // namespace

void test_system_table() {
  ASSERT_EQ(kSystemTableSignature, g_st->header.signature);
  ASSERT_TRUE(g_st->header.revision >= (2u << 16));
  ASSERT_TRUE(header_is_valid(g_st->header, kSystemTableSignature,
                              sizeof(EfiSystemTable)));

  ASSERT_TRUE(g_st->firmware_vendor != nullptr);
  ASSERT_TRUE(g_st->firmware_vendor[0] != 0);
  ASSERT_TRUE(g_st->con_out != nullptr);

  ASSERT_TRUE(bs() != nullptr);
  ASSERT_TRUE(bs()->hdr.revision >= (2u << 16));
  ASSERT_TRUE(header_is_valid(bs()->hdr, kBootServicesSignature,
                              sizeof(EfiBootService)));

  ASSERT_TRUE(rt() != nullptr);
  ASSERT_TRUE(rt()->hdr.revision >= (2u << 16));
  ASSERT_TRUE(header_is_valid(rt()->hdr, kRuntimeServicesSignature,
                              sizeof(EfiRuntimeService)));
}

void test_configuration_tables() {
  ASSERT_TRUE(g_st->number_of_table_entries > 0);
  ASSERT_TRUE(g_st->configuration_table != nullptr);
  for (size_t i = 0; i < g_st->number_of_table_entries; i++) {
    const EfiConfigurationTable &entry = g_st->configuration_table[i];
    ASSERT_TRUE(entry.vendor_table != nullptr);
    // A GUID names one table.
    ASSERT_EQ(entry.vendor_table, find_table(entry.vendor_guid));
  }

  // Only a platform that booted from a device tree passes one on.
  auto *fdt = static_cast<const uint8_t *>(find_table(DEVICE_TREE_GUID));
  if (fdt == nullptr) {
    print("    no device tree\r\n");
  } else {
    // Its header: the magic, a totalsize that has room for the header, and
    // an off_dt_struct inside of it.
    ASSERT_EQ(0xd00dfeed, read_be32(fdt));
    ASSERT_TRUE(read_be32(fdt + 4) >= 40);
    ASSERT_TRUE(read_be32(fdt + 8) < read_be32(fdt + 4));
  }

  auto *debug = static_cast<const DebugImageInfoTableHeader *>(
      find_table(EFI_DEBUG_IMAGE_INFO_TABLE_GUID));
  ASSERT_TRUE(debug != nullptr);
  ASSERT_EQ(0u, debug->update_status & kDebugImageInfoUpdateInProgress);
  ASSERT_TRUE((debug->update_status & kDebugImageInfoTableModified) != 0);
  const EfiLoadedImageProtocol *loaded = nullptr;
  for (uint32_t i = 0; i < debug->table_size; i++) {
    const DebugImageInfoNormal *info = debug->table[i];
    if (info != nullptr &&
        info->image_info_type == kDebugImageInfoTypeNormal &&
        info->image_handle == g_image) {
      loaded = info->loaded_image;
    }
  }
  ASSERT_TRUE(loaded != nullptr);
  // The entry points at the image's EFI_LOADED_IMAGE_PROTOCOL: the one that
  // its handle has.
  void *on_handle = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            bs()->handle_protocol(g_image, &EFI_LOADED_IMAGE_PROTOCOL_GUID,
                                  &on_handle));
  ASSERT_EQ(on_handle, loaded);
  ASSERT_EQ(&__ImageBase, loaded->image_base);
  ASSERT_TRUE(loaded->image_size >= image_size());
  ASSERT_EQ(g_st, loaded->system_table);

  // A debugger uses file_path (Media File Path UTF-16 node + End node) to
  // identify the image binary.
  const EfiDevicePathProtocol *node = loaded->file_path;
  ASSERT_TRUE(node != nullptr);
  ASSERT_EQ(EFI_DEVICE_PATH_TYPE_MEDIA_DEVICE_PATH, node->type);
  ASSERT_EQ(kMediaSubTypeFilePath, node->sub_type);
  const size_t node_size = node->length[0] + 256u * node->length[1];
  ASSERT_EQ(sizeof(*node) + sizeof(kFixtureImageNameUtf16), node_size);
  ASSERT_EQ(0, memcmp(node + 1, kFixtureImageNameUtf16,
                      sizeof(kFixtureImageNameUtf16)));
  const auto *end = reinterpret_cast<const EfiDevicePathProtocol *>(
      reinterpret_cast<const uint8_t *>(node) + node_size);
  ASSERT_EQ(EFI_DEVICE_PATH_TYPE_END_OF_HARDWARE_DEVICE_PATH, end->type);
  ASSERT_EQ(EFI_END_OF_HARDWARE_DEVICE_PATH_SUB_TYPE_END_ENTIRE_DEVICE_PATH,
            end->sub_type);
  ASSERT_EQ(sizeof(*end), end->length[0] + 256u * end->length[1]);
}
