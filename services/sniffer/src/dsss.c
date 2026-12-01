// SPDX-License-Identifier: MIT
/* The DSSS and CCK receiver (wifi.h): 1 and 2 Mbit/s (clause 15: Barker spreading, DBPSK and
 * DQPSK) and 5.5 and 11 Mbit/s (clause 16: CCK), behind the long or the short preamble.
 *
 * Optimizations:
 *   - ARM64 NEON 8-tap complex sinc interpolation in chips() (4 FMAs vs 16 scalar muls).
 *   - Cached per-chip CFO rotator `dw` (skips cos/sin across normal + early/late timing calls).
 *   - 7-bit register descrambler (eliminates 6-byte memmove on every bit).
 *   - Optional pre-PSDU header_peek short-circuit for <28-byte control frames in mgmt mode.
 */
#include <math.h>
#include <stdlib.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "wifi.h"

#define TC (20.0 / 11.0)	/* samples per chip */
#define SYMBOL 20		/* samples per Barker symbol */
#define PHASES 64
#define TAPS 8
#define TWO_PI 6.283185307179586
#define INV_TWO_PI (1.0 / TWO_PI)
#define SYNC_HUNT 220		/* symbols to an SFD: the long preamble's 144 and room */
#define CFO_SYMBOLS 24
#define TRACK_EVERY 4		/* symbols between early/late looks */
#define TRACK_LOOKS 8		/* looks per timing correction */

static const int8_t barker[11] = { 1, -1, 1, 1, -1, 1, 1, 1, -1, -1, -1 };

struct dsss {
	float interp[PHASES + 1][TAPS];
	uint8_t *bits, *psdu;
};

struct state {
	struct cstream *s;
	const struct dsss *d;
	double ts;		/* where the next symbol begins */
	double omega;		/* carrier offset, radians a sample */
	double dw_omega;	/* omega corresponding to cached dw */
	cf dw;			/* exp(-j * omega * TC) */
	double t_ref, phase;	/* the carrier's phase at t_ref */
	cf prev;		/* the symbol before, despread */
	uint8_t hist;		/* the descrambler: 7-bit shift register, bit 0 latest */
	float early, late;
	int looks, count;
	double chip_power, sym_power;
	int power_n;
};

struct dsss *dsss_new(void)
{
	struct dsss *d = calloc(1, sizeof(*d));

	if (!d)
		return NULL;
	d->bits = malloc(8 * WIFI_LEGACY_PSDU_MAX + 64);
	d->psdu = malloc(WIFI_LEGACY_PSDU_MAX + 8);
	if (!d->bits || !d->psdu) {
		dsss_free(d);
		return NULL;
	}
	/* A sample between samples: a sinc a little under the band's edge, under a Hann window. */
	for (int p = 0; p <= PHASES; p++) {
		double mu = (double)p / PHASES, sum = 0;

		for (int j = 0; j < TAPS; j++) {
			double x = (j - 3) - mu, a = 0.9 * 3.141592653589793 * x;
			double w = 0.5 + 0.5 * cos(TWO_PI * x / TAPS);

			d->interp[p][j] = (float)((fabs(a) < 1e-9 ? 1.0 : sin(a) / a) * w);
			sum += d->interp[p][j];
		}
		for (int j = 0; j < TAPS; j++)
			d->interp[p][j] = (float)(d->interp[p][j] / sum);
	}
	return d;
}

void dsss_free(struct dsss *d)
{
	if (d) {
		free(d->bits);
		free(d->psdu);
		free(d);
	}
}

/* `n` chips from time `t` on (the first chip's centre is half a chip later), the carrier offset
 * taken out. 0, or -1 at the stream's end. */
