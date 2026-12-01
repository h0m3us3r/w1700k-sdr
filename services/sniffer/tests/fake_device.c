// SPDX-License-Identifier: MIT
/* The kernel's device (kernel/w1700k_sdr, include/uapi/w1700k_sdr.h) as far as w1700k-sniffd
 * uses it, inside the program: for tests/test_sniffer_live.py, which run the daemon's own life
 * (a session, a stream, its end, the next) on a machine that has no radio. The daemon is
 * compiled with ioctl, mmap, munmap and pthread_create renamed to the functions here
 * (tests/sniffer_build.py), as fake_clock.c stands in for the clock.
 *
 * The device is the file W1700K_FAKE_DEVICE names: the daemon opens it as it would open
 * /dev/w1700k-sdr, and what it asks of that file is answered here. Everything else goes to the
 * system. Behind the file:
 *
 *   our WM's mailbox page, by the model radio_check has (wm_model.h). Here it also takes the
 *   go word of a stream it was asked for and acknowledges the stream once it is told to stop.
 *   A session begins with the firmware loaded anew, which no program here does; the model
 *   starts afresh where the daemon takes the device for the host (ACQUIRE_HOST), its first
 *   call of every session.
 *
 *   the stream ring: W1700K_FAKE_SLICES slices (16384) for 1536 descriptors.
 *
 *   the pump (STREAM_RX with a time limit), as the driver's: one at a time, and a call that
 *   comes while one runs waits its turn; the go word written at its start and the stop word
 *   at its end, whatever ended it; ended by a signal, by its time limit, or by idle_ms without
 *   a completion once one has come. While it runs and the producer has taken the go word, it
 *   puts the recording W1700K_FAKE_RECORDING (sample words, as the stream holds them) into
 *   the ring, W1700K_FAKE_RATE slices a second (8000: the radio's 78125 are more than a
 *   receiver built with the sanitizers keeps up with on a test machine), and then nothing, so
 *   that it ends for idleness and the daemon starts the stream again, as it would on a unit.
 *   Unlike the driver's it does not wait 300 ms more for the producer to go quiet.
 *
 * W1700K_FAKE_LOG: what was asked of it, a line each (and the model's lines).
 *
 * W1700K_FAKE_FAULT, to see what the daemon does when something goes wrong, comma-separated:
 *   deaf=N	the producer does not take the go word of the first N streams asked for, nor
 *		acknowledge them
 *   thread=N	the Nth thread the program makes is not made (EAGAIN), counted from 1
 */
#undef ioctl				/* here they are the system's own */
#undef mmap
#undef munmap
#undef pthread_create

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "front.h"
#include "w1700k_sdr.h"
#include "wm_model.h"

int fake_ioctl(int fd, unsigned long request, ...);
void *fake_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t offset);
int fake_munmap(void *addr, size_t len);
int fake_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*start)(void *), void *arg);

#define SLOTS 1536u

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;	/* of everything below */
static pthread_once_t once = PTHREAD_ONCE_INIT;
static struct stat device;
static int have_device;
static struct w1700k_sdr_stream_ring *ring;
static size_t ring_bytes;
static uint32_t slices = 16384, header_bytes;
static const uint8_t *recording;
static uint64_t recording_slices;
static double rate = 8000;
static int pumping, pumps, producing, deaf, fail_thread;
static uint32_t stream_req;		/* the stream request last seen */
static int streams;			/* stream requests so far, since the program began */
static uint64_t taken_ns, produced;	/* when the producer took the go word, and its completions since */
static uint64_t last_ns;		/* the last completion */
static atomic_int threads;

static uint64_t now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

__attribute__((format(printf, 1, 2)))
static void note(const char *fmt, ...)
{
	va_list ap;

	if (!wm_out)
		return;
	va_start(ap, fmt);
	vfprintf(wm_out, fmt, ap);
	va_end(ap);
	fputc('\n', wm_out);
	fflush(wm_out);
}

