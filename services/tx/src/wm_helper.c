#include <stdint.h>

/* Staged at patch SRAM 0x0090d000 (code, max 1024 B),
 * 0x0090d400..0x0090d4ff = MEM_DMA TX/RX descriptors (128 B each),
 * 0x0090d500..0x0090efff = 6912 B staging data (1728 words, 16-byte aligned).
 *
 * op == 0: CPU copy `n` u32 words from 0x0090d500 to `dst`
 * op == 1: CPU push `n` u32 words from 0x0090d500 into DSP DTCM ring at `dst`
 * op == 2: benchmark `n` unrolled stores to `dst`, returns 720 MHz cycles
 * op == 3: MEM_DMA copy `n` BYTES (16-byte aligned, <=4096) from 0x0090d500 to `dst`,
 *          returns 720 MHz cycles (or 0x80000000 | err on failure)
 */
#define STAGING_ADDR 0x0090d500u
#define MDMA_TXD     ((volatile uint32_t *)0x0090d400u)
#define MDMA_RXD     ((volatile uint32_t *)0x0090d480u)
#define MDMA_REG(o)  (*(volatile uint32_t *)(0x58000000u + (o)))

static inline uint32_t rdcyc(void)
{
	uint32_t v;
	__asm__ volatile("rdcycle %0" : "=r"(v));
	return v;
}

static inline void io_fence(void)
{
	__asm__ volatile("fence iorw, iorw" ::: "memory");
}

__attribute__((section(".text.entry")))
uint32_t wm_helper(uint32_t op, uint32_t dst, uint32_t n)
{
	volatile uint32_t *src = (volatile uint32_t *)STAGING_ADDR;
	if (op == 0u) {
		volatile uint32_t *d = (volatile uint32_t *)(uintptr_t)dst;
		uint32_t i = 0;
		for (; i + 4 <= n; i += 4) {
			d[i + 0] = src[i + 0];
			d[i + 1] = src[i + 1];
			d[i + 2] = src[i + 2];
			d[i + 3] = src[i + 3];
		}
		for (; i < n; i++)
			d[i] = src[i];
		return n;
	} else if (op == 1u) {
		volatile uint32_t *box = (volatile uint32_t *)(uintptr_t)dst;
		volatile uint32_t *ring = (volatile uint32_t *)(uintptr_t)(dst + 0x100u);
		uint32_t mask = box[7];
		uint32_t head = box[8];
		for (uint32_t i = 0; i < n; i++) {
			ring[head & mask] = src[i];
			head++;
		}
		box[8] = head;
		return head;
	} else if (op == 2u) {
		volatile uint32_t *reg = (volatile uint32_t *)(uintptr_t)dst;
		uint32_t c0 = rdcyc(), w = 0x00000c00u;
		for (uint32_t i = 0; i < n; i += 8) {
			*reg = w; *reg = w; *reg = w; *reg = w;
			*reg = w; *reg = w; *reg = w; *reg = w;
		}
		return rdcyc() - c0;
	} else if (op == 3u) {
		uint32_t bytes = n;
		if (bytes < 16u || bytes > 4096u || (bytes & 15u) || (dst & 15u))
			return 0x80000001u;
		uint32_t cfg = MDMA_REG(0x208u);
		if ((cfg & 10u) || MDMA_REG(0x308u) != MDMA_REG(0x30cu))
			return 0x80000002u;
		MDMA_REG(0x208u) = cfg & ~5u;
		for (uint32_t i = 0; i < 8u; i++) {
			MDMA_TXD[4*i + 0] = STAGING_ADDR;
			MDMA_TXD[4*i + 1] = 0x80000000u;
			MDMA_TXD[4*i + 2] = 0;
			MDMA_TXD[4*i + 3] = 0;
			MDMA_RXD[4*i + 0] = dst;
			MDMA_RXD[4*i + 1] = bytes << 16;
			MDMA_RXD[4*i + 2] = 0;
			MDMA_RXD[4*i + 3] = 0;
		}
		io_fence();
		MDMA_REG(0x300u) = 0x0090d400u; MDMA_REG(0x304u) = 8u; MDMA_REG(0x308u) = 0u;
		MDMA_REG(0x500u) = 0x0090d480u; MDMA_REG(0x504u) = 8u; MDMA_REG(0x508u) = 0u;
		MDMA_REG(0x20cu) = 1u; MDMA_REG(0x280u) = 1u;
		MDMA_REG(0x508u) = 7u;
		MDMA_REG(0x208u) = (cfg & ~10u) | 5u;

		MDMA_TXD[1] = 0x40000000u | (bytes << 16);
		io_fence();
		uint32_t t0 = rdcyc();
		MDMA_REG(0x308u) = 1u;
		uint32_t err = 0;
		while (MDMA_REG(0x30cu) != 1u || MDMA_REG(0x50cu) != 1u || !(MDMA_RXD[1] & 0x80000000u)) {
			if ((uint32_t)(rdcyc() - t0) > 7200000u) { err = 3u; break; }
		}
		io_fence();
		uint32_t elapsed = rdcyc() - t0;
		uint32_t ctrl = MDMA_RXD[1];
		if (!err && (((ctrl >> 16) & 0x3fffu) != bytes))
			err = 4u;
		MDMA_REG(0x208u) = cfg & ~5u;
		uint32_t ts = rdcyc();
		while (MDMA_REG(0x208u) & 10u) {
			if ((uint32_t)(rdcyc() - ts) > 7200000u) { err = 5u; break; }
		}
		return err ? (0x80000000u | err) : elapsed;
	}
	return 0xffffffffu;
}
