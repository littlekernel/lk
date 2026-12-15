LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

MODULE_OPTIONS += test

MODULE_DEFINES := \
	MSPACES=1 \

# uefi/types.h defines EfiStatus and the other EFI enums as scoped enums, or as
# integers with unscoped constants when this is defined. Every module has to
# see the same one: the functions of uefi_platform.h are called across modules,
# and allocate_pool() has an EFI enum in its mangled name. So the choice is made
# here for the whole build.
GLOBAL_DEFINES += GBL_EFI_DISABLE_CPP_ENUMS=1

MODULE_INCLUDES += \
	$(LKROOT)/lib/watchdog/include \

MODULE_WEAK_DEPS += \
	lib/watchdog \

MODULE_DEPS += \
	lib/bio \
	lib/cksum \
	lib/fdt \
	lib/fs \
	lib/heap/dlmalloc \
	lib/libcpp \

MODULE_SRCS += \
	$(LOCAL_DIR)/io_buffer.cpp \
	$(LOCAL_DIR)/image_permissions.cpp \
	$(LOCAL_DIR)/uefi.cpp \
	$(LOCAL_DIR)/relocation.cpp \
	$(LOCAL_DIR)/text_protocol.cpp \
	$(LOCAL_DIR)/boot_service_provider.cpp \
	$(LOCAL_DIR)/protocol_table.cpp \
	$(LOCAL_DIR)/memory_protocols.cpp \
	$(LOCAL_DIR)/blockio_protocols.cpp \
	$(LOCAL_DIR)/blockio2_protocols.cpp \
	$(LOCAL_DIR)/uefi_platform.cpp \
	$(LOCAL_DIR)/runtime_service_provider.cpp \
	$(LOCAL_DIR)/switch_stack.S \
	$(LOCAL_DIR)/configuration_table.cpp \
	$(LOCAL_DIR)/events.cpp \
	$(LOCAL_DIR)/io_stack.cpp \
	$(LOCAL_DIR)/debug_support.cpp \
	$(LOCAL_DIR)/charset.cpp \
	$(LOCAL_DIR)/variable_mem.cpp \

include make/module.mk
