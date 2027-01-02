LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

MODULE_SRCS += \
    $(LOCAL_DIR)/ltdc.cpp

MODULE_DEPS += \
    lib/libcpp

MODULE_OPTIONS := extra_warnings

include make/module.mk
