// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include "payload.h"

void test_console() {
  EfiSimpleTextOutputProtocol *out = g_st->con_out;
  ASSERT_TRUE(out->output_string != nullptr);

  EfiChar16 empty[] = {0};
  ASSERT_EQ(EFI_STATUS_SUCCESS, out->output_string(out, empty));
  // Longer than a buffer the console is likely to convert through. Spaces, so
  // that it does not show.
  static EfiChar16 text[2000];
  constexpr size_t kLength = sizeof(text) / sizeof(text[0]) - 1;
  for (size_t i = 0; i < kLength - 2; i++) {
    text[i] = ' ';
  }
  text[kLength - 2] = '\r';
  text[kLength - 1] = '\n';
  ASSERT_EQ(EFI_STATUS_SUCCESS, out->output_string(out, text));
}
