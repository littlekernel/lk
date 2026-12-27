// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <uefi/protocols/block_io2_protocol.h>
#include <uefi/protocols/block_io_protocol.h>
#include <uefi/protocols/erase_block_protocol.h>

#include "fixture.h"
#include "payload.h"

namespace {

constexpr size_t kBlock = kFixtureDiskBlockSize;
constexpr uint64_t kLastBlock = kFixtureDiskBlocks - 1;
constexpr EfiOpenProtocolAttributes kByHandle =
    EFI_OPEN_PROTOCOL_ATTRIBUTE_BY_HANDLE_PROTOCOL;

// In the image rather than on the stack, which a few blocks would fill. A
// buffer for a transfer is aligned as the media's io_align asks, which for
// lib/uefi is to a block.
alignas(kBlock) uint8_t g_buffer[8 * kBlock];

// Whether `buffer` has what the fixture disk holds from block `lba` on.
bool holds_disk(const uint8_t *buffer, uint64_t lba, size_t blocks) {
  constexpr size_t kWordsPerBlock = kBlock / sizeof(uint64_t);
  for (size_t i = 0; i < blocks * kWordsPerBlock; i++) {
    uint64_t word;
    memcpy(&word, buffer + i * sizeof(word), sizeof(word));
    if (word != fixture_disk_word(lba * kWordsPerBlock + i)) {
      return false;
    }
  }
  return true;
}

// The handle of the fixture disk and block I/O opened on it, found the way a
// boot loader finds its disk: by reading what each one holds.
void find_fixture_disk(EfiHandle *disk_out, EfiBlockIoProtocol **io_out) {
  const EfiGuid *guid = &EFI_BLOCK_IO_PROTOCOL_GUID;
  size_t count = 0;
  EfiHandle *handles = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            bs()->locate_handle_buffer(EFI_LOCATE_HANDLE_SEARCH_TYPE_BY_PROTOCOL,
                                       guid, nullptr, &count, &handles));
  DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->free_pool(handles)); };

  for (size_t i = 0; i < count; i++) {
    const void *interface = nullptr;
    if (bs()->open_protocol(handles[i], guid, &interface, g_image, nullptr,
                            kByHandle) != EFI_STATUS_SUCCESS) {
      continue;
    }
    auto *opened =
        static_cast<EfiBlockIoProtocol *>(const_cast<void *>(interface));
    const EfiBlockIoMedia *media = opened->media;
    if (media != nullptr && media->block_size == kBlock &&
        media->last_block == kLastBlock &&
        opened->read_blocks(opened, media->media_id, 0, kBlock, g_buffer) ==
            EFI_STATUS_SUCCESS &&
        holds_disk(g_buffer, 0, 1)) {
      *disk_out = handles[i];
      *io_out = opened;
      return;
    }
    bs()->close_protocol(handles[i], guid, g_image, nullptr);
  }
}

struct Completion {
  size_t calls;
};

void completed(EfiEvent, void *context) {
  static_cast<Completion *>(context)->calls++;
}

// Starts a read of `blocks` blocks at `lba` into g_buffer that signals `event`
// when it is done.
EfiStatus start_read(EfiBlockIo2Protocol *io, uint32_t media_id, uint64_t lba,
                     size_t blocks, EfiBlockIo2Token *token) {
  memset(g_buffer, 0, sizeof(g_buffer));
  token->transaction_status = EFI_STATUS_NOT_READY;
  return io->read_blocks_ex(io, media_id, lba, token, blocks * kBlock,
                            g_buffer);
}

// What the completion of one read takes to read some more.
struct ReadMore {
  EfiBlockIoProtocol *io;
  EfiBlockIo2Protocol *io2;
  uint32_t media_id;
  // Of the read that the completion starts.
  EfiBlockIo2Token token;
  size_t calls;
  EfiStatus read_status;
  EfiStatus start_status;
};

// Reads block 50 into the third block of g_buffer, and starts a read of block
// 60 into the fifth.
void read_more(EfiEvent, void *context) {
  auto *more = static_cast<ReadMore *>(context);
  more->calls++;
  more->read_status = more->io->read_blocks(more->io, more->media_id, 50,
                                            kBlock, g_buffer + 2 * kBlock);
  more->token.transaction_status = EFI_STATUS_NOT_READY;
  more->start_status =
      more->io2->read_blocks_ex(more->io2, more->media_id, 60, &more->token,
                                kBlock, g_buffer + 4 * kBlock);
}

}  // namespace

