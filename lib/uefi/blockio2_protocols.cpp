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

#include <assert.h>
#include <kernel/event.h>
#include <kernel/spinlock.h>
#include <kernel/thread.h>
#include <lib/bio.h>
#include <lk/compiler.h>
#include <lk/cpp.h>
#include <lk/err.h>
#include <lk/trace.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <uefi/protocols/block_io2_protocol.h>
#include <uefi/types.h>

#include "blockio_protocols.h"
#include "events.h"
#include "io_buffer.h"
#include "io_stack.h"
#include "protocol_table_priv.h"

#define LOCAL_TRACE 0

namespace {

class AsyncIoTracker {
 public:
  AsyncIoTracker() { event_init(&drained_, true, 0); }
  DISALLOW_COPY_ASSIGN_AND_MOVE(AsyncIoTracker);

  void begin() {
    AutoSpinLock guard(&lock_);
    if (in_flight_++ == 0) {
      event_unsignal(&drained_);
    }
  }

  void end(bool completed = true) {
    AutoSpinLock guard(&lock_);
    DEBUG_ASSERT(in_flight_ > 0);
    if (completed) {
      completions_++;
    }
    if (--in_flight_ == 0) {
      event_signal(&drained_, false);
    }
  }

  status_t wait_drained(lk_time_t stall_timeout_ms) {
    while (true) {
      uint64_t before;
      {
        AutoSpinLock guard(&lock_);
        if (in_flight_ == 0) {
          return NO_ERROR;
        }
        before = completions_;
      }
      const status_t err = event_wait_timeout(&drained_, stall_timeout_ms);
      if (err == NO_ERROR) {
        return NO_ERROR;
      }
      if (err != ERR_TIMED_OUT) {
        return err;
      }
      {
        AutoSpinLock guard(&lock_);
        if (in_flight_ == 0) {
          return NO_ERROR;
        }
        if (completions_ == before) {
          return ERR_TIMED_OUT;
        }
      }
    }
  }

