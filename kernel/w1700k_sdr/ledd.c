// SPDX-License-Identifier: GPL-2.0-only
/*
 * w1700k-led DEVICE [--state FILE] [--done FILE] [--key FILE] [--iface IF]... [--brightness B]
 * w1700k-led DEVICE --demo [SECONDS]
 * w1700k-led DEVICE --show H S B
 * w1700k-led DEVICE --status
 *
 * The front status LED as the unit's own voice (the vocabulary is in ledd.h). Started at boot and
 * left running: every quarter of a second it looks at what the unit knows of itself, and fifty
 * times a second it renders the look that goes with it.
 *
 *   the stream ports' carrier, and whether bytes leave them  /sys/class/net/IF: each --iface
 *                                                            (default eth1), and while a stream
 *                                                            runs the ports the record names
 *   radio loaded, band, sample rate, packing, lock           FILE, the controller's state record
 *                                                            (default /tmp/w1700k-state.json)
 *   a stream that ended by itself                            the record still names its packing
 *                                                            and --done FILE exists
 *                                                            (default /tmp/w1700k-stream.done)
 *   what the reset button is doing (the paperclip key)       --key FILE, w1700k-key's record,
 *                                                            read at every frame it changes
 *                                                            (default /run/w1700k-key)
 *
 * The device is opened for each change of the levels and closed again: a held descriptor would
 * keep the driver from being replaced (`w1700k load`). While the driver is away, nothing is
 * written and the LED keeps what it had.
 *
 * --brightness scales everything (0..1, default 0.8). --demo walks through every look, SECONDS
 * each (default 5), naming them on stdout. --show sets one colour (hue in degrees, saturation
 * and brightness 0..1) and exits. --status prints what the unit knows of itself and the look
 * that goes with it, and leaves the LED alone.
 */
#include "client.h"
#include <signal.h>
#include <sys/stat.h>
#include <time.h>
#include "ledd.h"

#define FRAME_NS 20000000L	/* 50 frames a second */
#define LOOK_EVERY 0.25		/* seconds between looks at the unit's state */
#define FLOWING_BYTES 250000	/* in a quarter second: 8 Mbit/s and more is a stream */

static const char *device;
static volatile sig_atomic_t stopping;

static void on_signal(int sig)
{
	(void)sig;
	stopping = 1;
}

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* The levels to the driver. 0, or -1 while there is no driver to take them. */
static int put(struct led_levels l)
{
	struct w1700k_sdr_led req = { .red = l.red, .green = l.green, .blue = l.blue, .white = l.white };
	int fd = open(device, O_RDWR | O_CLOEXEC), ret;

	if (fd < 0)
		return -1;
	ret = ioctl(fd, W1700K_SDR_LED, &req);
	close(fd);
	return ret ? -1 : 0;
}

static int read_text(const char *path, char *text, size_t size)
{
	FILE *f = fopen(path, "r");
	size_t n;

	if (!f)
		return -1;
	n = fread(text, 1, size - 1, f);
	text[n] = 0;
	fclose(f);
	return 0;
}

#define LED_PORTS 4	/* the unit's stream ports, as given, and any other a stream is found on */

struct watch {
	char port[LED_PORTS][LED_PORT_NAME];		/* [0, given): --iface, in order */
	unsigned long long last_tx[LED_PORTS];
	int given, ports;
	char stream[LED_STREAM_PORTS][LED_PORT_NAME];	/* what the running stream leaves by */
	int stream_ports, stream_needs;			/* and how many of them it needs */
	const char *state, *done, *key;
	time_t state_mtime, key_mtime;
	long state_nsec, key_nsec;
	int seen_state;
};

/* What the button is doing: looked at every frame, read when it has changed. */
static void look_key(struct watch *w, struct led_key *k)
{
	char text[64];
	struct stat st;

	if (stat(w->key, &st)) {
		k->phase = LED_KEY_NONE;
		w->key_mtime = 0;
	} else if (st.st_mtime != w->key_mtime || st.st_mtim.tv_nsec != w->key_nsec) {
		if (!read_text(w->key, text, sizeof(text)))
			led_key_parse(text, k);
		w->key_mtime = st.st_mtime;
		w->key_nsec = st.st_mtim.tv_nsec;
	}
}

/* The place of a port in the table, added if there is room; -1 without. */
static int port_index(struct watch *w, const char *name)
{
	int i;

	for (i = 0; i < w->ports; i++)
		if (!strcmp(w->port[i], name))
			return i;
	if (w->ports == LED_PORTS)
		return -1;
	snprintf(w->port[w->ports], LED_PORT_NAME, "%s", name);
	w->last_tx[w->ports] = 0;
	return w->ports++;
}

