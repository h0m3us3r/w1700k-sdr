/* SPDX-License-Identifier: MIT */
/* RF control while streaming: a mailbox in the WM mailbox page that the host fills through
 * W1700K_SDR_CTL (the stream's pump does the writes between sweeps), and a resumable op
 * interpreter the producer runs between chunks.
 *
 * The host writes the ops, then COUNT, CLEANUP and REQ (a new nonzero number). The
 * interpreter runs ops until CTL_BUDGET cycles have passed and never waits inside a call:
 * DELAY, an unmet POLL and the VCO search's settling return and resume on the next call, so a
 * slow sequence costs the stream only the time its register accesses take. When the program
 * ends (all ops, or the first hard failure) it writes STATUS, CYCLES, SOFT and ACK = REQ.
 * CLEANUP = index | guard << 16: a hard failure at an op in [guard, index) jumps to index and
 * runs the rest, still reporting the first failure.
 *
 * Ops are {op, a, b, c}; op = opcode [7:0] | flags [11:8] | arg [31:12]. Flag SOFT: a timeout
 * is counted in SOFT and the program goes on (the firmware ignores its own lock-poll
 * timeouts). arg is the DELAY/POLL time in microseconds.
 *   W32 a=addr b=value          RMW32 a=addr b=mask c=value     R32 a=addr -> res
 *   DELAY                       POLL a=addr b=mask c=value -> res = last read
 *   AW a=reg b=value            AR a=reg -> res                 ARMW a=reg b=mask c=value
 *   APOLL a=reg b=mask c=value -> res = last read
 *   SAR a=die -> res = the VCO band code
 *   RF a=command | band << 8, b, c -> res = its outcome: our WM's builder (radio/rfctl.h, published
 *      at MT7996_PROBE_OWN_WM_RF_BUILD) expands the command into ops of the kinds above, which run
 *      inside the RF op exactly as a posted program's do (resumable, the same budget, lock-poll
 *      timeouts in SOFT); its report goes to the RF block (probe_page.h "RF commands")
 * An A-die reg is die << 16 | k << 12 | index (k: chain 0..4, 15 the die's TOP bank; index is
 * a 12-bit register number). Each A-die access is one SPI transaction under CONN semaphore 12,
 * taken and released around it, as the ROM does. The words, opcodes and codes are
 * MT7996_PROBE_CTL_* (hw/mt7996/probe_page.h).
 *
 * The guard. A raw op reaches any MCU address and any A-die register, and a few of those are
 * not a host's to reach by mistake: what would let the radio transmit, what programs an eFuse,
 * and the accesses the headers mark HAZARD because they wedge a die or the MCU until a power
 * cycle. A posted program's raw ops are judged before they run (ctl_denied) and such an op ends
 * the program with MT7996_PROBE_CTL_DENIED (which ops: guard.h), unless the host has unlocked the WM
 * (MT7996_PROBE_OWN_WM_UNLOCK: for development, until the next load). The firmware's own
 * programs, an RF op's, are not judged: they are ours. One rule is applied at each A-die
 * transaction instead, to every program, an RF op's too: a die that is off on this board (our
 * WM's radio state word, radio_cmd.h RADIO_STATE_OFF: the W1701K's MT7975) is only read for what
 * it is, and that MT7975 under the bring-up asked for it is judged by its own map (ctl_adie,
 * guard.h ctl_die_off_denied; the RF builder never names a die that is off). It is
 * there because ctl_adie is not inlined into the producer's loop, whose code it leaves as it was.
 * This keeps a mistake out; it is no wall against the host, which loads the firmware and can
 * unlock it.
 */
#include "hw/adie/adie.h"
#include "hw/adie/mt7977.h"
#include "hw/adie/sx.h"
#include "hw/mt7996/mcu_periph.h"
#include "hw/mt7996/probe_page.h"

#include "adie_spi.h"
#include "guard.h"
#include "occ.h"
#include "../radio/rfctl.h"

