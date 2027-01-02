LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

MODULE_SRCS += \
    $(LOCAL_DIR)/sdmmc.cpp

MODULE_DEPS += \
    dev/gpio \
    dev/sdmmc \
    lib/libcpp

MODULE_OPTIONS := extra_warnings

include make/module.mk