static int port_carrier(const char *name)
{
	char path[96], text[8];

	snprintf(path, sizeof(path), "/sys/class/net/%s/carrier", name);
	return !read_text(path, text, sizeof(text)) && text[0] == '1';
}

/* What every port in the table has sent since the last look, summed. */
static unsigned long long ports_sent(struct watch *w)
{
	unsigned long long tx, sum = 0;
	char path[96], text[32];
	int i;

	for (i = 0; i < w->ports; i++) {
		snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/tx_bytes", w->port[i]);
		tx = !read_text(path, text, sizeof(text)) ? strtoull(text, NULL, 10) : 0;
		sum += tx - w->last_tx[i];
		w->last_tx[i] = tx;
	}
	return sum;
}

/* The link, as the unit's stream needs it. With no stream: any of the unit's stream ports has
 * its carrier, so there is a way out. With a stream: as many of the ports it leaves by as it
 * needs have: both where the two links together carry it, one of the two where either carries
 * it alone. *spare_down: such a stream has the one it needs and has lost the other, which was
 * there in case one went: it is whole, and its owner is told. A record that names no port (one
 * written before streams left by two) is judged as before, by the first port given.
 */
static int ports_link(struct watch *w, const struct led_status *s, int *spare_down)
{
	int i, up = 0;

	*spare_down = 0;
	if (s->streaming && w->stream_ports) {
		for (i = 0; i < w->stream_ports; i++)
			up += port_carrier(w->stream[i]);
		*spare_down = up >= w->stream_needs && up < w->stream_ports;
		return up >= w->stream_needs;
	}
	if (s->streaming)
		return port_carrier(w->port[0]);
	for (i = 0; i < w->given; i++)
		if (port_carrier(w->port[i]))
			return 1;
	return 0;
}

/* What the unit knows now. Returns 1 when the host has just rewritten the state record. */
static int look(struct watch *w, struct led_status *s)
{
	static char text[8192];
	struct stat st;
	int spoke = 0, i;

	if (stat(w->state, &st)) {
		led_parse_state(NULL, s);	/* no record: nothing loaded since boot */
		w->stream_ports = 0;
		w->seen_state = 0;
	} else if (!w->seen_state || st.st_mtime != w->state_mtime || st.st_mtim.tv_nsec != w->state_nsec) {
		if (!read_text(w->state, text, sizeof(text))) {
			led_parse_state(text, s);
			w->stream_ports = led_parse_interfaces(text, w->stream, &w->stream_needs);
			for (i = 0; i < w->stream_ports; i++)
				port_index(w, w->stream[i]);
		}
		spoke = w->seen_state;	/* not the record found at start */
		w->seen_state = 1;
		w->state_mtime = st.st_mtime;
		w->state_nsec = st.st_mtim.tv_nsec;
	}
	s->link = ports_link(w, s, &s->spare_down);
	s->flowing = ports_sent(w) >= FLOWING_BYTES;
	s->ended = s->streaming && !access(w->done, F_OK);
	return spoke;
}

static int report(struct watch *w)
{
	static const char *const patterns[] = { "steady", "breathing", "blinking", "rising" };
	const struct timespec quarter = { .tv_nsec = 250000000L };
	struct led_status s = { 0 };
	struct led_look l;

	look(w, &s);
	nanosleep(&quarter, NULL);	/* whether bytes leave the port takes two readings */
	w->seen_state = 0;
	look(w, &s);
	l = led_look_for(&s);
	printf("{\"at\":\"led\",\"link\":%d,\"spare_down\":%d,\"loaded\":%d,\"streaming\":%d,\"ended\":%d,\"unlocked\":%d"
	       ",\"flowing\":%d,\"reduced\":%d,\"rate_msps\":%d,\"look\":\"%s\",\"hue\":%.0f"
	       ",\"saturation\":%.2f,\"brightness\":%.2f,\"rainbow_seconds\":%.0f,\"caution_seconds\":%.1f}\n",
	       s.link, s.spare_down, s.loaded, s.streaming, s.ended, s.unlocked, s.flowing, s.reduced, s.rate_msps,
	       patterns[l.pattern], l.colour.h, l.colour.s, l.colour.b, l.turn, l.caution);
	return 0;
}

static void frame_sleep(void)
{
	const struct timespec t = { .tv_nsec = FRAME_NS };

	nanosleep(&t, NULL);
}

/* Render the engine until `until` (0: until stopped), looking at the unit's state unless `w` is NULL;
 * `shown`, if given, is what the button is doing (the demo's). */