struct ctl {
	uint32_t req, pc, count, started, wait_from, served, calls, cleanup, guard, failed, soft;
	uint32_t sub, sar_i, sar_acc, sar_low;
	const struct rfctl_op *rf;	/* an RF op's program while it runs, else 0 */
	uint32_t rf_pc, rf_count, rf_out, rf_check, rf_unlocked;
	uint32_t chunk, chunk0;		/* the producer keeps chunk = chunks published */
	int active;
	/* The longest slice (cycles), the longest a slice may be while a stream runs (cycles; 0: not
	 * known yet, or no stream), whether one was longer, and where the stream's rate was last
	 * taken (ctl_rate). */
	uint32_t slice_max, slice_limit, stalled, rate_chunk;
	uint64_t rate_at;
	/* An A-die transaction under way (ctl_adie): CTL_SPI_*, when that began, and the channel's
	 * status word and busy bit. `word`: what an op of two transactions keeps between them. */
	uint32_t spi, spi_from, spi_status, spi_busy, word;
	struct occ occ;			/* occupancy beside the stream (occ.h), a step once in 1024 idle calls */
};
#define CTL_SPI_SEMA	1u	/* waiting for the semaphore */
#define CTL_SPI_BUSY	2u	/* started, the semaphore held */

/* A stream's rate is taken over at least this many chunks. */
#define CTL_RATE_CHUNKS	64u
/* A slice may last three quarters of a lap of the capture ring, in chunks. */
#define CTL_SLICE_CHUNKS (RING / MT7996_IQ_CHUNK_BYTES / 4 * 3)

/* An op's return when it resumes on the next call: no CTL status code (BAD_OP is 1). */
#define CTL_YIELD 0xffffffffu

/* A wait inside an op: 1 while it lasts (the caller yields), 0 once `us` have passed. */
static int ctl_waiting(struct ctl *c, uint32_t us)
{
	if (!c->wait_from)
		c->wait_from = rdcycle() | 1;
	if (rdcycle() - c->wait_from < us * MT7996_MCU_CYCLES_PER_US)
		return 1;
	c->wait_from = 0;
	return 0;
}

/* One A-die SPI transaction, not waited for: 0 done (a read's value in *val), CTL_YIELD while it
 * is under way (call again with the same register), else a CTL code.
 *
 * A transaction is about 13 us of the SPI block's own time, and the interpreter used to spend
 * them in a loop on the busy bit (adie_xfer). The producer that runs these slices is packing a
 * 320 Msps stream with a few percent of its time to spare, and control work is let in only
 * while the stream is less than MT7996_PROBE_CTL_LAG_CHUNKS behind: every transaction put it
 * two chunks further behind and then waited for the packer to win them back. A retune, about
 * 135 transactions and 1.8 ms at 160 Msps, took 0.3 to 3.9 s at 320 Msps, and the host gave up
 * on it after 2 s. [measured] Started and left, a transaction costs the producer two register
 * visits, and the block does its 13 us while chunks are packed.
 *
 * The semaphore is held from the start to the end of the transaction, across calls. Nothing
 * else on this core asks for it meanwhile: radio commands and calls are served only while no
 * program is under way (wm.c), and a producer that ends with one under way settles it
 * (ctl_settle). */
static int ctl_unlocked(void);

static uint32_t ctl_adie(struct ctl *c, uint32_t reg, int read, uint32_t *val)
{
	struct adie_route r;

	if (adie_route(reg, &r))
		return MT7996_PROBE_CTL_BAD_OP;
	if (c->spi != CTL_SPI_BUSY) {
		if (!c->spi) {
			/* The guard's die rule (guard.h) here, as the transaction starts, and not with
			 * ctl_denied: this function is not inlined into the producer's loop. */
			if (ctl_die_off_denied(reg, read, read ? 0 : *val, R32(MT7996_PROBE_OWN_WM_RADIO_STATE)) &&
			    !ctl_unlocked())
				return MT7996_PROBE_CTL_DENIED;
			c->spi = CTL_SPI_SEMA;
			c->spi_from = rdcycle();
		}
		if (!ADIE_SEMA_GRANTED(R32(ADIE_SEMA_ACQ_MCU))) {	/* a READ is the acquire */
			if (rdcycle() - c->spi_from <= 1000u * MT7996_MCU_CYCLES_PER_US)
				return CTL_YIELD;
			c->spi = 0;
			return MT7996_PROBE_CTL_SEMA;
		}
		if (R32(r.m + ADIE_SPI_STATUS) & r.busy) {
			R32(ADIE_SEMA_REL_MCU) = ADIE_SEMA_REL_VAL;
			c->spi = 0;
			return MT7996_PROBE_CTL_BUSY;
		}
		adie_start(&r, reg, read, read ? 0 : *val);
		c->spi = CTL_SPI_BUSY;
		c->spi_from = rdcycle();
		c->spi_status = r.m + ADIE_SPI_STATUS;
		c->spi_busy = r.busy;
	}
	if (R32(c->spi_status) & c->spi_busy) {
		if (rdcycle() - c->spi_from <= 1000u * MT7996_MCU_CYCLES_PER_US)
			return CTL_YIELD;
		R32(ADIE_SEMA_REL_MCU) = ADIE_SEMA_REL_VAL;
		c->spi = 0;
		return MT7996_PROBE_CTL_SPI;
	}
	if (read)
		*val = R32(r.m + r.rd);
	R32(ADIE_SEMA_REL_MCU) = ADIE_SEMA_REL_VAL;
	c->spi = 0;
	return MT7996_PROBE_CTL_OK;
}

