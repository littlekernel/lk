/*
 * Copyright (c) 2015 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <dev/usb/class/bulktest.h>

#include <lk/debug.h>
#include <lk/trace.h>
#include <lk/err.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <lk/list.h>
#include <dev/usbc.h>
#include <dev/usb.h>
#include <lk/init.h>

/* A simple test device with one bulk endpoint in each direction, and two modes:
 *
 * source/sink: endless transfers of a fixed pattern in, and everything sent out is dropped.
 * loopback: each transfer out comes back in, one at a time.
 *
 * Vendor requests to the interface or the device:
 *   0x5b out       fill the control buffer
 *   0x5c in        read the control buffer back (these two are what the Linux usbtest driver uses)
 *   0x60 no data   select the mode in wValue, with receive transfers of wIndex bytes (0: the default)
 */

#define LOCAL_TRACE 0

#define W(w) (w & 0xff), (w >> 8)
#define W3(w) (w & 0xff), ((w >> 8) & 0xff), ((w >> 16) & 0xff)

#define REQ_CONTROL_WRITE 0x5b
#define REQ_CONTROL_READ  0x5c
#define REQ_SET_MODE      0x60

enum {
    MODE_SOURCE_SINK = 0,
    MODE_LOOPBACK = 1,
};

#define TRANSFER_SIZE 512

static struct {
    uint mode;
    size_t rx_size;
    ep_t epin, epout;

    usbc_transfer_t rx;
    usbc_transfer_t tx;
    uint8_t rx_buf[TRANSFER_SIZE];
    uint8_t tx_buf[TRANSFER_SIZE];

    uint8_t control_buf[256];
} bulktest;

static status_t ep_cb_rx(ep_t endpoint, usbc_transfer_t *t);
static status_t ep_cb_tx(ep_t endpoint, usbc_transfer_t *t);

static void queue_rx(void) {
    bulktest.rx = (usbc_transfer_t) {
        .callback = &ep_cb_rx,
        .buf = bulktest.rx_buf,
        .buflen = bulktest.rx_size,
    };
    usbc_queue_rx(bulktest.epout, &bulktest.rx);
}

static void queue_tx(void *buf, size_t len) {
    bulktest.tx = (usbc_transfer_t) {
        .callback = &ep_cb_tx,
        .buf = buf,
        .buflen = len,
    };
    usbc_queue_tx(bulktest.epin, &bulktest.tx);
}

static void start_mode(void) {
    queue_rx();
    if (bulktest.mode == MODE_SOURCE_SINK) {
        for (uint i = 0; i < sizeof(bulktest.tx_buf); i++) {
            bulktest.tx_buf[i] = ~i;
        }
        queue_tx(bulktest.tx_buf, sizeof(bulktest.tx_buf));
    }
}

static status_t ep_cb_rx(ep_t endpoint, usbc_transfer_t *t) {
#if LOCAL_TRACE
    LTRACEF("ep %u transfer %p\n", endpoint, t);
    usbc_dump_transfer(t);

    if (t->result >= 0) {
        hexdump8(t->buf, t->bufpos);
    }
#endif

    if (t->result == ERR_CANCELLED) {
        return NO_ERROR;
    }

    if (bulktest.mode == MODE_LOOPBACK) {
        queue_tx(bulktest.rx_buf, t->bufpos);
    } else {
        queue_rx();
    }

    return NO_ERROR;
}

static status_t ep_cb_tx(ep_t endpoint, usbc_transfer_t *t) {
#if LOCAL_TRACE
    LTRACEF("ep %u transfer %p\n", endpoint, t);
    usbc_dump_transfer(t);
#endif

    if (t->result < 0) {
        return NO_ERROR;
    }

    if (bulktest.mode == MODE_LOOPBACK) {
        queue_rx();
    } else {
        queue_tx(bulktest.tx_buf, sizeof(bulktest.tx_buf));
    }

    return NO_ERROR;
}

static void handle_setup(const struct usb_setup_packet *setup) {
    if ((setup->request_type & TYPE_MASK) != TYPE_VENDOR) {
        return;
    }

    const bool in = (setup->request_type & DIR_MASK) == DIR_IN;
    if (setup->request == REQ_CONTROL_WRITE && !in && setup->length > 0 &&
            setup->length <= sizeof(bulktest.control_buf)) {
        usbc_ep0_recv(bulktest.control_buf, setup->length, NULL);
        usbc_ep0_ack();
    } else if (setup->request == REQ_CONTROL_READ && in) {
        usbc_ep0_send(bulktest.control_buf, sizeof(bulktest.control_buf), setup->length);
    } else if (setup->request == REQ_SET_MODE && !in && setup->length == 0 &&
               setup->value <= MODE_LOOPBACK && setup->index <= TRANSFER_SIZE) {
        usbc_flush_ep(bulktest.epout);
        usbc_flush_ep(bulktest.epin | 0x80);
        bulktest.mode = setup->value;
        bulktest.rx_size = setup->index ? setup->index : TRANSFER_SIZE;
        start_mode();
        usbc_ep0_ack();
    } else {
        usbc_ep0_stall();
    }
}

static status_t bulktest_usb_cb(void *cookie, usb_callback_op_t op, const union usb_callback_args *args) {
    LTRACEF("cookie %p, op %u, args %p\n", cookie, op, args);

    if (op == USB_CB_ONLINE) {
        usbc_setup_endpoint(bulktest.epin, USB_IN, 0x40, USB_BULK);
        usbc_setup_endpoint(bulktest.epout, USB_OUT, 0x40, USB_BULK);

        bulktest.mode = MODE_SOURCE_SINK;
        bulktest.rx_size = TRANSFER_SIZE;
        start_mode();
    } else if (op == USB_CB_SETUP_MSG) {
        handle_setup(args->setup);
    }
    return NO_ERROR;
}

status_t usb_class_bulktest_init(uint interface_num, ep_t epin, ep_t epout) {
    LTRACEF("epin %u, epout %u\n", epin, epout);

    /* build a descriptor for it */
    uint8_t if_descriptor[] = {
        0x09,           /* length */
        INTERFACE,      /* type */
        interface_num,  /* interface num */
        0x00,           /* alternates */
        0x02,           /* endpoint count */
        0xff,           /* interface class */
        0xff,           /* interface subclass */
        0x00,           /* interface protocol */
        0x00,           /* string index */

        /* endpoint 1 IN */
        0x07,           /* length */
        ENDPOINT,       /* type */
        epin | 0x80,    /* address: 1 IN */
        0x02,           /* type: bulk */
        W(64),          /* max packet size: 64 */
        00,             /* interval */

        /* endpoint 1 OUT */
        0x07,           /* length */
        ENDPOINT,       /* type */
        epout,          /* address: 1 OUT */
        0x02,           /* type: bulk */
        W(64),          /* max packet size: 64 */
        00,             /* interval */
    };

    usb_append_interface_lowspeed(if_descriptor, sizeof(if_descriptor));
    usb_append_interface_highspeed(if_descriptor, sizeof(if_descriptor));

    bulktest.epin = epin;
    bulktest.epout = epout;

    usb_register_callback(&bulktest_usb_cb, NULL);

    return NO_ERROR;
}

