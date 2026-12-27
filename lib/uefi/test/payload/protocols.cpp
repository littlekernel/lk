// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <uefi/protocols/loaded_image_protocol.h>
#include <uefi/protocols/timestamp.h>

#include "payload.h"

namespace {

// Nothing implements this one.
constexpr EfiGuid kNoProtocol = {
    0x0e1f6c2b,
    0x7a4d,
    0x4f0c,
    {0x9b, 0x1e, 0x55, 0x2a, 0x8c, 0x63, 0xd4, 0x17}};

constexpr EfiOpenProtocolAttributes kByHandle =
    EFI_OPEN_PROTOCOL_ATTRIBUTE_BY_HANDLE_PROTOCOL;
constexpr EfiOpenProtocolAttributes kTest =
    EFI_OPEN_PROTOCOL_ATTRIBUTE_TEST_PROTOCOL;
constexpr EfiLocateHandleSearchType kByProtocol =
    EFI_LOCATE_HANDLE_SEARCH_TYPE_BY_PROTOCOL;

}  // namespace

void test_protocols() {
  // GBL opens EFI_LOADED_IMAGE_PROTOCOL on its own image handle via
  // OpenProtocol(BY_HANDLE_PROTOCOL) to query image_base and load path.
  const EfiGuid *image_guid = &EFI_LOADED_IMAGE_PROTOCOL_GUID;
  const void *opened = nullptr;
  {
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->open_protocol(g_image, image_guid, &opened, g_image,
                                  nullptr, kByHandle));
    DEFER {
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                bs()->close_protocol(g_image, image_guid, g_image, nullptr));
    };
    auto *loaded = static_cast<const EfiLoadedImageProtocol *>(opened);
    ASSERT_EQ(&__ImageBase, loaded->image_base);
    ASSERT_EQ(EFI_LOADED_IMAGE_PROTOCOL_REVISION, loaded->revision);
    ASSERT_EQ(g_st, loaded->system_table);
    ASSERT_TRUE(loaded->image_size >= image_size());
    ASSERT_EQ(EFI_MEMORY_TYPE_LOADER_CODE, loaded->image_code_type);
    ASSERT_EQ(EFI_MEMORY_TYPE_LOADER_DATA, loaded->image_data_type);

    // A handle has one interface for a protocol, whichever service is asked
    // for it.
    void *handled = nullptr;
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->handle_protocol(g_image, image_guid, &handled));
    ASSERT_EQ(opened, handled);

    // A null handle, protocol, or interface is an invalid parameter.
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
              bs()->open_protocol(nullptr, image_guid, &opened, g_image,
                                  nullptr, kByHandle));
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
              bs()->open_protocol(g_image, nullptr, &opened, g_image, nullptr,
                                  kByHandle));
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
              bs()->handle_protocol(nullptr, image_guid, &handled));
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
              bs()->handle_protocol(g_image, nullptr, &handled));
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
              bs()->handle_protocol(g_image, image_guid, nullptr));
  }

  ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
            bs()->open_protocol(g_image, &kNoProtocol, &opened, g_image,
                                nullptr, kByHandle));
  // Only a test for the protocol may leave the interface out.
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            bs()->open_protocol(g_image, image_guid, nullptr, g_image, nullptr,
                                kByHandle));
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            bs()->open_protocol(g_image, image_guid, nullptr, g_image, nullptr,
                                kTest));
  ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
            bs()->open_protocol(g_image, &kNoProtocol, nullptr, g_image,
                                nullptr, kTest));

  // LocateHandle() and LocateHandleBuffer() are how GBL's
  // BootServices::find_first_and_open() discovers singleton protocols.
  const EfiGuid *guid = &EFI_TIMESTAMP_PROTOCOL_GUID;
  EfiHandle handle = nullptr;
  EfiHandle unused = nullptr;
  size_t size = 0;
  ASSERT_EQ(EFI_STATUS_BUFFER_TOO_SMALL,
            bs()->locate_handle(kByProtocol, guid, nullptr, &size, nullptr));
  ASSERT_EQ(sizeof(EfiHandle), size);
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            bs()->locate_handle(kByProtocol, guid, nullptr, &size, &handle));
  ASSERT_EQ(sizeof(EfiHandle), size);
  ASSERT_TRUE(handle != nullptr);
  opened = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            bs()->open_protocol(handle, guid, &opened, g_image, nullptr,
                                kByHandle));
  ASSERT_TRUE(opened != nullptr);
  void *handled = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->handle_protocol(handle, guid, &handled));
  ASSERT_EQ(opened, handled);
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            bs()->close_protocol(handle, guid, g_image, nullptr));
  ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
            bs()->open_protocol(g_image, guid, &opened, g_image, nullptr,
                                kByHandle));
  ASSERT_EQ(EFI_STATUS_NOT_FOUND,
            bs()->close_protocol(g_image, guid, g_image, nullptr));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            bs()->open_protocol(nullptr, guid, &opened, g_image, nullptr,
                                kByHandle));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            bs()->close_protocol(nullptr, guid, g_image, nullptr));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            bs()->close_protocol(handle, nullptr, g_image, nullptr));
  size = sizeof(unused);
  ASSERT_EQ(EFI_STATUS_NOT_FOUND,
            bs()->locate_handle(kByProtocol, &kNoProtocol, nullptr, &size,
                                &unused));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            bs()->locate_handle(kByProtocol, nullptr, nullptr, &size, &unused));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            bs()->locate_handle(kByProtocol, guid, nullptr, nullptr, &unused));
  ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
            bs()->locate_handle(EFI_LOCATE_HANDLE_SEARCH_TYPE_ALL_HANDLES, guid,
                                nullptr, &size, &unused));

  // LocateHandleBuffer() allocates the list, for the caller to free.
  size_t count = 0;
  EfiHandle *handles = nullptr;
  {
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->locate_handle_buffer(kByProtocol, guid, nullptr, &count,
                                         &handles));
    DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->free_pool(handles)); };
    ASSERT_EQ(1, count);
    ASSERT_EQ(handle, handles[0]);
  }
  count = SIZE_MAX;
  handles = &unused;
  ASSERT_EQ(EFI_STATUS_NOT_FOUND,
            bs()->locate_handle_buffer(kByProtocol, &kNoProtocol, nullptr,
                                       &count, &handles));
  ASSERT_EQ(0, count);
  ASSERT_EQ(nullptr, handles);
}
