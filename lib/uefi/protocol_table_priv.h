// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#pragma once

#include <uefi/protocol_table.h>
#include <uefi/types.h>

// lib/uefi's side of the protocol table: the rows for the protocols it
// implements, and the search the boot services use.

// Adds lib/uefi's row for a protocol, written in the file that implements it:
//
//   UEFI_DEFAULT_PROTOCOL(EFI_BLOCK_IO_PROTOCOL_GUID,
//                         .open = open_block_device,
//                         .close = close_block_device,
//                         .list_handles = list_block_devices);
//
// The arguments are those of UEFI_PROTOCOL(), whose row for the same protocol
// replaces this one.
#define UEFI_DEFAULT_PROTOCOL(guid_, ...)                 \
  UEFI_PROTOCOL_ROW_(uefi_default_protocol_##guid_,       \
                     UefiProtocolLayer::kDefault, guid_, __VA_ARGS__)

// get_instance for a protocol whose interface a weak function of
// uefi_platform.h returns, such as open_efi_rng_protocol().
template <auto &platform_function>
EfiStatus uefi_instance_from(const void **intf) {
  *intf = platform_function();
  if (*intf == nullptr) {
    return EFI_STATUS_OUT_OF_RESOURCES;
  }
  return EFI_STATUS_SUCCESS;
}

// close for a protocol that has nothing to release.
inline EfiStatus uefi_close_nothing(EfiHandle handle) {
  return EFI_STATUS_SUCCESS;
}

// The row in effect for `guid`. A GUID without a row gets one that has no name
// and provides nothing, so callers need not check for it.
const UefiProtocolRow &uefi_protocol_row(const EfiGuid *guid);

// Prints every row of the table: the uefi_list_protocols command.
void uefi_list_protocols();
