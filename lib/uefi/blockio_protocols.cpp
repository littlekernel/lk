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
#include "blockio_protocols.h"

#include <kernel/mutex.h>
#include <kernel/vm.h>
#include <lib/bio.h>
#include <lk/compiler.h>
#include <lk/err.h>
#include <lk/list.h>
#include <lk/trace.h>
#include <malloc.h>
#include <string.h>
#include <type_traits>
#include <uefi/protocols/block_io_protocol.h>
#include <uefi/types.h>

#include "io_buffer.h"
#include "io_stack.h"
#include "protocol_table_priv.h"
#include "uefi_platform.h"

#define LOCAL_TRACE 0

static_assert(std::is_standard_layout_v<TrackedBdev>);

namespace {

EfiStatus read_blocks(EfiBlockIoProtocol *self, uint32_t media_id, uint64_t lba,
                      size_t buffer_size, void *buffer) {
  bdev_t *dev = containerof(self, TrackedBdev, block_io)->dev;
  if (lba >= dev->block_count) {
    printf("OOB read %s %llu %u\n", dev->name, lba, dev->block_count);
    return EFI_STATUS_END_OF_MEDIA;
  }

  if (buffer_size == 0) {
    return EFI_STATUS_SUCCESS;
  }
  if (buffer_size % dev->block_size != 0) {
    return EFI_STATUS_BAD_BUFFER_SIZE;
  }
  const size_t blocks = buffer_size / dev->block_size;
  if (blocks > dev->block_count - lba) {
    printf("OOB read %s %llu+%zu %u\n", dev->name, lba, blocks,
           dev->block_count);
    return EFI_STATUS_END_OF_MEDIA;
  }
  void *kernel_buffer;
  if (uefi_buffer_to_kernel(buffer, buffer_size, &kernel_buffer) != NO_ERROR) {
    return EFI_STATUS_INVALID_PARAMETER;
  }

  const ssize_t bytes_read = call_on_io_stack(
      bio_read_block, dev, kernel_buffer, lba, static_cast<uint>(blocks));
  if (bytes_read < 0 || static_cast<size_t>(bytes_read) != buffer_size) {
    printf("Failed to read %zu bytes from %s (%zd)\n", buffer_size, dev->name,
           bytes_read);
    return EFI_STATUS_DEVICE_ERROR;
  }
  return EFI_STATUS_SUCCESS;
}

EfiStatus write_blocks(EfiBlockIoProtocol *self, uint32_t media_id,
                       uint64_t lba, size_t buffer_size, void *buffer) {
  printf("Writing blocks from UEFI app is currently not supported to protect "
         "the device.\n");
  return EFI_STATUS_UNSUPPORTED;
}

EfiStatus flush_blocks(EfiBlockIoProtocol *self) {
  return EFI_STATUS_UNSUPPORTED;
}

EfiStatus reset(EfiBlockIoProtocol *self, bool extended_verification) {
  printf("%s is called\n", __FUNCTION__);
  return EFI_STATUS_UNSUPPORTED;
}

list_node tracked_bdevs = LIST_INITIAL_VALUE(tracked_bdevs);
Mutex tracked_bdevs_mutex;

TrackedBdev *find_tracked_bdev_locked(const char *name) {
  TrackedBdev *entry;
  list_for_every_entry(&tracked_bdevs, entry, TrackedBdev, node) {
    if (strcmp(entry->dev->name, name) == 0) {
      return entry;
    }
  }
  return nullptr;
}

size_t total_opens(const TrackedBdev &entry) {
  size_t total = 0;
  for (size_t count : entry.opens) {
    total += count;
  }
  return total;
}

}  // namespace

