LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)
MODULE_OPTIONS := extra_warnings test

MODULE_SRCS += \
	$(LOCAL_DIR)/irc.cpp \
	$(LOCAL_DIR)/parse.cpp \
	$(LOCAL_DIR)/protocol.cpp \
	$(LOCAL_DIR)/screen.cpp \
	$(LOCAL_DIR)/scrollback.cpp \

MODULE_DEPS := \
	lib/io \
	lib/libcpp \
	lib/minip \
	lib/term \
	lib/version

include make/module.mk