/* A transaction left under way by a program that will not be resumed (the stream ended): waited
 * for, and the semaphore given back, so that the next one finds the channel idle and the
 * semaphore free. */
static inline void ctl_settle(struct ctl *c)
{
	uint32_t t0 = rdcycle();

	if (c->spi == CTL_SPI_BUSY) {
		while (R32(c->spi_status) & c->spi_busy)
			if (rdcycle() - t0 > 1000u * MT7996_MCU_CYCLES_PER_US)
				break;
		R32(ADIE_SEMA_REL_MCU) = ADIE_SEMA_REL_VAL;
	}
	c->spi = 0;
	occ_settle(&c->occ);
}

/* The VCO band search (as the WM firmware does it, mt7977.h): 10 steps, each a measurement
 * (SX_CMD = MEASURE, 10 us, SX_CMD = PREP), comparator SX_CMP.KEEP kept as the next code bit, and
 * the next trial code written to SX_BAND[31:20] (the preset bits kept) and SX_BAND2[31:20].
 * Returns 0 done, CTL_YIELD, else a CTL code. One transaction to a state (c->sub): each may
 * yield, and the op is called again from where it was. */
static uint32_t sx_sar(struct ctl *c, uint32_t die, uint32_t *res)
{
	uint32_t sx = MT7996_PROBE_CTL_AREG(die, MT7977_K_SX, 0), v, e, code;

	for (;;) {
		switch (c->sub) {
		case 0:
			if ((e = ctl_adie(c, sx | ADIE_SX_BAND, 1, &v)))
				return e;
			c->sar_low = v & ADIE_SX_BAND_PRESET;
			c->sar_acc = 0;
			c->sar_i = 0;
			c->sub = 1;
			/* fall through */
		case 1:
			v = ADIE_SX_CMD_MEASURE;
			if ((e = ctl_adie(c, sx | ADIE_SX_CMD, 0, &v)))
				return e;
			c->sub = 2;
			/* fall through */
		case 2:
			if (ctl_waiting(c, ADIE_SX_SETTLE_US))
				return CTL_YIELD;
			c->sub = 3;
			/* fall through */
		case 3:
			v = ADIE_SX_CMD_PREP;
			if ((e = ctl_adie(c, sx | ADIE_SX_CMD, 0, &v)))
				return e;
			c->sub = 4;
			/* fall through */
		case 4:
			if ((e = ctl_adie(c, sx | ADIE_SX_CMP, 1, &v)))
				return e;
			c->sar_acc = (c->sar_acc +
				      (HW_GET(ADIE_SX_CMP_KEEP, v) << (MT7977_SAR_STEPS - 1 - c->sar_i))) & 0xffff;
			c->sub = 5;
			/* fall through */
		case 5:
			v = HW_PREP(ADIE_SX_BAND_WORD, MT7977_SAR_CODE(c->sar_acc, c->sar_i)) | c->sar_low;
			if ((e = ctl_adie(c, sx | ADIE_SX_BAND, 0, &v)))
				return e;
			c->sub = 6;
			/* fall through */
		default:
			code = MT7977_SAR_CODE(c->sar_acc, c->sar_i);
			v = HW_PREP(ADIE_SX_BAND2_WORD, code);
			if ((e = ctl_adie(c, sx | ADIE_SX_BAND2, 0, &v)))
				return e;
			if (++c->sar_i < MT7977_SAR_STEPS) {
				c->sub = 1;
				continue;
			}
			*res = code;
			c->sub = 0;
			return 0;
		}
	}
}

/* One op {op, a, b, cc} other than RF: 0 done, CTL_YIELD (resume this op next call), else a hard
 * failure code. */
