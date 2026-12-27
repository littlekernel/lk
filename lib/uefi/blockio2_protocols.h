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

#pragma once

#include <sys/types.h>
#include <uefi/types.h>

EfiStatus open_async_block_device(EfiHandle handle, const void **intf);
EfiStatus close_async_block_device(EfiHandle handle);

constexpr lk_time_t kAsyncIoDrainTimeoutMs = 5000;

// Waits for all in-flight BlockIo2 asynchronous reads to complete. Keeps
// waiting while reads are making progress, and returns ERR_TIMED_OUT if
// |stall_timeout_ms| milliseconds pass with no completion.
status_t drain_async_block_io(
    lk_time_t stall_timeout_ms = kAsyncIoDrainTimeoutMs);
