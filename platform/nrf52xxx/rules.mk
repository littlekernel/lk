LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

# ROMBASE, MEMBASE, and MEMSIZE are required for the linker script
ROMBASE := 0x0
MEMBASE := 0x20000000
# can be overridden by target

ARCH := arm
ARM_CPU := cortex-m4

ifeq ($(NRF52_CHIP),nrf52832-qfaa)
GLOBAL_DEFINES +=
ROMSIZE ?= 0x80000
MEMSIZE ?= 65536
endif
ifeq ($(NRF52_CHIP),nrf52832-qfab)
GLOBAL_DEFINES +=
ROMSIZE ?= 0x40000
MEMSIZE ?= 32768
endif
ifeq ($(NRF52_CHIP),nrf52832-chaa)
GLOBAL_DEFINES +=
ROMSIZE ?= 0x80000
MEMSIZE ?= 65536
endif
ifeq ($(NRF52_CHIP),nrf52832-chab)
GLOBAL_DEFINES +=
ROMSIZE ?= 0x40000
MEMSIZE ?= 32768
endif
ifeq ($(NRF52_CHIP),nrf52840-qiaa)
GLOBAL_DEFINES +=
ROMSIZE ?= 0x100000
MEMSIZE ?= 262144
endif

GLOBAL_INCLUDES += $(LOCAL_DIR)

LK_EMBEDDED := 1

GLOBAL_DEFINES += \
	MEMSIZE=$(MEMSIZE)

# Other important defines
GLOBAL_DEFINES += \
	NRFX_CLOCK_ENABLED=1 \

#	NRFX_ENABLE_LOGGING=1 \

MODULE_SRCS += \
	$(LOCAL_DIR)/clock.c \
	$(LOCAL_DIR)/i2c_master.c \
	$(LOCAL_DIR)/init.c \
	$(LOCAL_DIR)/debug.c \
	$(LOCAL_DIR)/uart.c \
	$(LOCAL_DIR)/vectab.c \
	$(LOCAL_DIR)/gpio.c \
	$(LOCAL_DIR)/timer.c \

LINKER_SCRIPT += \
	$(BUILDDIR)/system-twosegment.ld

MODULE_DEPS += \
	platform/nrfx \
	lib/cbuf

include make/module.mk
