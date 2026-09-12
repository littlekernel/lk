LOCAL_DIR := $(GET_LOCAL_DIR)

# needs vmm_alloc_contiguous and vaddr_to_paddr for the descriptor table
ifeq (true,$(call TOBOOL,$(WITH_KERNEL_VM)))

MODULE := $(LOCAL_DIR)

MODULE_SRCS += $(LOCAL_DIR)/debug.cpp
MODULE_SRCS += $(LOCAL_DIR)/dwcmshc.cpp
MODULE_SRCS += $(LOCAL_DIR)/sdhci.cpp

MODULE_DEPS += dev/sdmmc
MODULE_DEPS += lib/libcpp
MODULE_DEPS += lib/lktl

MODULE_COMPILEFLAGS += -Wmissing-declarations

include make/module.mk

endif
