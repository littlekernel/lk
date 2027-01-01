/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

/* TCP unit tests. The happy paths run over plain loopback (127.0.0.1) so
 * they work on NIC-less targets; the fault runs push both endpoints of a
 * connection through the testnetif's drop/duplicate/reorder pipeline, and
 * the injection tests feed hand-built frames straight into the stack.
 * Nothing here waits for a configured interface.
 */

#include <lib/unittest.h>
#include <lib/minip.h>
#include <lib/pktbuf.h>
#include <kernel/thread.h>
#include <platform.h>
#include <lk/err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../minip-internal.h"
#include "testnetif.h"

/* one listen port per test; TIME_WAIT sockets from earlier tests linger */
#define TCP_TEST_PORT_BASE 31000

#define TRANSFER_CHUNK 1000

/* A fast retransmit takes the lost segment plus three behind it to dup-ack.
 * A small pktbuf pool keeps fewer than that in flight, which leaves every
 * loss to the retransmit timer.
 */
static bool can_fast_retransmit(void) {
    return TCP_TX_MAX_PKTBUFS >= 4;
}

/* deterministic pattern both ends can generate */
static void fill_pattern(uint8_t *buf, size_t len, uint32_t seed) {
    for (size_t i = 0; i < len; i++) {
        buf[i] = (uint8_t)(seed + i * 7 + (i >> 8));
    }
}

static bool check_pattern(const uint8_t *buf, size_t len, uint32_t seed) {
    for (size_t i = 0; i < len; i++) {
        if (buf[i] != (uint8_t)(seed + i * 7 + (i >> 8))) {
            return false;
        }
    }
    return true;
}

static ssize_t tcp_read_full(tcp_socket_t *s, uint8_t *buf, size_t len) {
    size_t pos = 0;
    while (pos < len) {
        ssize_t ret = tcp_read(s, buf + pos, len - pos);
        if (ret < 0) {
            return ret;
        }
        pos += ret;
    }
    return pos;
}

/* accepts one connection and echoes until the peer closes */
struct echo_server {
    tcp_socket_t *listener;
    volatile bool accepted;
    volatile bool saw_close;
    thread_t *thread;
};

static int echo_server_worker(void *arg) {
    struct echo_server *srv = (struct echo_server *)arg;

    tcp_socket_t *conn = NULL;
    status_t err = tcp_accept_timeout(srv->listener, &conn, 10000);
    if (err < 0) {
        return err;
    }
    srv->accepted = true;

    uint8_t *buf = malloc(TRANSFER_CHUNK);
    if (!buf) {
        tcp_close(conn);
        return ERR_NO_MEMORY;
    }

    for (;;) {
        ssize_t len = tcp_read(conn, buf, TRANSFER_CHUNK);
        if (len < 0) {
            srv->saw_close = true;
            break;
        }
        if (tcp_write(conn, buf, len) < 0) {
            srv->saw_close = true;
            break;
        }
    }

    free(buf);
    tcp_close(conn);
    return 0;
}

static bool echo_server_start(struct echo_server *srv, uint16_t port) {
    memset(srv, 0, sizeof(*srv));
    if (tcp_open_listen(&srv->listener, port) < 0) {
        return false;
    }
    srv->thread = thread_create("tcp test echo", &echo_server_worker, srv,
                                DEFAULT_PRIORITY, DEFAULT_STACK_SIZE);
    thread_resume(srv->thread);
    return true;
}

static status_t echo_server_finish(struct echo_server *srv) {
    int retcode = -1;
    status_t err = thread_join(srv->thread, &retcode, 10000);
    tcp_close(srv->listener);
    if (err < 0) {
        return err;
    }
    return retcode;
}

/* write a chunk, read the echo back, compare; repeat to total bytes */
static bool echo_transfer(tcp_socket_t *sock, size_t total, size_t chunk, uint32_t seed) {
    uint8_t *txbuf = malloc(chunk);
    uint8_t *rxbuf = malloc(chunk);
    if (!txbuf || !rxbuf) {
        free(txbuf);
        free(rxbuf);
        return false;
    }

    bool ok = true;
    size_t pos = 0;
    while (pos < total && ok) {
        size_t n = MIN(chunk, total - pos);
        fill_pattern(txbuf, n, seed + pos);

        if (tcp_write(sock, txbuf, n) != (ssize_t)n) {
            ok = false;
            break;
        }
        if (tcp_read_full(sock, rxbuf, n) != (ssize_t)n) {
            ok = false;
            break;
        }
        if (!check_pattern(rxbuf, n, seed + pos)) {
            ok = false;
            break;
        }
        pos += n;
    }

    free(txbuf);
    free(rxbuf);
    return ok;
}

static bool loopback_echo_large(void) {
    BEGIN_TEST;

    struct echo_server srv;
    ASSERT_TRUE(echo_server_start(&srv, TCP_TEST_PORT_BASE + 0), "");

    tcp_socket_t *sock = NULL;
    ASSERT_EQ(NO_ERROR, tcp_connect(&sock, IPV4(127, 0, 0, 1), TCP_TEST_PORT_BASE + 0), "");

    /* bidirectional transfer spanning many segments and window updates */
    EXPECT_TRUE(echo_transfer(sock, 64 * 1024, TRANSFER_CHUNK, 0x1234), "echoed data should match");

    EXPECT_EQ(NO_ERROR, tcp_close(sock), "");
    EXPECT_EQ(NO_ERROR, echo_server_finish(&srv), "");
    EXPECT_TRUE(srv.saw_close, "server should see the close");

    END_TEST;
}

static bool loopback_small_writes(void) {
    BEGIN_TEST;

    struct echo_server srv;
    ASSERT_TRUE(echo_server_start(&srv, TCP_TEST_PORT_BASE + 1), "");

    tcp_socket_t *sock = NULL;
    ASSERT_EQ(NO_ERROR, tcp_connect(&sock, IPV4(127, 0, 0, 1), TCP_TEST_PORT_BASE + 1), "");

    /* a stream of tiny writes exercises tail coalescing on both queues */
    static uint8_t pattern[800];
    fill_pattern(pattern, sizeof(pattern), 0x77);
    for (size_t pos = 0; pos < sizeof(pattern); pos += 8) {
        ASSERT_EQ(8, tcp_write(sock, pattern + pos, 8), "");
    }

    static uint8_t rxbuf[800];
    ASSERT_EQ((ssize_t)sizeof(rxbuf), tcp_read_full(sock, rxbuf, sizeof(rxbuf)), "");
    EXPECT_BYTES_EQ(pattern, rxbuf, sizeof(pattern), "echoed data should match");

    EXPECT_EQ(NO_ERROR, tcp_close(sock), "");
    EXPECT_EQ(NO_ERROR, echo_server_finish(&srv), "");

    END_TEST;
}

/* the far side closes first: reads drain, then report the close */
static int close_server_worker(void *arg) {
    tcp_socket_t *listener = (tcp_socket_t *)arg;

    tcp_socket_t *conn = NULL;
    status_t err = tcp_accept_timeout(listener, &conn, 10000);
    if (err < 0) {
        return err;
    }

    static const char msg[] = "parting message";
    tcp_write(conn, msg, sizeof(msg));
    tcp_close(conn);
    return 0;
}

static bool remote_close(void) {
    BEGIN_TEST;

    tcp_socket_t *listener = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&listener, TCP_TEST_PORT_BASE + 2), "");

    thread_t *t = thread_create("tcp test closer", &close_server_worker, listener,
                                DEFAULT_PRIORITY, DEFAULT_STACK_SIZE);
    thread_resume(t);

    tcp_socket_t *sock = NULL;
    ASSERT_EQ(NO_ERROR, tcp_connect(&sock, IPV4(127, 0, 0, 1), TCP_TEST_PORT_BASE + 2), "");

    /* data written before their FIN still arrives... */
    uint8_t buf[32];
    ASSERT_EQ((ssize_t)sizeof("parting message"), tcp_read_full(sock, buf, sizeof("parting message")), "");
    EXPECT_BYTES_EQ((const uint8_t *)"parting message", buf, sizeof("parting message"), "");

    /* ...and the next read reports the close */
    EXPECT_EQ(ERR_CHANNEL_CLOSED, tcp_read(sock, buf, sizeof(buf)), "");

    EXPECT_EQ(NO_ERROR, tcp_close(sock), "");

    int retcode = -1;
    EXPECT_EQ(NO_ERROR, thread_join(t, &retcode, 10000), "");
    EXPECT_EQ(0, retcode, "");
    tcp_close(listener);

    END_TEST;
}

/* A peer that never reads fills the window and then the tx queue; a timed write gives up,
 * and what it reported as queued is exactly what the peer gets once it does read. */
static bool write_timeout(void) {
    BEGIN_TEST;

    tcp_socket_t *listener = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&listener, TCP_TEST_PORT_BASE + 14), "");
    tcp_socket_t *sock = NULL;
    ASSERT_EQ(NO_ERROR, tcp_connect(&sock, IPV4(127, 0, 0, 1), TCP_TEST_PORT_BASE + 14), "");
    tcp_socket_t *peer = NULL;
    ASSERT_EQ(NO_ERROR, tcp_accept_timeout(listener, &peer, 5000), "");

    uint8_t *buf = malloc(1024);
    ASSERT_NONNULL(buf, "");
    fill_pattern(buf, 1024, 7);

    size_t queued = 0;
    ssize_t ret = 0;
    for (int i = 0; i < 1024; i++) {
        ret = tcp_write_timeout(sock, buf, 1024, 50);
        if (ret < 0) {
            break;
        }
        queued += ret;
    }
    EXPECT_EQ(ERR_TIMED_OUT, ret, "a write to a stalled peer times out");
    EXPECT_GT(queued, 0U, "");

    const lk_time_t start = current_time();
    EXPECT_EQ(ERR_TIMED_OUT, tcp_write_timeout(sock, buf, 1024, 0), "no wait at all");
    EXPECT_LT(current_time() - start, 1000U, "");

    size_t got = 0;
    while (got < queued) {
        ssize_t n = tcp_read(peer, buf, MIN(queued - got, (size_t)1024));
        if (n <= 0) {
            break;
        }
        got += n;
    }
    EXPECT_EQ(queued, got, "the peer reads all that was queued");
    EXPECT_EQ(16, tcp_write_timeout(sock, buf, 16, 5000), "there is room again");

    free(buf);
    EXPECT_EQ(NO_ERROR, tcp_close(sock), "");
    EXPECT_EQ(NO_ERROR, tcp_close(peer), "");
    tcp_close(listener);

    END_TEST;
}