static uint32_t ctl_exec(struct ctl *c, uint32_t op, uint32_t a, uint32_t b, uint32_t cc, uint32_t *res)
{
	uint32_t arg = HW_GET(MT7996_PROBE_CTL_OP_ARG, op), v, e;

	switch (HW_GET(MT7996_PROBE_CTL_OP_CODE, op)) {
	case MT7996_PROBE_CTL_OP_END:
		return 0;
	case MT7996_PROBE_CTL_OP_W32:
		R32(a) = b;
		return 0;
	case MT7996_PROBE_CTL_OP_RMW32:
		R32(a) = (R32(a) & ~b) | cc;
		return 0;
	case MT7996_PROBE_CTL_OP_R32:
		*res = R32(a);
		return 0;
	case MT7996_PROBE_CTL_OP_DELAY:
		return ctl_waiting(c, arg) ? CTL_YIELD : 0;
	case MT7996_PROBE_CTL_OP_POLL:
		*res = v = R32(a);
		if ((v & b) == cc) {
			c->wait_from = 0;
			return 0;
		}
		return ctl_waiting(c, arg) ? CTL_YIELD : MT7996_PROBE_CTL_TIMEOUT;
	case MT7996_PROBE_CTL_OP_AW:
		v = b;
		return ctl_adie(c, a, 0, &v);
	case MT7996_PROBE_CTL_OP_AR:
		return ctl_adie(c, a, 1, res);
	case MT7996_PROBE_CTL_OP_ARMW:
		/* two transactions: the word read is kept while the second is under way */
		if (!c->sub) {
			if ((e = ctl_adie(c, a, 1, &v)))
				return e;
			c->word = (v & ~b) | cc;
			c->sub = 1;
		}
		if ((e = ctl_adie(c, a, 0, &c->word)))
			return e;
		*res = c->word;
		c->sub = 0;
		return 0;
	case MT7996_PROBE_CTL_OP_APOLL:
		if ((e = ctl_adie(c, a, 1, &v)))
			return e;
		*res = v;
		if ((v & b) == cc) {
			c->wait_from = 0;
			return 0;
		}
		return ctl_waiting(c, arg) ? CTL_YIELD : MT7996_PROBE_CTL_TIMEOUT;
	case MT7996_PROBE_CTL_OP_SAR:
		return sx_sar(c, a, res);
	}
	return MT7996_PROBE_CTL_BAD_OP;
}

/* An RF op. On its first execution our WM's builder makes the command's program and the RF block
 * gets its header; then the program's ops run here as a posted program's do, from op `out` on each
 * result into the RF block, yielding when an op waits or the slice's budget (from t0) is spent.
 * Returns as an op does; res: OK, MT7996_PROBE_CTL_RF_UNLOCKED when the check op read an unlocked
 * VCO, or the failure | the failing op of the program << 8. */
static uint32_t ctl_rf(struct ctl *c, uint32_t t0, uint32_t a, uint32_t b, uint32_t cc, uint32_t *res)
{
	const struct rfctl_op *o;
	struct rfctl_prog p;
	rfctl_build_fn build;
	uint32_t e, v, i;

	if (!c->rf) {
		build = (rfctl_build_fn)(uintptr_t)R32(MT7996_PROBE_OWN_WM_RF_BUILD);
		e = R32(MT7996_PROBE_OWN_WM_STATUS) == MT7996_PROBE_OWN_WM_MAGIC && build ? build(a, b, cc, &p) :
		    MT7996_PROBE_CTL_BAD_OP;
		if (e) {
			*res = e;
			return e;
		}
		R32(MT7996_PROBE_CTL_RF_LO) = p.lo;
		R32(MT7996_PROBE_CTL_RF_LO_HI) = p.lo_hi;
		R32(MT7996_PROBE_CTL_RF_OPS) = p.count;
		R32(MT7996_PROBE_CTL_RF_OUTS) = p.count - p.out;
		for (i = 0; i < MT7996_PROBE_CTL_RF_OUT_MAX; i++)
			R32(MT7996_PROBE_CTL_RF_OUT(i)) = 0;
		c->rf = p.ops;
		c->rf_count = p.count;
		c->rf_out = p.out;
		c->rf_check = p.check;
		c->rf_pc = 0;
		c->rf_unlocked = 0;
	}
	while (c->rf_pc < c->rf_count) {
		o = &c->rf[c->rf_pc];
		v = 0;
		e = ctl_exec(c, o->op, o->a, o->b, o->c, &v);
		if (e == CTL_YIELD)
			return CTL_YIELD;
		if (e) {
			c->wait_from = 0;
			c->sub = 0;
			if (e != MT7996_PROBE_CTL_TIMEOUT || !(o->op & MT7996_PROBE_CTL_OP_SOFT)) {
				*res = e | HW_PREP(MT7996_PROBE_CTL_STATUS_OP, c->rf_pc);
				c->rf = 0;
				return e;
			}
			c->soft++;
		}
		if (c->rf_pc >= c->rf_out && c->rf_pc - c->rf_out < MT7996_PROBE_CTL_RF_OUT_MAX)
			R32(MT7996_PROBE_CTL_RF_OUT(c->rf_pc - c->rf_out)) = v;
		if (c->rf_pc == c->rf_check && HW_GET(ADIE_SX_STATUS_VCO, v) != ADIE_SX_STATUS_VCO_LOCKED)
			c->rf_unlocked = 1;
		if (++c->rf_pc < c->rf_count && rdcycle() - t0 > MT7996_PROBE_CTL_BUDGET)
			return CTL_YIELD;
	}
	c->rf = 0;
	*res = c->rf_unlocked ? MT7996_PROBE_CTL_RF_UNLOCKED : MT7996_PROBE_CTL_OK;
	return 0;
}

