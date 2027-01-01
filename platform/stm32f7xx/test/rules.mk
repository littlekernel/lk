LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

MODULE_SRCS += \
    $(LOCAL_DIR)/dma_tests.cpp \
    $(LOCAL_DIR)/qspi_tests.cpp

MODULE_DEPS += \
    lib/bio \
    lib/unittest

include make/module.mk
