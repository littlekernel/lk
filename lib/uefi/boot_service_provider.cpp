/*
 * Copyright (C) 2024 The Android Open Source Project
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
#include "boot_service_provider.h"

#include <algorithm>
#include <endian.h>
#include <kernel/mutex.h>
#include <limits.h>
#include <lib/cksum.h>
#include <lk/compiler.h>
#include <lk/err.h>
#include <lk/list.h>
#include <lk/trace.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <platform.h>
#include <sys/types.h>
#include <uefi/boot_service.h>
#include <uefi/guids.h>
#include <uefi/protocols/device_path_protocol.h>
#include <uefi/protocols/load_file2_protocol.h>
#include <uefi/protocols/loaded_image_protocol.h>
#include <uefi/types.h>

#include "blockio2_protocols.h"
#include "charset.h"
#include "events.h"
#include "io_stack.h"
#include "memory_protocols.h"
#include "protocol_table_priv.h"
#include "uefi_platform.h"

#define LOCAL_TRACE 0

namespace {

bool guid_eq(const EfiGuid *a, const EfiGuid *b) {
  if (a == nullptr || b == nullptr) {
    return false;
  }
  return memcmp(a, b, sizeof(*a)) == 0;
}

bool guid_eq(const EfiGuid *a, const EfiGuid &b) {
  return guid_eq(a, &b);
}

EfiStatus open_protocol(EfiHandle handle, const EfiGuid *protocol, const void **intf,
                        EfiHandle agent_handle, EfiHandle controller_handle,
                        EfiOpenProtocolAttributes attr);

EfiStatus locate_handle_buffer(EfiLocateHandleSearchType search_type,
                               const EfiGuid *protocol, const void *search_key,
                               size_t *num_handles, EfiHandle **buf);

uint64_t guid_data4(const EfiGuid *guid) {
  uint64_t data4 = 0;
  memcpy(&data4, guid->data4, sizeof(data4));
  return LE64(data4);
}

const char *fmt_guid(const EfiGuid *protocol, char *buf, size_t buf_size) {
  const char *name = uefi_protocol_row(protocol).name;
  if (name != nullptr) {
    return name;
  }
  if (protocol == nullptr) {
    return "nullptr";
  }
  snprintf(buf, buf_size, "(0x%x 0x%x 0x%x 0x%llx)", protocol->data1,
           protocol->data2, protocol->data3,
           static_cast<unsigned long long>(guid_data4(protocol)));
  return buf;
}

// A protocol with one interface for the whole system has a single handle: its
// row in the table.
EfiHandle singleton_protocol_handle(const EfiGuid *protocol) {
  const UefiProtocolRow &row = uefi_protocol_row(protocol);
  if (row.ops.get_instance == nullptr) {
    return nullptr;
  }
  return &row;
}

// HandleProtocol() is OpenProtocol() without an agent, so that both give out
// the same interface for any protocol.
EfiStatus handle_protocol(EfiHandle handle, const EfiGuid *protocol,
                          void **intf) {
  return open_protocol(handle, protocol, const_cast<const void **>(intf),
                       nullptr, nullptr,
                       EFI_OPEN_PROTOCOL_ATTRIBUTE_BY_HANDLE_PROTOCOL);
}

EfiStatus register_protocol_notify(const EfiGuid *protocol, EfiEvent event,
                                   void **registration) {
  char name_buf[64];
  printf("%s(%s, event=%p, registration=%p) is unsupported\n", __FUNCTION__,
         fmt_guid(protocol, name_buf, sizeof(name_buf)), event, registration);
  return EFI_STATUS_UNSUPPORTED;
}

EfiStatus locate_handle(EfiLocateHandleSearchType search_type,
                        const EfiGuid *protocol, const void *search_key,
                        size_t *buf_size, EfiHandle *buf) {
  if (buf_size == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }
  if (search_type != EFI_LOCATE_HANDLE_SEARCH_TYPE_BY_PROTOCOL) {
    char name_buf[64];
    printf("%s(0x%x, %s, search_key=%p)\n", __FUNCTION__, search_type,
           fmt_guid(protocol, name_buf, sizeof(name_buf)), search_key);
    return EFI_STATUS_UNSUPPORTED;
  }
  if (protocol == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }

  const UefiProtocolOps &ops = uefi_protocol_row(protocol).ops;
  if (ops.list_handles != nullptr) {
    size_t num_handles = *buf_size / sizeof(EfiHandle);
    const EfiStatus status = ops.list_handles(&num_handles, buf);
    *buf_size = num_handles * sizeof(EfiHandle);
    return status;
  }

  const EfiHandle singleton_handle = singleton_protocol_handle(protocol);
  char name_buf[64];
  LTRACEF("0x%x, %s, search_key=%p\n", search_type,
          fmt_guid(protocol, name_buf, sizeof(name_buf)), search_key);

  if (singleton_handle != nullptr) {
    const size_t required_size = sizeof(EfiHandle);
    if (*buf_size < required_size) {
      *buf_size = required_size;
      return EFI_STATUS_BUFFER_TOO_SMALL;
    }

    *buf_size = required_size;
    if (buf == nullptr) {
      return EFI_STATUS_INVALID_PARAMETER;
    }
    *buf = singleton_handle;
    return EFI_STATUS_SUCCESS;
  }

  return EFI_STATUS_NOT_FOUND;
}

EfiStatus locate_protocol(const EfiGuid *protocol, void *registration,
                          void **intf) {
  if (protocol == nullptr || intf == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }

  const EfiHandle singleton_handle = singleton_protocol_handle(protocol);
  if (singleton_handle != nullptr) {
    return open_protocol(singleton_handle, protocol, const_cast<const void **>(intf),
                         nullptr, nullptr, 0);
  }

  char name_buf[64];
  printf("%s(%s) is unsupported\n", __FUNCTION__,
         fmt_guid(protocol, name_buf, sizeof(name_buf)));
  return EFI_STATUS_NOT_FOUND;
}

EfiStatus uninstall_multiple_protocol_interfaces(EfiHandle handle, ...) {
  printf("%s is unsupported\n", __FUNCTION__);
  return EFI_STATUS_UNSUPPORTED;
}
EfiStatus calculate_crc32(void *data, size_t len, uint32_t *crc_out) {
  if (data == nullptr || crc_out == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }
  // A non-null zero-length buffer has a well-defined CRC of 0. crc32() takes an
  // unsigned int length, so feed large buffers in UINT_MAX-sized chunks rather
  // than silently truncating; the running crc makes the split transparent.
  unsigned long crc = 0;
  const auto *buf = static_cast<const unsigned char *>(data);
  while (len > 0) {
    const auto chunk = static_cast<unsigned int>(std::min<size_t>(len, UINT_MAX));
    crc = crc32(crc, buf, chunk);
    buf += chunk;
    len -= chunk;
  }
  *crc_out = static_cast<uint32_t>(crc);
  return EFI_STATUS_SUCCESS;
}

EfiStatus uninstall_protocol_interface(EfiHandle handle,
                                       const EfiGuid *protocol, void *intf) {
  char name_buf[64];
  printf("%s(%s, handle=%p, intf=%p) is unsupported\n", __FUNCTION__,
         fmt_guid(protocol, name_buf, sizeof(name_buf)), handle, intf);
  return EFI_STATUS_UNSUPPORTED;
}

EfiStatus load_image(bool boot_policy, EfiHandle parent_image_handle,
                     EfiDevicePathProtocol *path, const void *src,
                     size_t src_size, EfiHandle *image_handle) {
  printf("%s is unsupported\n", __FUNCTION__);
  return EFI_STATUS_UNSUPPORTED;
}

EfiStatus locate_device_path(const EfiGuid *protocol,
                             EfiDevicePathProtocol **path, EfiHandle *device) {
  if (guid_eq(protocol, EFI_LOAD_FILE2_PROTOCOL_GUID)) {
    return EFI_STATUS_NOT_FOUND;
  }
  char name_buf[64];
  printf("%s(%s) is unsupported\n", __FUNCTION__,
         fmt_guid(protocol, name_buf, sizeof(name_buf)));
  return EFI_STATUS_UNSUPPORTED;
}

EfiStatus install_configuration_table(const EfiGuid *guid, void *table) {
  printf("%s is unsupported\n", __FUNCTION__);
  return EFI_STATUS_UNSUPPORTED;
}

void copy_mem(void *dest, const void *src, size_t len) {
  memmove(dest, src, len);
}
void set_mem(void *buf, size_t len, uint8_t val) { memset(buf, val, len); }

EfiTpl raise_tpl(EfiTpl new_tpl) {
  LTRACEF("%zu\n", new_tpl);
  return EFI_TPL_APPLICATION;
}

void restore_tpl(EfiTpl old_tpl) {
  LTRACEF("%zu\n", old_tpl);
}

// Every image, from create_loaded_image() to destroy_loaded_image(). It
// tells the handle of an image from any other handle.
list_node loaded_images = LIST_INITIAL_VALUE(loaded_images);
Mutex loaded_images_mutex;

EfiStatus open_loaded_image(EfiHandle handle, const void **intf) {
  AutoLock lock{&loaded_images_mutex};
  LoadedImage *image;
  list_for_every_entry(&loaded_images, image, LoadedImage, node) {
    if (image == handle) {
      *intf = &image->protocol;
      return EFI_STATUS_SUCCESS;
    }
  }
  return EFI_STATUS_UNSUPPORTED;
}

EfiStatus open_protocol(EfiHandle handle, const EfiGuid *protocol, const void **intf,
                        EfiHandle agent_handle, EfiHandle controller_handle,
                        EfiOpenProtocolAttributes attr) {
  char name_buf[64];
  LTRACEF("%s, handle=%p, agent_handle=%p, controller_handle=%p, attr=0x%x\n",
          fmt_guid(protocol, name_buf, sizeof(name_buf)), handle, agent_handle,
          controller_handle, attr);

  if (handle == nullptr || protocol == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }

  // Only a caller that tests for the protocol may leave `intf` out. A test
  // asks the row like any other open, so give the row somewhere to put the
  // interface.
  const void *unused_intf = nullptr;
  if (intf == nullptr) {
    if (attr != EFI_OPEN_PROTOCOL_ATTRIBUTE_TEST_PROTOCOL) {
      return EFI_STATUS_INVALID_PARAMETER;
    }
    intf = &unused_intf;
  }

  const UefiProtocolRow &row = uefi_protocol_row(protocol);
  const UefiProtocolOps &ops = row.ops;
  if (ops.get_instance != nullptr) {
    if (handle != &row) {
      return EFI_STATUS_UNSUPPORTED;
    }
    return ops.get_instance(intf);
  }
  if (ops.open != nullptr) {
    return ops.open(handle, intf);
  }
  return EFI_STATUS_UNSUPPORTED;
}

EfiStatus close_protocol(EfiHandle handle, const EfiGuid *protocol,
                         EfiHandle agent_handle, EfiHandle controller_handle) {
  char name_buf[64];
  LTRACEF("%s, handle=%p, agent_handle=%p, controller_handle=%p\n",
          fmt_guid(protocol, name_buf, sizeof(name_buf)), handle, agent_handle,
          controller_handle);

  if (handle == nullptr || protocol == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }

  const UefiProtocolRow &row = uefi_protocol_row(protocol);
  const UefiProtocolOps &ops = row.ops;
  if (ops.get_instance != nullptr) {
    if (handle != &row) {
      return EFI_STATUS_NOT_FOUND;
    }
    return ops.close != nullptr ? ops.close(handle) : EFI_STATUS_SUCCESS;
  }
  if (ops.close != nullptr) {
    return ops.close(handle);
  }
  if (ops.open != nullptr) {
    return EFI_STATUS_SUCCESS;
  }
  return EFI_STATUS_UNSUPPORTED;
}

EfiStatus locate_handle_buffer(EfiLocateHandleSearchType search_type,
                               const EfiGuid *protocol, const void *search_key,
                               size_t *num_handles, EfiHandle **buf) {
  if (num_handles == nullptr || buf == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }
  *num_handles = 0;
  *buf = nullptr;

  size_t buf_size = 0;
  EfiStatus status =
      locate_handle(search_type, protocol, search_key, &buf_size, nullptr);
  if (status != EFI_STATUS_BUFFER_TOO_SMALL) {
    return status;
  }

  status = allocate_pool(EFI_MEMORY_TYPE_BOOT_SERVICES_DATA, buf_size,
                         reinterpret_cast<void **>(buf));
  if (status != EFI_STATUS_SUCCESS) {
    return status;
  }

  status = locate_handle(search_type, protocol, search_key, &buf_size, *buf);
  if (status != EFI_STATUS_SUCCESS) {
    free_pool(*buf);
    *buf = nullptr;
    return status;
  }

  *num_handles = buf_size / sizeof(EfiHandle);
  if (*num_handles == 0) {
    free_pool(*buf);
    *buf = nullptr;
    return EFI_STATUS_NOT_FOUND;
  }

  return EFI_STATUS_SUCCESS;
}

EfiStatus stall(size_t microseconds) {
  uint64_t end_microseconds;

  end_microseconds = current_time_hires() + microseconds;
  while (current_time_hires() < end_microseconds) {
    thread_yield();
  }

  return EFI_STATUS_SUCCESS;
}

EfiStatus free_pages(EfiPhysicalAddr memory, size_t pages) {
  // NOLINTNEXTLINE(performance-no-int-to-ptr)
  return ::free_pages(reinterpret_cast<void *>(memory), pages);
}

// ExitBootServices() stops the timers and drains in-flight async block I/O
// before it calls the platform's exit_boot_services(): any callback that went
// on running would write to an event or buffer in memory that is the OS
// loader's from then on. They stay stopped when the platform refuses the call,
// after which an application is left with the memory services alone.
EfiStatus stop_timers_and_exit_boot_services_impl(void *image_handle,
                                                  size_t map_key) {
  cancel_all_timers();
  const status_t err = drain_async_block_io();
  if (err != NO_ERROR) {
    printf("ExitBootServices timed out draining async block I/O (%d)\n", err);
    return EFI_STATUS_DEVICE_ERROR;
  }
  return exit_boot_services(image_handle, map_key);
}

EfiStatus stop_timers_and_exit_boot_services(EfiHandle image_handle,
                                             size_t map_key) {
  return call_on_io_stack(stop_timers_and_exit_boot_services_impl,
                          const_cast<void *>(image_handle), map_key);
}

} // namespace

LoadedImage *create_loaded_image(EfiSystemTable *system_table,
                                 const void *image_base, size_t image_size,
                                 const char *name) {
  if (name == nullptr) {
    return nullptr;
  }
  // The file path is what a debugger shows for the image: a file path node
  // with `name` in it, as UTF-16 with its terminator, and the node that ends
  // a path. It goes behind the protocol.
  constexpr uint8_t kMediaSubTypeFilePath = 0x04;
  constexpr size_t kMaxNameChars =
      (UINT16_MAX - sizeof(EfiDevicePathProtocol)) / sizeof(char16_t);
  const size_t name_chars = strlen(name) + 1;
  if (name_chars > kMaxNameChars) {
    return nullptr;
  }
  const size_t node_size =
      sizeof(EfiDevicePathProtocol) + name_chars * sizeof(char16_t);
  const size_t size =
      sizeof(LoadedImage) + node_size + sizeof(EfiDevicePathProtocol);
  void *buf = nullptr;
  if (allocate_pool(EFI_MEMORY_TYPE_BOOT_SERVICES_DATA, size, &buf) !=
      EFI_STATUS_SUCCESS) {
    return nullptr;
  }
  memset(buf, 0, size);
  auto *image = static_cast<LoadedImage *>(buf);
  auto *file_path = reinterpret_cast<EfiDevicePathProtocol *>(image + 1);
  auto *end = reinterpret_cast<EfiDevicePathProtocol *>(
      reinterpret_cast<char *>(file_path) + node_size);
  file_path->type = EFI_DEVICE_PATH_TYPE_MEDIA_DEVICE_PATH;
  file_path->sub_type = kMediaSubTypeFilePath;
  file_path->length[0] = node_size % 256;
  file_path->length[1] = node_size / 256;
  utf8_to_utf16(reinterpret_cast<char16_t *>(file_path + 1), name, name_chars);
  end->type = EFI_DEVICE_PATH_TYPE_END_OF_HARDWARE_DEVICE_PATH;
  end->sub_type =
      EFI_END_OF_HARDWARE_DEVICE_PATH_SUB_TYPE_END_ENTIRE_DEVICE_PATH;
  end->length[0] = sizeof(EfiDevicePathProtocol);

  image->protocol.revision = EFI_LOADED_IMAGE_PROTOCOL_REVISION;
  image->protocol.system_table = system_table;
  image->protocol.file_path = file_path;
  image->protocol.image_base = image_base;
  image->protocol.image_size = image_size;
  image->protocol.image_code_type = EFI_MEMORY_TYPE_LOADER_CODE;
  image->protocol.image_data_type = EFI_MEMORY_TYPE_LOADER_DATA;
  AutoLock lock{&loaded_images_mutex};
  list_add_tail(&loaded_images, &image->node);
  return image;
}

void destroy_loaded_image(LoadedImage *image) {
  {
    AutoLock lock{&loaded_images_mutex};
    list_delete(&image->node);
  }
  free_pool(image);
}

UEFI_DEFAULT_PROTOCOL(EFI_LOADED_IMAGE_PROTOCOL_GUID, .open = open_loaded_image);
// No device paths are handed out, but an application may close one.
UEFI_DEFAULT_PROTOCOL(EFI_DEVICE_PATH_PROTOCOL_GUID,
                      .close = uefi_close_nothing);

void setup_boot_service_table(EfiBootService *service) {
  service->handle_protocol = handle_protocol;
  service->allocate_pool = allocate_pool;
  service->free_pool = free_pool;
  service->get_memory_map = get_physical_memory_map;
  service->register_protocol_notify = register_protocol_notify;
  service->locate_handle = locate_handle;
  service->locate_protocol = locate_protocol;
  service->allocate_pages = allocate_pages;
  service->free_pages = free_pages;
  service->uninstall_multiple_protocol_interfaces =
      uninstall_multiple_protocol_interfaces;
  service->calculate_crc32 = calculate_crc32;
  service->uninstall_protocol_interface = uninstall_protocol_interface;
  service->load_image = load_image;
  service->locate_device_path = locate_device_path;
  service->install_configuration_table = install_configuration_table;
  service->exit_boot_services = stop_timers_and_exit_boot_services;
  service->copy_mem = copy_mem;
  service->set_mem = set_mem;
  service->open_protocol = open_protocol;
  service->locate_handle_buffer = locate_handle_buffer;
  service->close_protocol = close_protocol;
  service->wait_for_event =
      switch_stack_wrapper<size_t, EfiEvent *, size_t *, wait_for_event>();
  service->signal_event = switch_stack_wrapper<EfiEvent, signal_event>();
  service->check_event = switch_stack_wrapper<EfiEvent, check_event>();
  service->create_event = create_event;
  service->close_event = close_event;
  service->set_timer = set_timer;
  service->stall = stall;
  service->raise_tpl = raise_tpl;
  service->restore_tpl = restore_tpl;
  service->set_watchdog_timer = set_watchdog_timer;
}
