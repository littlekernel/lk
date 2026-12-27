// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <kernel/event.h>
#include <kernel/thread.h>
#include <kernel/vm.h>
#include <lib/bio.h>
#include <lib/unittest.h>
#include <lk/err.h>
#include <stdint.h>
#include <string.h>
#include <uefi/boot_service.h>
#include <uefi/protocols/block_io2_protocol.h>

#include "../blockio_protocols.h"
#include "../blockio2_protocols.h"
#include "../boot_service_provider.h"
#include "../defer.h"
#include "../events.h"
#include "../io_buffer.h"
#include "../memory_protocols.h"
#include "../uefi_platform.h"

namespace {

bool buffer_aliases() {
  BEGIN_TEST;
  DEFER { reset_heap(); };
  auto *memory = static_cast<char *>(alloc_page(3 * PAGE_SIZE));
  ASSERT_NONNULL(memory, "identity allocation");
  DEFER { free_pages(memory, 3); };
  void *alias = nullptr;
  ASSERT_EQ(NO_ERROR, uefi_buffer_to_kernel(memory + 37, PAGE_SIZE + 29, &alias), "cross-page alias");
  ASSERT_NONNULL(alias, "kernel alias");
  ASSERT_EQ(reinterpret_cast<uintptr_t>(paddr_to_kvaddr(reinterpret_cast<paddr_t>(memory) + 37)),
            reinterpret_cast<uintptr_t>(alias), "preserve offset");
  auto *old = vmm_set_active_aspace(nullptr);
  memset(alias, 0x5a, PAGE_SIZE + 29);
  vmm_set_active_aspace(old);
  ASSERT_EQ(0x5a, static_cast<unsigned char>(memory[37]), "start visible in UEFI");
  ASSERT_EQ(0x5a, static_cast<unsigned char>(memory[PAGE_SIZE + 65]), "end visible in UEFI");
  void *same = nullptr;
  ASSERT_EQ(NO_ERROR, uefi_buffer_to_kernel(alias, PAGE_SIZE + 29, &same), "kernel input");
  ASSERT_EQ(alias, same, "kernel VA unchanged");
  ASSERT_EQ(ERR_INVALID_ARGS, uefi_buffer_to_kernel(nullptr, 512, &alias), "null");
  ASSERT_EQ(ERR_INVALID_ARGS, uefi_buffer_to_kernel(memory, 0, &alias), "empty helper input");
  ASSERT_EQ(ERR_INVALID_ARGS, uefi_buffer_to_kernel(reinterpret_cast<void *>(UINTPTR_MAX - 8), 32, &alias), "overflow");

  // The physical/identity contract does not depend on the calling thread
  // having the UEFI address space installed at conversion time.
  old = vmm_set_active_aspace(nullptr);
  const auto status = uefi_buffer_to_kernel(memory + 37, PAGE_SIZE + 29, &alias);
  vmm_set_active_aspace(old);
  ASSERT_EQ(NO_ERROR, status, "translate without UEFI address space");
  ASSERT_EQ(reinterpret_cast<uintptr_t>(paddr_to_kvaddr(reinterpret_cast<paddr_t>(memory) + 37)),
            reinterpret_cast<uintptr_t>(alias), "same physical alias");
  ASSERT_EQ(ERR_NOT_SUPPORTED,
            uefi_buffer_to_kernel(reinterpret_cast<void *>(USER_ASPACE_SIZE - PAGE_SIZE),
                                  PAGE_SIZE, &alias),
            "physical address has no kernel alias");
  END_TEST;
}

size_t read_calls;

// Force the BIO consumer into a kernel-only address space. The pre-fix
// protocol passes a low identity VA here, and fails before any dereference.
ssize_t kernel_read(bdev_t *, void *buffer, bnum_t, uint count) {
  ++read_calls;
  auto *old = vmm_set_active_aspace(nullptr);
  DEFER { vmm_set_active_aspace(old); };
  if (!is_kernel_address(reinterpret_cast<vaddr_t>(buffer))) {
    return ERR_INVALID_ARGS;
  }
  memset(buffer, 0xa7, count * 512);
  return count * 512;
}

status_t kernel_read_async(bdev_t *dev, void *buffer, off_t, size_t size,
                          bio_async_callback_t callback, void *cookie) {
  auto *old = vmm_set_active_aspace(nullptr);
  DEFER { vmm_set_active_aspace(old); };
  const auto bytes = kernel_read(dev, buffer, 0, size / 512);
  callback(cookie, dev, bytes);
  return NO_ERROR;
}

bool protocol_buffers() {
  BEGIN_TEST;
  DEFER { reset_heap(); };
  setup_heap();
  auto *memory = static_cast<char *>(alloc_page(3 * PAGE_SIZE));
  ASSERT_NONNULL(memory, "identity buffer");
  DEFER { free_pages(memory, 3); };
  // Stack-owned device; release tracked references before unregistering it.
  bdev_t device{};
  auto *dev = &device;
  bio_initialize_bdev(dev, "uefi-buffer-test", 512, 128, 0, nullptr, BIO_FLAGS_NONE);
  ASSERT_NONNULL(dev->name, "test device name");
  bio_register_device(dev);
  DEFER { bio_unregister_device(dev); };
  DEFER { close_tracked_bdevs(); };
  dev->read_block = kernel_read;
  dev->read_async = kernel_read_async;
  const void *intf;
  ASSERT_EQ(EFI_STATUS_SUCCESS, open_block_device(dev->name, &intf), "sync interface");
  auto *sync = const_cast<EfiBlockIoProtocol *>(static_cast<const EfiBlockIoProtocol *>(intf));
  const auto sync_reads_before = read_calls;
  ASSERT_EQ(EFI_STATUS_SUCCESS, sync->read_blocks(sync, 0, 0, 0, nullptr),
            "empty sync read accepts null buffer");
  ASSERT_EQ(sync_reads_before, read_calls, "empty sync read must not submit BIO");
  char *buffer = memory + 512;
  const size_t length = PAGE_SIZE;
  memset(memory, 0x3c, 3 * PAGE_SIZE);
  ASSERT_EQ(EFI_STATUS_SUCCESS, sync->read_blocks(sync, 0, 0, length, buffer), "kernel-only sync BIO");
  ASSERT_EQ(0xa7, static_cast<unsigned char>(buffer[length - 1]), "cross-page read result");
  ASSERT_EQ(0x3c, static_cast<unsigned char>(buffer[-1]), "leading canary");
  ASSERT_EQ(0x3c, static_cast<unsigned char>(buffer[length]), "trailing canary");

  ASSERT_EQ(EFI_STATUS_SUCCESS, open_async_block_device(dev->name, &intf), "async interface");
  auto *async = const_cast<EfiBlockIo2Protocol *>(static_cast<const EfiBlockIo2Protocol *>(intf));
  auto *token = static_cast<EfiBlockIo2Token *>(uefi_malloc(sizeof(EfiBlockIo2Token)));
  ASSERT_NONNULL(token, "UEFI token");
  ASSERT_EQ(EFI_STATUS_SUCCESS, create_event(0, 0, nullptr, nullptr, &token->event), "completion event");
  DEFER { close_event(token->event); };
  token->transaction_status = EFI_STATUS_NOT_READY;
  memset(buffer, 0, length);
  ASSERT_EQ(EFI_STATUS_SUCCESS, async->read_blocks_ex(async, 0, 0, token, length, buffer), "kernel-only async BIO");
  ASSERT_EQ(EFI_STATUS_SUCCESS, token->transaction_status, "completion can access UEFI token");
  ASSERT_EQ(EFI_STATUS_SUCCESS, check_event(token->event), "event signaled");
  ASSERT_EQ(0xa7, static_cast<unsigned char>(buffer[length - 1]), "async read visible in UEFI");
  ASSERT_EQ(0x3c, static_cast<unsigned char>(buffer[-1]), "async leading canary");
  ASSERT_EQ(0x3c, static_cast<unsigned char>(buffer[length]), "async trailing canary");

  // Exercise the background-thread fallback with a converted, nonempty
  // buffer. Waiting for its event also keeps the fixture's storage alive until
  // the thread and callback have finished.
  dev->read_async = nullptr;
  auto *fallback = static_cast<EfiBlockIo2Token *>(uefi_malloc(sizeof(EfiBlockIo2Token)));
  ASSERT_NONNULL(fallback, "fallback token");
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            create_event(0, 0, nullptr, nullptr, &fallback->event),
            "fallback completion event");
  DEFER { close_event(fallback->event); };
  fallback->transaction_status = EFI_STATUS_NOT_READY;
  memset(buffer, 0, length);
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            async->read_blocks_ex(async, 0, 0, fallback, length, buffer),
            "kernel-only fallback BIO");
  size_t event_index = SIZE_MAX;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            wait_for_event(1, &fallback->event, &event_index),
            "wait for fallback completion");
  ASSERT_EQ(0u, event_index, "fallback event index");
  ASSERT_EQ(EFI_STATUS_SUCCESS, fallback->transaction_status,
            "fallback completion can access UEFI token");
  ASSERT_EQ(0xa7, static_cast<unsigned char>(buffer[length - 1]),
            "fallback read visible in UEFI");
  ASSERT_EQ(0x3c, static_cast<unsigned char>(buffer[-1]),
            "fallback leading canary");
  ASSERT_EQ(0x3c, static_cast<unsigned char>(buffer[length]),
            "fallback trailing canary");

  // Both native-async and thread-fallback devices must complete empty reads
  // immediately without submitting BIO, even when the buffer is null.
  const auto reads_before = read_calls;
  for (unsigned backend = 0; backend < 2; ++backend) {
    dev->read_async = backend == 0 ? kernel_read_async : nullptr;
    for (unsigned null_buffer = 0; null_buffer < 2; ++null_buffer) {
      auto *empty = static_cast<EfiBlockIo2Token *>(uefi_malloc(sizeof(EfiBlockIo2Token)));
      ASSERT_NONNULL(empty, "empty-read token");
      ASSERT_EQ(EFI_STATUS_SUCCESS, create_event(0, 0, nullptr, nullptr, &empty->event), "empty-read event");
      const auto event = empty->event;
      DEFER { close_event(event); };
      empty->transaction_status = EFI_STATUS_NOT_READY;
      ASSERT_EQ(EFI_STATUS_NOT_READY, check_event(empty->event), "event initially unsignaled");
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                async->read_blocks_ex(async, 0, 0, empty, 0, null_buffer ? nullptr : buffer),
                "empty read succeeds");
      ASSERT_EQ(EFI_STATUS_SUCCESS, empty->transaction_status, "empty read completes immediately");
      ASSERT_EQ(EFI_STATUS_SUCCESS, check_event(empty->event), "empty read signals event");
      ASSERT_EQ(reads_before, read_calls, "empty read must not submit BIO");
      empty->event = nullptr;
      empty->transaction_status = EFI_STATUS_NOT_READY;
      ASSERT_EQ(EFI_STATUS_SUCCESS,
                async->read_blocks_ex(async, 0, 0, empty, 0, null_buffer ? nullptr : buffer),
                "empty blocking read succeeds without an event");
      ASSERT_EQ(EFI_STATUS_SUCCESS, empty->transaction_status, "blocking token completed");
      ASSERT_EQ(reads_before, read_calls, "empty blocking read must not submit BIO");
    }
  }

  // Blocking reads (null token or null event) complete synchronously, and
  // unaligned / tail-OOB requests fail upfront before touching BIO.
  dev->read_async = nullptr;
  memset(buffer, 0, length);
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            async->read_blocks_ex(async, 0, 0, nullptr, length, buffer),
            "blocking read with null token");
  ASSERT_EQ(0xa7, static_cast<unsigned char>(buffer[length - 1]),
            "blocking read wrote buffer");

  auto *blocking =
      static_cast<EfiBlockIo2Token *>(uefi_malloc(sizeof(EfiBlockIo2Token)));
  ASSERT_NONNULL(blocking, "blocking token");
  blocking->event = nullptr;
  blocking->transaction_status = EFI_STATUS_NOT_READY;
  memset(buffer, 0, length);
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            async->read_blocks_ex(async, 0, 0, blocking, length, buffer),
            "blocking read with null event");
  ASSERT_EQ(EFI_STATUS_SUCCESS, blocking->transaction_status,
            "blocking read updates token status");
  ASSERT_EQ(0xa7, static_cast<unsigned char>(buffer[length - 1]),
            "blocking read with token wrote buffer");

  const auto calls_before_invalid = read_calls;
  ASSERT_EQ(EFI_STATUS_BAD_BUFFER_SIZE,
            async->read_blocks_ex(async, 0, 0, blocking, 513, buffer),
            "unaligned BlockIo2 read rejected");
  ASSERT_EQ(EFI_STATUS_END_OF_MEDIA,
            async->read_blocks_ex(async, 0, 127, blocking, 1024, buffer),
            "tail-OOB BlockIo2 read rejected");
  ASSERT_EQ(EFI_STATUS_BAD_BUFFER_SIZE,
            sync->read_blocks(sync, 0, 0, 513, buffer),
            "unaligned BlockIo read rejected");
  ASSERT_EQ(EFI_STATUS_END_OF_MEDIA,
            sync->read_blocks(sync, 0, 127, 1024, buffer),
            "tail-OOB BlockIo read rejected");
  ASSERT_EQ(calls_before_invalid, read_calls,
            "invalid block reads must not submit BIO");
  END_TEST;
}

