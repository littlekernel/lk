LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)
MODULE_OPTIONS := extra_warnings test

MODULE_SRCS += \
	$(LOCAL_DIR)/irc.cpp \
	$(LOCAL_DIR)/parse.cpp \
	$(LOCAL_DIR)/scrollback.cpp \

MODULE_DEPS := \
    lib/libcpp \
    lib/minip \
    lib/version

MODULE_DEPS += lib/lktl

include make/module.mk