static int chips(struct state *st, double t, int n, cf *out)
{
	int64_t first = (int64_t)floor(t) - 4;
	const cf *x = cs_window(st->s, first, 32);
	double phase = -(st->phase + st->omega * (t + 0.5 * TC - st->t_ref));
	cf w, dw;

	if (!x)
		return -1;
	if (st->omega != st->dw_omega) {
		double step = -st->omega * TC;

		st->dw = (float)cos(step) + I * (float)sin(step);
		st->dw_omega = st->omega;
	}
	dw = st->dw;
	phase -= TWO_PI * floor(phase * INV_TWO_PI);
	w = cosf((float)phase) + I * sinf((float)phase);
	double tc = t + 0.5 * TC - (double)first;

	for (int c = 0; c < n; c++, tc += TC) {
		int i0 = (int)tc;
		const float *h = st->d->interp[(int)((tc - (double)i0) * PHASES + 0.5)];
		const cf *xp = x + i0 - 3;
		cf v;
#if defined(__ARM_NEON)
		const float *xf = (const float *)(const void *)xp;
		float32x4x2_t a = vld2q_f32(xf);
		float32x4x2_t b = vld2q_f32(xf + 8);
		float32x4_t h0 = vld1q_f32(h);
		float32x4_t h1 = vld1q_f32(h + 4);
		float vr = vaddvq_f32(vfmaq_f32(vmulq_f32(a.val[0], h0), b.val[0], h1));
		float vi = vaddvq_f32(vfmaq_f32(vmulq_f32(a.val[1], h0), b.val[1], h1));

		v = vr + I * vi;
#else
		float vr = 0, vi = 0;

		for (int j = 0; j < TAPS; j++) {
			float hj = h[j];

			vr += crealf(xp[j]) * hj;
			vi += cimagf(xp[j]) * hj;
		}
		v = vr + I * vi;
#endif
		out[c] = v * w;
		w *= dw;
	}
	return 0;
}

static cf despread(const cf *c)
{
	return (c[0] - c[1] + c[2] + c[3] - c[4] + c[5] + c[6] + c[7] - c[8] - c[9] - c[10]);
}

/* A timing look: the same symbol half a chip early and late. `ref`: the eight (CCK) or eleven
 * chips' code word, conjugated. */
static int look(struct state *st, const cf *ref, int n)
{
	cf c[11], e = 0, l = 0;

	if (chips(st, st->ts - 0.5 * TC, n, c))
		return -1;
	for (int i = 0; i < n; i++)
		e += c[i] * ref[i];
	if (chips(st, st->ts + 0.5 * TC, n, c))
		return -1;
	for (int i = 0; i < n; i++)
		l += c[i] * ref[i];
	st->early += crealf(e * conjf(e));
	st->late += crealf(l * conjf(l));
	if (++st->looks >= TRACK_LOOKS) {
		float sum = st->early + st->late;

		if (sum > 0)
			st->ts += 0.125 * (double)((st->late - st->early) / sum) * TC;
		st->early = st->late = 0;
		st->looks = 0;
	}
	return 0;
}

/* The carrier's phase brought up to the symbol that begins at ts. */
static void carry(struct state *st)
{
	double p = st->phase + st->omega * (st->ts - st->t_ref);

	st->phase = p - TWO_PI * floor(p * INV_TWO_PI);
	st->t_ref = st->ts;
}

/* The next Barker symbol, despread; the sampling point watched. */
static int barker_symbol(struct state *st, cf *z)
{
	static const cf ref[11] = { 1, -1, 1, 1, -1, 1, 1, 1, -1, -1, -1 };
	cf c[11];

	carry(st);
	if (chips(st, st->ts, 11, c))
		return -1;
	*z = despread(c);
	{
		float cp = 0.0f;

		for (int i = 0; i < 11; i++) {
			float cr = crealf(c[i]), ci = cimagf(c[i]);

			cp += cr * cr + ci * ci;
		}
		st->chip_power += (double)cp;
	}
	st->sym_power += (double)(crealf(*z) * crealf(*z) + cimagf(*z) * cimagf(*z));
	st->power_n++;
	if (!(st->count++ % TRACK_EVERY) && look(st, ref, 11))
		return -1;
	st->ts += SYMBOL;
	cs_release(st->s, (int64_t)st->ts - 4 * SYMBOL);
	return 0;
}