/* A referenced socket outlives its close, for a thread that has yet to notice. The refused
 * connection leaves it in CLOSED, where tcp_close() drops the stack's own reference at once. */
static bool ref_across_close(void) {
    BEGIN_TEST;

    tcp_socket_t *sock = NULL;
    EXPECT_LT(tcp_connect(&sock, IPV4(127, 0, 0, 1), TCP_TEST_PORT_BASE + 15), 0, "refused");
    ASSERT_NONNULL(sock, "");

    tcp_socket_ref(sock);
    EXPECT_EQ(NO_ERROR, tcp_close(sock), "");

    uint8_t b = 0;
    EXPECT_EQ(ERR_CHANNEL_CLOSED, tcp_read(sock, &b, 1), "");
    EXPECT_EQ(ERR_CHANNEL_CLOSED, tcp_write(sock, &b, 1), "");
    tcp_socket_unref(sock);

    END_TEST;
}

static bool accept_timeout(void) {
    BEGIN_TEST;

    tcp_socket_t *listener = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&listener, TCP_TEST_PORT_BASE + 3), "");

    tcp_socket_t *conn = NULL;
    lk_time_t start = current_time();
    EXPECT_EQ(ERR_TIMED_OUT, tcp_accept_timeout(listener, &conn, 50), "");
    EXPECT_GE(current_time() - start, 50U, "");

    EXPECT_EQ(NO_ERROR, tcp_close(listener), "");

    END_TEST;
}

static bool duplicate_listen(void) {
    BEGIN_TEST;

    tcp_socket_t *a = NULL;
    tcp_socket_t *b = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&a, TCP_TEST_PORT_BASE + 4), "");
    EXPECT_EQ(ERR_ALREADY_EXISTS, tcp_open_listen(&b, TCP_TEST_PORT_BASE + 4), "");
    EXPECT_EQ(NO_ERROR, tcp_close(a), "");

    /* the port is free again once the listener is gone */
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&b, TCP_TEST_PORT_BASE + 4), "");
    EXPECT_EQ(NO_ERROR, tcp_close(b), "");

    END_TEST;
}

/* --- fault runs over the testnetif ------------------------------------- */

/* connect to our own address on the testnetif, with a helper thread since
 * tcp_connect blocks */
struct connect_result {
    tcp_socket_t *sock;
    uint16_t port;
    status_t err;
};

static int connect_worker(void *arg) {
    struct connect_result *res = (struct connect_result *)arg;
    res->err = tcp_connect(&res->sock, IPV4(10, 99, 0, 1), res->port);
    return 0;
}

static bool syn_retransmit(void) {
    BEGIN_TEST;

    testnetif_get();

    struct echo_server srv;
    ASSERT_TRUE(echo_server_start(&srv, TCP_TEST_PORT_BASE + 5), "");

    /* black-hole the interface so the first SYN vanishes, then heal it and
     * let the retransmit complete the handshake */
    testnetif_faults_t faults = { .drop_every = 1 };
    testnetif_configure(&faults);

    struct connect_result res = { .port = TCP_TEST_PORT_BASE + 5, .err = 1 };
    thread_t *t = thread_create("tcp test connect", &connect_worker, &res,
                                DEFAULT_PRIORITY, DEFAULT_STACK_SIZE);
    thread_resume(t);

    thread_sleep(100);
    EXPECT_GE(testnetif_dropped_count(), 1U, "the SYN should have been swallowed");
    testnetif_configure(NULL);

    ASSERT_EQ(NO_ERROR, thread_join(t, NULL, 15000), "");
    ASSERT_EQ(NO_ERROR, res.err, "connect should succeed via SYN retransmit");

    EXPECT_TRUE(echo_transfer(res.sock, 2 * TRANSFER_CHUNK, TRANSFER_CHUNK, 0x51), "");

    EXPECT_EQ(NO_ERROR, tcp_close(res.sock), "");
    EXPECT_EQ(NO_ERROR, echo_server_finish(&srv), "");

    END_TEST;
}

/* establish cleanly, run the transfer with a fault pipeline, heal before
 * closing so the (unretransmitted) FIN handshake stays reliable */
static bool transfer_with_faults(const testnetif_faults_t *faults, size_t total, uint16_t port) {
    testnetif_get();

    struct echo_server srv;
    if (!echo_server_start(&srv, port)) {
        return false;
    }

    struct connect_result res = { .port = port, .err = 1 };
    thread_t *t = thread_create("tcp test connect", &connect_worker, &res,
                                DEFAULT_PRIORITY, DEFAULT_STACK_SIZE);
    thread_resume(t);
    if (thread_join(t, NULL, 15000) < 0 || res.err < 0) {
        echo_server_finish(&srv);
        return false;
    }

    testnetif_configure(faults);
    bool ok = echo_transfer(res.sock, total, TRANSFER_CHUNK, 0xfa);
    testnetif_configure(NULL);

    ok = (tcp_close(res.sock) == NO_ERROR) && ok;
    ok = (echo_server_finish(&srv) == NO_ERROR) && ok;
    return ok;
}

static bool data_retransmit(void) {
    BEGIN_TEST;

    /* every 5th frame (data and acks alike) vanishes; the retransmit timer
     * has to recover each loss */
    const testnetif_faults_t faults = { .drop_every = 5 };
    EXPECT_TRUE(transfer_with_faults(&faults, 4 * TRANSFER_CHUNK, TCP_TEST_PORT_BASE + 6),
                "transfer should survive dropped frames");

    END_TEST;
}

static bool reordered_segments(void) {
    BEGIN_TEST;

    /* pairwise-swapped delivery: segments arrive out of order, exercising
     * the receive queue's island insert and merge paths */
    const testnetif_faults_t faults = { .reorder_pairs = true };
    EXPECT_TRUE(transfer_with_faults(&faults, 4 * TRANSFER_CHUNK, TCP_TEST_PORT_BASE + 7),
                "transfer should survive reordered frames");

    END_TEST;
}

static bool duplicated_segments(void) {
    BEGIN_TEST;

    /* every 3rd frame is delivered twice: pure duplicates must be trimmed
     * away and dup-acked, never delivered twice to the reader */
    const testnetif_faults_t faults = { .dup_every = 3 };
    EXPECT_TRUE(transfer_with_faults(&faults, 4 * TRANSFER_CHUNK, TCP_TEST_PORT_BASE + 8),
                "transfer should survive duplicated frames");

    END_TEST;
}

/* a server that reads to EOF into one buffer, so a test can check that the
 * whole stream survived the peer's close */
struct sink_server {
    tcp_socket_t *listener;
    uint8_t *buf;
    size_t buflen;
    volatile size_t received;
    volatile status_t err;
    thread_t *thread;
};

static int sink_server_worker(void *arg) {
    struct sink_server *srv = (struct sink_server *)arg;

    tcp_socket_t *conn = NULL;
    status_t err = tcp_accept_timeout(srv->listener, &conn, 10000);
    if (err < 0) {
        srv->err = err;
        return err;
    }

    while (srv->received < srv->buflen) {
        ssize_t len = tcp_read(conn, srv->buf + srv->received, srv->buflen - srv->received);
        if (len < 0) {
            break;
        }
        srv->received += len;
    }

    srv->err = NO_ERROR;
    tcp_close(conn);
    return 0;
}

static bool close_with_unacked_data(void) {
    BEGIN_TEST;

    testnetif_get();

    const uint16_t port = TCP_TEST_PORT_BASE + 9;
    const size_t total = 8 * TRANSFER_CHUNK;

    uint8_t *expected = (uint8_t *)malloc(total);
    ASSERT_NONNULL(expected, "");

    struct sink_server srv;
    memset(&srv, 0, sizeof(srv));
    srv.buf = (uint8_t *)malloc(total);
    srv.buflen = total;
    if (!srv.buf) {
        free(expected);
        ASSERT_NONNULL(srv.buf, "");
    }

    for (size_t pos = 0; pos < total; pos += TRANSFER_CHUNK) {
        fill_pattern(expected + pos, TRANSFER_CHUNK, 0xc1 + pos);
    }

    ASSERT_EQ(NO_ERROR, tcp_open_listen(&srv.listener, port), "");
    srv.thread = thread_create("tcp test sink", &sink_server_worker, &srv,
                               DEFAULT_PRIORITY, DEFAULT_STACK_SIZE);
    thread_resume(srv.thread);

    struct connect_result res = { .port = port, .err = 1 };
    thread_t *t = thread_create("tcp test connect", &connect_worker, &res,
                                DEFAULT_PRIORITY, DEFAULT_STACK_SIZE);
    thread_resume(t);
    ASSERT_EQ(NO_ERROR, thread_join(t, NULL, 15000), "");
    ASSERT_EQ(NO_ERROR, res.err, "");

    /* swap delivery order so the FIN can overtake data still in flight: a
     * FIN sequenced anywhere but after the last byte would truncate the
     * stream, and one the peer discards has to be retransmitted */
    const testnetif_faults_t faults = { .reorder_pairs = true };
    testnetif_configure(&faults);

    for (size_t pos = 0; pos < total; pos += TRANSFER_CHUNK) {
        ASSERT_EQ((ssize_t)TRANSFER_CHUNK, tcp_write(res.sock, expected + pos, TRANSFER_CHUNK), "");
    }

    /* close with data still unacknowledged */
    EXPECT_EQ(NO_ERROR, tcp_close(res.sock), "");

    EXPECT_EQ(NO_ERROR, thread_join(srv.thread, NULL, 15000), "");
    testnetif_configure(NULL);

    EXPECT_EQ(total, srv.received, "the whole stream should arrive before the close");
    EXPECT_BYTES_EQ(expected, srv.buf, total, "");

    tcp_close(srv.listener);
    free(expected);
    free(srv.buf);

    END_TEST;
}