struct BlockingReadFixture {
  event_t started;
  event_t release;
};

BlockingReadFixture *g_blocking_read = nullptr;

ssize_t gated_kernel_read(bdev_t *, void *buffer, bnum_t, uint count) {
  event_signal(&g_blocking_read->started, false);
  event_wait(&g_blocking_read->release);
  memset(buffer, 0x5d, count * 512);
  return count * 512;
}

int release_gated_read_thread(void *arg) {
  auto *fixture = static_cast<BlockingReadFixture *>(arg);
  thread_sleep(10);
  event_signal(&fixture->release, false);
  return 0;
}

status_t g_failing_async_err = ERR_NO_RESOURCES;

status_t failing_read_async(bdev_t *, void *, off_t, size_t,
                            bio_async_callback_t, void *) {
  return g_failing_async_err;
}

status_t sync_completing_read_async(bdev_t *dev, void *buffer, off_t,
                                    size_t len, bio_async_callback_t cb,
                                    void *cookie) {
  memset(buffer, 0x7a, len);
  cb(cookie, dev, static_cast<ssize_t>(len));
  return NO_ERROR;
}

struct SyncNotifyFlushCtx {
  EfiBlockIo2Protocol *proto = nullptr;
  bool ran = false;
  EfiStatus flush_status = EFI_STATUS_NOT_READY;
};

