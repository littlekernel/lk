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

#include "blockio2_protocols.h"

#include <kernel/thread.h>
#include <kernel/vm.h>
#include <lib/bio.h>
#include <lk/compiler.h>
#include <lk/err.h>
#include <lk/trace.h>
#include <stddef.h>
#include <stdio.h>
#include <uefi/protocols/block_io2_protocol.h>
#include <uefi/types.h>

#include "blockio_protocols.h"
#include "events.h"
#include "io_stack.h"
#include "io_buffer.h"
#include "memory_protocols.h"
#include "protocol_table_priv.h"
#include "thread_utils.h"
#include "uefi_platform.h"

#define LOCAL_TRACE 0

namespace {

EfiStatus reset(EfiBlockIo2Protocol* self, bool extended_verification) {
  return EFI_STATUS_UNSUPPORTED;
}

void async_read_callback(void* cookie, struct bdev* dev, ssize_t bytes_read) {
  // |cookie| might be identity mapped memory, which is in UEFI address space.
  // We need to switch to the UEFI address space to access it.
  auto aspace = set_boot_aspace();
  auto old_aspace = vmm_set_active_aspace(aspace);
  auto token = reinterpret_cast<EfiBlockIo2Token*>(cookie);
  if (bytes_read < 0) {
    token->transaction_status = EFI_STATUS_DEVICE_ERROR;
  } else {
    token->transaction_status = EFI_STATUS_SUCCESS;
  }
  signal_event(token->event);
  vmm_set_active_aspace(old_aspace);
}

// Read from dev, after I/O completes, signal token->event and set
// token->transaction_status
EfiStatus read_blocks_async(bdev_t* dev, uint64_t lba, EfiBlockIo2Token* token,
                            size_t buffer_size, void* buffer) {
  if (lba >= dev->block_count) {
    printf("OOB async read %s %llu %u\n", dev->name, lba, dev->block_count);
    return EFI_STATUS_END_OF_MEDIA;
  }
  // BIO does not invoke its callback for an empty read.
  if (buffer_size == 0) {
    if (token != nullptr) {
      if (token->event == nullptr) {
        token->transaction_status = EFI_STATUS_SUCCESS;
      } else {
        async_read_callback(token, dev, 0);
      }
    }
    return EFI_STATUS_SUCCESS;
  }
  if (buffer_size % dev->block_size != 0) {
    return EFI_STATUS_BAD_BUFFER_SIZE;
  }
  const size_t blocks = buffer_size / dev->block_size;
  if (blocks > dev->block_count - lba) {
    printf("OOB async read %s %llu+%zu %u\n", dev->name, lba, blocks,
           dev->block_count);
    return EFI_STATUS_END_OF_MEDIA;
  }
  void *kernel_buffer;
  if (uefi_buffer_to_kernel(buffer, buffer_size, &kernel_buffer) != NO_ERROR) {
    return EFI_STATUS_INVALID_PARAMETER;
  }
  buffer = kernel_buffer;
  // Per UEFI spec, a null token or a token with a null event requests a
  // blocking read.
  if (token == nullptr || token->event == nullptr) {
    const ssize_t bytes_read =
        bio_read_block(dev, buffer, lba, static_cast<uint>(blocks));
    const EfiStatus status =
        (bytes_read < 0 || static_cast<size_t>(bytes_read) != buffer_size)
            ? EFI_STATUS_DEVICE_ERROR
            : EFI_STATUS_SUCCESS;
    if (token != nullptr) {
      token->transaction_status = status;
    }
    return status;
  }
  if (dev->read_async != nullptr) {
    bio_read_async(dev, buffer, lba * dev->block_size, buffer_size,
                   async_read_callback, token);
    return EFI_STATUS_SUCCESS;
  }
  // First draft of this API will just use a background thread.
  // More efficient version can be implemented once LK's bio layer
  // supports async IO
  auto thread = thread_create_functor(
      "async_bio",
      [dev, lba, buffer_size, buffer, token]() {
        auto aspace = set_boot_aspace();
        vmm_set_active_aspace(aspace);
        auto bytes_read =
            bio_read_block(dev, buffer, lba, buffer_size / dev->block_size);
        async_read_callback(token, dev, bytes_read);
        return 0;
      },
      get_current_thread()->priority, kIoStackSize);
  if (thread == nullptr) {
    printf("Failed to create thread for IO read\n");
    return EFI_STATUS_DEVICE_ERROR;
  }

  auto err = thread_detach_and_resume(thread);
  if (err != NO_ERROR) {
    printf("Failed to resume thread for IO read %d\n", err);
    return EFI_STATUS_DEVICE_ERROR;
  }
  return EFI_STATUS_SUCCESS;
}

EfiStatus read_blocks_trampoline(EfiBlockIo2Protocol* self, uint32_t media_id,
                                 uint64_t lba, EfiBlockIo2Token* token,
                                 size_t buffer_size, void* buffer) {
  bdev_t* dev = containerof(self, TrackedBdev, block_io2)->dev;
  return call_on_io_stack(read_blocks_async, dev, lba, token, buffer_size,
                          buffer);
}

EfiStatus write_blocks_ex(EfiBlockIo2Protocol* self, uint32_t media_id,
                          uint64_t lba, EfiBlockIo2Token* token,
                          size_t buffer_size, const void* buffer) {
  printf(
      "Writing blocks from UEFI app is currently not supported to protect the "
      "device.\n");
  return EFI_STATUS_UNSUPPORTED;
}

EfiStatus flush_blocks_ex(EfiBlockIo2Protocol* self, EfiBlockIo2Token* token) {
  if (token != nullptr) {
    token->transaction_status = EFI_STATUS_SUCCESS;
    if (token->event != nullptr) {
      signal_event(token->event);
    }
  }
  return EFI_STATUS_SUCCESS;
}

}  // namespace

__WEAK EfiStatus open_async_block_device(EfiHandle handle, const void** intf) {
  LTRACEF("(%p)\n", handle);
  if (get_io_stack() == nullptr) {
    return EFI_STATUS_OUT_OF_RESOURCES;
  }
  TrackedBdev* tracked = nullptr;
  const EfiStatus status = open_tracked_bdev(
      static_cast<const char*>(handle), BlockProtocolSlot::kBlockIo2, &tracked);
  if (status != EFI_STATUS_SUCCESS) {
    return status;
  }
  tracked->block_io2 = {
      .media = &tracked->media,
      .reset = reset,
      .read_blocks_ex = read_blocks_trampoline,
      .write_blocks_ex = write_blocks_ex,
      .flush_blocks_ex = flush_blocks_ex,
  };
  *intf = &tracked->block_io2;
  return EFI_STATUS_SUCCESS;
}

EfiStatus close_async_block_device(EfiHandle handle) {
  return close_tracked_bdev(static_cast<const char*>(handle),
                            BlockProtocolSlot::kBlockIo2);
}

UEFI_DEFAULT_PROTOCOL(EFI_BLOCK_IO2_PROTOCOL_GUID,
                      .open = open_async_block_device,
                      .close = close_async_block_device,
                      .list_handles = list_block_devices);