/* Lose one data segment out of a burst and let the duplicate acks the
 * rest provoke drive the recovery, rather than the retransmit timer.
 */
static bool fast_retransmit(void) {
    BEGIN_TEST;

    if (!can_fast_retransmit()) {
        unittest_printf("pktbuf pool too small; skipping\n");
        END_TEST;
    }

    testnetif_get();

    const uint16_t port = TCP_TEST_PORT_BASE + 10;
    /* enough segments behind the hole for three duplicate acks */
    const size_t total = 8 * TRANSFER_CHUNK;

    uint8_t *expected = (uint8_t *)malloc(total);
    ASSERT_NONNULL(expected, "");

    struct sink_server srv;
    memset(&srv, 0, sizeof(srv));
    srv.buf = (uint8_t *)malloc(total);
    srv.buflen = total;
    if (!srv.buf) {
        free(expected);
        ASSERT_NONNULL(srv.buf, "");
    }
    fill_pattern(expected, total, 0x2b);

    ASSERT_EQ(NO_ERROR, tcp_open_listen(&srv.listener, port), "");
    srv.thread = thread_create("tcp test sink", &sink_server_worker, &srv,
                               DEFAULT_PRIORITY, DEFAULT_STACK_SIZE);
    thread_resume(srv.thread);

    struct connect_result res = { .port = port, .err = 1 };
    thread_t *t = thread_create("tcp test connect", &connect_worker, &res,
                                DEFAULT_PRIORITY, DEFAULT_STACK_SIZE);
    thread_resume(t);
    ASSERT_EQ(NO_ERROR, thread_join(t, NULL, 15000), "");
    ASSERT_EQ(NO_ERROR, res.err, "");

    /* let the handshake's delayed ack drain so the next sizable frame on
     * the wire is our first data segment */
    thread_sleep(2 * 50);

    /* swallow it; everything behind it still arrives, out of order */
    const testnetif_faults_t faults = { .drop_once_min_len = 512 };
    testnetif_configure(&faults);

    ASSERT_EQ((ssize_t)total, tcp_write(res.sock, expected, total), "");

    EXPECT_EQ(NO_ERROR, thread_join(srv.thread, NULL, 15000), "");

    tcp_socket_stats_t stats;
    tcp_get_socket_stats(res.sock, &stats);

    EXPECT_EQ(1U, testnetif_dropped_count(), "exactly one segment should be lost");
    EXPECT_GE(stats.dupacks, (uint32_t)3, "the segments behind the hole should dup-ack");
    EXPECT_EQ(1U, stats.fast_retransmits, "the hole should be filled on the third dupack");
    EXPECT_EQ(0U, stats.retransmits, "the retransmit timer should not have been needed");

    testnetif_configure(NULL);

    EXPECT_EQ(total, srv.received, "the whole stream should arrive");
    EXPECT_BYTES_EQ(expected, srv.buf, total, "");

    EXPECT_EQ(NO_ERROR, tcp_close(res.sock), "");
    tcp_close(srv.listener);
    free(expected);
    free(srv.buf);

    END_TEST;
}

static bool wait_for_bytes(struct sink_server *srv, size_t n, lk_time_t timeout) {
    for (lk_time_t waited = 0; waited <= timeout; waited += 10) {
        if (srv->received >= n) {
            return true;
        }
        thread_sleep(10);
    }
    return false;
}

/* Watch the congestion window itself rather than throughput: both ends of
 * this connection are in one kernel with no path between them, so a
 * window that opens and collapses correctly looks exactly like one that
 * does nothing at all from the outside.
 */
static bool congestion_window(void) {
    BEGIN_TEST;

    testnetif_get();
    testnetif_configure(NULL);

    const uint16_t port = TCP_TEST_PORT_BASE + 11;
    const size_t clean = 6 * TRANSFER_CHUNK;
    const size_t lossy = 8 * TRANSFER_CHUNK;
    const size_t total = clean + lossy;

    uint8_t *expected = (uint8_t *)malloc(total);
    ASSERT_NONNULL(expected, "");

    struct sink_server srv;
    memset(&srv, 0, sizeof(srv));
    srv.buf = (uint8_t *)malloc(total);
    srv.buflen = total;
    if (!srv.buf) {
        free(expected);
        ASSERT_NONNULL(srv.buf, "");
    }
    fill_pattern(expected, total, 0x9d);

    ASSERT_EQ(NO_ERROR, tcp_open_listen(&srv.listener, port), "");
    srv.thread = thread_create("tcp test sink", &sink_server_worker, &srv,
                               DEFAULT_PRIORITY, DEFAULT_STACK_SIZE);
    thread_resume(srv.thread);

    struct connect_result res = { .port = port, .err = 1 };
    thread_t *t = thread_create("tcp test connect", &connect_worker, &res,
                                DEFAULT_PRIORITY, DEFAULT_STACK_SIZE);
    thread_resume(t);
    ASSERT_EQ(NO_ERROR, thread_join(t, NULL, 15000), "");
    ASSERT_EQ(NO_ERROR, res.err, "");

    /* a fresh connection starts at the initial window (RFC 3390) with no
     * threshold, so it is free to open up in slow start */
    tcp_socket_stats_t fresh;
    tcp_get_socket_stats(res.sock, &fresh);
    EXPECT_GE(fresh.cwnd, 2 * fresh.mss, "initial window should be a few segments");
    EXPECT_LE(fresh.cwnd, 4 * fresh.mss, "initial window should be a few segments");
    EXPECT_GT(fresh.ssthresh, 64u * 1024, "nothing has gone wrong yet");

    /* a clean transfer: slow start should open the window */
    ASSERT_EQ((ssize_t)clean, tcp_write(res.sock, expected, clean), "");
    EXPECT_TRUE(wait_for_bytes(&srv, clean, 10000), "");
    thread_sleep(2 * 50); /* let the last acks land */

    tcp_socket_stats_t opened;
    tcp_get_socket_stats(res.sock, &opened);
    EXPECT_GT(opened.cwnd, fresh.cwnd, "slow start should have opened the window");
    EXPECT_EQ(fresh.ssthresh, opened.ssthresh, "no loss, so no threshold yet");

    /* now lose a segment: the recovery should halve the window */
    const testnetif_faults_t faults = { .drop_once_min_len = 512 };
    testnetif_configure(&faults);

    ASSERT_EQ((ssize_t)lossy, tcp_write(res.sock, expected + clean, lossy), "");
    EXPECT_TRUE(wait_for_bytes(&srv, total, 10000), "");
    thread_sleep(2 * 50);

    tcp_socket_stats_t after;
    tcp_get_socket_stats(res.sock, &after);
    if (can_fast_retransmit()) {
        EXPECT_EQ(1U, after.fast_retransmits, "the loss should be recovered from dupacks");
        EXPECT_EQ(0U, after.retransmits, "and not from the retransmit timer");
    }
    EXPECT_LT(after.ssthresh, opened.cwnd, "the loss should have set a threshold below it");
    EXPECT_GE(after.ssthresh, 2 * after.mss, "but never below two segments");
    EXPECT_LE(after.cwnd, opened.cwnd, "and the window should have come back down");

    EXPECT_EQ(NO_ERROR, thread_join(srv.thread, NULL, 15000), "");
    testnetif_configure(NULL);

    EXPECT_EQ(total, srv.received, "the whole stream should arrive");
    EXPECT_BYTES_EQ(expected, srv.buf, total, "");

    EXPECT_EQ(NO_ERROR, tcp_close(res.sock), "");
    tcp_close(srv.listener);
    free(expected);
    free(srv.buf);

    END_TEST;
}

/* --- raw frame injection ----------------------------------------------- */

/* the wire header layout (the stack's own struct is private to tcp.cpp) */
typedef struct tcp_header_inject {
    uint16_t source_port;
    uint16_t dest_port;
    uint32_t seq_num;
    uint32_t ack_num;
    uint16_t length_flags;
    uint16_t win_size;
    uint16_t checksum;
    uint16_t urg_pointer;
} __PACKED tcp_header_inject_t;

/* struct ipv4_hdr carries the payload as a flexible array member, so it cannot
 * sit ahead of another field; this is the same header with nothing trailing it */
typedef struct ipv4_header_inject {
    uint8_t  ver_ihl;
    uint8_t  dscp_ecn;
    uint16_t len;
    uint16_t id;
    uint16_t flags_frags;
    uint8_t  ttl;
    uint8_t  proto;
    uint16_t chksum;
    uint32_t src_addr;
    uint32_t dst_addr;
} __PACKED ipv4_header_inject_t;

struct inject_frame {
    struct eth_hdr eth;
    ipv4_header_inject_t ip;
    tcp_header_inject_t tcp;
} __PACKED;

