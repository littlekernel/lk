/*
 * Copyright (C) 2024 The Android Open Source Project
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

#include <uefi/types.h>

// The GUIDs lib/uefi uses that no header under uefi/protocols/ defines. A
// protocol with a header there has its GUID in that header, next to its
// interface.

// Protocols

static constexpr auto LINUX_EFI_LOADED_IMAGE_FIXED_GUID =
    EfiGuid{0xf5a37b6d,
            0x3344,
            0x42a5,
            {0xb6, 0xbb, 0x97, 0x86, 0x48, 0xc1, 0x89, 0x0a}};

static constexpr auto EFI_TCG2_PROTOCOL_GUID =
    EfiGuid{0x607f766c,
            0x7455,
            0x42be,
            {0x93, 0x0b, 0xe4, 0xd7, 0x6d, 0xb2, 0x72, 0x0f}};

static constexpr auto EFI_LOAD_FILE2_PROTOCOL_GUID =
    EfiGuid{0x4006c0c1,
            0xfcb3,
            0x403e,
            {0x99, 0x6d, 0x4a, 0x6c, 0x87, 0x24, 0xe0, 0x6d}};

// Configuration tables

static constexpr auto LINUX_EFI_RANDOM_SEED_TABLE_GUID =
    EfiGuid{0x1ce1e5bc,
            0x7ceb,
            0x42f2,
            {0x81, 0xe5, 0x8a, 0xad, 0xf1, 0x80, 0xf5, 0x7b}};

static constexpr auto DEVICE_TREE_GUID =
    EfiGuid{0xb1b621d5,
            0xf19c,
            0x41a5,
            {0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0}};

static constexpr auto EFI_DEBUG_IMAGE_INFO_TABLE_GUID =
    EfiGuid{0x49152e77,
            0x1ada,
            0x4764,
            {0xb7, 0xa2, 0x7a, 0xfe, 0xfe, 0xd9, 0x5e, 0x8b}};

// Variable namespaces

static constexpr auto EFI_GLOBAL_VARIABLE_GUID =
    EfiGuid{0x8be4df61,
            0x93ca,
            0x11d2,
            {0xaa, 0x0d, 0x00, 0xe0, 0x98, 0x03, 0x2b, 0x8c}};
