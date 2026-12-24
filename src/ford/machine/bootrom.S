/*
 * Stand-in for the OMAP5432 boot ROM of a general purpose device.
 *
 * Both cores reset here in secure SVC. The real ROM finds the first loader
 * (MLO) on the boot device and copies it to SRAM; the machine does that copy
 * (sync3_load_mlo in sync3.c), or the loader runs in place, in flash on the
 * memory bus. This code does the rest: it opens the GIC to the non-secure world,
 * installs the monitor services, drops to non-secure SVC, enters the loader on
 * CPU0 with r0 = boot parameters, and parks CPU1 until somebody writes
 * AUX_CORE_BOOT_0/1 and sends an event.
 *
 * Regenerate sync3_bootrom.h with ./gen-bootrom.sh
 */
    .arch armv7-a
    .arch_extension sec
    .arm
    .globl  _start
_start:
    b       reset
    .balign 32
boot_params:                            @ filled in by the machine
    .word   0                           @ ROM message
    .word   0                           @ boot device descriptor
    .byte   0, 0, 0, 0                  @ boot device, reset reason, CH flags
    .word   0                           @ entry point of the loader, 0: none

reset:
    ldr     r0, =monitor_vectors
    mcr     p15, 0, r0, c12, c0, 1      @ MVBAR
    ldr     r0, =0x00060c00
    mcr     p15, 0, r0, c1, c1, 2       @ NSACR: VFP/NEON and SMP bit for non-secure
    ldr     r1, =0x48211080             @ GICD_IGROUPR0
    mvn     r0, #0
    mov     r2, #6
1:  str     r0, [r1], #4                @ all 192 interrupts are group 1
    subs    r2, r2, #1
    bne     1b
    ldr     r1, =0x48212000
    mov     r0, #0xff
    str     r0, [r1, #4]                @ GICC_PMR
    cps     #0x16                       @ monitor mode
    mov     r0, #0x31
    mcr     p15, 0, r0, c1, c1, 0       @ SCR: NS, FW, AW
    isb
    mov     r0, #0xd3
    msr     spsr_cxsf, r0
    mrc     p15, 0, r0, c0, c0, 5       @ MPIDR
    ands    r0, r0, #3
    ldreq   lr, =primary
    ldrne   lr, =secondary
    movs    pc, lr

primary:
    ldr     r0, =boot_params
    ldr     r1, [r0, #12]
    cmp     r1, #0
1:  wfieq
    beq     1b
    bx      r1

secondary:
    ldr     r1, =0x48281800
2:  wfe
    ldr     r0, [r1]                    @ AUX_CORE_BOOT_0: 0x10 << cpu
    tst     r0, #0x20
    beq     2b
    ldr     r0, [r1, #4]                @ AUX_CORE_BOOT_1: entry address
    cmp     r0, #0
    beq     2b
    bx      r0

    .balign 32
monitor_vectors:
    b       .
    b       .
    b       smc
    b       .
    b       .
    b       .
    b       .
    b       .

/* Service number in r12, value in r0 (U-Boot: OMAP5_SERVICE_*); r12 is lost. */
smc:
    sub     r12, r12, #0x100
    cmp     r12, #0x04                  @ 0x104: set L2ACTLR
    mcreq   p15, 1, r0, c15, c0, 0
    cmp     r12, #0x06                  @ 0x106: set L2PFR (prefetch control)
    mcreq   p15, 1, r0, c15, c0, 3
    cmp     r12, #0x07                  @ 0x107: set ACTLR
    mcreq   p15, 0, r0, c1, c0, 1
    cmp     r12, #0x02                  @ 0x102: go on at r0 in HYP mode
    movnes  pc, lr
    mrc     p15, 0, r12, c0, c1, 1      @ ID_PFR1
    tst     r12, #0xf000                @ virtualization extension?
    moveqs  pc, lr
    mrc     p15, 0, r12, c1, c1, 0
    orr     r12, r12, #0x100            @ SCR: HCE
    mcr     p15, 0, r12, c1, c1, 0
    isb
    mrs     r12, spsr
    bic     r12, r12, #0x1f
    orr     r12, r12, #0x1a
    msr     spsr_cxsf, r12
    mov     lr, r0
    movs    pc, lr
    .ltorg