static void build_tcp_frame_win(struct inject_frame *f, ipv4_addr_t src_ip, uint16_t src_port,
                                uint16_t dst_port, uint16_t flags, uint32_t seq, uint32_t ack,
                                uint16_t win) {
    netif_t *n = testnetif_get();

    memset(f, 0, sizeof(*f));
    mac_addr_copy(f->eth.dst_mac, n->mac_address);
    mac_addr_copy(f->eth.src_mac, testnetif_peer_mac());
    f->eth.type = htons(ETH_TYPE_IPV4);

    f->ip.ver_ihl = 0x45;
    f->ip.len = htons(sizeof(f->ip) + sizeof(f->tcp));
    f->ip.flags_frags = 0x40;
    f->ip.ttl = 64;
    f->ip.proto = IP_PROTO_TCP;
    f->ip.src_addr = src_ip;
    f->ip.dst_addr = n->ipv4_addr;
    f->ip.chksum = ~ones_sum16(0, &f->ip, sizeof(f->ip));

    f->tcp.source_port = htons(src_port);
    f->tcp.dest_port = htons(dst_port);
    f->tcp.seq_num = htonl(seq);
    f->tcp.ack_num = htonl(ack);
    f->tcp.length_flags = htons((uint16_t)((sizeof(f->tcp) / 4) << 12 | flags));
    f->tcp.win_size = htons(win);

    ipv4_pseudo_header_t pheader = {
        .source_addr = f->ip.src_addr,
        .dest_addr = f->ip.dst_addr,
        .zero = 0,
        .protocol = IP_PROTO_TCP,
        .tcp_length = htons(sizeof(f->tcp)),
    };
    f->tcp.checksum = cksum_pheader(&pheader, &f->tcp, sizeof(f->tcp));
}

static void build_tcp_frame_ack(struct inject_frame *f, ipv4_addr_t src_ip, uint16_t src_port,
                                uint16_t dst_port, uint16_t flags, uint32_t seq, uint32_t ack) {
    build_tcp_frame_win(f, src_ip, src_port, dst_port, flags, seq, ack, 4096);
}

static void build_tcp_frame(struct inject_frame *f, ipv4_addr_t src_ip, uint16_t src_port,
                            uint16_t dst_port, uint16_t flags, uint32_t seq) {
    build_tcp_frame_ack(f, src_ip, src_port, dst_port, flags, seq, 0);
}

/* count the TCP frames to dst_mac with the given flags in the capture ring; the most recent one is
 * copied to out if given */
static uint count_tcp_frames(const uint8_t *dst_mac, uint16_t flags, struct inject_frame *out) {
    uint count;
    uint tx_count;

    /* A frame sent in the middle of this moves the others along by one, and would have one of them
     * counted twice. Connections of earlier tests still retransmit now and then, so start over. */
    do {
        count = 0;
        tx_count = testnetif_tx_count();
        for (uint idx = 0; idx < TESTNETIF_CAPTURE_FRAMES; idx++) {
            uint8_t frame[TESTNETIF_CAPTURE_BYTES];
            size_t len = testnetif_capture_get(idx, frame, sizeof(frame));
            if (len < sizeof(struct inject_frame)) {
                continue;
            }
            const struct inject_frame *f = (const struct inject_frame *)frame;
            if (memcmp(f->eth.dst_mac, dst_mac, 6) != 0 ||
                    ntohs(f->eth.type) != ETH_TYPE_IPV4 ||
                    f->ip.proto != IP_PROTO_TCP) {
                continue;
            }
            if ((ntohs(f->tcp.length_flags) & 0x3f) == flags) {
                if (out && count == 0) {
                    *out = *f;
                }
                count++;
            }
        }
    } while (testnetif_tx_count() != tx_count);

    return count;
}

/* wait for a TCP frame to dst_mac with the given flags, copied to out if given */
static bool wait_for_tcp_frame(const uint8_t *dst_mac, uint16_t flags, lk_time_t timeout,
                               struct inject_frame *out) {
    for (lk_time_t waited = 0; waited <= timeout; waited += 10) {
        if (count_tcp_frames(dst_mac, flags, out) > 0) {
            return true;
        }
        thread_sleep(10);
    }
    return false;
}

static bool rst_on_closed_port(void) {
    BEGIN_TEST;

    testnetif_get();
    testnetif_configure(NULL);

    /* seed the fake peer's mac so the RST doesn't detour through ARP */
    const ipv4_addr_t peer_ip = IPV4(10, 99, 0, 99);
    arp_cache_update(peer_ip, testnetif_peer_mac());

    /* a SYN to a port nothing listens on must draw an RST, which acks the SYN: that is how a
     * peer in SYN_SENT knows the RST is meant for it */
    struct inject_frame f;
    struct inject_frame rst;
    build_tcp_frame(&f, peer_ip, 4321, TCP_TEST_PORT_BASE + 99, 0x02 /* SYN */, 1000);
    ASSERT_EQ(NO_ERROR, testnetif_inject(&f, sizeof(f)), "");

    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x14 /* RST|ACK */, 2000, &rst),
                "a RST should have been transmitted");
    EXPECT_EQ(0U, ntohl(rst.tcp.seq_num), "");
    EXPECT_EQ(1001U, ntohl(rst.tcp.ack_num), "the SYN takes up a sequence");

    /* a segment with an ACK says which sequence the peer expects */
    build_tcp_frame_ack(&f, peer_ip, 4321, TCP_TEST_PORT_BASE + 99, 0x10 /* ACK */, 1000, 77);
    ASSERT_EQ(NO_ERROR, testnetif_inject(&f, sizeof(f)), "");

    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x04 /* RST */, 2000, &rst),
                "a RST should have been transmitted");
    EXPECT_EQ(77U, ntohl(rst.tcp.seq_num), "");

    END_TEST;
}

/* One connection's local port must not give away the next one's. Connecting to a port nobody
 * listens on fails at once, and the SYN in the capture ring has the port that was picked. */
static bool ephemeral_ports(void) {
    BEGIN_TEST;

    const netif_t *n = testnetif_get();

    enum { CONNECTIONS = 4 };
    uint16_t ports[CONNECTIONS];
    for (uint i = 0; i < CONNECTIONS; i++) {
        testnetif_configure(NULL);

        tcp_socket_t *sock = NULL;
        EXPECT_EQ(ERR_CHANNEL_CLOSED,
                  tcp_connect(&sock, n->ipv4_addr, TCP_TEST_PORT_BASE + 17), "");
        ASSERT_NONNULL(sock, "");
        EXPECT_EQ(NO_ERROR, tcp_close(sock), "");

        struct inject_frame syn;
        ASSERT_TRUE(wait_for_tcp_frame(n->mac_address, 0x02 /* SYN */, 2000, &syn), "no SYN");
        ports[i] = ntohs(syn.tcp.source_port);
        EXPECT_GE(ports[i], 49152, "outside of the dynamic range");
    }

    /* any one pair can be neighbors by chance, but not all of them */
    uint sequential = 0;
    for (uint i = 1; i < CONNECTIONS; i++) {
        if (((ports[i] - ports[i - 1]) & 0x3fff) <= 1) {
            sequential++;
        }
    }
    EXPECT_LT(sequential, CONNECTIONS - 1U, "ports count up");

    testnetif_configure(NULL);

    END_TEST;
}

static int connect_peer_worker(void *arg) {
    struct connect_result *res = (struct connect_result *)arg;
    res->err = tcp_connect(&res->sock, IPV4(10, 99, 0, 99), res->port);
    return 0;
}

/* The peer accepts and closes before the connecting thread gets to run again. The thread is kept
 * waiting by sharing a cpu with this one at a lower priority; the peer is played by hand. */
static bool connect_then_remote_close(void) {
    BEGIN_TEST;

    testnetif_get();
    const ipv4_addr_t peer_ip = IPV4(10, 99, 0, 99);
    arp_cache_update(peer_ip, testnetif_peer_mac());

    /* nothing we send comes back; the capture ring still sees it */
    testnetif_faults_t faults = { .drop_every = 1 };
    testnetif_configure(&faults);

    const int old_cpu = thread_pinned_cpu(get_current_thread());
    thread_set_pinned_cpu(get_current_thread(), 0);

    const uint16_t port = TCP_TEST_PORT_BASE + 16;
    struct connect_result res = { .port = port, .err = 1 };
    thread_t *t = thread_create("tcp test connect", &connect_peer_worker, &res, LOW_PRIORITY,
                                DEFAULT_STACK_SIZE);
    thread_set_pinned_cpu(t, 0);
    thread_resume(t);

    struct inject_frame syn;
    bool ok = wait_for_tcp_frame(testnetif_peer_mac(), 0x02 /* SYN */, 5000, &syn);
    EXPECT_TRUE(ok, "no SYN");
    if (ok) {
        const uint16_t local_port = ntohs(syn.tcp.source_port);
        const uint32_t ack = ntohl(syn.tcp.seq_num) + 1;
        struct inject_frame f;
        build_tcp_frame_ack(&f, peer_ip, port, local_port, 0x12 /* SYN|ACK */, 5000, ack);
        EXPECT_EQ(NO_ERROR, testnetif_inject(&f, sizeof(f)), "");
        build_tcp_frame_ack(&f, peer_ip, port, local_port, 0x11 /* FIN|ACK */, 5001, ack);
        EXPECT_EQ(NO_ERROR, testnetif_inject(&f, sizeof(f)), "");

        /* hold the cpu, without blocking, while the netstack thread goes through both */
        spin(20 * 1000);
    }

    EXPECT_EQ(NO_ERROR, thread_join(t, NULL, 15000), "");
    thread_set_pinned_cpu(get_current_thread(), old_cpu);
    EXPECT_EQ(NO_ERROR, res.err, "it did connect");
    ASSERT_NONNULL(res.sock, "");

    uint8_t b;
    EXPECT_EQ(ERR_CHANNEL_CLOSED, tcp_read(res.sock, &b, 1), "and was then closed");
    EXPECT_EQ(NO_ERROR, tcp_close(res.sock), "");

    /* a reset, so our FIN isn't retransmitted into the void */
    if (ok) {
        struct inject_frame f;
        build_tcp_frame(&f, peer_ip, port, ntohs(syn.tcp.source_port), 0x04 /* RST */, 5002);
        EXPECT_EQ(NO_ERROR, testnetif_inject(&f, sizeof(f)), "");
    }
    testnetif_configure(NULL);

    END_TEST;
}