/* The phase step from the symbol before, as quarter turns 0..3; the carrier trimmed by what is
 * left over. `binary`: only 0 and 2 are steps. `turn`: quarter turns the step carries anyway
 * (CCK's odd symbols). `period`: samples between the two symbols. */
static int phase_step(struct state *st, cf z, int binary, int turn, double period)
{
	static const cf unit[4] = { 1, I, -1, -I };
	cf d = turn ? z * conjf(st->prev) * conjf(unit[turn & 3]) : z * conjf(st->prev);
	float err;
	int q;

	if (binary) {
		if (crealf(d) < 0) {
			q = 2;
			err = atan2f(-cimagf(d), -crealf(d));
		} else {
			q = 0;
			err = atan2f(cimagf(d), crealf(d));
		}
	} else {
		float a = atan2f(cimagf(d), crealf(d));

		q = (int)lrintf(a * 0.63661977f) & 3;
		err = cargf(d * conjf(unit[q]));
	}
	st->omega += 0.02 * (double)err / period;
	st->prev = z;
	return q;
}

static inline uint8_t descramble(struct state *st, int bit)
{
	uint8_t b = (uint8_t)(bit & 1);
	uint8_t out = (uint8_t)((b ^ (st->hist >> 3) ^ (st->hist >> 6)) & 1u);

	st->hist = (uint8_t)(((st->hist << 1) | b) & 0x7fu);
	return out;
}

/* One Barker symbol to one (DBPSK) or two (DQPSK) descrambled bits. */
static int barker_bits(struct state *st, int dqpsk, uint8_t *out)
{
	/* DQPSK (15.4.6.4): the step 0, 1, 2, 3 quarter turns for dibits (d0, d1) 00, 01, 11, 10 */
	static const uint8_t first[4] = { 0, 0, 1, 1 }, second[4] = { 0, 1, 1, 0 };
	cf z;
	int q;

	if (barker_symbol(st, &z))
		return -1;
	q = phase_step(st, z, !dqpsk, 0, SYMBOL);
	if (!dqpsk) {
		out[0] = descramble(st, q == 2);
		return 0;
	}
	out[0] = descramble(st, first[q]);
	out[1] = descramble(st, second[q]);
	return 0;
}

/* One CCK symbol (16.4.6.5, 16.4.6.6) to four or eight descrambled bits. `n`: its number in the
 * PSDU; the odd ones carry half a turn more. */
