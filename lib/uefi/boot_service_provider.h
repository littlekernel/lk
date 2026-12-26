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
#ifndef __BOOT_SERVICE_PROVIDER_
#define __BOOT_SERVICE_PROVIDER_

#include <lk/list.h>
#include <uefi/boot_service.h>
#include <uefi/protocols/loaded_image_protocol.h>
#include <uefi/system_table.h>

void setup_boot_service_table(EfiBootService *service);

// This function would be called from GBL before jumping into android kernel
// LK provides a default no-op implementation that is weakly linked,
// different platforms can override with their own implementation.
EfiStatus exit_boot_services(EfiHandle image_handle, size_t map_key);

// What lib/uefi keeps for an image that is loaded. The handle of the image
// is the address of this, which leads from the handle to what is specific to
// the image.
struct LoadedImage {
  struct list_node node;
  // The image's only EFI_LOADED_IMAGE_PROTOCOL, which has where the image is
  // loaded and how large it is. OpenProtocol() and HandleProtocol() give it
  // out for the handle, and the debug image info table points at it.
  EfiLoadedImageProtocol protocol;
};

// Makes the LoadedImage of the image of `image_size` bytes at `image_base`,
// which was read from `name`. Returns null when `name` cannot be encoded or
// there is no memory for it.
LoadedImage *create_loaded_image(EfiSystemTable *system_table,
                                 const void *image_base, size_t image_size,
                                 const char *name);
void destroy_loaded_image(LoadedImage *image);

#endif
