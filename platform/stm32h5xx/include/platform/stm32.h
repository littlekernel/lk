/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lk/compiler.h>

__BEGIN_CDECLS

void stm32_debug_early_init(void);
void stm32_debug_init(void);
void stm32_gpio_early_init(void);

__END_CDECLS
