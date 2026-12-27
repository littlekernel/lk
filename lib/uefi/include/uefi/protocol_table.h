// Copyright (c) 2026 Kelvin Zhang
// Use of this source code is governed by a MIT-style license in LICENSE.
#pragma once

#include <lk/compiler.h>
#include <stddef.h>
#include <stdint.h>
#include <uefi/types.h>

// The protocols an application can ask the boot services for are the rows of
// one table, which the linker gathers from the whole build. lib/uefi has a row
// for each protocol it implements. A platform adds a protocol, or replaces
// lib/uefi's implementation of one, with a row in a module of its own:
//
//   #include <uefi/protocol_table.h>
//   #include <uefi/protocols/random_number_generator_protocol.h>
//
//   static EfiStatus get_rng(const void **intf) {
//     *intf = &platform_rng;
//     return EFI_STATUS_SUCCESS;
//   }
//
//   UEFI_PROTOCOL(EFI_RNG_PROTOCOL_GUID, .get_instance = get_rng);
//
// lib/uefi/README.md has the details.

// What a row does for its protocol. A row sets get_instance or open. One that
// sets neither provides nothing; on one that sets both, open is never called.
// The interface goes in `*intf`, which is never null.
struct UefiProtocolOps {
  // A protocol with one interface for the whole system, which gets a single
  // handle. Called by every LocateProtocol() and OpenProtocol() of it.
  EfiStatus (*get_instance)(const void **intf) = nullptr;

  // A protocol that devices carry: opens it on `handle`.
  EfiStatus (*open)(EfiHandle handle, const void **intf) = nullptr;

  // CloseProtocol(). Without it, closing a provided protocol succeeds as a
  // no-op, and closing an unprovided one returns EFI_STATUS_UNSUPPORTED.
  EfiStatus (*close)(EfiHandle handle) = nullptr;

  // LocateHandle() for a protocol with `open`: the handles that carry it.
  // `*num_handles` is the room in `buf` going in and the number of handles
  // coming out; EFI_STATUS_BUFFER_TOO_SMALL sets it to the room needed.
  EfiStatus (*list_handles)(size_t *num_handles, EfiHandle *buf) = nullptr;
};

// Whose row it is. The platform's row for a protocol replaces lib/uefi's.
enum class UefiProtocolLayer : uint8_t { kDefault, kPlatform };

struct UefiProtocolRow {
  const EfiGuid *guid;
  const char *name;  // the GUID's constant, which is what the logs print
  const char *file;  // where the row is written
  uint32_t line;
  UefiProtocolLayer layer;
  UefiProtocolOps ops;
};

// Adds the platform's row for the protocol whose GUID is the constant `guid_`.
// The other arguments are designated initializers of UefiProtocolOps; without
// any, the row withholds the protocol. The row is a global named after the
// constant, so a second platform row for the same protocol does not link.
#define UEFI_PROTOCOL(guid_, ...)                                          \
  UEFI_PROTOCOL_ROW_(uefi_protocol_##guid_, UefiProtocolLayer::kPlatform,  \
                     guid_, __VA_ARGS__)

#define UEFI_PROTOCOL_ROW_(symbol_, layer_, guid_, ...)        \
  template <>                                                  \
  struct uefi_protocol_must_be_registered_at_global_scope<0>;  \
  extern const UefiProtocolRow symbol_;                        \
  constexpr UefiProtocolRow symbol_ __ALIGNED(sizeof(void *))  \
      __SECTION("uefi_protocols") = {                          \
          &guid_, #guid_, __FILE__, __LINE__, layer_, {__VA_ARGS__}}

// Specializing this in UEFI_PROTOCOL_ROW_() is an error anywhere but at global
// scope. Inside a namespace the row's name would not be global, and two rows
// for one protocol would link.
template <int>
struct uefi_protocol_must_be_registered_at_global_scope;
