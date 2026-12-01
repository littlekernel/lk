/*
 * Copyright (c) 2009 Corey Tabaka
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <platform/keyboard.h>

#include "platform_p.h"
#include <arch/x86.h>
#include <kernel/thread.h>
#include <lib/cbuf.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <lk/reg.h>
#include <lk/trace.h>
#include <platform.h>
#include <platform/interrupts.h>
#include <platform/pc.h>
#include <platform/pc/kbd_decode.h>
#include <platform/timer.h>
#include <platform/vga_console.h>
#include <sys/types.h>

static inline int i8042_read_data(void) {
    return inp(I8042_DATA_REG);
}

static inline int i8042_read_status(void) {
    return inp(I8042_STATUS_REG);
}

static inline void i8042_write_data(int val) {
    outp(I8042_DATA_REG, val);
}

static inline void i8042_write_command(int val) {
    outp(I8042_COMMAND_REG, val);
}

/*
 * timeout in milliseconds
 */
#define I8042_CTL_TIMEOUT 500

/*
 * status register bits
 */
#define I8042_STR_PARITY  0x80
#define I8042_STR_TIMEOUT 0x40
#define I8042_STR_AUXDATA 0x20
#define I8042_STR_KEYLOCK 0x10
#define I8042_STR_CMDDAT  0x08
#define I8042_STR_MUXERR  0x04
#define I8042_STR_IBF     0x02
#define I8042_STR_OBF     0x01

/*
 * control register bits
 */
#define I8042_CTR_KBDINT   0x01
#define I8042_CTR_AUXINT   0x02
#define I8042_CTR_IGNKEYLK 0x08
#define I8042_CTR_KBDDIS   0x10
#define I8042_CTR_AUXDIS   0x20
#define I8042_CTR_XLATE    0x40

/*
 * commands
 */
#define I8042_CMD_CTL_RCTR 0x0120
#define I8042_CMD_CTL_WCTR 0x1060
#define I8042_CMD_CTL_TEST 0x01aa

#define I8042_CMD_KBD_DIS  0x00ad
#define I8042_CMD_KBD_EN   0x00ae
#define I8042_CMD_KBD_TEST 0x01ab
#define I8042_CMD_KBD_MODE 0x01f0

/*
 * used for flushing buffers. the i8042 internal buffer shoudn't exceed this.
 */
#define I8042_BUFFER_LENGTH 32

static inline void delay(lk_time_t delay) {
    lk_time_t start = current_time();

    while (start + delay > current_time());
}

static cbuf_t *key_buf;
static bool keyboard_present;

// decoder state, shared by the interrupt and the polled path; only one runs at a time
static struct pc_kbd kbd;

// the rest of a sequence the polled path has handed out a byte of
static char poll_pending[PC_KBD_MAX_SEQ];
static size_t poll_len;
static size_t poll_pos;

static int i8042_wait_read(void) {
    int i = 0;
    while ((~i8042_read_status() & I8042_STR_OBF) && (i < I8042_CTL_TIMEOUT)) {
        delay(1);
        i++;
    }
    return -(i == I8042_CTL_TIMEOUT);
}

static int i8042_wait_write(void) {
    int i = 0;
    while ((i8042_read_status() & I8042_STR_IBF) && (i < I8042_CTL_TIMEOUT)) {
        delay(1);
        i++;
    }
    return -(i == I8042_CTL_TIMEOUT);
}

static int i8042_flush(void) {
    unsigned char data __UNUSED;
    int i = 0;

    // enter_critical_section();

    while ((i8042_read_status() & I8042_STR_OBF) && (i++ < I8042_BUFFER_LENGTH)) {
        delay(1);
        data = i8042_read_data();
    }

    // exit_critical_section();

    return i;
}

