/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

// Memory and irq layout of the ESWIN EIC7700X, from the EIC7700X TRM and the
// device tree U-Boot hands us. Everything below 2GB is MCPU internals and
// peripherals, DRAM starts at 2GB.

#define MEMORY_BASE_PHYS     (0x80000000UL)
// up to 32 GB of ram
#define MEMORY_APERTURE_SIZE (32ULL * 1024 * 1024 * 1024)

// map all of 0-2GB into kernel space in one shot
#define PERIPHERAL_BASE_PHYS (0)
#define PERIPHERAL_BASE_SIZE (0x80000000UL) // 2GB

// use the giant mapping at the bottom of the kernel as our peripheral space
#define PERIPHERAL_BASE_VIRT (KERNEL_ASPACE_BASE + PERIPHERAL_BASE_PHYS)

// interrupts (PLIC source ids)
#define IRQ_UART0       100
#define IRQ_UART1       101
#define IRQ_UART2       102
#define IRQ_MSHC0       79  // eMMC
#define IRQ_MSHC1       81  // SD slot
#define IRQ_MSHC2       83  // SDIO slot
#define NUM_IRQS        520

// addresses of some peripherals
#define CLINT_BASE          0x02000000
#define L3_CACHE_BASE       0x02010000 // SiFive L3 cache controller
#define L3_CACHE_BASE_VIRT  (PERIPHERAL_BASE_VIRT + L3_CACHE_BASE)
#define CLINT_BASE_VIRT     (PERIPHERAL_BASE_VIRT + CLINT_BASE)
// SiFive style L3 cache controller: flushing a line by physical address is how memory
// is made visible to DMA masters, which do not snoop the cpu caches
#define CCACHE_BASE         0x02010000
#define CCACHE_BASE_VIRT    (PERIPHERAL_BASE_VIRT + CCACHE_BASE)
#define CCACHE_FLUSH64      0x200   // write a physical address: write back + invalidate its line
#define CCACHE_LINE_SIZE    64
#define PLIC_BASE           0x0c000000
#define PLIC_BASE_VIRT      (PERIPHERAL_BASE_VIRT + PLIC_BASE)
// DesignWare 16550, 4 byte register stride, 200MHz reference clock
#define UART0_BASE          0x50900000
#define UART0_BASE_VIRT     (PERIPHERAL_BASE_VIRT + UART0_BASE)
#define UART1_BASE          0x50910000
#define UART2_BASE          0x50920000
#define DRAM_BASE           MEMORY_BASE_PHYS
#define DRAM_BASE_VIRT      (PERIPHERAL_BASE_VIRT + DRAM_BASE)

// DesignWare DWC_mshc SD host controllers: mshc0 drives the eMMC, mshc1 the SD slot,
// mshc2 the SDIO slot (TRM part 2 chapter 4; bases from the device tree)
#define MSHC0_BASE          0x50450000
#define MSHC1_BASE          0x50460000
#define MSHC2_BASE          0x50470000
#define MSHC_BASE_VIRT(n)   (PERIPHERAL_BASE_VIRT + MSHC0_BASE + (n) * 0x10000)

// high speed peripheral top CSR block: per controller clock and power handshake
// registers (TRM part 2 sections 4.2.5 and 4.3.5)
#define HSP_CSR_BASE        0x50440000
#define HSP_CSR_BASE_VIRT   (PERIPHERAL_BASE_VIRT + HSP_CSR_BASE)
#define HSP_MSHC_INT_STATUS(n) (0x508 + (n) * 0x100) // [28] card clk, [16] bclk, [8] aclk, [0] tmclk stable
#define HSP_MSHC_PWR_CTRL(n)   (0x50c + (n) * 0x100) // [0] host regulator voltage stable
#define HSP_MSHC_CLK_SEL(n)    (0x510 + (n) * 0x100)

// system clock and reset generator (TRM part 1 sections 3.4 and 3.5)
#define SYSCRG_BASE         0x51828000
#define SYSCRG_BASE_VIRT    (PERIPHERAL_BASE_VIRT + SYSCRG_BASE)
// mshc core clock: [16] gate enable, [15:4] one based divisor, [0] root select
// 0 = 400 MHz spll0_fout3, 1 = 416 MHz spll2_fout3
#define SYSCRG_MSHC_CORECLK_CTRL(n) (0x160 + (n) * 4)
#define SYSCRG_MSHC_CORECLK_EN      (1u << 16)
#define SYSCRG_MSHC_CORECLK_DIV_SHIFT 4
#define SYSCRG_MSHC_CORECLK_DIV_MASK  (0xfffu << 4)
#define SYSCRG_MSHC_CORECLK_SEL_416M  (1u << 0)
#define SYSCRG_MSHC_ROOT0_HZ        400000000
#define SYSCRG_MSHC_ROOT1_HZ        416000000
// high speed peripheral resets, active low
#define SYSCRG_HSPDMA_RST_CTRL      0x41c
#define SYSCRG_HSP_EMMC_ARSTN       (1u << 23)
#define SYSCRG_HSP_SD0_ARSTN        (1u << 22)
#define SYSCRG_HSP_SD1_ARSTN        (1u << 21)
#define SYSCRG_HSP_DMA_PRSTN        (1u << 20)
#define SYSCRG_HSP_EMMC_PRSTN       (1u << 19)
#define SYSCRG_HSP_SD0_PRSTN        (1u << 18)
#define SYSCRG_HSP_SD1_PRSTN        (1u << 17)
#define SYSCRG_MSHC_TXRX_RSTN(n)    (1u << (6 + (n)))
#define SYSCRG_MSHC_PHY_RSTN(n)     (1u << (3 + (n)))
