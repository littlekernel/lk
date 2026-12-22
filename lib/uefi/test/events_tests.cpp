// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <kernel/thread.h>
#include <lib/unittest.h>
#include <uefi/types.h>

#include "../defer.h"
#include "../events.h"

// What becomes of the events that an application does not close, which the
// application is not there to see. The loader calls close_all_events() when
// the application returns, and ExitBootServices() calls cancel_all_timers();
// the tests call the two as they do.

namespace {

constexpr auto kTimerNotify = static_cast<EfiEventType>(
    EFI_EVENT_TYPE_TIMER | EFI_EVENT_TYPE_NOTIFY_SIGNAL);
// SetTimer() counts in units of 100 ns.
constexpr uint64_t kOneMs = 10000;
constexpr lk_time_t kSeveralPeriodsMs = 5;

size_t g_notifications;

void count_notification(EfiEvent, void *) { g_notifications++; }

// CheckEvent(NULL) is where an application has its notifications dispatched.
void dispatch_notifications() { check_event(nullptr); }

bool timers_are_cancelled() {
  BEGIN_TEST;
  g_notifications = 0;
  EfiEvent timer = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            create_event(kTimerNotify, EFI_TPL_CALLBACK, count_notification,
                         nullptr, &timer));
  DEFER { close_event(timer); };
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            set_timer(timer, EFI_TIMER_DELAY_TIMER_PERIODIC, kOneMs));
  thread_sleep(kSeveralPeriodsMs);
  dispatch_notifications();
  ASSERT_LT(0u, g_notifications, "a periodic timer notifies");

  cancel_all_timers();
  // The notification of an expiration before that may still be on its way.
  dispatch_notifications();
  const size_t notifications = g_notifications;
  thread_sleep(kSeveralPeriodsMs);
  dispatch_notifications();
  EXPECT_EQ(notifications, g_notifications, "a stopped timer went on");
  END_TEST;
}

bool events_are_closed() {
  BEGIN_TEST;
  g_notifications = 0;
  EfiEvent timer = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            create_event(kTimerNotify, EFI_TPL_CALLBACK, count_notification,
                         nullptr, &timer));
  EfiEvent plain = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS, create_event(0, 0, nullptr, nullptr, &plain));
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            set_timer(timer, EFI_TIMER_DELAY_TIMER_PERIODIC, kOneMs));
  // Expired, with its notification still to be dispatched.
  thread_sleep(kSeveralPeriodsMs);

  close_all_events();
  thread_sleep(kSeveralPeriodsMs);
  dispatch_notifications();
  EXPECT_EQ(0u, g_notifications, "a closed event notified");
  END_TEST;
}

}  // namespace

BEGIN_TEST_CASE(uefi_events_tests)
RUN_TEST(timers_are_cancelled)
RUN_TEST(events_are_closed)
END_TEST_CASE(uefi_events_tests)
