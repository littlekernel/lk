LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

MODULE_SRCS += \
	$(LOCAL_DIR)/keys_tests.c \
	$(LOCAL_DIR)/parser_tests.c

MODULE_DEPS += \
	lib/term \
	lib/unittest

MODULE_OPTIONS := extra_warnings

include make/module.mk
