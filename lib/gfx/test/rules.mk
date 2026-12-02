LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)
MODULE_OPTIONS := extra_warnings

MODULE_SRCS += $(LOCAL_DIR)/gfx_tests.cpp

MODULE_DEPS += lib/gfx

# the tests cover every format, whatever the build's display drivers name
GFX_FORMATS += ALL
MODULE_DEPS += lib/unittest

include make/module.mk