/* The tests below play the peer at 10.99.0.99 by hand. Nothing we send comes back to us, the
 * capture ring still sees it. */
static void peer_start(void) {
    testnetif_get();
    arp_cache_update(IPV4(10, 99, 0, 99), testnetif_peer_mac());

    const testnetif_faults_t faults = { .drop_every = 1 };
    testnetif_configure(&faults);
}

static status_t peer_send(uint16_t peer_port, uint16_t port, uint16_t flags, uint32_t seq,
                          uint32_t ack) {
    struct inject_frame f;
    build_tcp_frame_ack(&f, IPV4(10, 99, 0, 99), peer_port, port, flags, seq, ack);
    return testnetif_inject(&f, sizeof(f));
}

/* A data segment of len zeros, too large for the stack */
static status_t peer_send_data(uint16_t peer_port, uint16_t port, uint32_t seq, uint32_t ack,
                               size_t len) {
    struct inject_frame *f = (struct inject_frame *)calloc(1, sizeof(*f) + len);
    if (!f) {
        return ERR_NO_MEMORY;
    }
    build_tcp_frame_ack(f, IPV4(10, 99, 0, 99), peer_port, port, 0x18 /* PSH|ACK */, seq, ack);

    /* zeros add nothing to the checksums, the length does */
    f->ip.len = htons(sizeof(f->ip) + sizeof(f->tcp) + len);
    f->ip.chksum = 0;
    f->ip.chksum = ~ones_sum16(0, &f->ip, sizeof(f->ip));
    ipv4_pseudo_header_t pheader = {
        .source_addr = f->ip.src_addr,
        .dest_addr = f->ip.dst_addr,
        .zero = 0,
        .protocol = IP_PROTO_TCP,
        .tcp_length = htons(sizeof(f->tcp) + len),
    };
    f->tcp.checksum = 0;
    f->tcp.checksum = cksum_pheader(&pheader, &f->tcp, sizeof(f->tcp) + len);

    status_t err = testnetif_inject(f, sizeof(*f) + len);
    free(f);
    return err;
}

/* The peer connects to port, which is being listened on, with a SYN at seq. Our side's initial
 * sequence is returned in iss. Leaves the capture ring empty. */
static bool peer_connect(tcp_socket_t *listener, uint16_t peer_port, uint16_t port, uint32_t seq,
                         tcp_socket_t **conn, uint32_t *iss) {
    peer_start();

    struct inject_frame synack;
    if (peer_send(peer_port, port, 0x02 /* SYN */, seq, 0) < 0 ||
            !wait_for_tcp_frame(testnetif_peer_mac(), 0x12 /* SYN|ACK */, 5000, &synack)) {
        return false;
    }
    *iss = ntohl(synack.tcp.seq_num);
    if (peer_send(peer_port, port, 0x10 /* ACK */, seq + 1, *iss + 1) < 0 ||
            tcp_accept_timeout(listener, conn, 5000) < 0) {
        return false;
    }

    peer_start();
    return true;
}

/* Only a reset at exactly the next sequence we expect ends a connection. One elsewhere in the
 * window is answered with an ack, and one outside of it is ignored. */
static bool rst_sequence_check(void) {
    BEGIN_TEST;

    const uint16_t port = TCP_TEST_PORT_BASE + 18;
    const uint16_t peer_port = 4400;
    tcp_socket_t *listener = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&listener, port), "");
    tcp_socket_t *conn = NULL;
    uint32_t iss = 0;
    ASSERT_TRUE(peer_connect(listener, peer_port, port, 7000, &conn, &iss), "");

    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, 7000, 0), "before the window");
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, 7001 + 0x10000, 0), "after it");
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, 7002, 0), "inside");

    struct inject_frame ack;
    bool ok = wait_for_tcp_frame(testnetif_peer_mac(), 0x10 /* ACK */, 2000, &ack);
    EXPECT_TRUE(ok, "the connection should be there to answer the last one");
    if (ok) {
        EXPECT_EQ(iss + 1, ntohl(ack.tcp.seq_num), "");
        EXPECT_EQ(7001U, ntohl(ack.tcp.ack_num), "");
        EXPECT_EQ(1U, count_tcp_frames(testnetif_peer_mac(), 0x10, NULL),
                  "the ones outside of the window are not answered");
    }

    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, 7001, 0), "the real one");

    /* the connection is gone, so more of it draws a reset */
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x10 /* ACK */, 7001, iss + 1), "");
    ok = wait_for_tcp_frame(testnetif_peer_mac(), 0x04 /* RST */, 2000, NULL);
    EXPECT_TRUE(ok, "the reset should have ended the connection");
    if (ok) {
        uint8_t b;
        EXPECT_EQ(ERR_CHANNEL_CLOSED, tcp_read(conn, &b, 1), "");
    }

    EXPECT_EQ(NO_ERROR, tcp_close(conn), "");
    EXPECT_EQ(NO_ERROR, tcp_close(listener), "");
    testnetif_configure(NULL);

    END_TEST;
}

/* There is no window yet in SYN_SENT: a reset counts if it acks our SYN. */
static bool rst_in_syn_sent(void) {
    BEGIN_TEST;

    const uint16_t port = TCP_TEST_PORT_BASE + 19;

    for (int refuse = 0; refuse < 2; refuse++) {
        peer_start();

        struct connect_result res = { .port = port, .err = 1 };
        thread_t *t = thread_create("tcp test connect", &connect_peer_worker, &res,
                                    DEFAULT_PRIORITY, DEFAULT_STACK_SIZE);
        thread_resume(t);

        struct inject_frame syn;
        bool ok = wait_for_tcp_frame(testnetif_peer_mac(), 0x02 /* SYN */, 5000, &syn);
        EXPECT_TRUE(ok, "no SYN");
        if (ok) {
            const uint16_t local_port = ntohs(syn.tcp.source_port);
            const uint32_t iss = ntohl(syn.tcp.seq_num);
            if (refuse) {
                peer_send(port, local_port, 0x14 /* RST|ACK */, 0, iss + 1);
            } else {
                peer_send(port, local_port, 0x04 /* RST */, 0, 0);
                peer_send(port, local_port, 0x04 /* RST */, 0, iss + 1);
                peer_send(port, local_port, 0x14 /* RST|ACK */, 0, iss);
                peer_send(port, local_port, 0x14 /* RST|ACK */, 0, iss + 2);
                peer_send(port, local_port, 0x12 /* SYN|ACK */, 5000, iss + 1);
            }
        }

        /* sooner than the SYN would time out; if not, wait for that, as the thread uses res */
        status_t joined = thread_join(t, NULL, ok ? 10000 : INFINITE_TIME);
        if (joined != NO_ERROR) {
            thread_join(t, NULL, INFINITE_TIME);
        }
        ASSERT_EQ(NO_ERROR, joined, "");
        if (refuse) {
            EXPECT_EQ(ERR_CHANNEL_CLOSED, res.err, "refused");
        } else {
            EXPECT_EQ(NO_ERROR, res.err, "none of those resets acked the SYN");
            if (ok) {
                peer_send(port, ntohs(syn.tcp.source_port), 0x04 /* RST */, 5001, 0);
            }
        }
        ASSERT_NONNULL(res.sock, "");
        EXPECT_EQ(NO_ERROR, tcp_close(res.sock), "");
    }
    testnetif_configure(NULL);

    END_TEST;
}

/* A peer that repeats its SYN has not seen our SYN|ACK, and gets it again. */
static bool repeated_syn(void) {
    BEGIN_TEST;

    const uint16_t port = TCP_TEST_PORT_BASE + 20;
    const uint16_t peer_port = 4401;
    tcp_socket_t *listener = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&listener, port), "");

    peer_start();
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x02 /* SYN */, 8000, 0), "");
    struct inject_frame first;
    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x12 /* SYN|ACK */, 5000, &first), "");
    const uint32_t iss = ntohl(first.tcp.seq_num);

    /* the retransmit timer sends SYN|ACKs too, but not this many in 2 seconds */
    const uint repeats = 3;
    peer_start();
    for (uint i = 0; i < repeats; i++) {
        EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x02 /* SYN */, 8000, 0), "");
    }
    struct inject_frame again;
    uint count = 0;
    for (lk_time_t waited = 0; waited < 2000 && count < repeats; waited += 10) {
        thread_sleep(10);
        count = count_tcp_frames(testnetif_peer_mac(), 0x12 /* SYN|ACK */, &again);
    }
    EXPECT_GE(count, repeats, "each SYN should draw a SYN|ACK");
    if (count > 0) {
        EXPECT_EQ(iss, ntohl(again.tcp.seq_num), "the same one as before");
        EXPECT_EQ(8001U, ntohl(again.tcp.ack_num), "");
    }
    EXPECT_EQ(0U, count_tcp_frames(testnetif_peer_mac(), 0x14 /* RST|ACK */, NULL), "");

    /* a SYN|ACK is no repeat of theirs. Two ends that answered one with another would not stop. */
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x12 /* SYN|ACK */, 8000, 99), "");
    struct inject_frame rst;
    EXPECT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x04 /* RST */, 2000, &rst), "");

    /* the handshake still completes */
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x10 /* ACK */, 8001, iss + 1), "");
    tcp_socket_t *conn = NULL;
    ASSERT_EQ(NO_ERROR, tcp_accept_timeout(listener, &conn, 5000), "");
    uint8_t b = 0;
    EXPECT_EQ(1, tcp_write_timeout(conn, &b, 1, 5000), "");

    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, 8001, 0), "");
    EXPECT_EQ(NO_ERROR, tcp_close(conn), "");
    EXPECT_EQ(NO_ERROR, tcp_close(listener), "");
    testnetif_configure(NULL);

    END_TEST;
}