void sync_notify_flush_cb(EfiEvent, void *ctx) {
  auto *state = static_cast<SyncNotifyFlushCtx *>(ctx);
  state->ran = true;
  state->flush_status = state->proto->flush_blocks_ex(state->proto, nullptr);
}

struct StaggeredReadFixture {
  event_t started[2];
  event_t release[2];
};

StaggeredReadFixture *g_staggered_read = nullptr;

ssize_t staggered_kernel_read(bdev_t *, void *buffer, bnum_t lba, uint count) {
  const size_t idx = (lba == 0) ? 0 : 1;
  event_signal(&g_staggered_read->started[idx], false);
  event_wait(&g_staggered_read->release[idx]);
  memset(buffer, static_cast<int>(0x60 + idx), count * 512);
  return count * 512;
}

int release_staggered_reads_thread(void *arg) {
  auto *fixture = static_cast<StaggeredReadFixture *>(arg);
  thread_sleep(80);
  event_signal(&fixture->release[0], false);
  thread_sleep(160);
  event_signal(&fixture->release[1], false);
  return 0;
}

bool submit_and_verify_drain(EfiBlockIo2Protocol *async,
                             BlockingReadFixture *fixture,
                             EfiBlockIo2Token *token, char *buffer,
                             EfiStatus (*drain_fn)(EfiBlockIo2Protocol *,
                                                   EfiBlockIo2Token *),
                             EfiBlockIo2Token *flush_token) {
  BEGIN_TEST;
  event_unsignal(&fixture->started);
  event_unsignal(&fixture->release);
  token->transaction_status = EFI_STATUS_NOT_READY;
  memset(buffer, 0, 512);
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            async->read_blocks_ex(async, 0, 0, token, 512, buffer),
            "submit gated async read");
  ASSERT_EQ(NO_ERROR, event_wait(&fixture->started),
            "background thread entered read_block");

  thread_t *releaser = thread_create("uefi_release_io", release_gated_read_thread,
                                     fixture, DEFAULT_PRIORITY, DEFAULT_STACK_SIZE);
  ASSERT_NONNULL(releaser, "releaser thread");
  thread_resume(releaser);
  DEFER {
    event_signal(&fixture->release, false);
    int ret = 0;
    thread_join(releaser, &ret, INFINITE_TIME);
  };

  ASSERT_EQ(EFI_STATUS_SUCCESS, drain_fn(async, flush_token),
            "drain call succeeded");
  ASSERT_EQ(EFI_STATUS_SUCCESS, token->transaction_status,
            "drained read completed successfully");
  ASSERT_EQ(EFI_STATUS_SUCCESS, check_event(token->event),
            "drained read signaled completion event");
  ASSERT_EQ(0x5d, static_cast<unsigned char>(buffer[511]),
            "drained read populated buffer");
  END_TEST;
}

