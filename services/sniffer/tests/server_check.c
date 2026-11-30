// SPDX-License-Identifier: MIT
/* server_check PORT RING_BYTES BLOCKS BLOCK_LEN CLIENTS [LATE_AT]
 *
 * server.c on its own, for tests/test_sniffer_parts.py: serves a preamble ("PREAMBLE\n") and
 * BLOCKS blocks of BLOCK_LEN octets on 127.0.0.1:PORT, one a millisecond, once CLIENTS
 * connections are there. A block is its number (four octets, little-endian) and then octets
 * that count up from it. With LATE_AT it waits at that block for one more connection. On stdout
 * at the end: connected, accepted, dropped, sent, and on how many sockets the server turned
 * Nagle's algorithm off.
 *
 * That last one cannot be asked of a connection from its other end, so it is taken where it is
 * done: the program is compiled with setsockopt renamed to the function here
 * (tests/sniffer_build.py), which passes every call on and counts those.
 */
#undef setsockopt			/* here it is the system's own */

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "server.h"

int spy_setsockopt(int fd, int level, int name, const void *value, socklen_t len);

static atomic_int nodelay;

int spy_setsockopt(int fd, int level, int name, const void *value, socklen_t len)
{
	if (level == IPPROTO_TCP && name == TCP_NODELAY && len == sizeof(int) && *(const int *)value)
		atomic_fetch_add(&nodelay, 1);
	return setsockopt(fd, level, name, value, len);
}

int main(int argc, char **argv)
{
	static uint8_t block[65536];
	struct server_stats st = { 0 };
	struct server *s;
	int port, blocks, len, clients, late_at;
	size_t ring;

	if (argc < 6)
		return 2;
	port = atoi(argv[1]);
	ring = (size_t)atol(argv[2]);
	blocks = atoi(argv[3]);
	len = atoi(argv[4]);
	clients = atoi(argv[5]);
	late_at = argc > 6 ? atoi(argv[6]) : -1;
	if (len < 4 || len > (int)sizeof(block))
		return 2;
	s = server_new("127.0.0.1", port, (const uint8_t *)"PREAMBLE\n", 9, ring);
	if (!s || server_start(s))
		return 1;
	for (int waited = 0; waited < 20000 && st.connected < clients; waited += 5) {
		usleep(5000);
		server_stats(s, &st);
	}
	for (int n = 0; n < blocks; n++) {
		if (n == late_at)
			for (int waited = 0; waited < 20000 && (int)st.accepted < clients + 1; waited += 5) {
				usleep(5000);
				server_stats(s, &st);
			}
		block[0] = (uint8_t)n;
		block[1] = (uint8_t)(n >> 8);
		block[2] = (uint8_t)(n >> 16);
		block[3] = (uint8_t)(n >> 24);
		for (int i = 4; i < len; i++)
			block[i] = (uint8_t)(n + i);
		server_emit(s, block, (size_t)len);
		usleep(1000);
	}
	server_stats(s, &st);
	printf("{\"connected\":%d,\"accepted\":%llu,\"dropped\":%llu,\"sent\":%llu,\"nodelay\":%d}\n", st.connected,
	       (unsigned long long)st.accepted, (unsigned long long)st.dropped, (unsigned long long)st.sent,
	       atomic_load(&nodelay));
	fflush(stdout);
	server_stop(s, 3000);
	return 0;
}
