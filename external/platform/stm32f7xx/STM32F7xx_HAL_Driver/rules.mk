LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

GLOBAL_INCLUDES += $(LOCAL_DIR)/Inc

# makes stm32f7xx.h include the HAL
GLOBAL_DEFINES += USE_HAL_DRIVER=1

MODULE_DEPS += platform/stm32f7xx/CMSIS

MODULE_SRCS += \
    $(LOCAL_DIR)/lk_hal.c \
\
    $(LOCAL_DIR)/Src/stm32f7xx_hal.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_cortex.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_dma.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_eth.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_flash.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_flash_ex.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_gpio.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_ltdc.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_pcd.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_pcd_ex.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_pwr.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_pwr_ex.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_qspi.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_rcc.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_rcc_ex.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_rng.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_sdram.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_spi.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_sram.c \
    $(LOCAL_DIR)/Src/stm32f7xx_hal_uart.c \
    $(LOCAL_DIR)/Src/stm32f7xx_ll_fmc.c \
    $(LOCAL_DIR)/Src/stm32f7xx_ll_usb.c

MODULE_COMPILEFLAGS += -Wno-error -Wno-shadow

include make/module.mk

