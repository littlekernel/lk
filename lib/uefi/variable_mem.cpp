/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include "variable_mem.h"

#include <kernel/mutex.h>
#include <lk/list.h>
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <uefi/types.h>
#include "charset.h"

namespace {
  constexpr size_t kVarNameMax = 128;

  struct EfiVariable {
    struct list_node node;
    char16_t VariableName[kVarNameMax];
    EfiGuid VendorGuid;
    uint32_t Attributes;
    char* Data;
    size_t DataLen;
  };
}

static list_node variables_in_mem = LIST_INITIAL_VALUE(variables_in_mem);
static Mutex variables_mutex;

static EfiVariable *search_existing_variable_locked(const char16_t *varname,
                                                    const EfiGuid *guid) {
  /* search for existing variable */
  struct EfiVariable *var = nullptr;
  list_for_every_entry(&variables_in_mem, var, struct EfiVariable, node) {
    if (guid != NULL && memcmp(&var->VendorGuid, guid, sizeof(EfiGuid)) != 0) {
      continue;
    }
    if (utf16_strcmp(varname, var->VariableName) != 0) {
      continue;
    }
    return var;
  }
  return nullptr;
}

EfiStatus efi_get_variable(const char16_t *variable_name,
                           const EfiGuid *guid,
                           uint32_t *attribute,
                           char **data,
                           size_t *data_size) {
  if (data)
    *data = nullptr;
  if (data_size)
    *data_size = 0;
  if (attribute)
    *attribute = 0;
  if (variable_name == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }

  AutoLock lock{&variables_mutex};
  struct EfiVariable *var = search_existing_variable_locked(variable_name, guid);
  if (var) {
    if (data)
      *data = var->Data;
    if (data_size)
      *data_size = var->DataLen;
    if (attribute)
      *attribute = var->Attributes;
    return EFI_STATUS_SUCCESS;
  }
  return EFI_STATUS_NOT_FOUND;
}

EfiStatus efi_set_variable(const char16_t *variable_name,
                           const EfiGuid *guid,
                           uint32_t attribute,
                           const char *data,
                           size_t data_len) {
  if (variable_name == nullptr || variable_name[0] == 0) {
    return EFI_STATUS_INVALID_PARAMETER;
  }
  if (data_len > 0 && data == nullptr) {
    return EFI_STATUS_INVALID_PARAMETER;
  }

  AutoLock lock{&variables_mutex};
  struct EfiVariable *var = search_existing_variable_locked(variable_name, guid);

  /* A zero-size write deletes the variable, but only when this is not an
   * append. With EFI_VARIABLE_APPEND_WRITE set, appending zero bytes is a
   * no-op that must leave any existing value unchanged. */
  if (data_len == 0) {
    if ((attribute & EFI_VARIABLE_APPEND_WRITE) == 0 && var) {
      list_delete(&var->node);
      free(var->Data);
      free(var);
    }
    return EFI_STATUS_SUCCESS;
  }

  /* Allocate the replacement buffer (and new entry when creating) before
   * mutating the store so OOM leaves existing state unchanged. */
  const bool append = (attribute & EFI_VARIABLE_APPEND_WRITE) != 0;
  const size_t prefix_len =
      (var != nullptr && append && var->Data != nullptr) ? var->DataLen : 0;
  if (data_len > SIZE_MAX - prefix_len) {
    return EFI_STATUS_OUT_OF_RESOURCES;
  }
  const size_t new_len = prefix_len + data_len;
  char *new_data = reinterpret_cast<char *>(malloc(new_len));
  if (new_data == nullptr) {
    return EFI_STATUS_OUT_OF_RESOURCES;
  }
  if (prefix_len > 0) {
    memcpy(new_data, var->Data, prefix_len);
  }
  memcpy(new_data + prefix_len, data, data_len);

  if (var == nullptr) {
    var = reinterpret_cast<struct EfiVariable *>(malloc(sizeof(struct EfiVariable)));
    if (var == nullptr) {
      free(new_data);
      return EFI_STATUS_OUT_OF_RESOURCES;
    }
    memset(var, 0, sizeof(struct EfiVariable));
    var->node = LIST_INITIAL_CLEARED_VALUE;
    size_t name_len = utf16_strlen(variable_name);
    if (name_len >= kVarNameMax) {
      name_len = kVarNameMax - 1;
    }
    memcpy(var->VariableName, variable_name, name_len * sizeof(char16_t));
    list_add_tail(&variables_in_mem, &var->node);
  } else {
    free(var->Data);
  }

  var->Data = new_data;
  var->DataLen = new_len;
  /* The append bit is a per-call modifier, not stored variable state. */
  var->Attributes = attribute & ~EFI_VARIABLE_APPEND_WRITE;
  if (guid) {
    memcpy(&var->VendorGuid, guid, sizeof(EfiGuid));
  }
  return EFI_STATUS_SUCCESS;
}

void efi_list_variable(void) {
  AutoLock lock{&variables_mutex};
  struct EfiVariable *var = nullptr;
  list_for_every_entry(&variables_in_mem, var, struct EfiVariable, node) {
    char varname[kVarNameMax];

    utf16_to_utf8(varname, var->VariableName, sizeof(varname));
    printf("%s\n", varname);
    /* print GUID */
    printf("    %08x-%04x-%04x",
           var->VendorGuid.data1,
           var->VendorGuid.data2,
           var->VendorGuid.data3);
    for (int i = 0; i < 8 ; i++) {
      if (i == 0 || i == 2) {
        printf("-");
      }
      printf("%02x", var->VendorGuid.data4[i]);
    }
    printf("\n");
    printf("    ");
    /* print attributes */
    for (uint32_t attr = 1; attr <= var->Attributes; attr <<= 1) {
      if (var->Attributes & attr) {
        if (attr == EFI_VARIABLE_NON_VOLATILE) {
          printf("NV");
        } else if (attr == EFI_VARIABLE_BOOTSERVICE_ACCESS) {
          printf("BS");
        } else if (attr == EFI_VARIABLE_RUNTIME_ACCESS) {
          printf("RT");
        } else {
          printf("0x%02x", attr);
        }
        if (attr << 1 <= var->Attributes) {
          printf("|");
        }
      }
    }
    printf(", DataSize = 0x%zx\n", var->DataLen);
    /* dump data */
    for (size_t i = 0; i < var->DataLen ; i+=16) {
      printf("    %08zx:", i);
      for (size_t j = 0; j < 16; j++) {
        if (i + j < var->DataLen) {
          printf(" %02x", var->Data[i + j]);
        } else {
          printf("   ");
        }
      }
      printf("  ");
      for (size_t j = 0; j < 16 && i + j < var->DataLen; j++) {
        if (var->Data[i + j] >= 0x20 && var->Data[i + j] < 0x7e) {
          printf("%c", var->Data[i + j]);
        } else {
          printf(".");
        }
      }
      printf("\n");
    }
  }
}
