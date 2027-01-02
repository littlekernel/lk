LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

STM32_CHIP := stm32f746

PLATFORM := stm32f7xx

SDRAM_SIZE := 0x00800000
SDRAM_BASE := 0xc0000000

GLOBAL_DEFINES += \
    ENABLE_UART1=1 \
    ENABLE_SDRAM=1 \
    USE_HSE_XTAL=1 \
    SDRAM_BASE=$(SDRAM_BASE) \
    SDRAM_SIZE=$(SDRAM_SIZE) \
    PLL_M_VALUE=8 \
    PLL_N_VALUE=336 \
    PLL_P_VALUE=2 \
\
    PKTBUF_POOL_SIZE=64

# Scrolling takes 9ms out of the sdram
GLOBAL_DEFINES += GFXCONSOLE_DEFERRED=1

# The filesystem unit tests need about 2.5KB of stack
GLOBAL_DEFINES += SHELL_STACK_SIZE=4096

MODULE_SRCS += \
    $(LOCAL_DIR)/init.c \
    $(LOCAL_DIR)/lcd.c \
    $(LOCAL_DIR)/usb.c

MODULE_DEPS += \
    lib/gfx \
    dev/usb/class/bulktest \
    platform/stm32f7xx/ltdc \
    platform/stm32f7xx/sdmmc

MODULE_WEAK_DEPS += lib/minip

# what lcd.c asks for
GFX_FORMATS += ARGB_8888

include make/module.mk

