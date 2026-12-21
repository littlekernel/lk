// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <uefi/gbl_efi_common.h>

#include "fixture.h"
#include "payload.h"

namespace {

// The EFI_VARIABLE_* attributes, by their values in the specification.
constexpr uint32_t kNonVolatile = 0x01;
constexpr uint32_t kBootService = 0x02;
constexpr uint32_t kRuntime = 0x04;
constexpr uint32_t kAppend = 0x40;

constexpr EfiGuid kOtherGuid = {
    0x3d5a9f10,
    0x62c7,
    0x4b8e,
    {0xa4, 0x13, 0x7e, 0x90, 0x2f, 0x5b, 0xc6, 0x48}};
constexpr char16_t kName[] = u"LkTestVariable";

const EfiChar16 *chars(const char16_t *text) {
  return reinterpret_cast<const EfiChar16 *>(text);
}

size_t length(const char *text) {
  size_t length = 0;
  while (text[length] != 0) {
    length++;
  }
  return length;
}

// Sets a variable to a string, without its terminator. "" deletes it.
EfiStatus set(const char16_t *name, const EfiGuid &guid, uint32_t attributes,
              const char *text) {
  return rt()->set_variable(chars(name), &guid, attributes, length(text), text);
}

struct Value {
  EfiStatus status;
  uint32_t attributes;
  size_t size;
  char data[64];

  bool is(const char *text) const {
    return status == EFI_STATUS_SUCCESS && size == length(text) &&
           memcmp(data, text, size) == 0;
  }
};

Value get(const char16_t *name, const EfiGuid &guid,
          size_t room = sizeof(Value::data)) {
  Value value = {};
  value.size = room;
  value.status = rt()->get_variable(chars(name), &guid, &value.attributes,
                                    &value.size, value.data);
  return value;
}

}  // namespace

void test_variables() {
  const EfiGuid &guid = kFixtureGuid;
  // Clean up both before (in case of a prior run) and on any early return.
  auto cleanup = [&]() {
    set(kName, guid, kBootService, "");
    set(kName, guid, kNonVolatile | kBootService, "");
    set(kName, kOtherGuid, kBootService, "");
  };
  cleanup();
  DEFER { cleanup(); };

  ASSERT_TRUE(get(kName, guid).status != EFI_STATUS_SUCCESS);
  KNOWN_GAP_EQ(EFI_STATUS_NOT_FOUND, get(kName, guid).status);

  ASSERT_EQ(EFI_STATUS_SUCCESS, set(kName, guid, kBootService, "first"));
  Value value = get(kName, guid);
  ASSERT_TRUE(value.is("first"));
  ASSERT_EQ(kBootService, value.attributes);

  // Too little room is answered with the room needed, which is also how a
  // caller asks for the size.
  value = get(kName, guid, 2);
  ASSERT_EQ(EFI_STATUS_BUFFER_TOO_SMALL, value.status);
  ASSERT_EQ(5, value.size);
  size_t size = 0;
  ASSERT_EQ(EFI_STATUS_BUFFER_TOO_SMALL,
            rt()->get_variable(chars(kName), &guid, nullptr, &size, nullptr));
  ASSERT_EQ(5, size);
  // Room for the value, and nowhere to put it.
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            rt()->get_variable(chars(kName), &guid, nullptr, &size, nullptr));

  // A write replaces the value, an append adds to it.
  ASSERT_EQ(EFI_STATUS_SUCCESS, set(kName, guid, kBootService, "second value"));
  ASSERT_TRUE(get(kName, guid).is("second value"));
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            set(kName, guid, kBootService | kAppend, ", more"));
  value = get(kName, guid);
  ASSERT_TRUE(value.is("second value, more"));
  ASSERT_EQ(kBootService, value.attributes);

  // The GUID is part of the name.
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            set(kName, kOtherGuid, kBootService | kRuntime, "other"));
  value = get(kName, kOtherGuid);
  ASSERT_TRUE(value.is("other"));
  ASSERT_EQ(kBootService | kRuntime, value.attributes);
  ASSERT_TRUE(get(kName, guid).is("second value, more"));

  // A write of nothing deletes.
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            set(kName, kOtherGuid, kBootService | kRuntime, ""));
  ASSERT_TRUE(get(kName, kOtherGuid).status != EFI_STATUS_SUCCESS);
  ASSERT_TRUE(get(kName, guid).is("second value, more"));
  ASSERT_EQ(EFI_STATUS_SUCCESS, set(kName, guid, kBootService, ""));
  ASSERT_TRUE(get(kName, guid).status != EFI_STATUS_SUCCESS);

  // Non-volatile storage is optional: skip when unsupported, otherwise check
  // round-trip and delete the variable.
  const EfiStatus nv_status =
      set(kName, guid, kNonVolatile | kBootService, "kept");
  if (nv_status == EFI_STATUS_UNSUPPORTED) {
    ASSERT_TRUE(get(kName, guid).status != EFI_STATUS_SUCCESS);
  } else {
    ASSERT_EQ(EFI_STATUS_SUCCESS, nv_status);
    value = get(kName, guid);
    ASSERT_TRUE(value.is("kept"));
    ASSERT_EQ(kNonVolatile | kBootService, value.attributes);
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              set(kName, guid, kNonVolatile | kBootService, ""));
    ASSERT_TRUE(get(kName, guid).status != EFI_STATUS_SUCCESS);
  }

  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            rt()->get_variable(nullptr, &guid, nullptr, &size, nullptr));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            rt()->get_variable(chars(kName), nullptr, nullptr, &size, nullptr));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            rt()->get_variable(chars(kName), &guid, nullptr, nullptr, nullptr));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            rt()->set_variable(nullptr, &guid, kBootService, 1, "x"));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            rt()->set_variable(chars(u""), &guid, kBootService, 1, "x"));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            rt()->set_variable(chars(kName), nullptr, kBootService, 1, "x"));
  ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
            rt()->set_variable(chars(kName), &guid, kBootService, 1, nullptr));

  // Variables cross between the kernel and the application in both
  // directions: the kernel set this one, and reads the other after the run.
  ASSERT_TRUE(get(kFixtureFromKernelName, guid).is(kFixtureFromKernelValue));
  // GBL reads firmware metadata such as `gbl_fw_api_level` under its vendor
  // GUID with Attributes == NULL.
  char api_level[32] = {};
  size_t api_size = sizeof(api_level);
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            rt()->get_variable(chars(kFixtureFwApiLevelName),
                               &GBL_EFI_VENDOR_GUID, nullptr, &api_size,
                               api_level));
  ASSERT_EQ(length(kFixtureFwApiLevelValue), api_size);
  ASSERT_EQ(0, memcmp(api_level, kFixtureFwApiLevelValue, api_size));
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            set(kFixtureFromPayloadName, guid, kBootService,
                kFixtureFromPayloadValue));
}