/* ---- The guard (see the head of this file) ---- */

static int ctl_unlocked(void)
{
	return R32(MT7996_PROBE_OWN_WM_UNLOCK) == MT7996_PROBE_OWN_WM_UNLOCK_MAGIC;
}

/* One op of the posted program, at `at`. */
static uint32_t ctl_op(struct ctl *c, uint32_t t0, uint32_t at, uint32_t *res)
{
	uint32_t op = R32(at), a = R32(at + 4), b = R32(at + 8), cc = R32(at + 12);

	if (HW_GET(MT7996_PROBE_CTL_OP_CODE, op) == MT7996_PROBE_CTL_OP_RF)
		return ctl_rf(c, t0, a, b, cc, res);
	if (ctl_denied(op, a, b, cc) && !ctl_unlocked())
		return MT7996_PROBE_CTL_DENIED;
	return ctl_exec(c, op, a, b, cc, res);
}

static void ctl_finish(struct ctl *c, uint32_t status)
{
	if (c->failed)
		status = c->failed;
	R32(MT7996_PROBE_CTL_STATUS) = status;
	R32(MT7996_PROBE_CTL_SOFT) = c->soft;
	R32(MT7996_PROBE_CTL_CHUNK0) = c->chunk0;
	R32(MT7996_PROBE_CTL_CHUNK1) = c->chunk;
	R32(MT7996_PROBE_CTL_CYCLES) = rdcycle() - c->started;
	R32(MT7996_PROBE_CTL_SERVED) = ++c->served;
	asm volatile("fence" ::: "memory");
	R32(MT7996_PROBE_CTL_ACK) = c->req;
	c->active = 0;
}

/*
 * How long a slice may last while a stream runs, from the stream itself: the cycles a chunk
 * takes, over the chunks the producer published since the last time, times CTL_SLICE_CHUNKS.
 * Called once in 1024 idle calls. Nothing while no chunks pass (no stream), and nothing from a
 * stretch too long for the 32-bit division.
 */
static void ctl_rate(struct ctl *c)
{
	uint64_t now = rdcycle64(), took = now - c->rate_at;
	uint32_t chunks = c->chunk - c->rate_chunk;

	if (chunks < CTL_RATE_CHUNKS)
		return;
	if (!(took >> 32))
		c->slice_limit = (uint32_t)took / chunks * CTL_SLICE_CHUNKS;
	c->rate_at = now;
	c->rate_chunk = c->chunk;
}

static void ctl_run(struct ctl *c, uint32_t t0);

/*
 * One slice of work: start a new program if one is posted, then run ops until the budget is
 * spent or an op yields.
 *
 * A slice that did something is timed. It is the one thing in the producer's loop that can
 * take long (an RF op waiting a millisecond on a semaphore that is not given, a read of an
 * address that does not answer), and the producer counts a lap of the capture ring by seeing
 * the capture pointer wrap: a look that comes more than a lap after the one before counts one
 * lap too few, the lag is then a megabyte short, no overrun is seen, and a megabyte of samples
 * is dropped with the chunk numbers running on. A slice past three quarters of a lap sets
 * `stalled`, and the producer ends the stream as the overrun it is.
 *
 * All of this is here and in struct ctl, and none of it in the producer's loop, on purpose.
 * That loop has no time to give away at 320 Msps, and which of its variables the compiler
 * keeps in registers changes with any line added to it: a version of this check that only
 * added two locals there tripled the peak lag and overran one start in four. [measured]
 */
