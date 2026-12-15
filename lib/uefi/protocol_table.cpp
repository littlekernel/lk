// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#include "protocol_table_priv.h"

#include <lk/compiler.h>
#include <string.h>
#include <uefi/guids.h>
#include <uefi/protocols/gbl_efi_avf_protocol.h>
#include <uefi/protocols/gbl_efi_debug_protocol.h>
#include <uefi/protocols/gbl_efi_fastboot_protocol.h>
#include <uefi/protocols/gbl_efi_fastboot_transport_protocol.h>
#include <uefi/protocols/simple_text_input_protocol.h>
#include <uefi/types.h>

extern const UefiProtocolRow __start_uefi_protocols[] __WEAK;
extern const UefiProtocolRow __stop_uefi_protocols[] __WEAK;

// Protocols that applications ask for and lib/uefi does not provide. These
// rows only give the GUIDs a name in the logs.
UEFI_DEFAULT_PROTOCOL(LINUX_EFI_LOADED_IMAGE_FIXED_GUID);
UEFI_DEFAULT_PROTOCOL(EFI_TCG2_PROTOCOL_GUID);
UEFI_DEFAULT_PROTOCOL(EFI_LOAD_FILE2_PROTOCOL_GUID);
UEFI_DEFAULT_PROTOCOL(EFI_SIMPLE_TEXT_INPUT_PROTOCOL_GUID);
UEFI_DEFAULT_PROTOCOL(GBL_EFI_AVF_PROTOCOL_GUID);
UEFI_DEFAULT_PROTOCOL(GBL_EFI_DEBUG_PROTOCOL_GUID);
UEFI_DEFAULT_PROTOCOL(GBL_EFI_FASTBOOT_PROTOCOL_GUID);
UEFI_DEFAULT_PROTOCOL(GBL_EFI_FASTBOOT_TRANSPORT_PROTOCOL_GUID);

const UefiProtocolRow &uefi_protocol_row(const EfiGuid *guid) {
  static constexpr UefiProtocolRow kNoRow = {};
  if (guid == nullptr) {
    return kNoRow;
  }
  const UefiProtocolRow *in_effect = &kNoRow;
  for (const UefiProtocolRow *row = __start_uefi_protocols;
       row != __stop_uefi_protocols; row++) {
    if (memcmp(row->guid, guid, sizeof(*guid)) != 0) {
      continue;
    }
    if (row->layer == UefiProtocolLayer::kPlatform) {
      return *row;
    }
    in_effect = row;
  }
  return *in_effect;
}