/* A new connection from the ports of one in TIME_WAIT. The SYN is answered with an ack of the old
 * connection, the peer resets that, and its next SYN gets through. */
static bool syn_in_time_wait(void) {
    BEGIN_TEST;

    const uint16_t port = TCP_TEST_PORT_BASE + 21;
    const uint16_t peer_port = 4402;
    tcp_socket_t *listener = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&listener, port), "");
    tcp_socket_t *conn = NULL;
    uint32_t iss = 0;
    ASSERT_TRUE(peer_connect(listener, peer_port, port, 9000, &conn, &iss), "");

    /* we close first, which leaves us in TIME_WAIT */
    EXPECT_EQ(NO_ERROR, tcp_close(conn), "");
    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x11 /* FIN|ACK */, 5000, NULL), "");
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x11 /* FIN|ACK */, 9001, iss + 2), "");
    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x10 /* ACK */, 5000, NULL), "");

    peer_start();
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x02 /* SYN */, 500000, 0), "");
    struct inject_frame f;
    bool ok = wait_for_tcp_frame(testnetif_peer_mac(), 0x10 /* ACK */, 2000, &f);
    EXPECT_TRUE(ok, "the SYN should draw an ack");
    if (ok) {
        EXPECT_EQ(iss + 2, ntohl(f.tcp.seq_num), "");
        EXPECT_EQ(9002U, ntohl(f.tcp.ack_num), "");
    }

    /* what a peer in SYN_SENT makes of that ack */
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, 9002, 0), "");
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x02 /* SYN */, 500000, 0), "");
    ok = wait_for_tcp_frame(testnetif_peer_mac(), 0x12 /* SYN|ACK */, 2000, &f);
    EXPECT_TRUE(ok, "the listener should get the second SYN");
    if (ok) {
        EXPECT_EQ(500001U, ntohl(f.tcp.ack_num), "");
        EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, 500001, 0), "");
    }

    EXPECT_EQ(NO_ERROR, tcp_close(listener), "");
    testnetif_configure(NULL);

    END_TEST;
}

/* Closing a socket again is refused, whether the first close is still under way or done with. */
static bool close_twice(void) {
    BEGIN_TEST;

    const uint16_t port = TCP_TEST_PORT_BASE + 26;
    const uint16_t peer_port = 4404;
    tcp_socket_t *listener = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&listener, port), "");
    tcp_socket_t *conn = NULL;
    uint32_t iss = 0;
    ASSERT_TRUE(peer_connect(listener, peer_port, port, 600, &conn, &iss), "");

    tcp_socket_ref(conn);
    EXPECT_EQ(NO_ERROR, tcp_close(conn), "");
    EXPECT_EQ(ERR_CHANNEL_CLOSED, tcp_close(conn), "");

    /* the peer closes as well, and gets its ack */
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x11 /* FIN|ACK */, 601, iss + 2), "");
    EXPECT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x10 /* ACK */, 2000, NULL), "");

    /* ends the TIME_WAIT; after the answer to the second segment the connection is gone */
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, 602, 0), "");
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x10 /* ACK */, 602, 99), "");
    EXPECT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x04 /* RST */, 2000, NULL), "");
    EXPECT_EQ(ERR_CHANNEL_CLOSED, tcp_close(conn), "closed, and over");
    tcp_socket_unref(conn);

    /* one that the peer has reset is still ours to close, once */
    ASSERT_TRUE(peer_connect(listener, peer_port, port, 600, &conn, &iss), "");
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, 601, 0), "");
    uint8_t b;
    EXPECT_EQ(ERR_CHANNEL_CLOSED, tcp_read(conn, &b, 1), "");
    tcp_socket_ref(conn);
    EXPECT_EQ(NO_ERROR, tcp_close(conn), "");
    EXPECT_EQ(ERR_CHANNEL_CLOSED, tcp_close(conn), "");
    tcp_socket_unref(conn);

    tcp_socket_ref(listener);
    EXPECT_EQ(NO_ERROR, tcp_close(listener), "");
    EXPECT_EQ(ERR_CHANNEL_CLOSED, tcp_close(listener), "");
    tcp_socket_unref(listener);
    testnetif_configure(NULL);

    END_TEST;
}

/* The peer closes its window with data of ours still waiting. We have to keep asking, as the
 * segment that opens it again can get lost, and not give up as long as there are answers. */
static bool zero_window_probe(void) {
    BEGIN_TEST;

    const uint16_t port = TCP_TEST_PORT_BASE + 27;
    const uint16_t peer_port = 4405;
    tcp_socket_t *listener = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&listener, port), "");
    tcp_socket_t *conn = NULL;
    uint32_t iss = 0;
    ASSERT_TRUE(peer_connect(listener, peer_port, port, 700, &conn, &iss), "");

    /* one byte arrives, and is acked with a closed window */
    uint8_t b = 0;
    EXPECT_EQ(1, tcp_write(conn, &b, 1), "");
    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x18 /* PSH|ACK */, 2000, NULL), "");
    struct inject_frame f;
    build_tcp_frame_win(&f, IPV4(10, 99, 0, 99), peer_port, port, 0x10 /* ACK */, 701, iss + 2, 0);
    EXPECT_EQ(NO_ERROR, testnetif_inject(&f, sizeof(f)), "");

    /* a segment that always gets an answer: the window is closed once that is here */
    EXPECT_EQ(NO_ERROR, peer_send(1, port, 0x10 /* ACK */, 0, 1), "");
    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x04 /* RST */, 2000, NULL), "");

    /* a segment from before that is late: it gets an ack, but its window is history */
    peer_start();
    EXPECT_EQ(1, tcp_write(conn, &b, 1), "");
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x10 /* ACK */, 700, iss + 2), "");
    struct inject_frame ack;
    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x10 /* ACK */, 2000, &ack), "");
    EXPECT_EQ(701U, ntohl(ack.tcp.ack_num), "");
    EXPECT_EQ(NO_ERROR, peer_send(1, port, 0x10 /* ACK */, 0, 1), "");
    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x04 /* RST */, 2000, NULL), "");
    EXPECT_EQ(0U, count_tcp_frames(testnetif_peer_mac(), 0x18 /* PSH|ACK */, NULL), "");

    peer_start();
    for (uint i = 0; i < 2; i++) {
        struct inject_frame probe;
        bool ok = wait_for_tcp_frame(testnetif_peer_mac(), 0x10 /* ACK */, 3000, &probe);
        EXPECT_TRUE(ok, "no probe");
        if (ok) {
            EXPECT_EQ(iss + 1, ntohl(probe.tcp.seq_num), "before the window, to draw an ack");
        }
        EXPECT_EQ(0U, count_tcp_frames(testnetif_peer_mac(), 0x18 /* PSH|ACK */, NULL), "");
        peer_start();
        EXPECT_EQ(NO_ERROR, testnetif_inject(&f, sizeof(f)), "still closed");
    }

    /* open it again */
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x10 /* ACK */, 701, iss + 2), "");
    struct inject_frame data;
    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x18 /* PSH|ACK */, 2000, &data), "");
    EXPECT_EQ(iss + 2, ntohl(data.tcp.seq_num), "");

    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, 701, 0), "");
    EXPECT_EQ(NO_ERROR, tcp_close(conn), "");
    EXPECT_EQ(NO_ERROR, tcp_close(listener), "");
    testnetif_configure(NULL);

    END_TEST;
}

/* Keepalives and window probes are empty segments just before what we expect next. The peer takes
 * the connection for dead if they are not answered. */
static bool answer_probe(void) {
    BEGIN_TEST;

    const uint16_t port = TCP_TEST_PORT_BASE + 28;
    const uint16_t peer_port = 4406;
    tcp_socket_t *listener = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&listener, port), "");
    tcp_socket_t *conn = NULL;
    uint32_t iss = 0;
    ASSERT_TRUE(peer_connect(listener, peer_port, port, 800, &conn, &iss), "");

    /* an ordinary ack first, which must not get one back */
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x10 /* ACK */, 801, iss + 1), "");
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x10 /* ACK */, 800, iss + 1), "");
    struct inject_frame ack;
    bool ok = wait_for_tcp_frame(testnetif_peer_mac(), 0x10 /* ACK */, 2000, &ack);
    EXPECT_TRUE(ok, "no answer");
    if (ok) {
        EXPECT_EQ(iss + 1, ntohl(ack.tcp.seq_num), "");
        EXPECT_EQ(801U, ntohl(ack.tcp.ack_num), "");
        EXPECT_EQ(1U, count_tcp_frames(testnetif_peer_mac(), 0x10 /* ACK */, NULL), "");
    }

    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, 801, 0), "");
    EXPECT_EQ(NO_ERROR, tcp_close(conn), "");
    EXPECT_EQ(NO_ERROR, tcp_close(listener), "");
    testnetif_configure(NULL);

    END_TEST;
}

static int accept_worker(void *arg) {
    tcp_socket_t *conn = NULL;
    return tcp_accept((tcp_socket_t *)arg, &conn);
}

