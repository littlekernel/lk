#pragma once

#include <lib/bio.h>
#include <lk/list.h>
#include <stddef.h>
#include <uefi/protocols/block_io2_protocol.h>
#include <uefi/protocols/block_io_protocol.h>
#include <uefi/protocols/erase_block_protocol.h>
#include <uefi/types.h>

enum class BlockProtocolSlot : size_t {
  kBlockIo = 0,
  kBlockIo2 = 1,
  kEraseBlock = 2,
  kCount = 3,
};

struct TrackedBdev {
  list_node node;
  bdev_t *dev;
  size_t opens[static_cast<size_t>(BlockProtocolSlot::kCount)];
  EfiBlockIoMedia media;
  EfiBlockIoProtocol block_io;
  EfiBlockIo2Protocol block_io2;
  EfiEraseBlockProtocol erase_block;
};

EfiStatus open_block_device(EfiHandle handle, const void **intf);
EfiStatus close_block_device(EfiHandle handle);

EfiStatus list_block_devices(size_t *num_handles, EfiHandle *buf);

// Opens (or reuses) a tracked bdev entry for `slot` and returns it to the
// caller to populate its embedded protocol struct. The entry is zeroed and its
// `media` fields are initialized on first open; the underlying bio reference is
// released once all slots close via close_tracked_bdev() or at teardown via
// close_tracked_bdevs().
EfiStatus open_tracked_bdev(const char *name, BlockProtocolSlot slot,
                            TrackedBdev **out_tracked);

// Drops one outstanding open of `slot` on the named device, releasing the
// tracked entry and its bio reference once all slots are closed. Returns
// EFI_STATUS_NOT_FOUND if the device or slot is not currently open.
EfiStatus close_tracked_bdev(const char *name, BlockProtocolSlot slot);

void close_tracked_bdevs();
