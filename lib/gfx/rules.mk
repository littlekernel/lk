LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)
MODULE_OPTIONS := test

MODULE_SRCS += \
	$(LOCAL_DIR)/gfx.cpp

# the console command's Mandelbrot set is the only floating point
MODULE_FLOAT_SRCS += \
	$(LOCAL_DIR)/gfx_cmd.c

include make/module.mk