 private:
  SpinLock lock_;
  size_t in_flight_ = 0;
  uint64_t completions_ = 0;
  event_t drained_ = {};
};

AsyncIoTracker async_io_tracker;

EfiStatus reset(EfiBlockIo2Protocol* self, bool extended_verification) {
  return EFI_STATUS_UNSUPPORTED;
}

void async_read_callback(void* cookie, struct bdev* dev, ssize_t bytes_read) {
  auto* token = reinterpret_cast<EfiBlockIo2Token*>(cookie);
  if (bytes_read < 0) {
    token->transaction_status = EFI_STATUS_DEVICE_ERROR;
  } else {
    token->transaction_status = EFI_STATUS_SUCCESS;
  }
  bool needs_dispatch = false;
  if (token->event != nullptr) {
    signal_event_no_dispatch(token->event, &needs_dispatch);
  }
  async_io_tracker.end();
  if (needs_dispatch) {
    dispatch_pending_events();
  }
}

struct AsyncReadRequest {
  bdev_t* dev;
  uint64_t lba;
  size_t buffer_size;
  void* buffer;
  EfiBlockIo2Token* token;
};

int async_read_thread(void* arg) {
  auto* req = static_cast<AsyncReadRequest*>(arg);
  bdev_t* dev = req->dev;
  const uint64_t lba = req->lba;
  const size_t buffer_size = req->buffer_size;
  void* buffer = req->buffer;
  EfiBlockIo2Token* token = req->token;
  free(req);

  const ssize_t bytes_read =
      bio_read_block(dev, buffer, lba, buffer_size / dev->block_size);
  const ssize_t result =
      (bytes_read < 0 || static_cast<size_t>(bytes_read) != buffer_size)
          ? ERR_IO
          : bytes_read;
  async_read_callback(token, dev, result);
  return 0;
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
      token->transaction_status = EFI_STATUS_SUCCESS;
      if (token->event != nullptr) {
        signal_event(token->event);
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
  void* kernel_buffer = nullptr;
  if (uefi_buffer_to_kernel(buffer, buffer_size, &kernel_buffer) != NO_ERROR) {
    return EFI_STATUS_INVALID_PARAMETER;
  }
  // Per UEFI spec, a null token or a token with a null event requests a
  // blocking read.
  if (token == nullptr || token->event == nullptr) {
    const ssize_t bytes_read =
        bio_read_block(dev, kernel_buffer, lba, static_cast<uint>(blocks));
    const EfiStatus status =
        (bytes_read < 0 || static_cast<size_t>(bytes_read) != buffer_size)
            ? EFI_STATUS_DEVICE_ERROR
            : EFI_STATUS_SUCCESS;
    if (token != nullptr) {
      token->transaction_status = status;
    }
    return status;
  }
  void* kernel_token_ptr = nullptr;
  if (uefi_buffer_to_kernel(token, sizeof(*token), &kernel_token_ptr) !=
      NO_ERROR) {
    return EFI_STATUS_INVALID_PARAMETER;
  }
  auto* kernel_token = static_cast<EfiBlockIo2Token*>(kernel_token_ptr);
  if (dev->read_async != nullptr) {
    async_io_tracker.begin();
    const status_t err =
        bio_read_async(dev, kernel_buffer, lba * dev->block_size, buffer_size,
                       async_read_callback, kernel_token);
    if (err == NO_ERROR) {
      return EFI_STATUS_SUCCESS;
    }
    async_io_tracker.end(/*completed=*/false);
    // Partition subdevices install subdev_read_async unconditionally and
    // return ERR_NOT_SUPPORTED when their parent has no native async hook;
    // fall through to the background thread path in that case.
    if (err != ERR_NOT_SUPPORTED) {
      printf("Failed to submit async IO read %d\n", err);
      if (err == ERR_NO_RESOURCES || err == ERR_NO_MEMORY) {
        return EFI_STATUS_OUT_OF_RESOURCES;
      }
      return EFI_STATUS_DEVICE_ERROR;
    }
  }
  // First draft of this API will just use a background thread.
  // More efficient version can be implemented once LK's bio layer
  // supports async IO
  auto* req = static_cast<AsyncReadRequest*>(malloc(sizeof(AsyncReadRequest)));
  if (req == nullptr) {
    printf("Failed to allocate request for IO read\n");
    return EFI_STATUS_OUT_OF_RESOURCES;
  }
  *req = {
      .dev = dev,
      .lba = lba,
      .buffer_size = buffer_size,
      .buffer = kernel_buffer,
      .token = kernel_token,
  };
  thread_t* thread =
      thread_create("async_bio", async_read_thread, req,
                    get_current_thread()->priority, kIoStackSize);
  if (thread == nullptr) {
    free(req);
    printf("Failed to create thread for IO read\n");
    return EFI_STATUS_DEVICE_ERROR;
  }

  async_io_tracker.begin();
  const status_t err = thread_detach_and_resume(thread);
  if (err != NO_ERROR) {
    async_io_tracker.end(/*completed=*/false);
    free(req);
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

EfiStatus flush_blocks_ex_impl(EfiBlockIo2Token* token) {
  const status_t err = drain_async_block_io();
  if (err != NO_ERROR) {
    printf("FlushBlocksEx timed out draining async block I/O (%d)\n", err);
    return EFI_STATUS_DEVICE_ERROR;
  }
  if (token != nullptr) {
    token->transaction_status = EFI_STATUS_SUCCESS;
    if (token->event != nullptr) {
      signal_event(token->event);
    }
  }
  return EFI_STATUS_SUCCESS;
}

EfiStatus flush_blocks_ex(EfiBlockIo2Protocol* self, EfiBlockIo2Token* token) {
  return call_on_io_stack(flush_blocks_ex_impl, token);
}

}  // namespace

status_t drain_async_block_io(lk_time_t stall_timeout_ms) {
  return async_io_tracker.wait_drained(stall_timeout_ms);
}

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
