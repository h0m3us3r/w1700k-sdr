// SPDX-License-Identifier: MIT
/* The stream's server (server.h): every connection gets the capture from the moment it connects.
 *
 * One copy. A block is copied once into a ring of bytes that every connection reads from with
 * its own cursor; the kernel takes it from there. A thread wakes every twenty milliseconds, or
 * when a socket has room again, and sends each connection whatever lies between its cursor and
 * the ring's end in one call: at a few hundred frames a second that is one segment per wake
 * instead of one per frame.
 *
 * A connection that falls a whole ring behind is closed, not skipped ahead: its cursor may be
 * in the middle of a block, and a stream that resumes at another block's start is no longer a
 * capture file. It can connect again, and starts at the present.
 *
 * The thread's wake is the batching, so the kernel's own (Nagle's) is turned off: with it, a
 * wake's last partial segment waits for the receiver to acknowledge the one before, and a
 * receiver with nothing to send back acknowledges late (40 ms on Linux, 200 on Windows).
 *
 * What a connection has been sent is the thread's own to know. Whoever else wants to know
 * something of it is told by the thread, in an atomic: nothing of a connection is read from
 * another thread.
 *
 * No authentication, as asked for: whoever reaches the address has the frames, and nothing can
 * be sent to the unit through it (what a connection writes is read and dropped).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "server.h"

#define CLIENTS_MAX SERVER_CLIENTS_MAX
#define TICK_MS 20
#define REBIND_MS 1000
#define CHUNK_BYTES 65536
#define SUN_PATH_CAP sizeof(((struct sockaddr_un *)0)->sun_path)

struct client {
	int fd;
	uint64_t at;		/* the ring offset it has been sent up to */
	size_t lead;		/* bytes of the preamble sent */
};

struct server {
	struct sockaddr_in addr;
	char unix_path[SUN_PATH_CAP];
	uint8_t *ring, *chunk, preamble[512];
	size_t cap, preamble_len;
	_Atomic uint64_t end;	/* bytes ever written */
	pthread_mutex_t lock;	/* writers */
	pthread_t thread;
	int started;
	int listener;		/* TCP listener (the thread's, as the connections are) */
	int unix_listener;	/* optional AF_UNIX listener sharing the same ring */
	atomic_int stopping, flush_ms;	/* asked to stop, and how long the connections may still catch up */
	struct client clients[CLIENTS_MAX];
	_Atomic uint64_t accepted, dropped, sent;
	atomic_int connected, listening, bound_port;
};

struct server *server_new(const char *address, int port, const uint8_t *preamble, size_t preamble_len,
			  size_t ring_bytes)
{
	struct server *s = calloc(1, sizeof(*s));

	if (!s || !address || port < 0 || port > 65535 || !ring_bytes ||
	    preamble_len > sizeof(s->preamble) || (preamble_len && !preamble) ||
	    (ring_bytes & (ring_bytes - 1)))
		goto fail;
	s->addr.sin_family = AF_INET;
	s->addr.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, address, &s->addr.sin_addr) != 1)
		goto fail;
	s->ring = malloc(ring_bytes);
	s->chunk = malloc(CHUNK_BYTES);
	if (!s->ring || !s->chunk)
		goto fail;
	s->cap = ring_bytes;
	if (preamble_len)
		memcpy(s->preamble, preamble, preamble_len);
	s->preamble_len = preamble_len;
	s->listener = -1;
	s->unix_listener = -1;
	atomic_store(&s->bound_port, port);
	pthread_mutex_init(&s->lock, NULL);
	for (int i = 0; i < CLIENTS_MAX; i++)
		s->clients[i].fd = -1;
	return s;
fail:
	if (s) {
		free(s->ring);
		free(s->chunk);
	}
	free(s);
	return NULL;
}

int server_add_unix(struct server *s, const char *path)
{
	if (!s || !path || !path[0] || strlen(path) >= sizeof(s->unix_path))
		return -1;
	memcpy(s->unix_path, path, strlen(path) + 1);
	return 0;
}

void server_emit(struct server *s, const uint8_t *block, size_t len)
{
	uint64_t end;
	size_t at, first;

	if (!len || len > s->cap / 2)
		return;
	pthread_mutex_lock(&s->lock);
	end = atomic_load(&s->end);
	at = (size_t)(end & (s->cap - 1));
	first = len < s->cap - at ? len : s->cap - at;
	memcpy(s->ring + at, block, first);
	memcpy(s->ring, block + first, len - first);
	atomic_store(&s->end, end + len);
	pthread_mutex_unlock(&s->lock);
}