static int cck_symbol(struct state *st, int full, int n, uint8_t *out)
{
	static const cf unit[4] = { 1, I, -1, -I };
	static const uint8_t first[4] = { 0, 0, 1, 1 }, second[4] = { 0, 1, 1, 0 };
	cf r[8], best = 0, ref[8];
	float most = -1;
	int p2 = 0, p3 = 0, p4 = 0, q, b = 0;

	carry(st);
	if (chips(st, st->ts, 8, r))
		return -1;
	for (int i2 = 0; i2 < 4; i2++) {
		cf w2 = conjf(unit[i2]);
		cf a0 = r[0] * w2 + r[1], a1 = r[2] * w2 - r[3], a2 = r[4] * w2 + r[5], a3 = r[7] - r[6] * w2;

		if (!full && !(i2 & 1))
			continue;		/* 5.5 Mbit/s: phi2 is a quarter or three quarters */
		for (int i3 = 0; i3 < (full ? 4 : 1); i3++) {
			cf w3 = conjf(unit[i3]), b0 = a0 * w3 + a1, b1 = a2 * w3 + a3;
			float b0r = crealf(b0), b0i = cimagf(b0), b1r = crealf(b1), b1i = cimagf(b1);
			float base = b0r * b0r + b0i * b0i + b1r * b1r + b1i * b1i;
			float pre = b1r * b0r + b1i * b0i;
			float pim = b1i * b0r - b1r * b0i;
			int i4;
			float add;

			if (!full) {
				i4 = pre >= 0.0f ? 0 : 2;
				add = fabsf(pre);
			} else if (fabsf(pre) >= fabsf(pim)) {
				i4 = pre >= 0.0f ? 0 : 2;
				add = fabsf(pre);
			} else {
				i4 = pim >= 0.0f ? 3 : 1;
				add = fabsf(pim);
			}
			float m = base + 2.0f * add;

			if (m > most) {
				most = m;
				best = b0 * conjf(unit[i4]) + b1;
				p2 = i2;
				p3 = i3;
				p4 = i4;
			}
		}
	}
	{
		float cp = 0.0f;

		for (int i = 0; i < 8; i++) {
			float cr = crealf(r[i]), ci = cimagf(r[i]);

			cp += cr * cr + ci * ci;
		}
		st->chip_power += (double)cp;
	}
	if (!(st->count++ % TRACK_EVERY)) {
		const int turns[8] = { p2 + p3 + p4, p3 + p4, p2 + p4, p4 + 2, p2 + p3, p3, p2 + 2, 0 };

		for (int i = 0; i < 8; i++)
			ref[i] = conjf(unit[turns[i] & 3]);
		if (look(st, ref, 8))
			return -1;
	}
	q = phase_step(st, best, 0, n & 1 ? 2 : 0, 8 * TC);
	out[b++] = descramble(st, first[q]);
	out[b++] = descramble(st, second[q]);
	if (full) {
		/* QPSK (16.4.6.5): 0, 1, 2, 3 quarter turns for dibits 00, 01, 10, 11 */
		out[b++] = descramble(st, p2 >> 1);
		out[b++] = descramble(st, p2 & 1);
		out[b++] = descramble(st, p3 >> 1);
		out[b++] = descramble(st, p3 & 1);
		out[b++] = descramble(st, p4 >> 1);
		out[b++] = descramble(st, p4 & 1);
	} else {
		out[b++] = descramble(st, p2 == 3);
		out[b++] = descramble(st, p4 == 2);
	}
	st->ts += 8 * TC;
	cs_release(st->s, (int64_t)st->ts - 4 * SYMBOL);
	return 0;
}

static unsigned int field(const uint8_t *bits, int from, int count)
{
	unsigned int v = 0;

	for (int i = 0; i < count; i++)
		v |= (unsigned int)(bits[from + i] & 1u) << i;
	return v;
}