/* Threads that wait for a connection find out when the listener is closed. */
static bool close_wakes_accept(void) {
    BEGIN_TEST;

    tcp_socket_t *listener = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&listener, TCP_TEST_PORT_BASE + 29), "");
    tcp_socket_ref(listener);

    thread_t *threads[3];
    for (uint i = 0; i < countof(threads); i++) {
        threads[i] = thread_create("tcp test accept", &accept_worker, listener, DEFAULT_PRIORITY,
                                   DEFAULT_STACK_SIZE);
        thread_resume(threads[i]);
    }
    thread_sleep(20);
    EXPECT_EQ(NO_ERROR, tcp_close(listener), "");

    for (uint i = 0; i < countof(threads); i++) {
        int ret = 0;
        EXPECT_EQ(NO_ERROR, thread_join(threads[i], &ret, 5000), "still waiting");
        EXPECT_EQ(ERR_CHANNEL_CLOSED, ret, "");
    }

    /* and one that comes too late does not wait at all */
    tcp_socket_t *conn = NULL;
    EXPECT_EQ(ERR_CHANNEL_CLOSED, tcp_accept_timeout(listener, &conn, 5000), "");
    tcp_socket_unref(listener);

    END_TEST;
}

/* A FIN takes up a sequence, so it waits for the window to open like data does. */
static bool zero_window_fin(void) {
    BEGIN_TEST;

    const uint16_t port = TCP_TEST_PORT_BASE + 30;
    const uint16_t peer_port = 4407;
    tcp_socket_t *listener = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&listener, port), "");
    tcp_socket_t *conn = NULL;
    uint32_t iss = 0;
    ASSERT_TRUE(peer_connect(listener, peer_port, port, 700, &conn, &iss), "");

    uint8_t b = 0;
    EXPECT_EQ(1, tcp_write(conn, &b, 1), "");
    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x18 /* PSH|ACK */, 2000, NULL), "");
    struct inject_frame f;
    build_tcp_frame_win(&f, IPV4(10, 99, 0, 99), peer_port, port, 0x10 /* ACK */, 701, iss + 2, 0);
    EXPECT_EQ(NO_ERROR, testnetif_inject(&f, sizeof(f)), "");
    EXPECT_EQ(NO_ERROR, peer_send(1, port, 0x10 /* ACK */, 0, 1), "");
    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x04 /* RST */, 2000, NULL), "");

    peer_start();
    EXPECT_EQ(NO_ERROR, tcp_close(conn), "");
    EXPECT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x10 /* ACK */, 3000, NULL), "no probe");
    EXPECT_EQ(0U, count_tcp_frames(testnetif_peer_mac(), 0x11 /* FIN|ACK */, NULL), "");

    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x10 /* ACK */, 701, iss + 2), "");
    struct inject_frame fin;
    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x11 /* FIN|ACK */, 2000, &fin), "");
    EXPECT_EQ(iss + 2, ntohl(fin.tcp.seq_num), "");

    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, 701, 0), "");
    EXPECT_EQ(NO_ERROR, tcp_close(listener), "");
    testnetif_configure(NULL);

    END_TEST;
}

/* A peer that runs out of room takes back window it had offered, and drops what is on its way.
 * That goes out again as soon as the window opens, not when a backed off timer gets to it. */
static bool window_taken_back(void) {
    BEGIN_TEST;

    const uint16_t port = TCP_TEST_PORT_BASE + 31;
    const uint16_t peer_port = 4408;
    tcp_socket_t *listener = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&listener, port), "");
    tcp_socket_t *conn = NULL;
    uint32_t iss = 0;
    ASSERT_TRUE(peer_connect(listener, peer_port, port, 700, &conn, &iss), "");

    /* two bytes are sent, one arrives */
    uint8_t b = 0;
    EXPECT_EQ(1, tcp_write(conn, &b, 1), "");
    EXPECT_EQ(1, tcp_write(conn, &b, 1), "");
    struct inject_frame f;
    build_tcp_frame_win(&f, IPV4(10, 99, 0, 99), peer_port, port, 0x10 /* ACK */, 701, iss + 2, 0);
    EXPECT_EQ(NO_ERROR, testnetif_inject(&f, sizeof(f)), "");

    /* answer two attempts, which puts the next one 800ms out */
    for (uint i = 0; i < 2; i++) {
        EXPECT_EQ(NO_ERROR, peer_send(1, port, 0x10 /* ACK */, 0, 1), "");
        ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x04 /* RST */, 2000, NULL), "");
        peer_start();
        EXPECT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x18 /* PSH|ACK */, 3000, NULL), "");
        EXPECT_EQ(NO_ERROR, testnetif_inject(&f, sizeof(f)), "");
    }
    EXPECT_EQ(NO_ERROR, peer_send(1, port, 0x10 /* ACK */, 0, 1), "");
    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x04 /* RST */, 2000, NULL), "");

    peer_start();
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x10 /* ACK */, 701, iss + 2), "");
    EXPECT_EQ(NO_ERROR, peer_send(1, port, 0x10 /* ACK */, 0, 1), "");
    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x04 /* RST */, 2000, NULL), "");
    EXPECT_EQ(1U, count_tcp_frames(testnetif_peer_mac(), 0x18 /* PSH|ACK */, NULL), "at once");

    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, 701, 0), "");
    EXPECT_EQ(NO_ERROR, tcp_close(conn), "");
    EXPECT_EQ(NO_ERROR, tcp_close(listener), "");
    testnetif_configure(NULL);

    END_TEST;
}

/* The window we offer is what we take, to the byte, and reads zero once it is used up. */
static bool receive_window_edge(void) {
    BEGIN_TEST;

    const uint16_t port = TCP_TEST_PORT_BASE + 32;
    const uint16_t peer_port = 4409;
    tcp_socket_t *listener = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&listener, port), "");
    tcp_socket_t *conn = NULL;
    uint32_t iss = 0;
    ASSERT_TRUE(peer_connect(listener, peer_port, port, 700, &conn, &iss), "");

    /* have it tell us the window, by way of an empty segment that is late */
    struct inject_frame ack;
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x10 /* ACK */, 700, iss + 1), "");
    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x10 /* ACK */, 2000, &ack), "");
    const uint32_t end = 701 + ntohs(ack.tcp.win_size);

    /* a reset right behind the window is ignored, one at the end of it is not */
    peer_start();
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, end, 0), "");
    EXPECT_EQ(NO_ERROR, peer_send(1, port, 0x10 /* ACK */, 0, 1), "");
    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x04 /* RST */, 2000, NULL), "");
    EXPECT_EQ(0U, count_tcp_frames(testnetif_peer_mac(), 0x10 /* ACK */, NULL), "outside");
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, end - 1, 0), "");
    EXPECT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x10 /* ACK */, 2000, NULL), "inside");

    /* fill it, and then try one more byte, like some do to probe a closed window */
    uint32_t seq = 701;
    while (seq != end) {
        const size_t len = MIN(end - seq, 1000U);
        EXPECT_EQ(NO_ERROR, peer_send_data(peer_port, port, seq, iss + 1, len), "");
        seq += len;
    }
    EXPECT_EQ(NO_ERROR, peer_send(1, port, 0x10 /* ACK */, 0, 2), "");
    for (uint i = 0; i < 2; i++) {
        thread_sleep(100);
        peer_start();
        EXPECT_EQ(NO_ERROR, peer_send_data(peer_port, port, end, iss + 1, 1), "");
        ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x10 /* ACK */, 2000, &ack), "");
        EXPECT_EQ(end, ntohl(ack.tcp.ack_num), "");
        EXPECT_EQ(0U, ntohs(ack.tcp.win_size), "");
    }

    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, end, 0), "");
    EXPECT_EQ(NO_ERROR, tcp_close(conn), "");
    EXPECT_EQ(NO_ERROR, tcp_close(listener), "");
    testnetif_configure(NULL);

    END_TEST;
}

/* Connections queue up while nobody accepts them, and are handed out in order. */
static bool accept_backlog(void) {
    BEGIN_TEST;

    enum { CONNECTIONS = 2 };
    const uint16_t port = TCP_TEST_PORT_BASE + 22;
    tcp_socket_t *listener = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&listener, port), "");

    tcp_socket_t *socks[CONNECTIONS] = {};
    const lk_time_t start = current_time();
    for (uint8_t i = 0; i < CONNECTIONS; i++) {
        EXPECT_EQ(NO_ERROR, tcp_connect(&socks[i], IPV4(127, 0, 0, 1), port), "");
        EXPECT_EQ(1, tcp_write(socks[i], &i, 1), "");
    }
    EXPECT_LT(current_time() - start, 1000U, "no SYN had to be sent twice");

    for (uint8_t i = 0; i < CONNECTIONS; i++) {
        tcp_socket_t *conn = NULL;
        ASSERT_EQ(NO_ERROR, tcp_accept_timeout(listener, &conn, 5000), "");
        uint8_t b = 0xff;
        EXPECT_EQ(1, tcp_read(conn, &b, 1), "");
        EXPECT_EQ(i, b, "in the order they came");
        EXPECT_EQ(NO_ERROR, tcp_close(socks[i]), "");
        EXPECT_EQ(NO_ERROR, tcp_close(conn), "");
    }
    EXPECT_EQ(NO_ERROR, tcp_close(listener), "");

    END_TEST;
}

