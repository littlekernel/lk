LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

MODULE_SRCS += $(LOCAL_DIR)/block.cpp
MODULE_SRCS += $(LOCAL_DIR)/card.cpp
MODULE_SRCS += $(LOCAL_DIR)/debug.cpp
MODULE_SRCS += $(LOCAL_DIR)/host.cpp
MODULE_SRCS += $(LOCAL_DIR)/mmc.cpp
MODULE_SRCS += $(LOCAL_DIR)/sd.cpp

MODULE_DEPS += lib/bio
MODULE_DEPS += lib/libcpp
MODULE_DEPS += lib/lktl

MODULE_WEAK_DEPS += lib/partition

MODULE_COMPILEFLAGS += -Wmissing-declarations

MODULE_OPTIONS := test

include make/module.mk
