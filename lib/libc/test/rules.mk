LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

MODULE_SRCS += $(LOCAL_DIR)/errno_tests.c
MODULE_SRCS += $(LOCAL_DIR)/printf_tests.cpp
MODULE_SRCS += $(LOCAL_DIR)/rand_tests.c
MODULE_SRCS += $(LOCAL_DIR)/stdatomic_cxx_tests.cpp
MODULE_SRCS += $(LOCAL_DIR)/stdatomic_tests.c
MODULE_SRCS += $(LOCAL_DIR)/string_tests.c
MODULE_FLOAT_SRCS += $(LOCAL_DIR)/printf_tests_float.cpp

MODULE_DEPS += lib/libc
MODULE_DEPS += lib/libcpp
MODULE_DEPS += lib/unittest

include make/module.mk