bool async_drain_and_error_recovery() {
  BEGIN_TEST;
  DEFER { reset_heap(); };
  setup_heap();
  auto *buffer = static_cast<char *>(alloc_page(PAGE_SIZE));
  ASSERT_NONNULL(buffer, "identity buffer");
  DEFER { free_pages(buffer, 1); };

  BlockingReadFixture fixture{};
  event_init(&fixture.started, false, 0);
  event_init(&fixture.release, false, 0);
  DEFER {
    event_destroy(&fixture.started);
    event_destroy(&fixture.release);
  };
  g_blocking_read = &fixture;
  DEFER { g_blocking_read = nullptr; };

  bdev_t device{};
  bio_initialize_bdev(&device, "uefi-drain-test", 512, 16, 0, nullptr,
                      BIO_FLAGS_NONE);
  ASSERT_NONNULL(device.name, "test device name");
  device.read_block = gated_kernel_read;
  bio_register_device(&device);
  DEFER { bio_unregister_device(&device); };
  DEFER { close_tracked_bdevs(); };
  DEFER {
    event_signal(&fixture.release, false);
    drain_async_block_io();
  };

  const void *intf = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS, open_async_block_device(device.name, &intf),
            "open BlockIo2");
  auto *async = const_cast<EfiBlockIo2Protocol *>(
      static_cast<const EfiBlockIo2Protocol *>(intf));

  // A native async read that fails to enqueue must not leak an in-flight
  // count or wedge drain_async_block_io(), and must map resource exhaustion
  // errors to EFI_STATUS_OUT_OF_RESOURCES.
  device.read_async = failing_read_async;
  auto *token = static_cast<EfiBlockIo2Token *>(uefi_malloc(sizeof(EfiBlockIo2Token)));
  ASSERT_NONNULL(token, "UEFI token");
  ASSERT_EQ(EFI_STATUS_SUCCESS, create_event(0, 0, nullptr, nullptr, &token->event),
            "completion event");
  DEFER { close_event(token->event); };
  g_failing_async_err = ERR_NO_RESOURCES;
  ASSERT_EQ(EFI_STATUS_OUT_OF_RESOURCES,
            async->read_blocks_ex(async, 0, 0, token, 512, buffer),
            "ERR_NO_RESOURCES maps to OUT_OF_RESOURCES");
  ASSERT_EQ(NO_ERROR, drain_async_block_io(0),
            "ERR_NO_RESOURCES leaves no in-flight count");
  g_failing_async_err = ERR_NO_MEMORY;
  ASSERT_EQ(EFI_STATUS_OUT_OF_RESOURCES,
            async->read_blocks_ex(async, 0, 0, token, 512, buffer),
            "ERR_NO_MEMORY maps to OUT_OF_RESOURCES");
  ASSERT_EQ(NO_ERROR, drain_async_block_io(0),
            "ERR_NO_MEMORY leaves no in-flight count");
  g_failing_async_err = ERR_IO;
  ASSERT_EQ(EFI_STATUS_DEVICE_ERROR,
            async->read_blocks_ex(async, 0, 0, token, 512, buffer),
            "ERR_IO maps to DEVICE_ERROR");
  ASSERT_EQ(NO_ERROR, drain_async_block_io(0),
            "ERR_IO leaves no in-flight count");

  // Synchronous completion with a NOTIFY_SIGNAL callback that calls
  // FlushBlocksEx() must not deadlock waiting on its own in-flight count.
  device.read_async = sync_completing_read_async;
  SyncNotifyFlushCtx notify_ctx = {.proto = async};
  auto *notify_token =
      static_cast<EfiBlockIo2Token *>(uefi_malloc(sizeof(EfiBlockIo2Token)));
  ASSERT_NONNULL(notify_token, "notify token");
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            create_event(EFI_EVENT_TYPE_NOTIFY_SIGNAL, 0, sync_notify_flush_cb,
                         &notify_ctx, &notify_token->event),
            "notify completion event");
  DEFER { close_event(notify_token->event); };
  notify_token->transaction_status = EFI_STATUS_NOT_READY;
  memset(buffer, 0, 512);
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            async->read_blocks_ex(async, 0, 0, notify_token, 512, buffer),
            "synchronous async completion succeeds");
  ASSERT_TRUE(notify_ctx.ran, "NOTIFY_SIGNAL callback ran");
  ASSERT_EQ(EFI_STATUS_SUCCESS, notify_ctx.flush_status,
            "FlushBlocksEx inside synchronous notify callback did not deadlock");
  ASSERT_EQ(EFI_STATUS_SUCCESS, notify_token->transaction_status,
            "synchronous completion set transaction_status");
  ASSERT_EQ(0x7a, static_cast<unsigned char>(buffer[511]),
            "synchronous completion populated buffer");
  ASSERT_EQ(NO_ERROR, drain_async_block_io(0),
            "synchronous completion left no in-flight count");

  // FlushBlocksEx() drains in-flight async reads and completes its token.
  device.read_async = nullptr;
  auto *flush_token =
      static_cast<EfiBlockIo2Token *>(uefi_malloc(sizeof(EfiBlockIo2Token)));
  ASSERT_NONNULL(flush_token, "flush token");
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            create_event(0, 0, nullptr, nullptr, &flush_token->event),
            "flush completion event");
  DEFER { close_event(flush_token->event); };
  flush_token->transaction_status = EFI_STATUS_NOT_READY;
  ASSERT_TRUE(
      submit_and_verify_drain(
          async, &fixture, token, buffer,
          [](EfiBlockIo2Protocol *proto, EfiBlockIo2Token *ft) {
            return proto->flush_blocks_ex(proto, ft);
          },
          flush_token),
      "FlushBlocksEx drains in-flight read");
  ASSERT_EQ(EFI_STATUS_SUCCESS, flush_token->transaction_status,
            "FlushBlocksEx sets transaction_status");
  ASSERT_EQ(EFI_STATUS_SUCCESS, check_event(flush_token->event),
            "FlushBlocksEx signals event");

  // ExitBootServices() drains in-flight async reads.
  ASSERT_TRUE(
      submit_and_verify_drain(
          async, &fixture, token, buffer,
          [](EfiBlockIo2Protocol *, EfiBlockIo2Token *) {
            EfiBootService bs{};
            setup_boot_service_table(&bs);
            return bs.exit_boot_services(nullptr, 0);
          },
          nullptr),
      "ExitBootServices drains in-flight read");

  // Teardown calls drain_async_block_io() directly.
  ASSERT_TRUE(
      submit_and_verify_drain(
          async, &fixture, token, buffer,
          [](EfiBlockIo2Protocol *, EfiBlockIo2Token *) -> EfiStatus {
            return drain_async_block_io() == NO_ERROR
                       ? EFI_STATUS_SUCCESS
                       : EFI_STATUS_DEVICE_ERROR;
          },
          nullptr),
      "drain_async_block_io drains in-flight read");

  // drain_async_block_io(timeout) returns ERR_TIMED_OUT when an async read
  // stays blocked past the timeout, and succeeds once it completes.
  event_unsignal(&fixture.started);
  event_unsignal(&fixture.release);
  token->transaction_status = EFI_STATUS_NOT_READY;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            async->read_blocks_ex(async, 0, 0, token, 512, buffer),
            "submit read for timeout check");
  ASSERT_EQ(NO_ERROR, event_wait(&fixture.started),
            "background thread entered read_block for timeout check");
  ASSERT_EQ(ERR_TIMED_OUT, drain_async_block_io(10),
            "drain times out while read is still in flight");
  event_signal(&fixture.release, false);
  ASSERT_EQ(NO_ERROR, drain_async_block_io(),
            "drain succeeds after read completes");
  ASSERT_EQ(EFI_STATUS_SUCCESS, token->transaction_status,
            "completed read sets success status");
  ASSERT_EQ(EFI_STATUS_SUCCESS, check_event(token->event),
            "completed read signals event");

  // A subdevice (partition) over a parent with no native read_async has
  // subdev_read_async installed, which returns ERR_NOT_SUPPORTED. BlockIo2
  // must fall through to the background thread path instead of failing.
  ASSERT_EQ(NO_ERROR,
            bio_publish_subdevice(device.name, "uefi-drain-sub", 1, 4),
            "publish subdevice over non-async parent");
  bdev_t *sub = bio_open("uefi-drain-sub");
  ASSERT_NONNULL(sub, "open published subdevice");
  DEFER {
    event_signal(&fixture.release, false);
    drain_async_block_io();
    close_tracked_bdevs();
    bio_close(sub);
    bio_unregister_device(sub);
  };
  const void *sub_intf = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS, open_async_block_device(sub->name, &sub_intf),
            "open BlockIo2 on subdevice");
  auto *sub_async = const_cast<EfiBlockIo2Protocol *>(
      static_cast<const EfiBlockIo2Protocol *>(sub_intf));
  ASSERT_TRUE(
      submit_and_verify_drain(
          sub_async, &fixture, token, buffer,
          [](EfiBlockIo2Protocol *proto, EfiBlockIo2Token *) {
            return proto->flush_blocks_ex(proto, nullptr);
          },
          nullptr),
      "subdevice over non-async parent falls back to background thread");
  END_TEST;
}

