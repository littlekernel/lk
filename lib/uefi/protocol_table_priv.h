// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#pragma once

#include <lk/compiler.h>
#include <stddef.h>
#include <uefi/types.h>

// The protocols an application can ask the boot services for are the rows of
// one table. A row is written in the file that implements the protocol:
//
//   UEFI_DEFAULT_PROTOCOL(EFI_BLOCK_IO_PROTOCOL_GUID,
//                         .open = open_block_device,
//                         .close = close_block_device,
//                         .list_handles = list_block_devices);
//
// The linker gathers the rows, so nothing has to register them at run time.

// What a row does for its protocol. A row sets get_instance or open. One that
// sets neither provides nothing; on one that sets both, open is never called.
struct UefiProtocolOps {
  // A protocol with one interface for the whole system, which gets a single
  // handle. Called by every LocateProtocol() and OpenProtocol() of it.
  EfiStatus (*get_instance)(const void **intf) = nullptr;

  // A protocol that devices carry: opens it on `handle`.
  EfiStatus (*open)(EfiHandle handle, const void **intf) = nullptr;

  // CloseProtocol(). Without it, closing the protocol is unsupported.
  EfiStatus (*close)(EfiHandle handle) = nullptr;

  // LocateHandle() for a protocol with `open`: the handles that carry it.
  // `*num_handles` is the room in `buf` going in and the number of handles
  // coming out; EFI_STATUS_BUFFER_TOO_SMALL sets it to the room needed.
  EfiStatus (*list_handles)(size_t *num_handles, EfiHandle *buf) = nullptr;
};

struct UefiProtocolRow {
  const EfiGuid *guid;
  const char *name;  // the GUID's constant, which is what the logs print
  UefiProtocolOps ops;
};

// Adds a row for the protocol whose GUID is the constant `guid_`; the other
// arguments are designated initializers of UefiProtocolOps. The row is a global
// named after the constant, so a second row for the same protocol does not
// link.
#define UEFI_DEFAULT_PROTOCOL(guid_, ...)                        \
  template <>                                                    \
  struct uefi_protocol_must_be_registered_at_global_scope<0>;    \
  extern const UefiProtocolRow uefi_default_protocol_##guid_;    \
  constexpr UefiProtocolRow uefi_default_protocol_##guid_        \
      __ALIGNED(sizeof(void *)) __SECTION("uefi_protocols") = {  \
          &guid_, #guid_, {__VA_ARGS__}}

// Specializing this in UEFI_DEFAULT_PROTOCOL() is an error anywhere but at
// global scope. Inside a namespace the row's name would not be global, and two
// rows for one protocol would link.
template <int>
struct uefi_protocol_must_be_registered_at_global_scope;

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

// The row for `guid`. A GUID without a row gets one that has no name and
// provides nothing, so callers need not check for it.
const UefiProtocolRow &uefi_protocol_row(const EfiGuid *guid);
