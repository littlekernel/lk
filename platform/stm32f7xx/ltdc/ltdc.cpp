/*
 * Copyright (c) 2027 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

// The LTDC display controller (RM0385 chapter 18): one layer that covers the whole panel.
//
// It reads the framebuffer behind the cache. Nothing in here deals with that past the first
// clear, since gfx_flush() cleans the cache over what it is told to flush.

#include <platform/ltdc.h>

#include <arch/defines.h>
#include <arch/ops.h>
#include <assert.h>
#include <kernel/novm.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <platform/stm32.h>
#include <stdlib.h>
#include <string.h>

namespace {

struct {
    void *framebuffer;
    uint width, height;
    uint bytes_per_pixel;
    display_format format;
} display;

void start_pixel_clock(const stm32_ltdc_config_t &config) {
    RCC->CR &= ~RCC_CR_PLLSAION;
    while (RCC->CR & RCC_CR_PLLSAIRDY)
        ;

    RCC->PLLSAICFGR = (RCC->PLLSAICFGR & ~(RCC_PLLSAICFGR_PLLSAIN | RCC_PLLSAICFGR_PLLSAIR)) |
                      static_cast<uint32_t>(config.pllsai_n) << RCC_PLLSAICFGR_PLLSAIN_Pos |
                      static_cast<uint32_t>(config.pllsai_r) << RCC_PLLSAICFGR_PLLSAIR_Pos;

    uint32_t div = 0; // by 2, and twice that for each step
    while ((2u << div) < config.pllsai_div) div++;
    RCC->DCKCFGR1 = (RCC->DCKCFGR1 & ~RCC_DCKCFGR1_PLLSAIDIVR) | div << RCC_DCKCFGR1_PLLSAIDIVR_Pos;

    RCC->CR |= RCC_CR_PLLSAION;
    while (!(RCC->CR & RCC_CR_PLLSAIRDY))
        ;
}

} // namespace

status_t stm32_ltdc_init(const stm32_ltdc_config_t *_config) {
    const stm32_ltdc_config_t &config = *_config;
    DEBUG_ASSERT(!display.framebuffer);
    DEBUG_ASSERT(config.pllsai_n >= 100 && config.pllsai_n <= 432);
    DEBUG_ASSERT(config.pllsai_r >= 2 && config.pllsai_r <= 7);

    uint32_t pixel_format;
    switch (config.format) {
        case DISPLAY_FORMAT_RGB_565:
            pixel_format = 2;
            display.bytes_per_pixel = 2;
            break;
        case DISPLAY_FORMAT_RGB_x888:
        case DISPLAY_FORMAT_ARGB_8888:
            pixel_format = 0;
            display.bytes_per_pixel = 4;
            break;
        default:
            return ERR_NOT_SUPPORTED;
    }
    display.format = config.format;
    display.width = config.width;
    display.height = config.height;

    const uint32_t rowbytes = display.width * display.bytes_per_pixel;
    const size_t size = rowbytes * display.height;
    void *framebuffer = novm_alloc_pages(PAGE_ALIGN(size) / PAGE_SIZE, NOVM_ARENA_SECONDARY);
    if (!framebuffer) return ERR_NO_MEMORY;
    memset(framebuffer, 0, size);
    arch_clean_cache_range(reinterpret_cast<addr_t>(framebuffer), size);

    start_pixel_clock(config);
    target_ltdc_gpio_init();

    RCC->APB2ENR |= RCC_APB2ENR_LTDCEN;
    (void)RCC->APB2ENR;
    RCC->APB2RSTR |= RCC_APB2RSTR_LTDCRST;
    RCC->APB2RSTR &= ~RCC_APB2RSTR_LTDCRST;

    // All of these count from the start of the sync pulse, and are the last one of their kind. The
    // vertical ones are in the low half.
    uint32_t h = config.hsync - 1u;
    uint32_t v = config.vsync - 1u;
    LTDC->SSCR = h << 16 | v;
    h += config.hbp;
    v += config.vbp;
    LTDC->BPCR = h << 16 | v;
    const uint32_t h_start = h + 1;
    const uint32_t v_start = v + 1;
    h += config.width;
    v += config.height;
    LTDC->AWCR = h << 16 | v;
    LTDC_Layer1->WHPCR = h << 16 | h_start;
    LTDC_Layer1->WVPCR = v << 16 | v_start;
    h += config.hfp;
    v += config.vfp;
    LTDC->TWCR = h << 16 | v;
    LTDC->BCCR = 0;

    // Opaque: the constant alpha of 1 for the layer, and 1 minus that for what is behind it.
    LTDC_Layer1->CACR = 255;
    LTDC_Layer1->BFCR = 4u << LTDC_LxBFCR_BF1_Pos | 5u << LTDC_LxBFCR_BF2_Pos;
    LTDC_Layer1->PFCR = pixel_format;
    LTDC_Layer1->CFBAR = reinterpret_cast<uintptr_t>(framebuffer);
    LTDC_Layer1->CFBLR = rowbytes << LTDC_LxCFBLR_CFBP_Pos | (rowbytes + 3);
    LTDC_Layer1->CFBLNR = config.height;
    LTDC_Layer1->CR = LTDC_LxCR_LEN;
    LTDC->SRCR = LTDC_SRCR_IMR;

    LTDC->GCR |= LTDC_GCR_LTDCEN;

    display.framebuffer = framebuffer;
    return NO_ERROR;
}

// -------- dev/display.h --------

status_t display_get_framebuffer(struct display_framebuffer *fb) {
    if (!display.framebuffer) return ERR_NOT_FOUND;

    fb->format = display.format;
    fb->image.format = display.format == DISPLAY_FORMAT_RGB_565     ? IMAGE_FORMAT_RGB_565
                       : display.format == DISPLAY_FORMAT_ARGB_8888 ? IMAGE_FORMAT_ARGB_8888
                                                                    : IMAGE_FORMAT_RGB_x888;
    fb->image.pixels = display.framebuffer;
    fb->image.width = display.width;
    fb->image.height = display.height;
    fb->image.stride = display.width;
    fb->image.rowbytes = display.width * display.bytes_per_pixel;
    fb->flush = nullptr;
    return NO_ERROR;
}

status_t display_get_info(struct display_info *info) {
    if (!display.framebuffer) return ERR_NOT_FOUND;

    info->format = display.format;
    info->width = display.width;
    info->height = display.height;
    return NO_ERROR;
}

status_t display_present(struct display_image *image, uint starty, uint endy) {
    return ERR_NOT_SUPPORTED;
}