/* The address may not be on its interface yet when the unit starts: tried again until it is. */
static void listen_on(struct server *s)
{
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0), one = 1;

	if (fd < 0)
		return;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(fd, (const struct sockaddr *)&s->addr, sizeof(s->addr)) || listen(fd, 8)) {
		close(fd);
		return;
	}
	struct sockaddr_in bound;
	socklen_t blen = sizeof(bound);

	if (getsockname(fd, (struct sockaddr *)&bound, &blen) == 0)
		atomic_store(&s->bound_port, (int)ntohs(bound.sin_port));
	s->listener = fd;
	atomic_store(&s->listening, 1);
}

static void listen_unix(struct server *s)
{
	struct sockaddr_un uaddr;
	int fd;

	if (!s->unix_path[0] || s->unix_listener >= 0)
		return;
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return;
	memset(&uaddr, 0, sizeof(uaddr));
	uaddr.sun_family = AF_UNIX;
	memcpy(uaddr.sun_path, s->unix_path, strlen(s->unix_path) + 1);
	unlink(s->unix_path);
	if (bind(fd, (const struct sockaddr *)&uaddr, sizeof(uaddr)) || listen(fd, 8)) {
		close(fd);
		return;
	}
	s->unix_listener = fd;
}

static void drop(struct server *s, struct client *c)
{
	close(c->fd);
	c->fd = -1;
	atomic_fetch_sub(&s->connected, 1);
}

static void take_from(struct server *s, int listener, int is_tcp)
{
	for (;;) {
		int fd = accept4(listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC), size = 1 << 20, one = 1;
		struct client *c = NULL;

		if (fd < 0)
			return;
		for (int i = 0; i < CLIENTS_MAX && !c; i++)
			if (s->clients[i].fd < 0)
				c = &s->clients[i];
		if (!c) {
			close(fd);
			continue;
		}
		setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
		if (is_tcp)
			setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		*c = (struct client){ .fd = fd, .at = atomic_load(&s->end) };
		atomic_fetch_add(&s->accepted, 1);
		atomic_fetch_add(&s->connected, 1);
	}
}

/* Whatever the connection has not had yet. 1: its socket is full and more is waiting. */
static int feed(struct server *s, struct client *c)
{
	uint8_t scrap[256];
	ssize_t n;

	/* It has nothing to say; what it says is taken off the socket, and its end noticed. */
	while ((n = recv(c->fd, scrap, sizeof(scrap), 0)) > 0)
		;
	if (!n || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
		drop(s, c);
		return 0;
	}
	while (c->lead < s->preamble_len) {
		n = send(c->fd, s->preamble + c->lead, s->preamble_len - c->lead, MSG_NOSIGNAL);
		if (n <= 0)
			goto blocked;
		c->lead += (size_t)n;
	}
	for (;;) {
		size_t take = 0, more = 0;
		int overflowed = 0;

		pthread_mutex_lock(&s->lock);
		uint64_t end = atomic_load(&s->end);

		if (end - c->at > s->cap) {
			overflowed = 1;
		} else if (end > c->at) {
			size_t avail = (size_t)(end - c->at);
			size_t at = (size_t)(c->at & (s->cap - 1));

			take = avail < CHUNK_BYTES ? avail : CHUNK_BYTES;
			more = avail > take;
			size_t first = take < s->cap - at ? take : s->cap - at;

			memcpy(s->chunk, s->ring + at, first);
			if (take > first)
				memcpy(s->chunk + first, s->ring, take - first);
		}
		pthread_mutex_unlock(&s->lock);

		if (overflowed)
			break;
		if (take == 0)
			return 0;
#ifdef MSG_MORE
		n = send(c->fd, s->chunk, take, MSG_NOSIGNAL | (more ? MSG_MORE : 0));
#else
		(void)more;
		n = send(c->fd, s->chunk, take, MSG_NOSIGNAL);
#endif
		if (n <= 0)
			goto blocked;
		c->at += (uint64_t)n;
		atomic_fetch_add(&s->sent, (uint64_t)n);
		if ((size_t)n < take)
			return 1;
	}
	atomic_fetch_add(&s->dropped, 1);
	drop(s, c);
	return 0;
blocked:
	if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
		return 1;
	drop(s, c);
	return 0;
}

