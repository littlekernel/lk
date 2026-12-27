LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

MODULE_SRCS += \
	$(LOCAL_DIR)/parse_tests.cpp \
	$(LOCAL_DIR)/scrollback_tests.cpp

MODULE_DEPS += \
	app/irc \
	lib/libcpp \
	lib/unittest

MODULE_OPTIONS := extra_warnings

include make/module.mk
