/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lk/compiler.h>

/* The peripheral interrupt handlers in the vector table (vectab.c). Each has a weak default
 * that panics; a driver overrides one by defining it. A C++ driver has to see these
 * declarations: without C linkage its handler is an unrelated function, which links fine and
 * leaves the default in the table. */

__BEGIN_CDECLS

void stm32_WWDG_IRQ(void);
void stm32_PVD_IRQ(void);
void stm32_TAMP_STAMP_IRQ(void);
void stm32_RTC_WKUP_IRQ(void);
void stm32_FLASH_IRQ(void);
void stm32_RCC_IRQ(void);
void stm32_EXTI0_IRQ(void);
void stm32_EXTI1_IRQ(void);
void stm32_EXTI2_IRQ(void);
void stm32_EXTI3_IRQ(void);
void stm32_EXTI4_IRQ(void);
void stm32_DMA1_Stream0_IRQ(void);
void stm32_DMA1_Stream1_IRQ(void);
void stm32_DMA1_Stream2_IRQ(void);
void stm32_DMA1_Stream3_IRQ(void);
void stm32_DMA1_Stream4_IRQ(void);
void stm32_DMA1_Stream5_IRQ(void);
void stm32_DMA1_Stream6_IRQ(void);
void stm32_ADC_IRQ(void);
void stm32_CAN1_TX_IRQ(void);
void stm32_CAN1_RX0_IRQ(void);
void stm32_CAN1_RX1_IRQ(void);
void stm32_CAN1_SCE_IRQ(void);
void stm32_EXTI9_5_IRQ(void);
void stm32_TIM1_BRK_TIM9_IRQ(void);
void stm32_TIM1_UP_TIM10_IRQ(void);
void stm32_TIM1_TRG_COM_TIM11_IRQ(void);
void stm32_TIM1_CC_IRQ(void);
void stm32_TIM2_IRQ(void);
void stm32_TIM3_IRQ(void);
void stm32_TIM4_IRQ(void);
void stm32_I2C1_EV_IRQ(void);
void stm32_I2C1_ER_IRQ(void);
void stm32_I2C2_EV_IRQ(void);
void stm32_I2C2_ER_IRQ(void);
void stm32_SPI1_IRQ(void);
void stm32_SPI2_IRQ(void);
void stm32_USART1_IRQ(void);
void stm32_USART2_IRQ(void);
void stm32_USART3_IRQ(void);
void stm32_EXTI15_10_IRQ(void);
void stm32_RTC_Alarm_IRQ(void);
void stm32_OTG_FS_WKUP_IRQ(void);
void stm32_TIM8_BRK_TIM12_IRQ(void);
void stm32_TIM8_UP_TIM13_IRQ(void);
void stm32_TIM8_TRG_COM_TIM14_IRQ(void);
void stm32_TIM8_CC_IRQ(void);
void stm32_DMA1_Stream7_IRQ(void);
void stm32_FSMC_IRQ(void);
void stm32_SDIO_IRQ(void);
void stm32_TIM5_IRQ(void);
void stm32_SPI3_IRQ(void);
void stm32_UART4_IRQ(void);
void stm32_UART5_IRQ(void);
void stm32_TIM6_DAC_IRQ(void);
void stm32_TIM7_IRQ(void);
void stm32_DMA2_Stream0_IRQ(void);
void stm32_DMA2_Stream1_IRQ(void);
void stm32_DMA2_Stream2_IRQ(void);
void stm32_DMA2_Stream3_IRQ(void);
void stm32_DMA2_Stream4_IRQ(void);
void stm32_ETH_IRQ(void);
void stm32_ETH_WKUP_IRQ(void);
void stm32_CAN2_TX_IRQ(void);
void stm32_CAN2_RX0_IRQ(void);
void stm32_CAN2_RX1_IRQ(void);
void stm32_CAN2_SCE_IRQ(void);
void stm32_OTG_FS_IRQ(void);
void stm32_DMA2_Stream5_IRQ(void);
void stm32_DMA2_Stream6_IRQ(void);
void stm32_DMA2_Stream7_IRQ(void);
void stm32_USART6_IRQ(void);
void stm32_I2C3_EV_IRQ(void);
void stm32_I2C3_ER_IRQ(void);
void stm32_OTG_HS_EP1_OUT_IRQ(void);
void stm32_OTG_HS_EP1_IN_IRQ(void);
void stm32_OTG_HS_WKUP_IRQ(void);
void stm32_OTG_HS_IRQ(void);
void stm32_DCMI_IRQ(void);
void stm32_CRYP_IRQ(void);
void stm32_HASH_RNG_IRQ(void);
void stm32_FMC_IRQ(void);
void stm32_SDMMC1_IRQ(void);
void stm32_RNG_IRQ(void);
void stm32_FPU_IRQ(void);
void stm32_UART7_IRQ(void);
void stm32_UART8_IRQ(void);
void stm32_SPI4_IRQ(void);
void stm32_SPI5_IRQ(void);
void stm32_SPI6_IRQ(void);
void stm32_SAI1_IRQ(void);
void stm32_LTDC_IRQ(void);
void stm32_LTDC_ER_IRQ(void);
void stm32_DMA2D_IRQ(void);
void stm32_SAI2_IRQ(void);
void stm32_QUADSPI_IRQ(void);
void stm32_LPTIM1_IRQ(void);
void stm32_CEC_IRQ(void);
void stm32_I2C4_EV_IRQ(void);
void stm32_I2C4_ER_IRQ(void);
void stm32_SPDIF_RX_IRQ(void);

__END_CDECLS
