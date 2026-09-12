LOCAL_DIR := $(GET_LOCAL_DIR)

ifeq (true,$(call TOBOOL,$(WITH_KERNEL_VM)))

MODULE := $(LOCAL_DIR)

MODULE_SRCS += $(LOCAL_DIR)/pci.cpp

MODULE_DEPS += dev/bus/pci
MODULE_DEPS += dev/sdmmc/sdhci
MODULE_DEPS += lib/libcpp

MODULE_COMPILEFLAGS += -Wmissing-declarations

include make/module.mk

endif
