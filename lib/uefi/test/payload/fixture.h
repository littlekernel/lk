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

// The block device name from which payload_tests.cpp loads this image, which
// also appears as the UTF-16 file path in EFI_LOADED_IMAGE_PROTOCOL.
constexpr char kFixtureImageName[] = "uefi-payload";
constexpr char16_t kFixtureImageNameUtf16[] = u"uefi-payload";

// Set by the kernel when it runs the payload again, which then leaves out the
// list of known gaps that the first run printed.
constexpr char16_t kFixtureRepeatName[] = u"LkTestRepeat";

// The block device the kernel registers for the payload to find among the
// machine's own, by what it reads from it: the 64-bit words of the device
// count up from this one.
constexpr uint64_t kFixtureDiskMagic = 0x4b53444946454b4c;  // "LKEFIDSK"
constexpr uint32_t kFixtureDiskBlockSize = 512;
constexpr uint32_t kFixtureDiskBlocks = 64;
constexpr uint64_t kFixtureEraseLba = 12;
constexpr uint32_t kFixtureEraseBlocks = 3;
constexpr uint64_t fixture_disk_word(uint64_t index) {
  return kFixtureDiskMagic + index;
}

// A variable the kernel sets for the payload to read, and one the payload
// leaves behind for the kernel to read.
constexpr char16_t kFixtureFromKernelName[] = u"LkTestFromKernel";
constexpr char kFixtureFromKernelValue[] = "from the kernel";
constexpr char16_t kFixtureFromPayloadName[] = u"LkTestFromPayload";
constexpr char kFixtureFromPayloadValue[] = "from the payload";
// Mirrors GBL's Ops::get_fw_api_level() lookup under GBL_EFI_VENDOR_GUID.
constexpr char16_t kFixtureFwApiLevelName[] = u"gbl_fw_api_level";
constexpr char kFixtureFwApiLevelValue[] = "202604";