EfiStatus open_tracked_bdev(const char *name, BlockProtocolSlot slot,
                            TrackedBdev **out_tracked) {
  *out_tracked = nullptr;
  if (name == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }
  AutoLock lock{&tracked_bdevs_mutex};
  TrackedBdev *entry = find_tracked_bdev_locked(name);
  if (entry == nullptr) {
    bdev_t *dev = bio_open(name);
    if (dev == nullptr) {
      return EFI_STATUS_NOT_FOUND;
    }
    entry = static_cast<TrackedBdev *>(malloc(sizeof(TrackedBdev)));
    if (entry == nullptr) {
      bio_close(dev);
      printf("%s: out of memory tracking %s\n", __FUNCTION__, name);
      return EFI_STATUS_OUT_OF_RESOURCES;
    }
    memset(entry, 0, sizeof(*entry));
    entry->node = LIST_INITIAL_CLEARED_VALUE;
    entry->dev = dev;
    entry->media.media_present = true;
    entry->media.block_size = dev->block_size;
    entry->media.io_align = dev->block_size;
    entry->media.last_block = dev->block_count > 0 ? dev->block_count - 1 : 0;
    list_add_tail(&tracked_bdevs, &entry->node);
  }
  entry->opens[static_cast<size_t>(slot)]++;
  *out_tracked = entry;
  return EFI_STATUS_SUCCESS;
}

EfiStatus close_tracked_bdev(const char *name, BlockProtocolSlot slot) {
  if (name == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }
  TrackedBdev *stale_entry = nullptr;
  {
    AutoLock lock{&tracked_bdevs_mutex};
    TrackedBdev *entry = find_tracked_bdev_locked(name);
    if (entry == nullptr) {
      return EFI_STATUS_NOT_FOUND;
    }
    const size_t idx = static_cast<size_t>(slot);
    if (entry->opens[idx] == 0) {
      return EFI_STATUS_NOT_FOUND;
    }
    entry->opens[idx]--;
    if (total_opens(*entry) == 0) {
      list_delete(&entry->node);
      stale_entry = entry;
    }
  }
  if (stale_entry != nullptr) {
    bio_close(stale_entry->dev);
    free(stale_entry);
  }
  return EFI_STATUS_SUCCESS;
}

void close_tracked_bdevs() {
  list_node to_close = LIST_INITIAL_VALUE(to_close);
  {
    AutoLock lock{&tracked_bdevs_mutex};
    TrackedBdev *entry;
    while ((entry = list_remove_head_type(&tracked_bdevs, TrackedBdev, node)) !=
           nullptr) {
      list_add_tail(&to_close, &entry->node);
    }
  }
  TrackedBdev *entry;
  while ((entry = list_remove_head_type(&to_close, TrackedBdev, node)) !=
         nullptr) {
    bio_close(entry->dev);
    free(entry);
  }
}

__WEAK EfiStatus open_block_device(EfiHandle handle, const void **intf) {
  LTRACEF("(%p)\n", handle);
  if (get_io_stack() == nullptr) {
    return EFI_STATUS_OUT_OF_RESOURCES;
  }
  TrackedBdev *tracked = nullptr;
  const EfiStatus status = open_tracked_bdev(
      static_cast<const char *>(handle), BlockProtocolSlot::kBlockIo, &tracked);
  if (status != EFI_STATUS_SUCCESS) {
    return status;
  }
  tracked->block_io = {
      .revision = EFI_BLOCK_IO_PROTOCOL_REVISION,
      .media = &tracked->media,
      .reset = reset,
      .read_blocks = read_blocks,
      .write_blocks = write_blocks,
      .flush_blocks = flush_blocks,
  };
  *intf = &tracked->block_io;
  return EFI_STATUS_SUCCESS;
}

EfiStatus list_block_devices(size_t *num_handles, EfiHandle *buf) {
  if (num_handles == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }

  size_t device_count = 0;
  bio_iter_devices([&device_count](bdev_t *dev) {
    device_count++;
    return true;
  });

  if (device_count == 0) {
    *num_handles = 0;
    return EFI_STATUS_NOT_FOUND;
  }

  if (*num_handles < device_count) {
    *num_handles = device_count;
    return EFI_STATUS_BUFFER_TOO_SMALL;
  }

  // Allow null buffers for size queries, but require storage before writing.
  if (buf == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }

  size_t i = 0;
  bio_iter_devices([&i, buf, device_count](bdev_t *dev) {
    buf[i] = dev->name;
    i++;
    return i < device_count;
  });
  *num_handles = i;
  return EFI_STATUS_SUCCESS;
}

EfiStatus close_block_device(EfiHandle handle) {
  return close_tracked_bdev(static_cast<const char *>(handle),
                            BlockProtocolSlot::kBlockIo);
}

UEFI_DEFAULT_PROTOCOL(EFI_BLOCK_IO_PROTOCOL_GUID, .open = open_block_device,
                      .close = close_block_device,
                      .list_handles = list_block_devices);