int64_t dsss_receive(struct dsss *d, struct cstream *s, double symbol, const struct wifi_cfg *cfg,
		     wifi_ppdu_fn fn, void *ctx)
{
	struct state st = { .s = s, .d = d, .ts = symbol, .t_ref = symbol, .dw_omega = 1e30, .dw = 1.0f };
	struct wifi_ppdu p = { .format = WIFI_FMT_DSSS };
	uint8_t head[48], bit[8];
	unsigned int sfd = 0, signal, service, micros, crc = 0;
	cf z, acc = 0;
	double amp2, noise;
	int found = 0, octets, symbols, per, ask;
	int64_t resume;

	(void)barker;
	while (symbol < (double)s->base + 8)
		symbol += SYMBOL;
	st.ts = st.t_ref = symbol;
	resume = (int64_t)symbol + (SYNC_HUNT - 144) * SYMBOL;

	/* The carrier offset, from symbols despread as they come. */
	for (int m = 0; m < CFO_SYMBOLS; m++) {
		cf c[11], step;

		if (chips(&st, symbol + (double)m * SYMBOL, 11, c))
			return -1;
		z = despread(c);
		if (m) {
			step = z * conjf(st.prev);
			acc += step * step;
		}
		st.prev = z;
	}
	st.omega = (double)cargf(acc) / 2 / SYMBOL;
	st.prev = 0;

	/* SYNC and the SFD, at 1 Mbit/s: 0xF3A0 behind the long preamble, 0x05CF behind the short,
	 * either sent least significant bit first. */
	for (int m = 0; m < SYNC_HUNT && !found; m++) {
		if (barker_bits(&st, 0, bit))
			return -1;
		sfd = (sfd >> 1) | (unsigned int)bit[0] << 15;
		if (m >= 15 + 7)
			found = sfd == 0xf3a0 ? 1 : sfd == 0x05cf ? 2 : 0;
		if (m == 31 && !found && st.sym_power < 0.22 * 11.0 * st.chip_power)
			break;
	}
	if (!found)
		return resume;
	resume = (int64_t)st.ts;
	p.short_preamble = found == 2;
	p.start = (int64_t)(st.ts + 0.5) - (p.short_preamble ? 72 : 144) * SYMBOL;
	amp2 = st.sym_power / st.power_n / 121.0;
	noise = st.chip_power / st.power_n / 11.0 - amp2;
	p.power = (float)(st.chip_power / st.power_n / 11.0);
	p.snr_db = (float)(10.0 * log10(amp2 / (noise > 1e-6 * amp2 ? noise : 1e-6 * amp2)));

	/* The PLCP header: 48 bits at 1 Mbit/s, or at 2 behind the short preamble. */
	for (int i = 0; i < 48; i += p.short_preamble ? 2 : 1)
		if (barker_bits(&st, p.short_preamble, head + i))
			return -1;
	for (int i = 0; i < 16; i++)
		crc |= (unsigned int)head[32 + i] << (15 - i);
	resume = (int64_t)st.ts;
	if (crc != wifi_crc16_plcp(head, 32))
		return resume;
	signal = field(head, 0, 8);
	service = field(head, 8, 8);
	micros = field(head, 16, 16);
	switch (signal) {
	case 0x0a:
		octets = (int)micros / 8;
		symbols = 8 * octets;
		per = 1;
		break;
	case 0x14:
		octets = (int)micros / 4;
		symbols = 4 * octets;
		per = 2;
		break;
	case 0x37:
		octets = (int)(micros * 11 / 16);
		symbols = 2 * octets;
		per = 4;
		break;
	case 0x6e:
		octets = (int)(micros * 11 / 8) - (service & 0x80u ? 1 : 0);
		symbols = octets;
		per = 8;
		break;
	default:
		return resume;
	}
	if (octets < 1 || octets > WIFI_LEGACY_PSDU_MAX || (p.short_preamble && per == 1))
		return resume;
	p.rate_500k = (uint16_t)(signal / 5);
	p.length = (uint32_t)octets;
	p.cfo_hz = (float)(st.omega * WIFI_FS / TWO_PI);
	p.psdu_start = (int64_t)(st.ts + 0.5);
	p.end = p.psdu_start + (int64_t)micros * SYMBOL;
	if (cfg->header_peek) {
		int why = cfg->header_peek(ctx, &p);

		if (why) {
			p.why = (uint8_t)why;
			fn(ctx, &p, NULL);
			return p.end;
		}
	}
	ask = cfg->peek && octets > WIFI_PEEK ? 8 * WIFI_PEEK / per : 0;

	for (int n = 0; n < symbols; n++) {
		int bad = per >= 4 ? cck_symbol(&st, per == 8, n, d->bits + n * per)
				   : barker_bits(&st, per == 2, d->bits + n * per);

		if (bad) {
			p.why = WIFI_WHY_TRUNCATED;
			fn(ctx, &p, NULL);
			return -1;
		}
		if (n + 1 == ask) {
			uint8_t peek_head[WIFI_PEEK] = { 0 };
			int why;

			for (int i = 0; i < 8 * WIFI_PEEK; i++)
				if (d->bits[i])
					peek_head[i >> 3] |= (uint8_t)(1u << (i & 7));
			why = cfg->peek(ctx, &p, peek_head);
			if (why) {
				p.why = (uint8_t)why;
				fn(ctx, &p, NULL);
				return p.end;
			}
		}
	}
	memset(d->psdu, 0, (size_t)octets);
	for (int i = 0; i < 8 * octets; i++)
		if (d->bits[i])
			d->psdu[i >> 3] |= (uint8_t)(1u << (i & 7));
	fn(ctx, &p, d->psdu);
	return p.end;
}