static uint64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

/* Every connection has been sent all there is. */
static int caught_up(const struct server *s)
{
	const uint64_t end = atomic_load(&s->end);

	for (int i = 0; i < CLIENTS_MAX; i++)
		if (s->clients[i].fd >= 0 && (s->clients[i].at != end || s->clients[i].lead < s->preamble_len))
			return 0;
	return 1;
}

static void *serve(void *arg)
{
	struct server *s = arg;
	uint64_t last_bind = 0;
	uint64_t flush_until = 0;

	setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -5);
	for (;;) {
		struct pollfd fds[CLIENTS_MAX + 2];
		int n = 0;
		int stop = atomic_load(&s->stopping);
		uint64_t now_t = now_ms();

		if (!stop && (s->listener < 0 || (s->unix_path[0] && s->unix_listener < 0)) &&
		    (!last_bind || now_t - last_bind >= REBIND_MS)) {
			if (s->listener < 0)
				listen_on(s);
			if (s->unix_path[0] && s->unix_listener < 0)
				listen_unix(s);
			last_bind = now_t;
		}
		if (!stop && s->listener >= 0)
			fds[n++] = (struct pollfd){ .fd = s->listener, .events = POLLIN };
		if (!stop && s->unix_listener >= 0)
			fds[n++] = (struct pollfd){ .fd = s->unix_listener, .events = POLLIN };
		for (int i = 0; i < CLIENTS_MAX; i++) {
			struct client *c = &s->clients[i];

			if (c->fd < 0)
				continue;
			fds[n++] = (struct pollfd){ .fd = c->fd, .events = (short)(POLLIN | (feed(s, c) ? POLLOUT : 0)) };
			if (c->fd < 0)
				n--;
		}
		/* Asked to stop: the connections get the chance to take what is still in the ring,
		 * for as long as whoever asked allows, and nothing more is written to it. */
		if (stop) {
			const uint64_t now = now_ms();

			if (!flush_until)
				flush_until = now + (uint64_t)(atomic_load(&s->flush_ms) > 0 ? atomic_load(&s->flush_ms) : 0);
			if (caught_up(s) || now >= flush_until)
				break;
		}
		poll(fds, (nfds_t)n, TICK_MS);
		if (!stop && s->listener >= 0)
			take_from(s, s->listener, 1);
		if (!stop && s->unix_listener >= 0)
			take_from(s, s->unix_listener, 0);
	}
	return NULL;
}

int server_start(struct server *s)
{
	pthread_attr_t attr;
	int rc;

	listen_on(s);
	listen_unix(s);
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 1u << 20);
	rc = pthread_create(&s->thread, &attr, serve, s);
	pthread_attr_destroy(&attr);
	if (rc) {
		if (s->listener >= 0) {
			close(s->listener);
			s->listener = -1;
		}
		if (s->unix_listener >= 0) {
			close(s->unix_listener);
			s->unix_listener = -1;
			if (s->unix_path[0])
				unlink(s->unix_path);
		}
		atomic_store(&s->listening, 0);
		return -1;
	}
	s->started = 1;
	return 0;
}

void server_stop(struct server *s, int flush_ms)
{
	if (!s)
		return;
	if (s->started) {
		/* the thread gives the connections their chance to catch up (serve) */
		atomic_store(&s->flush_ms, flush_ms);
		atomic_store(&s->stopping, 1);
		pthread_join(s->thread, NULL);
	}
	for (int i = 0; i < CLIENTS_MAX; i++)
		if (s->clients[i].fd >= 0)
			close(s->clients[i].fd);
	if (s->listener >= 0)
		close(s->listener);
	if (s->unix_listener >= 0) {
		close(s->unix_listener);
		if (s->unix_path[0])
			unlink(s->unix_path);
	}
	pthread_mutex_destroy(&s->lock);
	free(s->ring);
	free(s->chunk);
	free(s);
}

void server_stats(struct server *s, struct server_stats *out)
{
	out->connected = atomic_load(&s->connected);
	out->accepted = atomic_load(&s->accepted);
	out->dropped = atomic_load(&s->dropped);
	out->sent = atomic_load(&s->sent);
	out->listening = atomic_load(&s->listening);
}

int server_port(struct server *s)
{
	return s ? atomic_load(&s->bound_port) : 0;
}
