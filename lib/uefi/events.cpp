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

#include "events.h"

#include <kernel/event.h>
#include <kernel/mutex.h>
#include <kernel/thread.h>
#include <kernel/timer.h>
#include <lk/err.h>
#include <lk/list.h>
#include <lk/trace.h>
#include <new>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uefi/types.h>

#include "defer.h"

#define LOCAL_TRACE 0

namespace {

constexpr uint64_t kEfiTimerTicksPerMs = 10000;  // 100 ns units per ms
// LK orders timers by the signed 32-bit difference of their times. A delay of
// at most half of what that holds leaves the other half for a timer in the
// queue that is overdue, which still has to compare as the earlier one.
constexpr lk_time_t kMaxTimerDelayMs = INT32_MAX / 2;

lk_time_t backoff_wait_time = 0;

Mutex event_list_mutex;

struct DispatchFrame {
  struct list_node node;
  thread_t *thread;
};

// Every event, from CreateEvent() to CloseEvent().
struct list_node all_events = LIST_INITIAL_VALUE(all_events);
struct list_node dispatching_threads = LIST_INITIAL_VALUE(dispatching_threads);

lk_time_t efi_ticks_to_ms(uint64_t ticks) {
  if (ticks == 0) {
    return 0;
  }
  const uint64_t ms = (ticks - 1) / kEfiTimerTicksPerMs + 1;
  if (ms > kMaxTimerDelayMs) {
    return kMaxTimerDelayMs;
  }
  return static_cast<lk_time_t>(ms);
}

enum handler_return uefi_timer_callback(timer_t *, lk_time_t, void *arg) {
  signal_event(arg);
  return INT_RESCHEDULE;
}

}  // namespace

// Drains pending NOTIFY_SIGNAL callbacks created by the current thread.
// Returns true if any callback ran (which may have signalled another event).
bool dispatch_pending_events() {
  thread_t *curr = get_current_thread();
  DispatchFrame frame = {LIST_INITIAL_CLEARED_VALUE, curr};
  {
    AutoLock al{&event_list_mutex};
    // Guard against re-entering notification dispatch on the same thread from
    // inside a callback (e.g. self-signalling or calling CreateEvent() after a
    // timer re-fires). Newly signalled notifications stay pending and drain
    // iteratively once the active callback returns.
    DispatchFrame *active = nullptr;
    list_for_every_entry(&dispatching_threads, active, DispatchFrame, node) {
      if (active->thread == curr) {
        return false;
      }
    }
    list_add_tail(&dispatching_threads, &frame.node);
  }
  DEFER {
    AutoLock al{&event_list_mutex};
    list_delete(&frame.node);
  };

  bool dispatched = false;
  while (true) {
    EfiEventImpl *ready_ev = nullptr;
    EfiEventNotify notify_fn = nullptr;
    void *notify_ctx = nullptr;
    {
      AutoLock al{&event_list_mutex};
      EfiEventImpl *ev = nullptr;
      list_for_every_entry(&all_events, ev, EfiEventImpl, node) {
        if (ev->creator_thread != curr) {
          continue;
        }
        if (ev->notify_pending.exchange(false, std::memory_order_acq_rel)) {
          // Move to tail so multiple ready events dispatch in FIFO order.
          list_delete(&ev->node);
          list_add_tail(&all_events, &ev->node);
          ready_ev = ev;
          notify_fn = ev->notify_fn;
          notify_ctx = ev->notify_ctx;
          backoff_wait_time = 0;
          break;
        }
      }
    }
    if (ready_ev == nullptr) {
      break;
    }
    dispatched = true;
    LTRACEF("Triggering event %p callback %p ctx %p on thread %s\n", ready_ev,
            notify_fn, notify_ctx, curr->name);
    notify_fn(ready_ev, notify_ctx);
  }
  return dispatched;
}

