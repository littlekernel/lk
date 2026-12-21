// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <uefi/types.h>

// What the payload and the kernel side of its test (../payload_tests.cpp) agree
// on, which is everything the one has to recognize of the other.

// A GUID of the test's own, for the names it makes up.
constexpr EfiGuid kFixtureGuid = {
    0x6c6b7465,
    0x7374,
    0x4c4b,
    {0x75, 0x65, 0x66, 0x69, 0x74, 0x65, 0x73, 0x74}};

// Set by the kernel when it runs the payload again, which then leaves out the
// list of known gaps that the first run printed.
constexpr char16_t kFixtureRepeatName[] = u"LkTestRepeat";
