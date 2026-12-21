// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include <uefi/protocols/dt_fixup_protocol.h>

#include "payload.h"

namespace {

constexpr uint32_t kFdtMagic = 0xd00dfeed;
constexpr uint32_t kFdtBeginNode = 1;
constexpr uint32_t kFdtEndNode = 2;
constexpr uint32_t kFdtProp = 3;
constexpr uint32_t kFdtNop = 4;
constexpr uint32_t kFdtEnd = 9;
constexpr size_t kFdtHeaderSize = 40;

size_t align4(size_t n) { return (n + 3) & ~size_t{3}; }

size_t cstr_len(const char *s) {
  size_t len = 0;
  while (s[len] != 0) {
    len++;
  }
  return len;
}

struct FdtProperty {
  const char *name;
  const uint8_t *value;
  size_t length;
};

// Builds a minimal v17 FDT in `out` with a `/chosen` node carrying `props`.
// Returns the FDT's totalsize, or 0 if `out` is too small.
size_t build_test_fdt(uint8_t *out, size_t capacity, const FdtProperty *props,
                      size_t num_props) {
  constexpr size_t kOffMemRsv = kFdtHeaderSize;  // 8-byte aligned
  constexpr size_t kOffStruct = kOffMemRsv + 16;  // 16-byte empty terminator
  if (capacity < kOffStruct) {
    return 0;
  }
  memset(out, 0, capacity);

  uint8_t strings[256] = {};
  size_t strings_len = 0;
  size_t pos = kOffStruct;
  bool overflow = false;

  auto push_u32 = [&](uint32_t v) {
    if (overflow || capacity - pos < 4) {
      overflow = true;
      return;
    }
    write_be32(out + pos, v);
    pos += 4;
  };
  auto push_padded = [&](const void *data, size_t len) {
    const size_t padded = align4(len);
    if (overflow || padded < len || capacity - pos < padded) {
      overflow = true;
      return;
    }
    if (len > 0) {
      memcpy(out + pos, data, len);
    }
    pos += padded;
  };

  // Root node "/"
  push_u32(kFdtBeginNode);
  push_padded("", 1);

  push_u32(kFdtBeginNode);
  push_padded("chosen", 7);
  for (size_t i = 0; i < num_props; i++) {
    const size_t name_off = strings_len;
    const size_t name_len = cstr_len(props[i].name) + 1;
    if (sizeof(strings) - strings_len < name_len) {
      return 0;
    }
    memcpy(strings + strings_len, props[i].name, name_len);
    strings_len += name_len;
    push_u32(kFdtProp);
    push_u32(static_cast<uint32_t>(props[i].length));
    push_u32(static_cast<uint32_t>(name_off));
    push_padded(props[i].value, props[i].length);
  }
  push_u32(kFdtEndNode);

  push_u32(kFdtEndNode);
  push_u32(kFdtEnd);
  if (overflow) {
    return 0;
  }

  const size_t size_struct = pos - kOffStruct;
  const size_t off_strings = pos;
  const size_t padded_strings = align4(strings_len);
  if (padded_strings < strings_len || capacity - off_strings < padded_strings) {
    return 0;
  }
  if (strings_len > 0) {
    memcpy(out + off_strings, strings, strings_len);
  }
  const size_t total_size = off_strings + padded_strings;

  write_be32(out + 0, kFdtMagic);
  write_be32(out + 4, static_cast<uint32_t>(total_size));
  write_be32(out + 8, static_cast<uint32_t>(kOffStruct));
  write_be32(out + 12, static_cast<uint32_t>(off_strings));
  write_be32(out + 16, static_cast<uint32_t>(kOffMemRsv));
  write_be32(out + 20, 17);  // version
  write_be32(out + 24, 16);  // last_comp_version
  write_be32(out + 28, 0);   // boot_cpuid_phys
  write_be32(out + 32, static_cast<uint32_t>(strings_len));
  write_be32(out + 36, static_cast<uint32_t>(size_struct));
  return total_size;
}

// Finds property `target` directly under `/chosen` in a validated FDT.
bool find_chosen_prop(const uint8_t *fdt, size_t fdt_size, const char *target,
                      const uint8_t **value_out, size_t *len_out) {
  if (fdt_size < kFdtHeaderSize || read_be32(fdt) != kFdtMagic) {
    return false;
  }
  const size_t total = read_be32(fdt + 4);
  const size_t off_struct = read_be32(fdt + 8);
  const size_t off_strings = read_be32(fdt + 12);
  const size_t size_strings = read_be32(fdt + 32);
  const size_t size_struct = read_be32(fdt + 36);
  if (total > fdt_size || off_struct < kFdtHeaderSize ||
      off_struct > total || size_struct > total - off_struct ||
      off_strings > total || size_strings > total - off_strings) {
    return false;
  }

  const size_t target_len = cstr_len(target);
  const size_t struct_end = off_struct + size_struct;
  size_t pos = off_struct;
  size_t depth = 0;
  bool in_chosen = false;

  while (pos + 4 <= struct_end) {
    const uint32_t token = read_be32(fdt + pos);
    pos += 4;
    if (token == kFdtBeginNode) {
      size_t name_end = pos;
      while (name_end < struct_end && fdt[name_end] != 0) {
        name_end++;
      }
      if (name_end >= struct_end) {
        return false;
      }
      const size_t name_len = name_end - pos;
      depth++;
      if (depth == 2 && name_len == 6 &&
          memcmp(fdt + pos, "chosen", 6) == 0) {
        in_chosen = true;
      }
      pos = align4(name_end + 1);
    } else if (token == kFdtEndNode) {
      if (depth == 0) {
        return false;
      }
      if (depth == 2) {
        in_chosen = false;
      }
      depth--;
    } else if (token == kFdtProp) {
      if (pos + 8 > struct_end) {
        return false;
      }
      const size_t prop_len = read_be32(fdt + pos);
      const size_t name_off = read_be32(fdt + pos + 4);
      pos += 8;
      const size_t padded_len = align4(prop_len);
      if (padded_len > struct_end - pos || name_off >= size_strings) {
        return false;
      }
      if (in_chosen && depth == 2 &&
          target_len + 1 <= size_strings - name_off &&
          memcmp(fdt + off_strings + name_off, target, target_len + 1) == 0) {
        *value_out = fdt + pos;
        *len_out = prop_len;
        return true;
      }
      pos += padded_len;
    } else if (token == kFdtNop) {
      continue;
    } else if (token == kFdtEnd) {
      return false;
    } else {
      return false;
    }
  }
  return false;
}

void verify_fixed_fdt(const uint8_t *buf, size_t out_size,
                      const FdtProperty *props, size_t num_props) {
  ASSERT_TRUE(out_size >= kFdtHeaderSize);
  ASSERT_EQ(kFdtMagic, read_be32(buf));
  const size_t total = read_be32(buf + 4);
  ASSERT_TRUE(total >= kFdtHeaderSize && total <= out_size);
  for (size_t i = 0; i < num_props; i++) {
    const uint8_t *got = nullptr;
    size_t got_len = 0;
    ASSERT_TRUE(find_chosen_prop(buf, total, props[i].name, &got, &got_len));
    ASSERT_EQ(props[i].length, got_len);
    ASSERT_EQ(0, memcmp(props[i].value, got, props[i].length));
  }
}

}  // namespace