static void ctl_step(struct ctl *c)
{
	uint32_t t0 = rdcycle(), v;

	if (!c->active) {
		v = R32(MT7996_PROBE_CTL_REQ);
		if (!(++c->calls & 1023)) {
			R32(MT7996_PROBE_CTL_CALLS) = c->calls;
			R32(MT7996_PROBE_CTL_SEEN) = v;
			ctl_rate(c);
			occ_step(&c->occ, c->chunk);
		}
		if (v == c->req || !v)
			return;
		c->req = v;
		c->count = R32(MT7996_PROBE_CTL_COUNT);
		v = R32(MT7996_PROBE_CTL_CLEANUP);
		c->cleanup = HW_GET(MT7996_PROBE_CTL_CLEANUP_INDEX, v);
		c->guard = HW_GET(MT7996_PROBE_CTL_CLEANUP_GUARD, v);
		c->failed = 0;
		c->soft = 0;
		c->pc = 0;
		c->sub = 0;
		c->rf = 0;
		c->wait_from = 0;
		c->started = t0;
		c->chunk0 = c->chunk;
		c->active = 1;
		if (c->count > MT7996_PROBE_CTL_MAX) {
			ctl_finish(c, MT7996_PROBE_CTL_TOO_MANY);
			return;
		}
	}
	ctl_run(c, t0);
	v = rdcycle() - t0;
	if (v > c->slice_max)
		c->slice_max = v;
	if (c->slice_limit && v > c->slice_limit)
		c->stalled = 1;
}

static void ctl_run(struct ctl *c, uint32_t t0)
{
	uint32_t e, at, res;

	while (c->pc < c->count) {
		at = MT7996_PROBE_CTL_OP(c->pc);
		res = R32(MT7996_PROBE_CTL_RES(c->pc));
		e = ctl_op(c, t0, at, &res);
		R32(MT7996_PROBE_CTL_RES(c->pc)) = res;
		if (e == CTL_YIELD)
			return;
		if (e) {
			c->wait_from = 0;
			c->sub = 0;
			if (e == MT7996_PROBE_CTL_TIMEOUT && (R32(at) & MT7996_PROBE_CTL_OP_SOFT)) {
				c->soft++;
			} else if (!c->failed && c->pc >= c->guard && c->pc < c->cleanup &&
				   c->cleanup < c->count) {
				c->failed = e | HW_PREP(MT7996_PROBE_CTL_STATUS_OP, c->pc);
				c->pc = c->cleanup;
				continue;
			} else {
				ctl_finish(c, e | HW_PREP(MT7996_PROBE_CTL_STATUS_OP, c->pc));
				return;
			}
		}
		c->pc++;
		if (rdcycle() - t0 > MT7996_PROBE_CTL_BUDGET)
			return;
	}
	ctl_finish(c, MT7996_PROBE_CTL_OK);
}

/* Programs posted before the stream are not run: whatever REQ holds at the start is taken as
 * already served, so a stale request from an earlier run cannot replay.
 *
 * A request that had not been acknowledged is one this passes over, or one that was left
 * part-way (the producer's, at a stream's end). The host waits for ACK = REQ and then reads
 * STATUS: so STATUS says that it was not run, before the ACK. It used to keep the status of
 * the program before, which as a rule was OK. */
static void ctl_init(struct ctl *c)
{
	c->req = R32(MT7996_PROBE_CTL_REQ);
	c->active = 0;
	c->rf = 0;
	c->served = 0;
	c->calls = 0;
	c->slice_max = 0;
	c->slice_limit = 0;
	c->stalled = 0;
	c->spi = 0;
	c->sub = 0;
	c->rate_chunk = 0;
	c->rate_at = rdcycle64();
	occ_init(&c->occ);
	if (R32(MT7996_PROBE_CTL_ACK) != c->req) {
		R32(MT7996_PROBE_CTL_STATUS) = MT7996_PROBE_CTL_NOT_RUN;
		asm volatile("fence" ::: "memory");
	}
	R32(MT7996_PROBE_CTL_ACK) = c->req;
}