static void run(struct led_engine *e, struct watch *w, const struct led_key *shown, float brightness, double until)
{
	struct led_key key = { 0 };
	struct led_levels last = { 0 }, l;
	struct led_status status = { 0 };
	struct led_look target;
	double t, looked = 0;
	struct hsb c;
	int first = 1;

	while (!stopping && (!until || now() < until)) {
		t = now();
		if (w && t - looked >= LOOK_EVERY) {
			looked = t;
			if (look(w, &status))
				led_engine_heard(e, t);
			if (t - e->started >= LED_BOOT_SECONDS) {	/* after the greeting */
				target = led_look_for(&status);
				led_engine_show(e, &target, t);
			}
		}
		if (w)
			look_key(w, &key);
		c = led_key_over(led_engine_at(e, t), shown ? shown : &key, t);
		c.b *= brightness;
		l = hsb_to_levels(c);
		if (first || memcmp(&l, &last, sizeof(l))) {
			if (!put(l)) {
				last = l;
				first = 0;
			}
		}
		frame_sleep();
	}
}

static void demo(float brightness, double seconds)
{
	static const struct {
		const char *name;
		struct led_status s;
	} states[] = {
		{ "no stream link (yellow, breathing)", { .link = 0 } },
		{ "link up, radio idle (white, brightening from low to full)", { .link = 1 } },
		{ "radio ready (green)", { .link = 1, .loaded = 1 } },
		{ "streaming 40 Msps, lossless (cyan, solid)", { .link = 1, .loaded = 1, .streaming = 1, .flowing = 1, .rate_msps = 40 } },
		{ "streaming 80 Msps, lossless (blue)", { .link = 1, .loaded = 1, .streaming = 1, .flowing = 1, .rate_msps = 80 } },
		{ "streaming 160 Msps, lossless (magenta)", { .link = 1, .loaded = 1, .streaming = 1, .flowing = 1, .rate_msps = 160 } },
		{ "streaming 160 Msps, reduced bits (the same colour, breathing)",
		  { .link = 1, .loaded = 1, .streaming = 1, .flowing = 1, .reduced = 1, .rate_msps = 160 } },
		{ "streaming 320 Msps, lossless (the rainbow, steady brightness)", { .link = 1, .loaded = 1, .streaming = 1, .flowing = 1, .rate_msps = 320 } },
		{ "streaming 320 Msps, reduced bits (the rainbow, breathing)",
		  { .link = 1, .loaded = 1, .streaming = 1, .flowing = 1, .reduced = 1, .rate_msps = 320 } },
		{ "streaming but nothing leaving the port (slow blink)",
		  { .link = 1, .loaded = 1, .streaming = 1, .rate_msps = 320 } },
		{ "warning: synthesizer out of lock (yellow blink)", { .link = 1, .loaded = 1, .unlocked = 1 } },
		{ "fault: the stream ended by itself (red blink)",
		  { .link = 1, .loaded = 1, .streaming = 1, .ended = 1, .rate_msps = 160 } },
		{ "radio ready again (green), with the host's acknowledgement", { .link = 1, .loaded = 1 } },
	};
	static const struct {
		const char *name;
		struct led_key key;
		double seconds;
	} keys[] = {
		{ "reset button held, the key is off: green rises (5 s), flashes and pulses (letting go switches it on), then blue (10 s: a new key)",
		  { .phase = LED_KEY_HELD, .slot = KEY_SLOT_OFF }, 13 },
		{ "let go in the blue: waiting for a key (blue, breathing)", { .phase = LED_KEY_WINDOW }, 6 },
		{ "a key has come and waits for the hand (magenta, two flashes and a rest)", { .phase = LED_KEY_PENDING }, 6 },
		{ "reset button held for that key: green rises (3 s), flashes and pulses (letting go keeps it, and so does 5 s)",
		  { .phase = LED_KEY_CONFIRM }, 5 },
		{ "the key is in (a flash, then green, steady for two seconds)", { .phase = LED_KEY_TAKEN }, 3.5 },
		{ "or a tap, or a minute without a press: the key that came is discarded (red, twice up and down)",
		  { .phase = LED_KEY_DISCARDED }, 2.5 },
		{ "reset button held, the key is on: red sinks (5 s), flashes and pulses (letting go switches it off)",
		  { .phase = LED_KEY_HELD, .slot = KEY_SLOT_ON }, 8 },
		{ "let go in the red: switched off (red, sinking into the dark)", { .phase = LED_KEY_OFF }, 3.5 },
		{ "held again and let go in the green: switched on (green, twice up)", { .phase = LED_KEY_ON }, 3.5 },
		{ "reset button held with nothing in the slot: white rises for all of 10 s (nothing to switch), then blue",
		  { .phase = LED_KEY_HELD, .slot = KEY_SLOT_EMPTY }, 12.5 },
		{ "let go too early: what had filled runs out", { .phase = LED_KEY_DRAIN, .held = 3.0, .slot = KEY_SLOT_OFF }, 2 },
		{ "the wait ended without a key, or a press ended it (the blue goes out)", { .phase = LED_KEY_CLOSED }, 2.5 },
		{ "reset button held 15 s with a key in the slot: red sinks and pulses, blue, then red blinking hard (letting go erases it)",
		  { .phase = LED_KEY_HELD, .slot = KEY_SLOT_ON }, 19 },
		{ "let go there: erased (the red pales as it sinks into the dark)", { .phase = LED_KEY_PURGED }, 3 },
		{ "the key could not be kept (red, three times)", { .phase = LED_KEY_FAILED }, 3 },
	};
	struct led_engine e;
	struct led_look target;
	unsigned int k;

	led_engine_start(&e, now());
	printf("starting (the hue once round, out of the dark)\n");
	fflush(stdout);
	run(&e, NULL, NULL, brightness, now() + LED_BOOT_SECONDS);
	for (k = 0; k < sizeof(states) / sizeof(states[0]) && !stopping; k++) {
		target = led_look_for(&states[k].s);
		led_engine_show(&e, &target, now());
		if (k + 1 == sizeof(states) / sizeof(states[0]))
			e.ack = now() + 1.5;
		printf("%s\n", states[k].name);
		fflush(stdout);
		run(&e, NULL, NULL, brightness, now() + seconds);
	}
	/* The reset button, over the green of a ready radio: each as long as it takes. */
	for (k = 0; k < sizeof(keys) / sizeof(keys[0]) && !stopping; k++) {
		struct led_key key = keys[k].key;

		key.since = now();
		printf("%s\n", keys[k].name);
		fflush(stdout);
		run(&e, NULL, &key, brightness, now() + keys[k].seconds);
	}
}

