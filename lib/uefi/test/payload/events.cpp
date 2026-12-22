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

void signal_target(EfiEvent, void *context) {
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            bs()->signal_event(static_cast<EfiEvent>(context)));
}

struct ReentryState {
  size_t calls;
  size_t depth;
  size_t max_depth;
  size_t target_calls;
};

void self_signalling_notify(EfiEvent event, void *context) {
  auto *state = static_cast<ReentryState *>(context);
  state->depth++;
  DEFER { state->depth--; };
  if (state->depth > state->max_depth) {
    state->max_depth = state->depth;
  }
  state->calls++;
  if (state->calls < state->target_calls) {
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->signal_event(event));
  }
  // CreateEvent() inside an active callback must not re-enter it.
  EfiEvent tmp = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            bs()->create_event(0, 0, nullptr, nullptr, &tmp));
  ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(tmp));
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

    // WaitForEvent() says which of its events is signalled, and clears the
    // signal as CheckEvent() does.
    size_t index = SIZE_MAX;
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->wait_for_event(2, events, &index));
    ASSERT_EQ(1, index);
    ASSERT_EQ(EFI_STATUS_NOT_READY, bs()->check_event(events[1]));
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->signal_event(events[0]));
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->check_event(events[0]));
    ASSERT_EQ(EFI_STATUS_NOT_READY, bs()->check_event(events[0]));
    // Only a timer event has a time to set.
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
              bs()->set_timer(events[0], EFI_TIMER_DELAY_TIMER_CANCEL, 0));
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
              bs()->set_timer(nullptr, EFI_TIMER_DELAY_TIMER_CANCEL, 0));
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
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER, bs()->check_event(event));
    // WaitForEvent() does not wait for an event that notifies, and says which
    // of its events that is.
    EfiEvent plain = nullptr;
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->create_event(0, 0, nullptr, nullptr, &plain));
    DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(plain)); };
    EfiEvent events[2] = {plain, event};
    size_t index = SIZE_MAX;
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
              bs()->wait_for_event(2, events, &index));
    ASSERT_EQ(1, index);
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->signal_event(event));
    ASSERT_EQ(1, notified.calls);
    ASSERT_EQ(event, notified.event);
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->signal_event(event));
    ASSERT_EQ(2, notified.calls);
  }

  // GBL's Timeout uses timer events, SetTimer(TimerRelative) (including
  // re-arming via reset()), and CheckEvent() polling.
  constexpr uint64_t kEfiTicksPerMs = 10000;
  {
    EfiEvent timer = nullptr;
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->create_event(EFI_EVENT_TYPE_TIMER, 0, nullptr, nullptr,
                                 &timer));
    DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(timer)); };

    ASSERT_EQ(EFI_STATUS_NOT_READY, bs()->check_event(timer));
    // Arm a far-future timer and cancel it before it can fire.
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->set_timer(timer, EFI_TIMER_DELAY_TIMER_RELATIVE,
                              60000 * kEfiTicksPerMs));
    ASSERT_EQ(EFI_STATUS_NOT_READY, bs()->check_event(timer));
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->set_timer(timer, EFI_TIMER_DELAY_TIMER_CANCEL, 0));
    ASSERT_EQ(EFI_STATUS_NOT_READY, bs()->check_event(timer));

    // Arm a far-future timer then re-arm it to 10 ms (GBL Timeout::reset()).
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->set_timer(timer, EFI_TIMER_DELAY_TIMER_RELATIVE,
                              60000 * kEfiTicksPerMs));
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->set_timer(timer, EFI_TIMER_DELAY_TIMER_RELATIVE,
                              10 * kEfiTicksPerMs));
    size_t index = SIZE_MAX;
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->wait_for_event(1, &timer, &index));
    ASSERT_EQ(0, index);
    ASSERT_EQ(EFI_STATUS_NOT_READY, bs()->check_event(timer));

    // Periodic timer fires repeatedly until cancelled.
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->set_timer(timer, EFI_TIMER_DELAY_TIMER_PERIODIC,
                              10 * kEfiTicksPerMs));
    for (int i = 0; i < 2; i++) {
      index = SIZE_MAX;
      ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->wait_for_event(1, &timer, &index));
      ASSERT_EQ(0, index);
    }
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->set_timer(timer, EFI_TIMER_DELAY_TIMER_CANCEL, 0));
  }

  // Timer + NOTIFY_SIGNAL delivers callbacks via CheckEvent(nullptr).
  {
    Notified notified = {};
    EfiEvent timer = nullptr;
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->create_event(
                  static_cast<EfiEventType>(EFI_EVENT_TYPE_TIMER |
                                            EFI_EVENT_TYPE_NOTIFY_SIGNAL),
                  EFI_TPL_CALLBACK, notify, &notified, &timer));
    DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(timer)); };
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->set_timer(timer, EFI_TIMER_DELAY_TIMER_RELATIVE,
                              10 * kEfiTicksPerMs));
    EfiStatus poll_status = EFI_STATUS_INVALID_PARAMETER;
    for (int i = 0; notified.calls == 0 && i < 10000; i++) {
      poll_status = bs()->check_event(nullptr);
      if (poll_status != EFI_STATUS_INVALID_PARAMETER) {
        break;
      }
    }
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER, poll_status);
    ASSERT_EQ(1, notified.calls);
    ASSERT_EQ(timer, notified.event);

    // A cancelled timer does not notify afterwards, also when it had expired
    // by then, which Stall() gives it the time for. Whether it notified before
    // the cancel is up to when the firmware dispatches.
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->set_timer(timer, EFI_TIMER_DELAY_TIMER_RELATIVE,
                              10 * kEfiTicksPerMs));
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->stall(20000));
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->set_timer(timer, EFI_TIMER_DELAY_TIMER_CANCEL, 0));
    const size_t calls = notified.calls;
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER, bs()->check_event(nullptr));
    ASSERT_EQ(calls, notified.calls);
  }

  // WaitForEvent() on an ordinary event must still dispatch TIMER|NOTIFY_SIGNAL
  // callbacks that signal it, in both single-event and multi-event waits.
  {
    EfiEvent idle = nullptr;
    EfiEvent done = nullptr;
    EfiEvent timer = nullptr;
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->create_event(0, 0, nullptr, nullptr, &idle));
    DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(idle)); };
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->create_event(0, 0, nullptr, nullptr, &done));
    DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(done)); };
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->create_event(
                  static_cast<EfiEventType>(EFI_EVENT_TYPE_TIMER |
                                            EFI_EVENT_TYPE_NOTIFY_SIGNAL),
                  EFI_TPL_CALLBACK, signal_target, done, &timer));
    DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(timer)); };

    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->set_timer(timer, EFI_TIMER_DELAY_TIMER_RELATIVE,
                              10 * kEfiTicksPerMs));
    size_t index = SIZE_MAX;
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->wait_for_event(1, &done, &index));
    ASSERT_EQ(0, index);
    ASSERT_EQ(EFI_STATUS_NOT_READY, bs()->check_event(done));

    EfiEvent pair[2] = {idle, done};
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->set_timer(timer, EFI_TIMER_DELAY_TIMER_RELATIVE,
                              10 * kEfiTicksPerMs));
    index = SIZE_MAX;
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->wait_for_event(2, pair, &index));
    ASSERT_EQ(1, index);
    ASSERT_EQ(EFI_STATUS_NOT_READY, bs()->check_event(done));
  }

  // Self-signalling or calling CreateEvent() from a callback drains
  // iteratively without re-entering the active callback.
  {
    ReentryState state = {0, 0, 0, 4};
    EfiEvent event = nullptr;
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->create_event(EFI_EVENT_TYPE_NOTIFY_SIGNAL, EFI_TPL_CALLBACK,
                                 self_signalling_notify, &state, &event));
    DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->close_event(event)); };
    ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->signal_event(event));
    ASSERT_EQ(4, state.calls);
    ASSERT_EQ(1, state.max_depth);
    ASSERT_EQ(0, state.depth);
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
