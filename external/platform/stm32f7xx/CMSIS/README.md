ST CMSIS device headers for the STM32F7 family, trimmed to the STM32F745, F746
and F756.

Imported unmodified from
https://github.com/STMicroelectronics/cmsis-device-f7 at tag **v1.2.11**. The
startup files and `system_stm32f7xx.c` are not imported: LK has its own vector
table in `platform/stm32f7xx/vectab.c`, and `platform/stm32f7xx/init.c` provides
`SystemInit()` and `SystemCoreClock`.

`stm32f7xx.h` includes the ST HAL when `USE_HAL_DRIVER` is defined, which
`../STM32F7xx_HAL_Driver/rules.mk` does.

To re-import, drop the new stock files over `inc/` and update this file. The HAL
next door is from 2015, so compare the generated code of a project before and
after: the headers have corrected register bit definitions over time.