static int usage(void)
{
	fprintf(stderr, "usage: w1700k-led DEVICE [--state FILE] [--done FILE] [--key FILE] [--iface IF]... [--brightness B]\n"
		"       [--demo [SECONDS] | --show H S B | --status]\n");
	return 2;
}

int main(int argc, char **argv)
{
	struct sigaction sa = { .sa_handler = on_signal };
	static struct watch w = { .state = "/tmp/w1700k-state.json", .done = "/tmp/w1700k-stream.done",
				  .key = "/run/w1700k-key" };
	float brightness = 0.8f;
	struct led_engine e;
	struct hsb colour = { 0 };
	double demo_seconds = 0;
	int i, fd, show = 0, status = 0;

	if (argc < 2 || argv[1][0] == '-')
		return usage();
	device = argv[1];
	for (i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--state") && i + 1 < argc) {
			w.state = argv[++i];
		} else if (!strcmp(argv[i], "--done") && i + 1 < argc) {
			w.done = argv[++i];
		} else if (!strcmp(argv[i], "--key") && i + 1 < argc) {
			w.key = argv[++i];
		} else if (!strcmp(argv[i], "--iface") && i + 1 < argc) {
			if (port_index(&w, argv[++i]) < 0)
				return usage();
		} else if (!strcmp(argv[i], "--brightness") && i + 1 < argc) {
			brightness = led_clamp((float)atof(argv[++i]));
		} else if (!strcmp(argv[i], "--demo")) {
			demo_seconds = i + 1 < argc && argv[i + 1][0] != '-' ? atof(argv[++i]) : 5;
		} else if (!strcmp(argv[i], "--status")) {
			status = 1;
		} else if (!strcmp(argv[i], "--show") && i + 3 < argc) {
			show = 1;
			colour = (struct hsb){ (float)atof(argv[i + 1]), (float)atof(argv[i + 2]), (float)atof(argv[i + 3]) };
			i += 3;
		} else {
			return usage();
		}
	}
	fd = client_open(device, O_RDWR, W1700K_SDR_CAP_LED);	/* the driver, and that it has the LED */
	if (fd < 0)
		return 1;
	close(fd);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	if (show)
		return put(hsb_to_levels(colour)) ? client_fail(device) : 0;
	if (demo_seconds > 0) {
		demo(brightness, demo_seconds);
		return 0;
	}
	if (!w.ports)
		port_index(&w, "eth1");
	w.given = w.ports;
	if (status)
		return report(&w);
	led_engine_start(&e, now());
	run(&e, &w, NULL, brightness, 0);
	return 0;
}
