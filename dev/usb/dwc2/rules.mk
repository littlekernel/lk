LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

MODULE_SRCS += \
    $(LOCAL_DIR)/device.cpp

MODULE_DEPS += \
    dev/usb \
    lib/libcpp

MODULE_OPTIONS := extra_warnings

include make/module.mk
