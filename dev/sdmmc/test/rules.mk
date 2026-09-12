LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

MODULE_SRCS += $(LOCAL_DIR)/fake_host.cpp
MODULE_SRCS += $(LOCAL_DIR)/sdmmc_tests.cpp

MODULE_DEPS += dev/sdmmc
MODULE_DEPS += lib/bio
MODULE_DEPS += lib/libcpp
MODULE_DEPS += lib/unittest

include make/module.mk