void test_block_io() {
  EfiHandle disk = nullptr;
  EfiBlockIoProtocol *io = nullptr;
  find_fixture_disk(&disk, &io);
  ASSERT_TRUE(disk != nullptr);
  DEFER {
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->close_protocol(disk, &EFI_BLOCK_IO_PROTOCOL_GUID, g_image,
                                   nullptr));
  };

  const uint32_t media_id = io->media->media_id;
  ASSERT_TRUE(io->media->media_present);
  // GBL skips handles with logical_partition set and requires power-of-2
  // io_align (0 or 1 means unaligned).
  ASSERT_TRUE(!io->media->logical_partition);
  ASSERT_EQ(0, io->media->io_align & (io->media->io_align - 1));

  // Several blocks at once, the last block, and into the stack.
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            io->read_blocks(io, media_id, 5, 8 * kBlock, g_buffer));
  ASSERT_TRUE(holds_disk(g_buffer, 5, 8));

  ASSERT_EQ(EFI_STATUS_SUCCESS,
            io->read_blocks(io, media_id, kLastBlock, kBlock, g_buffer));
  ASSERT_TRUE(holds_disk(g_buffer, kLastBlock, 1));

  alignas(kBlock) uint8_t on_stack[kBlock];
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            io->read_blocks(io, media_id, 9, kBlock, on_stack));
  ASSERT_TRUE(holds_disk(on_stack, 9, 1));

  // A read that runs off the end of the device, or that is not whole blocks,
  // fails instead of coming back short.
  ASSERT_TRUE(io->read_blocks(io, media_id, kLastBlock + 1, kBlock, g_buffer) !=
              EFI_STATUS_SUCCESS);
  ASSERT_TRUE(io->read_blocks(io, media_id, kLastBlock, 2 * kBlock, g_buffer) !=
              EFI_STATUS_SUCCESS);
  ASSERT_TRUE(io->read_blocks(io, media_id, 0, kBlock + 1, g_buffer) !=
              EFI_STATUS_SUCCESS);
  const EfiStatus flush_status = io->flush_blocks(io);
  if (flush_status != EFI_STATUS_UNSUPPORTED &&
      flush_status != EFI_STATUS_NOT_FOUND) {
    ASSERT_EQ(EFI_STATUS_SUCCESS, flush_status);
  }

  // Block I/O 2 starts a read and signals the token's event when it is done.
  {
    const EfiGuid *guid2 = &EFI_BLOCK_IO2_PROTOCOL_GUID;
    size_t bio2_count = 0;
    EfiHandle *bio2_handles = nullptr;
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->locate_handle_buffer(
                  EFI_LOCATE_HANDLE_SEARCH_TYPE_BY_PROTOCOL, guid2, nullptr,
                  &bio2_count, &bio2_handles));
    DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->free_pool(bio2_handles)); };
    bool found_bio2 = false;
    for (size_t i = 0; i < bio2_count; i++) {
      if (bio2_handles[i] == disk) {
        found_bio2 = true;
        break;
      }
    }
    ASSERT_TRUE(found_bio2);

    const void *interface = nullptr;
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->open_protocol(disk, guid2, &interface, g_image, nullptr,
                                  kByHandle));
    DEFER {
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                bs()->close_protocol(disk, guid2, g_image, nullptr));
    };
    auto *io2 =
        static_cast<EfiBlockIo2Protocol *>(const_cast<void *>(interface));
    ASSERT_TRUE(io2->media->media_present);
    ASSERT_EQ(kBlock, io2->media->block_size);
    ASSERT_EQ(kLastBlock, io2->media->last_block);

    {
      EfiBlockIo2Token token = {};
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                bs()->create_event(0, 0, nullptr, nullptr, &token.event));
      DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(token.event)); };
      ASSERT_EQ(EFI_STATUS_SUCCESS, start_read(io2, media_id, 17, 4, &token));
      size_t index = SIZE_MAX;
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                bs()->wait_for_event(1, &token.event, &index));
      ASSERT_EQ(0, index);
      ASSERT_EQ(EFI_STATUS_SUCCESS, token.transaction_status);
      ASSERT_TRUE(holds_disk(g_buffer, 17, 4));
    }

    // GBL's BlockIo2 wait loop polls CheckEvent(nullptr) to pump deferred
    // NOTIFY_SIGNAL callbacks without busy-spinning on the event handle.
    {
      Completion completion = {};
      EfiBlockIo2Token token = {};
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                bs()->create_event(EFI_EVENT_TYPE_NOTIFY_SIGNAL,
                                   EFI_TPL_CALLBACK, completed, &completion,
                                   &token.event));
      DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(token.event)); };
      ASSERT_EQ(EFI_STATUS_SUCCESS, start_read(io2, media_id, 40, 2, &token));
      EfiStatus poll_status = EFI_STATUS_INVALID_PARAMETER;
      for (int i = 0; completion.calls == 0 && i < 10000; i++) {
        poll_status = bs()->check_event(nullptr);
        if (poll_status != EFI_STATUS_INVALID_PARAMETER) {
          break;
        }
      }
      ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER, poll_status);
      ASSERT_EQ(1, completion.calls);
      ASSERT_EQ(EFI_STATUS_SUCCESS, token.transaction_status);
      ASSERT_TRUE(holds_disk(g_buffer, 40, 2));
    }

    // A notification runs at TPL_CALLBACK, where block I/O may be called: the
    // completion of one read reads a block, and starts the read of another.
    {
      ReadMore more = {};
      more.io = io;
      more.io2 = io2;
      more.media_id = media_id;
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                bs()->create_event(0, 0, nullptr, nullptr, &more.token.event));
      DEFER {
        ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(more.token.event));
      };
      EfiBlockIo2Token token = {};
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                bs()->create_event(EFI_EVENT_TYPE_NOTIFY_SIGNAL,
                                   EFI_TPL_CALLBACK, read_more, &more,
                                   &token.event));
      DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(token.event)); };
      ASSERT_EQ(EFI_STATUS_SUCCESS, start_read(io2, media_id, 22, 1, &token));
      EfiStatus poll_status = EFI_STATUS_INVALID_PARAMETER;
      for (int i = 0; more.calls == 0 && i < 10000; i++) {
        poll_status = bs()->check_event(nullptr);
        if (poll_status != EFI_STATUS_INVALID_PARAMETER) {
          break;
        }
      }
      ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER, poll_status);
      ASSERT_EQ(1, more.calls);
      ASSERT_EQ(EFI_STATUS_SUCCESS, more.start_status);
      size_t index = SIZE_MAX;
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                bs()->wait_for_event(1, &more.token.event, &index));
      ASSERT_EQ(EFI_STATUS_SUCCESS, more.token.transaction_status);
      ASSERT_EQ(EFI_STATUS_SUCCESS, more.read_status);
      ASSERT_EQ(EFI_STATUS_SUCCESS, token.transaction_status);
      ASSERT_TRUE(holds_disk(g_buffer, 22, 1));
      ASSERT_TRUE(holds_disk(g_buffer + 2 * kBlock, 50, 1));
      ASSERT_TRUE(holds_disk(g_buffer + 4 * kBlock, 60, 1));
    }

    // Empty async read completes immediately; OOB read fails with END_OF_MEDIA.
    {
      Completion completion = {};
      EfiBlockIo2Token token = {};
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                bs()->create_event(EFI_EVENT_TYPE_NOTIFY_SIGNAL,
                                   EFI_TPL_CALLBACK, completed, &completion,
                                   &token.event));
      DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(token.event)); };
      token.transaction_status = EFI_STATUS_NOT_READY;
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                io2->read_blocks_ex(io2, media_id, 0, &token, 0, g_buffer));
      ASSERT_EQ(1, completion.calls);
      ASSERT_EQ(EFI_STATUS_SUCCESS, token.transaction_status);
      ASSERT_EQ(EFI_STATUS_END_OF_MEDIA,
                io2->read_blocks_ex(io2, media_id, kLastBlock + 1, &token,
                                    kBlock, g_buffer));
      ASSERT_EQ(EFI_STATUS_END_OF_MEDIA,
                io2->read_blocks_ex(io2, media_id, kLastBlock, &token,
                                    2 * kBlock, g_buffer));
      ASSERT_EQ(EFI_STATUS_BAD_BUFFER_SIZE,
                io2->read_blocks_ex(io2, media_id, 0, &token, kBlock + 1,
                                    g_buffer));

      // Blocking ReadBlocksEx() with null token or null event.
      memset(g_buffer, 0, kBlock);
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                io2->read_blocks_ex(io2, media_id, 7, nullptr, kBlock,
                                    g_buffer));
      ASSERT_TRUE(holds_disk(g_buffer, 7, 1));
      EfiBlockIo2Token blocking_token = {};
      blocking_token.transaction_status = EFI_STATUS_NOT_READY;
      memset(g_buffer, 0, kBlock);
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                io2->read_blocks_ex(io2, media_id, 8, &blocking_token, kBlock,
                                    g_buffer));
      ASSERT_EQ(EFI_STATUS_SUCCESS, blocking_token.transaction_status);
      ASSERT_TRUE(holds_disk(g_buffer, 8, 1));
    }

    // FlushBlocksEx() with an event must signal it on completion (GBL treats
    // UNSUPPORTED and NOT_FOUND as no-ops).
    {
      Completion completion = {};
      EfiBlockIo2Token token = {};
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                bs()->create_event(EFI_EVENT_TYPE_NOTIFY_SIGNAL,
                                   EFI_TPL_CALLBACK, completed, &completion,
                                   &token.event));
      DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(token.event)); };
      token.transaction_status = EFI_STATUS_NOT_READY;
      const EfiStatus flush_ex = io2->flush_blocks_ex(io2, &token);
      if (flush_ex != EFI_STATUS_UNSUPPORTED &&
          flush_ex != EFI_STATUS_NOT_FOUND) {
        ASSERT_EQ(EFI_STATUS_SUCCESS, flush_ex);
        EfiStatus poll_status = EFI_STATUS_INVALID_PARAMETER;
        for (int i = 0; completion.calls == 0 && i < 10000; i++) {
          poll_status = bs()->check_event(nullptr);
          if (poll_status != EFI_STATUS_INVALID_PARAMETER) {
            break;
          }
        }
        ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER, poll_status);
        ASSERT_EQ(1, completion.calls);
        ASSERT_EQ(EFI_STATUS_SUCCESS, token.transaction_status);
        ASSERT_EQ(EFI_STATUS_SUCCESS, io2->flush_blocks_ex(io2, nullptr));
      }
    }
  }

  // GBL opens EFI_ERASE_BLOCK_PROTOCOL on every block handle, tries
  // non-blocking erase first, and falls back to blocking erase (event == NULL).
  const EfiGuid *erase_guid = &EFI_ERASE_BLOCK_PROTOCOL_GUID;
  const void *interface = nullptr;
  const EfiStatus erase_open =
      bs()->open_protocol(disk, erase_guid, &interface, g_image, nullptr,
                          kByHandle);
  if (erase_open == EFI_STATUS_UNSUPPORTED) {
    return;
  }
  ASSERT_EQ(EFI_STATUS_SUCCESS, erase_open);
  DEFER {
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->close_protocol(disk, erase_guid, g_image, nullptr));
  };
  auto *erase =
      static_cast<EfiEraseBlockProtocol *>(const_cast<void *>(interface));
  ASSERT_EQ(EFI_ERASE_BLOCK_PROTOCOL_REVISION, erase->revision);
  ASSERT_TRUE(erase->erase_length_granularity >= 1);
  ASSERT_TRUE(erase->erase_blocks != nullptr);

  {
    Completion completion = {};
    EfiEraseBlockToken erase_token = {};
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->create_event(EFI_EVENT_TYPE_NOTIFY_SIGNAL, EFI_TPL_CALLBACK,
                                 completed, &completion, &erase_token.event));
    DEFER {
      ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(erase_token.event));
    };
    erase_token.transaction_status = EFI_STATUS_NOT_READY;
    if (KNOWN_GAP_EQ(EFI_STATUS_SUCCESS,
                     erase->erase_blocks(erase, media_id, kFixtureEraseLba,
                                         &erase_token,
                                         kFixtureEraseBlocks * kBlock))) {
      EfiStatus poll_status = EFI_STATUS_INVALID_PARAMETER;
      for (int i = 0; completion.calls == 0 && i < 10000; i++) {
        poll_status = bs()->check_event(nullptr);
        if (poll_status != EFI_STATUS_INVALID_PARAMETER) {
          break;
        }
      }
      ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER, poll_status);
      ASSERT_EQ(1, completion.calls);
      ASSERT_EQ(EFI_STATUS_SUCCESS, erase_token.transaction_status);
    }
  }

  EfiEraseBlockToken erase_token = {};
  erase_token.transaction_status = EFI_STATUS_NOT_READY;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            erase->erase_blocks(erase, media_id, kFixtureEraseLba, &erase_token,
                                kFixtureEraseBlocks * kBlock));
  ASSERT_EQ(EFI_STATUS_SUCCESS, erase_token.transaction_status);
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            erase->erase_blocks(erase, media_id, kFixtureEraseLba, nullptr,
                                kFixtureEraseBlocks * kBlock));
  erase_token.transaction_status = EFI_STATUS_NOT_READY;
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            erase->erase_blocks(erase, media_id, kLastBlock + 1, &erase_token,
                                kBlock));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            erase->erase_blocks(erase, media_id, kLastBlock, &erase_token,
                                2 * kBlock));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            erase->erase_blocks(erase, media_id, 0, &erase_token, kBlock + 1));
}
