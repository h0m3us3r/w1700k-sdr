#include "dsp_layout.h"

#define CTRL_TAG 0x86c00014

.section .text.entry,"ax"
.global _start
_start:
    csrci mstatus, 8
    csrw mie, zero
    li t0, 0x7807800
    csrs mstatus, t0
    csrw 0x9dc, zero
    li t0, 0x10000
    csrw 0x9de, t0
    li t0, 0x200000
    csrw 0x9dd, t0
    li t0, 0x210000
    csrw 0x9df, t0
    li t0, 0xc0
    csrw 0x9e0, t0
    li t0, 0x10000
    csrw 0x9f0, t0
    li t0, 0x2000c0
    csrw 0x9e1, t0
    li t0, 0x210000
    csrw 0x9f1, t0
    li t0, 0x400000c0
    csrw 0x9e2, t0
    li t0, 0x80000000
    csrw 0x9f2, t0
    li t0, 0x800002c0
    csrw 0x9e3, t0
    li t0, 0xc0000000
    csrw 0x9f3, t0
    li t0, 0xc00003c0
    csrw 0x9e4, t0
    li t0, -1
    csrw 0x9f4, t0
    li t0, 0x1f
    csrw 0x9c0, t0
    li t0, 0x37fc
    csrw 0x7c0, t0
    fence.i
    li sp, DSP_TX_STACK_TOP
    la t0, trap
    csrw mtvec, t0
    li t0, 0x1f
    csrs 0xbc0, t0
    csrw fcsr, zero
    /* Zero BSS */
    la t0, __bss_start
    la t1, __bss_end
1:  bgeu t0, t1, 2f
    sw zero, 0(t0)
    addi t0, t0, 4
    j 1b
2:  li t0, CTRL_TAG
    li t1, DSP_TX_MAGIC
    sw t1, 0(t0)
    li t1, 1
    sw t1, -4(t0)
    call dsp_tx_main
3:  j 3b

.balign 4
trap:
    li t0, DSP_TX_DTCM_BASE
    csrr t1, mcause
    sw t1, 0x70(t0)
    csrr t1, mepc
    sw t1, 0x74(t0)
    csrr t1, mtval
    sw t1, 0x78(t0)
    li t1, DSP_STATE_TRAPPED
    sw t1, 0x04(t0)
4:  j 4b
