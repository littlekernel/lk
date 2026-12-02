LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

MODULE_SRCS += $(LOCAL_DIR)/virtio-gpu.cpp

MODULE_DEPS += \
	dev/virtio \
	lib/gfx \
	lib/libcpp

# the framebuffer it hands out
GFX_FORMATS += RGB_x888

include make/module.mk