static int i8042_command(uint8_t *param, int command) {
    int retval = 0, i = 0;

    // enter_critical_section();

    retval = i8042_wait_write();
    if (!retval) {
        i8042_write_command(command & 0xff);
    }

    if (!retval) {
        for (i = 0; i < ((command >> 12) & 0xf); i++) {
            if ((retval = i8042_wait_write())) {
                break;
            }

            i8042_write_data(param[i]);
        }
    }

    if (!retval) {
        for (i = 0; i < ((command >> 8) & 0xf); i++) {
            if ((retval = i8042_wait_read())) {
                break;
            }

            if (i8042_read_status() & I8042_STR_AUXDATA) {
                param[i] = ~i8042_read_data();
            } else {
                param[i] = i8042_read_data();
            }
        }
    }

    // exit_critical_section();

    return retval;
}

static enum handler_return i8042_interrupt(void *arg) {
    uint8_t str, data = 0;
    bool resched = false;

    // enter_critical_section();
    str = i8042_read_status();
    if (str & I8042_STR_OBF) {
        data = i8042_read_data();
    }
    // exit_critical_section();

    if ((str & I8042_STR_OBF) && !(str & I8042_STR_AUXDATA)) { // not the mouse's
        char seq[PC_KBD_MAX_SEQ];
        const size_t n = pc_kbd_decode(&kbd, data, seq);
        // a whole sequence or nothing, so a full buffer never leaves half an escape sequence
        if (n > 0 && cbuf_space_avail(key_buf) >= n) {
            cbuf_write(key_buf, seq, n, false);
            pc_console_input_source(true);
        }
        resched = true;
    }

    return resched ? INT_RESCHEDULE : INT_NO_RESCHEDULE;
}

int platform_read_key(char *c) {
    ssize_t len;

    len = cbuf_read_char(key_buf, c, true);
    return len;
}

int platform_poll_key(char *c) {
    if (!keyboard_present) {
        return ERR_NOT_READY;
    }
    if (poll_pos < poll_len) {
        *c = poll_pending[poll_pos++];
        return 0;
    }
    const uint8_t str = i8042_read_status();
    if (!(str & I8042_STR_OBF)) {
        return ERR_NOT_READY;
    }
    const uint8_t data = i8042_read_data();
    if (str & I8042_STR_AUXDATA) {
        return ERR_NOT_READY; // mouse
    }
    poll_len = pc_kbd_decode(&kbd, data, poll_pending);
    poll_pos = 0;
    if (poll_len == 0) {
        return ERR_NOT_READY;
    }
    *c = poll_pending[poll_pos++];
    return 0;
}

void platform_i8042_keyboard_reset(void) {
    /*
     * Drain pending output bytes first so stale keyboard data does not
     * interfere with command sequencing on controllers that multiplex data.
     */
    for (uint i = 0; i < I8042_BUFFER_LENGTH; ++i) {
        if ((i8042_read_status() & I8042_STR_OBF) == 0) {
            break;
        }
        (void)i8042_read_data();
    }

    /*
     * Wait for input buffer empty (controller ready), then issue 0xFE,
     * the i8042 "pulse CPU reset" command used on classic PC-compatible
     * systems. If the controller never becomes ready, fall through.
     */
    for (uint i = 0; i < 100000; ++i) {
        if ((i8042_read_status() & I8042_STR_IBF) == 0) {
            i8042_write_command(0xfe);
            break;
        }
    }
}

void platform_init_keyboard(cbuf_t *buffer) {
    uint8_t ctr;

    key_buf = buffer;

    i8042_flush();

    ctr = 0;
    if (i8042_command(&ctr, I8042_CMD_CTL_RCTR)) {
        dprintf(SPEW, "Failed to read CTR while initializing i8042\n");
        return;
    }

    // turn on translation
    ctr |= I8042_CTR_XLATE;

    // enable keyboard and keyboard irq
    ctr &= ~I8042_CTR_KBDDIS;
    ctr |= I8042_CTR_KBDINT;

    if (i8042_command(&ctr, I8042_CMD_CTL_WCTR)) {
        dprintf(SPEW, "Failed to write CTR while initializing i8042\n");
        return;
    }

    keyboard_present = true;
    register_int_handler(INT_KEYBOARD, &i8042_interrupt, NULL);
    unmask_interrupt(INT_KEYBOARD);

    i8042_interrupt(NULL);
}