void test_dt_fixup() {
  EfiHandle handle = nullptr;
  auto *dt_fixup = try_open_protocol<EfiDtFixupProtocol>(
      EFI_DT_FIXUP_PROTOCOL_GUID, &handle);
  if (dt_fixup == nullptr) {
    return;
  }
  DEFER {
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              bs()->close_protocol(handle, &EFI_DT_FIXUP_PROTOCOL_GUID, g_image,
                                   nullptr));
  };
  ASSERT_EQ(EFI_DT_FIXUP_PROTOCOL_REVISION, dt_fixup->revision);
  ASSERT_TRUE(dt_fixup->fixup != nullptr);

  // Build the same `/chosen` properties GBL populates before calling
  // EFI_DT_FIXUP_PROTOCOL.fixup(): bootargs, initrd range, plus a marker.
  const char bootargs[] = "androidboot.test=gbl_payload";
  uint8_t initrd_start[8] = {};
  uint8_t initrd_end[8] = {};
  write_be64(initrd_start, 0x48000000ULL);
  write_be64(initrd_end, 0x48123400ULL);
  const char marker[] = "preserved";
  const FdtProperty chosen_props[] = {
      {"bootargs", reinterpret_cast<const uint8_t *>(bootargs),
       sizeof(bootargs)},
      {"linux,initrd-start", initrd_start, sizeof(initrd_start)},
      {"linux,initrd-end", initrd_end, sizeof(initrd_end)},
      {"lk,test-prop", reinterpret_cast<const uint8_t *>(marker),
       sizeof(marker)},
  };
  constexpr size_t kNumProps = sizeof(chosen_props) / sizeof(chosen_props[0]);

  alignas(8) uint8_t minimal[512];
  const size_t minimal_size =
      build_test_fdt(minimal, sizeof(minimal), chosen_props, kNumProps);
  ASSERT_TRUE(minimal_size > kFdtHeaderSize && minimal_size <= sizeof(minimal));

  // Probe with the exact-sized FDT buffer: platforms that fix up in place
  // return SUCCESS, platforms merging a larger FDT return BUFFER_TOO_SMALL
  // with the required size, and platforms without DT fixup may return
  // UNSUPPORTED.
  size_t required = minimal_size;
  const EfiStatus probe = dt_fixup->fixup(dt_fixup, minimal, &required);
  if (probe == EFI_STATUS_UNSUPPORTED) {
    return;
  }
  if (probe == EFI_STATUS_SUCCESS) {
    ASSERT_TRUE(required <= minimal_size);
    verify_fixed_fdt(minimal, required, chosen_props, kNumProps);
    return;
  }
  ASSERT_EQ(EFI_STATUS_BUFFER_TOO_SMALL, probe);
  ASSERT_TRUE(required > minimal_size);

  const size_t capacity = required + 4096;
  void *fdt_buf = nullptr;
  ASSERT_EQ(EFI_STATUS_SUCCESS,
            bs()->allocate_pool(EFI_MEMORY_TYPE_LOADER_DATA, capacity,
                                &fdt_buf));
  DEFER { ASSERT_EQ(EFI_STATUS_SUCCESS, bs()->free_pool(fdt_buf)); };

  auto *buf = static_cast<uint8_t *>(fdt_buf);
  memcpy(buf, minimal, minimal_size);
  size_t out_size = capacity;
  ASSERT_EQ(EFI_STATUS_SUCCESS, dt_fixup->fixup(dt_fixup, buf, &out_size));
  ASSERT_TRUE(out_size <= capacity);
  verify_fixed_fdt(buf, out_size, chosen_props, kNumProps);
}