bool async_drain_progress_timeout() {
  BEGIN_TEST;
  DEFER { reset_heap(); };
  setup_heap();
  auto *buffer = static_cast<char *>(alloc_page(PAGE_SIZE));
  ASSERT_NONNULL(buffer, "identity buffer");
  DEFER { free_pages(buffer, 1); };

  StaggeredReadFixture fixture{};
  for (size_t i = 0; i < 2; i++) {
    event_init(&fixture.started[i], false, 0);
    event_init(&fixture.release[i], false, 0);
  }
  DEFER {
    for (size_t i = 0; i < 2; i++) {
      event_destroy(&fixture.started[i]);
      event_destroy(&fixture.release[i]);
    }
  };
  g_staggered_read = &fixture;
  DEFER { g_staggered_read = nullptr; };

  bdev_t device{};
  bio_initialize_bdev(&device, "uefi-progress-test", 512, 16, 0, nullptr,
                      BIO_FLAGS_NONE);
  ASSERT_NONNULL(device.name, "test device name");
  device.read_block = staggered_kernel_read;
  bio_register_device(&device);
  DEFER { bio_unregister_device(&device); };
  DEFER { close_tracked_bdevs(); };
  DEFER {
    for (size_t i = 0; i < 2; i++) {
      event_signal(&fixture.release[i], false);
    }
    drain_async_block_io();
  };

  const void *intf = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS, open_async_block_device(device.name, &intf),
            "open BlockIo2");
  auto *async = const_cast<EfiBlockIo2Protocol *>(
      static_cast<const EfiBlockIo2Protocol *>(intf));

  EfiBlockIo2Token *tokens[2] = {};
  for (size_t i = 0; i < 2; i++) {
    tokens[i] =
        static_cast<EfiBlockIo2Token *>(uefi_malloc(sizeof(EfiBlockIo2Token)));
    ASSERT_NONNULL(tokens[i], "token");
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              create_event(0, 0, nullptr, nullptr, &tokens[i]->event),
              "token event");
    tokens[i]->transaction_status = EFI_STATUS_NOT_READY;
  }
  DEFER {
    for (size_t i = 0; i < 2; i++) {
      if (tokens[i] && tokens[i]->event) {
        close_event(tokens[i]->event);
      }
    }
  };

  ASSERT_EQ(EFI_STATUS_SUCCESS,
            async->read_blocks_ex(async, 0, 0, tokens[0], 512, buffer),
            "submit staggered read 0");
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            async->read_blocks_ex(async, 0, 1, tokens[1], 512, buffer + 512),
            "submit staggered read 1");
  ASSERT_EQ(NO_ERROR, event_wait(&fixture.started[0]), "read 0 entered");
  ASSERT_EQ(NO_ERROR, event_wait(&fixture.started[1]), "read 1 entered");

  // Total time (~240 ms) exceeds the 200 ms stall timeout, but read 0 completes
  // at ~80 ms so progress resets the stall window for read 1.
  thread_t *releaser =
      thread_create("uefi_release_prog", release_staggered_reads_thread,
                    &fixture, DEFAULT_PRIORITY, DEFAULT_STACK_SIZE);
  ASSERT_NONNULL(releaser, "releaser thread");
  thread_resume(releaser);
  DEFER {
    for (size_t i = 0; i < 2; i++) {
      event_signal(&fixture.release[i], false);
    }
    int ret = 0;
    thread_join(releaser, &ret, INFINITE_TIME);
  };

  ASSERT_EQ(NO_ERROR, drain_async_block_io(200),
            "drain extends wait while completions make progress");
  ASSERT_EQ(EFI_STATUS_SUCCESS, tokens[0]->transaction_status, "read 0 status");
  ASSERT_EQ(EFI_STATUS_SUCCESS, tokens[1]->transaction_status, "read 1 status");
  ASSERT_EQ(0x60, static_cast<unsigned char>(buffer[511]), "read 0 data");
  ASSERT_EQ(0x61, static_cast<unsigned char>(buffer[1023]), "read 1 data");
  END_TEST;
}
} // namespace

BEGIN_TEST_CASE(uefi_io_buffer_tests)
RUN_TEST(buffer_aliases)
RUN_TEST(protocol_buffers)
RUN_TEST(async_drain_and_error_recovery)
RUN_TEST(async_drain_progress_timeout)
END_TEST_CASE(uefi_io_buffer_tests)
