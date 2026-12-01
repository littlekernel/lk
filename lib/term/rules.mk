LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

MODULE_SRCS += \
	$(LOCAL_DIR)/emu.c \
	$(LOCAL_DIR)/keys.c \
	$(LOCAL_DIR)/lineedit.c \
	$(LOCAL_DIR)/out.c \
	$(LOCAL_DIR)/parser.c

MODULE_DEPS += \
	lib/io

MODULE_OPTIONS := extra_warnings test

include make/module.mk