/* A connection can be accepted once its handshake is through, not before. */
static bool accept_after_handshake(void) {
    BEGIN_TEST;

    const uint16_t port = TCP_TEST_PORT_BASE + 23;
    const uint16_t peer_port = 4403;
    tcp_socket_t *listener = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&listener, port), "");
    tcp_socket_t *conn = NULL;

    /* an answer to a SYN that nobody sent is no connection */
    peer_start();
    struct inject_frame rst;
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x12 /* SYN|ACK */, 100, 77), "");
    EXPECT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x04 /* RST */, 2000, &rst), "");
    EXPECT_EQ(77U, ntohl(rst.tcp.seq_num), "");
    EXPECT_EQ(0U, count_tcp_frames(testnetif_peer_mac(), 0x12 /* SYN|ACK */, NULL), "");

    /* one that the peer calls off never shows up */
    peer_start();
    struct inject_frame synack;
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x02 /* SYN */, 100, 0), "");
    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x12 /* SYN|ACK */, 5000, NULL), "");
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, 101, 0), "");

    peer_start();
    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x02 /* SYN */, 200, 0), "");
    ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x12 /* SYN|ACK */, 5000, &synack), "");
    EXPECT_EQ(201U, ntohl(synack.tcp.ack_num), "");
    EXPECT_EQ(ERR_TIMED_OUT, tcp_accept_timeout(listener, &conn, 20), "");

    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x10 /* ACK */, 201,
                                  ntohl(synack.tcp.seq_num) + 1), "");
    ASSERT_EQ(NO_ERROR, tcp_accept_timeout(listener, &conn, 5000), "");
    uint8_t b = 0;
    EXPECT_EQ(1, tcp_write_timeout(conn, &b, 1, 0), "");
    EXPECT_EQ(ERR_TIMED_OUT, tcp_accept_timeout(listener, &conn, 0), "just the one");

    EXPECT_EQ(NO_ERROR, peer_send(peer_port, port, 0x04 /* RST */, 201, 0), "");
    EXPECT_EQ(NO_ERROR, tcp_close(conn), "");
    EXPECT_EQ(NO_ERROR, tcp_close(listener), "");
    testnetif_configure(NULL);

    END_TEST;
}

/* Handshakes that nobody finishes fill the queue. Once one of them has gone without an answer for
 * a retransmit timeout, it makes room for the next. */
static bool accept_queue_full(void) {
    BEGIN_TEST;

    const uint16_t port = TCP_TEST_PORT_BASE + 24;
    const uint16_t peer_port = 4500;
    tcp_socket_t *listener = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&listener, port), "");

    uint count = 0;
    struct inject_frame synack = {};
    for (; count < 64; count++) {
        peer_start();
        struct inject_frame f;
        EXPECT_EQ(NO_ERROR, peer_send(peer_port + count, port, 0x02 /* SYN */, 100, 0), "");
        /* flush it out with a segment that always gets an answer */
        EXPECT_EQ(NO_ERROR, peer_send(1, port, 0x10 /* ACK */, 0, 1), "");
        ASSERT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x04 /* RST */, 5000, NULL), "");
        if (count_tcp_frames(testnetif_peer_mac(), 0x12 /* SYN|ACK */, &f) == 0) {
            break;
        }
        synack = f;
    }
    EXPECT_GE(count, 2U, "more than one fits");
    EXPECT_LT(count, 64U, "but there is a limit");

    /* a client that keeps trying gets in */
    bool ok = false;
    for (uint tries = 0; tries < 50 && !ok; tries++) {
        thread_sleep(100);
        peer_start();
        EXPECT_EQ(NO_ERROR, peer_send(4600, port, 0x02 /* SYN */, 300, 0), "");
        thread_sleep(10);
        struct inject_frame f;
        ok = count_tcp_frames(testnetif_peer_mac(), 0x12 /* SYN|ACK */, &f) > 0 &&
             ntohl(f.tcp.ack_num) == 301;
    }
    EXPECT_TRUE(ok, "the oldest handshake should have made room");

    /* closing the listener takes the rest along: the last one of the batch is gone */
    EXPECT_EQ(NO_ERROR, tcp_close(listener), "");
    peer_start();
    const uint32_t ack = ntohl(synack.tcp.seq_num) + 1;
    EXPECT_EQ(NO_ERROR, peer_send(peer_port + count - 1, port, 0x10 /* ACK */, 101, ack), "");
    EXPECT_TRUE(wait_for_tcp_frame(testnetif_peer_mac(), 0x04 /* RST */, 2000, NULL), "");
    testnetif_configure(NULL);

    END_TEST;
}

/* A connection that is still waiting to be accepted is reset when the listener closes. */
static bool close_with_backlog(void) {
    BEGIN_TEST;

    const uint16_t port = TCP_TEST_PORT_BASE + 25;
    tcp_socket_t *listener = NULL;
    ASSERT_EQ(NO_ERROR, tcp_open_listen(&listener, port), "");
    tcp_socket_t *sock = NULL;
    ASSERT_EQ(NO_ERROR, tcp_connect(&sock, IPV4(127, 0, 0, 1), port), "");

    uint8_t b = 0;
    EXPECT_EQ(1, tcp_write(sock, &b, 1), "");
    EXPECT_EQ(NO_ERROR, tcp_close(listener), "");

    status_t err = NO_ERROR;
    for (uint i = 0; i < 100 && err != ERR_CHANNEL_CLOSED; i++) {
        thread_sleep(10);
        ssize_t ret = tcp_write_timeout(sock, &b, 1, 0);
        err = ret < 0 ? (status_t)ret : NO_ERROR;
    }
    EXPECT_EQ(ERR_CHANNEL_CLOSED, err, "");
    EXPECT_EQ(NO_ERROR, tcp_close(sock), "");

    END_TEST;
}

static bool ipv4_input_validation(void) {
    BEGIN_TEST;

    testnetif_get();

    pktbuf_stats_t before;
    pktbuf_get_stats(&before);

    /* hostile inputs: none may crash the stack or leak a buffer */
    struct inject_frame f;

    /* truncated: an ipv4 header that doesn't fit the frame */
    build_tcp_frame(&f, IPV4(10, 99, 0, 98), 1, 2, 0x02, 1);
    ASSERT_EQ(NO_ERROR, testnetif_inject(&f, sizeof(f.eth) + 4), "");

    /* wrong IP version */
    build_tcp_frame(&f, IPV4(10, 99, 0, 98), 1, 2, 0x02, 1);
    f.ip.ver_ihl = 0x65;
    ASSERT_EQ(NO_ERROR, testnetif_inject(&f, sizeof(f)), "");

    /* corrupted header checksum */
    build_tcp_frame(&f, IPV4(10, 99, 0, 98), 1, 2, 0x02, 1);
    f.ip.chksum ^= 0xffff;
    ASSERT_EQ(NO_ERROR, testnetif_inject(&f, sizeof(f)), "");

    /* ip length larger than the buffer that arrived */
    build_tcp_frame(&f, IPV4(10, 99, 0, 98), 1, 2, 0x02, 1);
    f.ip.len = htons(1400);
    f.ip.chksum = 0;
    f.ip.chksum = ~ones_sum16(0, &f.ip, sizeof(f.ip));
    ASSERT_EQ(NO_ERROR, testnetif_inject(&f, sizeof(f)), "");

    /* corrupted TCP checksum on an otherwise valid frame */
    build_tcp_frame(&f, IPV4(10, 99, 0, 98), 1, 2, 0x02, 1);
    f.tcp.checksum ^= 0xffff;
    ASSERT_EQ(NO_ERROR, testnetif_inject(&f, sizeof(f)), "");

    /* give the worker a moment to chew through them */
    thread_sleep(50);

    /* every injected frame was freed */
    for (int i = 0; i < 300; i++) {
        pktbuf_stats_t after;
        pktbuf_get_stats(&after);
        if (after.bufs_free >= before.bufs_free) {
            break;
        }
        thread_sleep(10);
    }
    pktbuf_stats_t after;
    pktbuf_get_stats(&after);
    EXPECT_GE(after.bufs_free, before.bufs_free, "no pool buffers may leak");

    /* the stack is still alive: a loopback connection works */
    struct echo_server srv;
    ASSERT_TRUE(echo_server_start(&srv, TCP_TEST_PORT_BASE + 9), "");
    tcp_socket_t *sock = NULL;
    ASSERT_EQ(NO_ERROR, tcp_connect(&sock, IPV4(127, 0, 0, 1), TCP_TEST_PORT_BASE + 9), "");
    EXPECT_TRUE(echo_transfer(sock, TRANSFER_CHUNK, TRANSFER_CHUNK, 0xab), "");
    EXPECT_EQ(NO_ERROR, tcp_close(sock), "");
    EXPECT_EQ(NO_ERROR, echo_server_finish(&srv), "");

    END_TEST;
}

BEGIN_TEST_CASE(tcp_tests)
RUN_TEST(loopback_echo_large)
RUN_TEST(loopback_small_writes)
RUN_TEST(remote_close)
RUN_TEST(write_timeout)
RUN_TEST(ref_across_close)
RUN_TEST(accept_timeout)
RUN_TEST(duplicate_listen)
RUN_TEST(syn_retransmit)
RUN_TEST(data_retransmit)
RUN_TEST(reordered_segments)
RUN_TEST(duplicated_segments)
RUN_TEST(close_with_unacked_data)
RUN_TEST(fast_retransmit)
RUN_TEST(congestion_window)
RUN_TEST(rst_on_closed_port)
RUN_TEST(ephemeral_ports)
RUN_TEST(connect_then_remote_close)
RUN_TEST(rst_sequence_check)
RUN_TEST(rst_in_syn_sent)
RUN_TEST(repeated_syn)
RUN_TEST(syn_in_time_wait)
RUN_TEST(close_twice)
RUN_TEST(zero_window_probe)
RUN_TEST(zero_window_fin)
RUN_TEST(window_taken_back)
RUN_TEST(answer_probe)
RUN_TEST(receive_window_edge)
RUN_TEST(accept_backlog)
RUN_TEST(accept_after_handshake)
RUN_TEST(accept_queue_full)
RUN_TEST(close_with_backlog)
RUN_TEST(close_wakes_accept)
RUN_TEST(ipv4_input_validation)
END_TEST_CASE(tcp_tests)
