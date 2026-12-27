LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

MODULE_DEPS += lib/uefi lib/bio lib/unittest
MODULE_SRCS += $(LOCAL_DIR)/loader_tests.cpp $(LOCAL_DIR)/io_buffer_tests.cpp
MODULE_SRCS += $(LOCAL_DIR)/memory_protocols_tests.cpp
MODULE_SRCS += $(LOCAL_DIR)/events_tests.cpp
MODULE_SRCS += $(LOCAL_DIR)/debug_support_tests.cpp
MODULE_SRCS += $(LOCAL_DIR)/image_permissions_tests.cpp
MODULE_SRCS += $(LOCAL_DIR)/protocol_tests.cpp
MODULE_SRCS += $(LOCAL_DIR)/runtime_service_tests.cpp
MODULE_DEFINES += LOCAL_DIR=\"$(LOCAL_DIR)\"
MODULE_SRCDEPS += $(LOCAL_DIR)/../helloworld_aa64.efi

include $(LOCAL_DIR)/payload/payload.mk
ifneq ($(UEFI_TEST_PAYLOAD),)
MODULE_SRCS += $(LOCAL_DIR)/payload_tests.cpp
MODULE_DEFINES += UEFI_TEST_PAYLOAD=\"$(UEFI_TEST_PAYLOAD)\"
MODULE_SRCDEPS += $(UEFI_TEST_PAYLOAD)
endif

include make/module.mk
