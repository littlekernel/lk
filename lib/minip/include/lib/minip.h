/*
 * Copyright (c) 2014 Chris Anderson
 * Copyright (c) 2014 Brian Swetland
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <endian.h>
#include <iovec.h>
#include <lib/pktbuf.h>
#include <lk/compiler.h>
#include <lk/list.h>
#include <stdint.h>
#include <sys/types.h>

__BEGIN_CDECLS

/* note: the octets are cast to uint32_t before shifting; shifting a value of
 * 128 or more left by 24 as an int is undefined behavior.
 */
#define IPV4(a,b,c,d) (((uint32_t)(a)&0xFF)|(((uint32_t)(b)&0xFF)<<8)| \
                       (((uint32_t)(c)&0xFF)<<16)|(((uint32_t)(d)&0xFF)<<24))
#define IPV4_SPLIT(a) (a & 0xFF), ((a >> 8) & 0xFF), ((a >> 16) & 0xFF), ((a >> 24) & 0xFF)
#define IPV4_PACK(a) (((uint32_t)(a)[3] << 24) | ((uint32_t)(a)[2] << 16) | \
                      ((uint32_t)(a)[1] << 8) | (uint32_t)(a)[0])
#define IPV4_BCAST (0xFFFFFFFF)
#define IPV4_NONE (0)

/* types */
typedef uint32_t ipv4_addr_t;
typedef struct netif netif_t;

typedef int (*tx_func_t)(void *arg, pktbuf_t *p);
typedef void (*udp_callback_t)(void *data, size_t len,
                               uint32_t srcaddr, uint16_t srcport, void *arg);

/* initialize and start minip with DHCP configuration
 * note: may take a while to have an ip address assigned, check
 * for configuration with minip_is_configured()
 */
void minip_start_dhcp(netif_t *);

/* check or wait for minip to be configured */
bool minip_is_configured(void);
status_t minip_wait_for_configured(lk_time_t timeout);

/* Hand a received ethernet frame to the stack; ownership of the pktbuf
 * transfers to the stack, which processes it on its own thread and frees
 * it (returning driver owned buffers via their free callback). The driver
 * must not touch p again after this call. IRQ safe and non blocking.
 */
void minip_rx_pktbuf(netif_t *netif, pktbuf_t *p);

/* As minip_rx_pktbuf, but copies the frame into a pool pktbuf first, for
 * drivers that cannot give their receive buffer away. Drops the frame and
 * returns ERR_NO_MEMORY when the pool is exhausted.
 */
status_t minip_rx_driver_callback_copy(netif_t *netif, const void *frame, size_t len);


/* global configuration state */
uint32_t minip_get_gateway(void);
void minip_set_gateway(const ipv4_addr_t addr);
ipv4_addr_t minip_get_dns_server(void);
void minip_set_dns_server(const ipv4_addr_t addr);
void minip_set_hostname(const char *name);
const char *minip_get_hostname(void);
void minip_set_configured(void); // set by dhcp or static init to signal minip is ready to be used

/* udp */
typedef struct udp_socket udp_socket_t;

int udp_listen(uint16_t port, udp_callback_t cb, void *arg);
status_t udp_open(ipv4_addr_t host, uint16_t sport, uint16_t dport, udp_socket_t **handle);
status_t udp_open_raw(ipv4_addr_t host, uint16_t sport, uint16_t dport, netif_t *netif, udp_socket_t **handle);
status_t udp_send(void *buf, size_t len, udp_socket_t *handle);
status_t udp_send_iovec(const iovec_t *iov, uint iov_count, udp_socket_t *handle);
status_t udp_close(udp_socket_t *handle);

/* tcp */
typedef struct tcp_socket tcp_socket_t;

// Connect and wait for the handshake to finish. Succeeds even if the peer has already closed its
// side again. *handle is set on ERR_CHANNEL_CLOSED too (refused or no answer), and needs closing.
status_t tcp_connect(tcp_socket_t **handle, uint32_t addr, uint16_t port);

// Listen on a port. Connections are answered from here on, and up to a fixed number of them
// (16, less with a small pktbuf pool) wait until they are accepted. Closing the listener resets
// the ones that were not.
status_t tcp_open_listen(tcp_socket_t **handle, uint16_t port);

// Get the next connection whose handshake is through, waiting up to timeout for one. The peer may
// have closed or reset it again already, which reading or writing it will tell. Returns
// ERR_CHANNEL_CLOSED once the listener is closed, also to threads that are waiting by then.
status_t tcp_accept_timeout(tcp_socket_t *listen_socket, tcp_socket_t **accept_socket, lk_time_t timeout);
status_t tcp_close(tcp_socket_t *socket);

// Keep a socket valid across a tcp_close() by another thread, which can otherwise free it. A
// thread that reads or writes a socket somebody else closes needs a reference, taken before the
// close can happen; its calls then return ERR_CHANNEL_CLOSED once the socket is closed.
void tcp_socket_ref(tcp_socket_t *socket);
void tcp_socket_unref(tcp_socket_t *socket);

ssize_t tcp_read(tcp_socket_t *socket, void *buf, size_t len);

// Queue len bytes for sending, waiting up to timeout for room as the peer drains them. Returns
// the number of bytes queued, which is less than len if the time ran out partway, or
// ERR_TIMED_OUT if there was no room for any.
ssize_t tcp_write_timeout(tcp_socket_t *socket, const void *buf, size_t len, lk_time_t timeout);

static inline ssize_t tcp_write(tcp_socket_t *socket, const void *buf, size_t len) {
    return tcp_write_timeout(socket, buf, len, INFINITE_TIME);
}

static inline status_t tcp_accept(tcp_socket_t *listen_socket, tcp_socket_t **accept_socket) {
    return tcp_accept_timeout(listen_socket, accept_socket, INFINITE_TIME);
}

/* dns */
#define DNS_DEFAULT_TIMEOUT 5000

/* Resolve a host name to an address, blocking until an answer arrives or
 * the timeout expires. Answers are cached for their TTL. Must not be called
 * from the netstack thread, which is what delivers the reply.
 */
status_t dns_resolve(const char *name, ipv4_addr_t *out, lk_time_t timeout);
void dns_cache_flush(void);

/* Accept either a literal dotted quad or a host name to resolve. */
status_t minip_resolve(const char *host, ipv4_addr_t *out);

/* utilities */
void gen_random_mac_address(uint8_t *mac_addr);

/* parse a dotted quad. rejects anything that is not exactly four decimal
 * octets, so it doubles as the "is this a literal address?" test.
 */
status_t minip_parse_ipaddr_checked(const char *addr, size_t len, ipv4_addr_t *out);

/* as above, but returns IPV4_NONE if the string does not parse */
ipv4_addr_t minip_parse_ipaddr(const char *addr, size_t len);
void print_mac_address(const uint8_t *mac);
void print_ipv4_address(ipv4_addr_t x);
void print_ipv4_address_named(const char *s, ipv4_addr_t x);

__END_CDECLS