EfiStatus wait_for_event(size_t num_events, EfiEvent *event, size_t *index) {
  if (num_events == 0 || event == nullptr || index == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }
  for (size_t i = 0; i < num_events; i++) {
    auto *ev = reinterpret_cast<EfiEventImpl *>(event[i]);
    if (ev == nullptr || (ev->type & EFI_EVENT_TYPE_NOTIFY_SIGNAL) != 0) {
      *index = i;
      return EFI_STATUS_INVALID_PARAMETER;
    }
  }
  LTRACEF("waiting for %zu events\n", num_events);
  // Bounded waits let WaitForEvent() keep dispatching deferred NOTIFY_SIGNAL
  // callbacks (such as TIMER | NOTIFY_SIGNAL) that may signal one of the
  // waited-on events.
  while (true) {
    dispatch_pending_events();
    for (size_t i = 0; i < num_events; i++) {
      auto *ev = reinterpret_cast<EfiEventImpl *>(event[i]);
      if (event_wait_timeout(&ev->ev, 0) == NO_ERROR) {
        *index = i;
        return EFI_STATUS_SUCCESS;
      }
    }
    for (size_t i = 0; i < num_events; i++) {
      auto *ev = reinterpret_cast<EfiEventImpl *>(event[i]);
      const status_t status = event_wait_timeout(&ev->ev, 10);
      if (status == ERR_TIMED_OUT) {
        if (dispatch_pending_events()) {
          break;
        }
        continue;
      }
      if (status != NO_ERROR) {
        return EFI_STATUS_DEVICE_ERROR;
      }
      *index = i;
      return EFI_STATUS_SUCCESS;
    }
  }
}

EfiStatus signal_event_no_dispatch(EfiEvent e, bool *needs_dispatch) {
  if (needs_dispatch != nullptr) {
    *needs_dispatch = false;
  }
  if (e == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }
  auto *event = reinterpret_cast<EfiEventImpl *>(e);
  LTRACEF("%s(type=0x%x, ready=%d)\n", __FUNCTION__, event->type,
          event->ready());
  // This function can be called from interrupt context. In interrupt context,
  // we can't switch thread context, so any blocking APIs such as malloc/free
  // or mutexes are not allowed.
  if ((event->type & EFI_EVENT_TYPE_NOTIFY_SIGNAL) != 0 &&
      event->notify_fn != nullptr) {
    // Once notify_pending is set the creator thread can run the callback and
    // close the event, so read the creator thread first.
    thread_t *creator_thread = event->creator_thread;
    event->notify_pending.store(true, std::memory_order_release);
    // If this event is signaled on a different thread or from interrupt
    // context, defer calling the callback until the creator thread drains
    // pending notifications.
    if (creator_thread != get_current_thread() || arch_ints_disabled()) {
      LTRACEF(
          "Event %p is signaled from thread %s, defer notify_fn because event "
          "is created on another thread %s or interrupt is disabled\n",
          event, get_current_thread()->name, creator_thread->name);
      return EFI_STATUS_SUCCESS;
    }
    if (needs_dispatch != nullptr) {
      *needs_dispatch = true;
    }
    return EFI_STATUS_SUCCESS;
  }
  event_signal(&event->ev, !arch_ints_disabled());
  return EFI_STATUS_SUCCESS;
}

EfiStatus signal_event(EfiEvent e) {
  bool needs_dispatch = false;
  const EfiStatus status = signal_event_no_dispatch(e, &needs_dispatch);
  if (needs_dispatch) {
    dispatch_pending_events();
  }
  return status;
}

EfiStatus create_event(EfiEventType type, EfiTpl notify_tpl,
                       EfiEventNotify notify_fn, void *notify_ctx,
                       EfiEvent *event) {
  dispatch_pending_events();
  if (event == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }
  constexpr uint32_t kSupportedTypes =
      EFI_EVENT_TYPE_TIMER | EFI_EVENT_TYPE_NOTIFY_SIGNAL;
  if ((type & ~kSupportedTypes) != 0) {
    printf("Creating event type 0x%x is not supported yet\n", type);
    return EFI_STATUS_UNSUPPORTED;
  }
  if ((type & EFI_EVENT_TYPE_NOTIFY_SIGNAL) != 0 && notify_fn == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }
  auto *ev = new (std::nothrow) EfiEventImpl{};
  if (ev == nullptr) {
    return EFI_STATUS_OUT_OF_RESOURCES;
  }
  ev->type = type;
  event_init(&ev->ev, false, EVENT_FLAG_AUTOUNSIGNAL);
  list_clear_node(&ev->node);
  if ((type & EFI_EVENT_TYPE_TIMER) != 0) {
    timer_initialize(&ev->timer);
  }
  ev->notify_ctx = notify_ctx;
  ev->notify_fn = notify_fn;
  ev->creator_thread = get_current_thread();
  {
    AutoLock al{&event_list_mutex};
    list_add_tail(&all_events, &ev->node);
  }
  if ((type & EFI_EVENT_TYPE_NOTIFY_SIGNAL) != 0) {
    backoff_wait_time = 0;
  }

  LTRACEF("Created event 0x%x callback %p %p on thread %s\n", type, notify_fn,
          notify_ctx, get_current_thread()->name);
  *event = ev;
  return EFI_STATUS_SUCCESS;
}

