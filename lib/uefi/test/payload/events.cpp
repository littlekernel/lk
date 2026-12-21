// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <uefi/protocols/timestamp.h>

#include "payload.h"

namespace {

struct Notified {
  EfiEvent event;
  size_t calls;
};

void notify(EfiEvent event, void *context) {
  auto *notified = static_cast<Notified *>(context);
  notified->event = event;
  notified->calls++;
}

}  // namespace

void test_events() {
  // GBL guards BlockIo media reads with RaiseTpl/RestoreTpl.
  {
    const EfiTpl old = bs()->raise_tpl(EFI_TPL_NOTIFY);
    DEFER { bs()->restore_tpl(old); };
    ASSERT_EQ(EFI_TPL_APPLICATION, old);
  }

  // Events without a notification: signalled by one call, found by another.
  {
    EfiEvent events[2] = {};
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->create_event(0, 0, nullptr, nullptr, &events[0]));
    DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(events[0])); };
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->create_event(0, 0, nullptr, nullptr, &events[1]));
    DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(events[1])); };
    ASSERT_TRUE(events[0] != nullptr && events[1] != nullptr);
    ASSERT_TRUE(events[0] != events[1]);
    ASSERT_EQ(EFI_STATUS_NOT_READY, bs()->check_event(events[0]));
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->signal_event(events[1]));
    ASSERT_EQ(EFI_STATUS_NOT_READY, bs()->check_event(events[0]));

    // WaitForEvent() says which of its events is signalled, and takes the
    // signal with it as CheckEvent() does. lib/uefi leaves the event signalled
    // after either.
    size_t index = SIZE_MAX;
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->wait_for_event(2, events, &index));
    ASSERT_EQ(1, index);
    KNOWN_GAP_EQ(EFI_STATUS_NOT_READY, bs()->check_event(events[1]));
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->signal_event(events[0]));
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->check_event(events[0]));
    KNOWN_GAP_EQ(EFI_STATUS_NOT_READY, bs()->check_event(events[0]));
    // Only a timer event has a time to set.
    KNOWN_GAP_EQ(EFI_STATUS_INVALID_PARAMETER,
                 bs()->set_timer(events[0], EFI_TIMER_DELAY_TIMER_CANCEL, 0));
  }

  // GBL's async BlockIo2/EraseBlock wrappers use NOTIFY_SIGNAL events at
  // TPL_CALLBACK and poll CheckEvent(nullptr) to pump deferred callbacks.
  {
    Notified notified = {};
    EfiEvent event = nullptr;
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->create_event(EFI_EVENT_TYPE_NOTIFY_SIGNAL, EFI_TPL_CALLBACK,
                                 notify, &notified, &event));
    DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(event)); };
    ASSERT_EQ(0, notified.calls);
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER, bs()->check_event(nullptr));
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->signal_event(event));
    ASSERT_EQ(1, notified.calls);
    ASSERT_EQ(event, notified.event);
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->signal_event(event));
    KNOWN_GAP_EQ(2, notified.calls);
  }

  // GBL's Timeout uses timer events and SetTimer().
  EfiEvent timer = nullptr;
  KNOWN_GAP_EQ(EFI_STATUS_SUCCESS,
               bs()->create_event(EFI_EVENT_TYPE_TIMER, 0, nullptr, nullptr,
                                  &timer));
  if (timer != nullptr) {
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(timer));
  }
}

void test_timing() {
  auto *timestamp =
      try_open_protocol<EfiTimestampProtocol>(EFI_TIMESTAMP_PROTOCOL_GUID);
  ASSERT_TRUE(timestamp != nullptr);
  EfiTimestampProperties properties = {};
  ASSERT_EQ(EFI_STATUS_SUCCESS, timestamp->get_properties(&properties));
  ASSERT_TRUE(properties.frequency > 0);
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER, timestamp->get_properties(nullptr));

  // Stall() returns no sooner than asked, give or take the clock's
  // resolution. How much later is up to the machine.
  constexpr uint64_t kMicroseconds = 10000;
  const uint64_t before = timestamp->get_timestamp();
  ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->stall(kMicroseconds));
  const uint64_t ticks = timestamp->get_timestamp() - before;
  ASSERT_TRUE(ticks * 1000000 >=
              properties.frequency * (kMicroseconds - kMicroseconds / 100));
}
