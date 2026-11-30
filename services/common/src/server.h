/* SPDX-License-Identifier: MIT */
/* The capture as a TCP stream ("PCAP-over-IP"): a connection is sent the stream's preamble and
 * then every block from the moment it connected. See server.c for how, and what it does with a
 * connection that does not keep up.
 */
#ifndef SNIFFER_SERVER_H
#define SNIFFER_SERVER_H

#include <stddef.h>
#include <stdint.h>

#define SERVER_CLIENTS_MAX 16	/* connections at once; one more is turned away */

struct server;

struct server_stats {
	int connected, listening;
	uint64_t accepted;	/* connections ever taken */
	uint64_t dropped;	/* closed for falling a ring behind */
	uint64_t sent;		/* bytes of blocks sent, all connections */
};

/* address: dotted IPv4, the one address listened on. ring_bytes: a power of two; a connection
 * may fall that far behind. NULL: no memory, or a bad argument. */
struct server *server_new(const char *address, int port, const uint8_t *preamble, size_t preamble_len,
			  size_t ring_bytes);
/* Optional local AF_UNIX stream listener sharing the same ring (call before server_start). */
int server_add_unix(struct server *s, const char *path);
int server_start(struct server *s);
/* One whole block (at most half the ring), from any thread. */
void server_emit(struct server *s, const uint8_t *block, size_t len);
/* Stops and frees it, after letting connections catch up for at most flush_ms. */
void server_stop(struct server *s, int flush_ms);
void server_stats(struct server *s, struct server_stats *out);
int server_port(struct server *s);

#endif