EfiStatus check_event(EfiEvent e) {
  // Events can get signaled from interrupt context, in which we don't
  // call the callback. check_event is called from the UEFI app thread, so
  // dispatch any pending notifications here.
  dispatch_pending_events();
  if (e == nullptr) {
    // Some UEFI applications repeatedly call check_event(NULL) to poll for
    // completed events. Use exponential backoff when no events completed.
    if (backoff_wait_time == 0) {
      thread_yield();
      backoff_wait_time++;
    } else {
      thread_sleep(backoff_wait_time);
      if (backoff_wait_time < 500) {
        backoff_wait_time <<= 1;
      }
    }
    return EFI_STATUS_INVALID_PARAMETER;
  }
  auto *event = reinterpret_cast<EfiEventImpl *>(e);
  if ((event->type & EFI_EVENT_TYPE_NOTIFY_SIGNAL) != 0) {
    return EFI_STATUS_INVALID_PARAMETER;
  }
  if (event_wait_timeout(&event->ev, 0) == NO_ERROR) {
    return EFI_STATUS_SUCCESS;
  }
  return EFI_STATUS_NOT_READY;
}

EfiStatus close_event(EfiEvent e) {
  if (e == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }
  auto *event = reinterpret_cast<EfiEventImpl *>(e);
  if ((event->type & EFI_EVENT_TYPE_TIMER) != 0) {
    timer_cancel(&event->timer);
  }
  {
    AutoLock al{&event_list_mutex};
    list_delete(&event->node);
  }
  event_destroy(&event->ev);
  delete event;
  return EFI_STATUS_SUCCESS;
}

void close_all_events() {
  while (true) {
    EfiEventImpl *event = nullptr;
    {
      AutoLock al{&event_list_mutex};
      event = list_peek_head_type(&all_events, EfiEventImpl, node);
    }
    if (event == nullptr) {
      return;
    }
    close_event(event);
  }
}

void cancel_all_timers() {
  AutoLock al{&event_list_mutex};
  EfiEventImpl *event = nullptr;
  list_for_every_entry(&all_events, event, EfiEventImpl, node) {
    if ((event->type & EFI_EVENT_TYPE_TIMER) != 0) {
      timer_cancel(&event->timer);
    }
  }
}

EfiStatus set_timer(EfiEvent e, EfiTimerDelay type, uint64_t trigger_time) {
  if (e == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }
  auto *ev = reinterpret_cast<EfiEventImpl *>(e);
  if ((ev->type & EFI_EVENT_TYPE_TIMER) == 0) {
    return EFI_STATUS_INVALID_PARAMETER;
  }
  if (type != EFI_TIMER_DELAY_TIMER_CANCEL &&
      type != EFI_TIMER_DELAY_TIMER_PERIODIC &&
      type != EFI_TIMER_DELAY_TIMER_RELATIVE) {
    return EFI_STATUS_INVALID_PARAMETER;
  }

  // Cancel any active timer before reprogramming or canceling; timer_cancel()
  // waits for any in-flight callback on another CPU to finish.
  timer_cancel(&ev->timer);
  // A notification that an expiration left to be dispatched goes with the
  // timer: after a cancel the application may have let go of what its callback
  // uses.
  ev->notify_pending.store(false, std::memory_order_release);

  if (type == EFI_TIMER_DELAY_TIMER_CANCEL) {
    return EFI_STATUS_SUCCESS;
  }

  // Clear any stale signal from a prior expiration before arming the new one.
  event_unsignal(&ev->ev);
  backoff_wait_time = 0;

  const lk_time_t delay_ms = efi_ticks_to_ms(trigger_time);
  if (type == EFI_TIMER_DELAY_TIMER_RELATIVE) {
    timer_set_oneshot(&ev->timer, delay_ms, uefi_timer_callback, ev);
  } else {
    timer_set_periodic(&ev->timer, delay_ms, uefi_timer_callback, ev);
  }
  return EFI_STATUS_SUCCESS;
}
