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

#ifndef __LIB_UEFI_EVENTS_H_
#define __LIB_UEFI_EVENTS_H_
#include <atomic>
#include <kernel/event.h>
#include <kernel/thread.h>
#include <kernel/timer.h>
#include <lk/list.h>
#include <uefi/types.h>

struct EfiEventImpl final {
  EfiEventType type = 0;
  event_t ev = {};
  timer_t timer = {};
  EfiEventNotify notify_fn = nullptr;
  void *notify_ctx = nullptr;
  std::atomic<bool> notify_pending{false};
  thread_t *creator_thread = nullptr;
  bool ready() const { return event_is_signaled(&ev); }
  struct list_node node = LIST_INITIAL_CLEARED_VALUE;
};

EfiStatus wait_for_event(size_t num_events, EfiEvent *event, size_t *index);

// Safe to call from interrupt context
EfiStatus signal_event(EfiEvent event);

// Marks |event| signaled (or queues its NOTIFY_SIGNAL callback) without
// dispatching notifications on the current thread. Sets |*needs_dispatch| (if
// non-null) when the caller is on the event's creator thread with interrupts
// enabled and should call dispatch_pending_events() once safe to re-enter UEFI
// callbacks. Safe to call from interrupt context.
EfiStatus signal_event_no_dispatch(EfiEvent event,
                                   bool *needs_dispatch = nullptr);

// Dispatches any pending NOTIFY_SIGNAL callbacks created by the current thread.
// Returns true if any callback ran. Must not be called from interrupt context.
bool dispatch_pending_events();

EfiStatus check_event(EfiEvent event);

EfiStatus create_event(EfiEventType type, EfiTpl notify_tpl,
                       EfiEventNotify notify_fn, void *notify_ctx,
                       EfiEvent *event);

EfiStatus close_event(EfiEvent event);

EfiStatus set_timer(EfiEvent event, EfiTimerDelay type, uint64_t trigger_time);

// Closes the events that an application left open when it returned.
void close_all_events();

// Stops the timer of every event, as ExitBootServices() does.
void cancel_all_timers();

#endif