static void setup(void)
{
	const char *path = getenv("W1700K_FAKE_DEVICE"), *log = getenv("W1700K_FAKE_LOG");
	const char *played = getenv("W1700K_FAKE_RECORDING"), *fault = getenv("W1700K_FAKE_FAULT");
	struct stat sb;
	int fd;

	if (log)
		wm_out = fopen(log, "a");
	have_device = path && !stat(path, &device);
	if (getenv("W1700K_FAKE_SLICES"))
		slices = (uint32_t)atol(getenv("W1700K_FAKE_SLICES"));
	if (getenv("W1700K_FAKE_RATE"))
		rate = atof(getenv("W1700K_FAKE_RATE"));
	if (fault && strstr(fault, "deaf="))
		deaf = atoi(strstr(fault, "deaf=") + 5);
	if (fault && strstr(fault, "thread="))
		fail_thread = atoi(strstr(fault, "thread=") + 7);
	header_bytes = (uint32_t)((sizeof(*ring) + (size_t)slices * sizeof(uint32_t) + 4095) & ~(size_t)4095);
	ring_bytes = header_bytes + (size_t)slices * SLICE_BYTES;
	ring = mmap(NULL, ring_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (ring == MAP_FAILED) {
		note("no memory for a ring of %u slices", slices);
		exit(3);
	}
	ring->slots = SLOTS;
	ring->slices = slices;
	ring->slice_bytes = SLICE_BYTES;
	ring->header_bytes = header_bytes;
	fd = played ? open(played, O_RDONLY | O_CLOEXEC) : -1;
	if (fd >= 0 && !fstat(fd, &sb) && sb.st_size >= SLICE_BYTES) {
		recording_slices = (uint64_t)sb.st_size / SLICE_BYTES;
		recording = mmap(NULL, (size_t)recording_slices * SLICE_BYTES, PROT_READ, MAP_PRIVATE, fd, 0);
		if (recording == MAP_FAILED)
			recording_slices = 0;
	}
	if (fd >= 0)
		close(fd);
	wm_boot();
}

static int is_device(int fd)
{
	struct stat sb;

	pthread_once(&once, setup);
	return have_device && !fstat(fd, &sb) && sb.st_dev == device.st_dev && sb.st_ino == device.st_ino;
}

/* What the stream's producer in our WM does between two looks. With the lock. */
static void producer_step(void)
{
	uint32_t *st = at(WM_STATUS), *go = at(MT7996_PROBE_WM_GO);
	const int asked = st[WM_RADIO_REQ / 4] != st[WM_RADIO_ACK / 4] && st[WM_RADIO_OP / 4] == RADIO_OP_STREAM;

	if (asked && st[WM_RADIO_REQ / 4] != stream_req) {
		stream_req = st[WM_RADIO_REQ / 4];
		streams++;
		note("stream %d asked for", streams);
	}
	if (streams <= deaf)		/* this one hears neither word */
		return;
	if (asked && *go == MT7996_PROBE_GO_MAGIC) {
		*go = 0;
		producing = 1;
		produced = 0;
		taken_ns = now_ns();
		note("stream %d: the go word taken", streams);
	} else if (*go == MT7996_PROBE_STOP_MAGIC) {
		*go = 0;
		producing = 0;
		if (asked)
			st[WM_RADIO_ACK / 4] = st[WM_RADIO_REQ / 4];
		note("stream %d: stopped and acknowledged", streams);
	}
}

/* The completions that are due at `now`. With the lock. */
static void produce(uint64_t now)
{
	const uint64_t due = (uint64_t)((double)(now - taken_ns) / 1e9 * rate);

	while (producing && produced < due && produced < recording_slices) {
		const uint64_t seq = ring->completed;

		memcpy((uint8_t *)ring + header_bytes + (seq % slices) * (uint64_t)SLICE_BYTES,
		       recording + produced * (uint64_t)SLICE_BYTES, SLICE_BYTES);
		ring->ctrl[seq % slices] = (uint32_t)SLICE_BYTES << 16;
		__atomic_store_n(&ring->completed, seq + 1, __ATOMIC_RELEASE);
		produced++;
		last_ns = now;
	}
}

/* A signal for this thread is looked for where the driver looks for one, not taken wherever it
 * comes: SIGUSR1 is held back while a call is in here, and asked after. 1: there was one. */
static int signalled(const sigset_t *usr1, long wait_ns)
{
	const struct timespec wait = { .tv_nsec = wait_ns };

	return sigtimedwait(usr1, NULL, &wait) == SIGUSR1;
}

static int stream_rx(struct w1700k_sdr_stream_rx *rx)
{
	const uint64_t began = now_ns();
	sigset_t usr1, before;
	const char *ended = "its time limit";
	int waited = 0, mine;

	sigemptyset(&usr1);
	sigaddset(&usr1, SIGUSR1);
	pthread_sigmask(SIG_BLOCK, &usr1, &before);
	/* One call at a time holds the device, and the next waits for it (the driver's io_lock). */
	pthread_mutex_lock(&lock);
	while (pumping) {
		const struct timespec wait = { .tv_nsec = 2000000 };

		if (!waited++)
			note("a call waits behind pump %d", pumps);
		pthread_mutex_unlock(&lock);
		/* any signal the caller takes ends the wait (mutex_lock_interruptible) */
		if (ppoll(NULL, 0, &wait, &before) < 0 && errno == EINTR) {
			note("the call that waited was interrupted");
			pthread_sigmask(SIG_SETMASK, &before, NULL);
			errno = EINTR;
			return -1;
		}
		pthread_mutex_lock(&lock);
	}
	rx->slots = SLOTS;
	rx->slices = slices;
	rx->slice_bytes = SLICE_BYTES;
	rx->header_bytes = header_bytes;
	if (!rx->timeout_ms) {			/* the geometry and nothing else */
		pthread_mutex_unlock(&lock);
		pthread_sigmask(SIG_SETMASK, &before, NULL);
		return 0;
	}
	pumping = 1;
	mine = ++pumps;
	last_ns = 0;
	if (rx->go_address)
		*at(rx->go_address) = rx->go_value;
	note("pump %d begins", mine);
	pthread_mutex_unlock(&lock);
	for (;;) {
		uint64_t now;
		int idle;

		pthread_mutex_lock(&lock);
		wm_step();
		producer_step();
		/* Idle is judged at the moment the completions were brought up to: a thread that
		 * was kept from running for a while finds them due, not the stream at its end. */
		now = now_ns();
		produce(now);
		idle = rx->idle_ms && producing && produced && last_ns &&
		       now - last_ns >= (uint64_t)rx->idle_ms * 1000000ull;
		pthread_mutex_unlock(&lock);
		if (signalled(&usr1, 1000000)) {
			ended = "a signal";
			break;
		}
		if (idle) {
			ended = "nothing more coming";
			break;
		}
		if (now - began >= (uint64_t)rx->timeout_ms * 1000000ull)
			break;
	}
	pthread_mutex_lock(&lock);
	if (rx->stop_address)
		*at(rx->stop_address) = rx->stop_value;
	wm_step();
	producer_step();
	rx->buffers = produced;
	note("pump %d ends: %s, %llu completions", mine, ended, (unsigned long long)produced);
	pumping = 0;
	pthread_mutex_unlock(&lock);
	pthread_sigmask(SIG_SETMASK, &before, NULL);
	return 0;
}

static int control(struct w1700k_sdr_ctl *c)
{
	if (c->count > W1700K_SDR_CTL_MAX || c->read_count > W1700K_SDR_CTL_MAX) {
		errno = EINVAL;
		return -1;
	}
	pthread_mutex_lock(&lock);
	calls++;
	wm_step();
	producer_step();
	for (uint32_t i = 0; i < c->count; i++)
		*at(c->address[i]) = c->value[i];
	for (uint32_t i = 0; i < c->read_count; i++)
		c->read[i] = *at(c->read_address + 4u * i);
	c->result = 0;
	c->via_pump = (uint32_t)pumping;
	pthread_mutex_unlock(&lock);
	return 0;
}

int fake_ioctl(int fd, unsigned long request, ...)
{
	va_list ap;
	void *arg;

	va_start(ap, request);
	arg = va_arg(ap, void *);
	va_end(ap);
	if (!is_device(fd))
		return ioctl(fd, request, arg);
	switch (request) {
	case W1700K_SDR_GET_INFO: {
		struct w1700k_sdr_info *info = arg;

		memset(info, 0, sizeof(*info));
		info->abi_version = W1700K_SDR_ABI_VERSION;
		info->capabilities = W1700K_SDR_CAP_STREAM_RX | W1700K_SDR_CAP_CTL;
		return 0;
	}
	case W1700K_SDR_ACQUIRE_HOST:
		pthread_mutex_lock(&lock);
		wm_boot();		/* the session's firmware, loaded anew (see the top) */
		producing = 0;
		stream_req = 0;
		note("session: the device taken for the host");
		pthread_mutex_unlock(&lock);
		return 0;
	case W1700K_SDR_CTL:
		return control(arg);
	case W1700K_SDR_STREAM_RX:
		return stream_rx(arg);
	}
	errno = ENOTTY;
	return -1;
}

void *fake_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t offset)
{
	if (fd < 0 || !is_device(fd))
		return mmap(addr, len, prot, flags, fd, offset);
	if (len != ring_bytes || offset) {
		errno = EINVAL;
		return MAP_FAILED;
	}
	note("the ring mapped");
	return ring;
}

int fake_munmap(void *addr, size_t len)
{
	if (ring && addr == (void *)ring) {
		note("the ring unmapped");
		return 0;
	}
	return munmap(addr, len);
}

int fake_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*start)(void *), void *arg)
{
	const int n = atomic_fetch_add(&threads, 1) + 1;

	pthread_once(&once, setup);
	if (n == fail_thread) {
		note("thread %d: not made", n);
		return EAGAIN;
	}
	return pthread_create(thread, attr, start, arg);
}
