/*
 * Stand-in for the DRA74x boot ROM (and, on the VP4R, the secure half of its
 * IPL). Both cores reset here in secure SVC. It opens the GIC to the non-secure
 * world, drops to non-secure SVC, sends CPU0 to the program that the machine
 * names in the words at DRA7_BOOTROM_PARAMS (dra7_soc.h) and parks CPU1 the way
 * the real ROM does (AUX_CORE_BOOT_0/1 + SEV).
 * Regenerate the array in dra7_bootrom.h with ./gen-bootrom.sh
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
    .arch armv7-a
    .arch_extension sec
    .arm
_start:
    ldr     r0, =monitor_vectors
    mcr     p15, 0, r0, c12, c0, 1      @ MVBAR
    ldr     r0, =6144000
    mcr     p15, 0, r0, c14, c0, 0      @ CNTFRQ (writable in secure state only)
    ldr     r0, =0x00060c00
    mcr     p15, 0, r0, c1, c1, 2       @ NSACR: VFP/NEON and SMP bit for non-secure
    ldr     r1, =0x48211080             @ GICD_IGROUPR0
    mvn     r0, #0
    mov     r2, #8
1:  str     r0, [r1], #4                @ every interrupt is group 1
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
    ldrne   lr, =secondary
    ldreq   lr, entry
    ldreq   r0, argument
    movs    pc, lr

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

    .org    0xe0
entry:      .word 0                     @ set by the machine, see dra7_soc.h
argument:   .word 0
bridge:     .word 0

    .org    0x100
monitor_vectors:
    b       .
    b       .
    b       smc
    b       .
    b       .
    b       .
    b       .
    b       .

/*
 * ROM services of the kernel succeed silently. A call of the secure world
 * bridge (smc #1 with r6 = 0xff, r12 = 0; r0 = service, r3 = physical address of
 * the parameters) goes to the vp4r.secure device, which has registers per core.
 * "bridge" tells whether the machine has the device.
 */
smc:
    cmp     r6, #0xff
    cmpeq   r12, #0
    bne     1f
    ldr     r12, bridge
    cmp     r12, #0
    beq     1f
    mrc     p15, 0, r12, c0, c0, 5      @ MPIDR
    and     r12, r12, #3
    lsl     r12, r12, #4
    add     r12, r12, #0x40000000
    add     r12, r12, #0x1000           @ VP4R_SECURE_BASE
    str     r3, [r12, #0]               @ parameters
    str     r0, [r12, #4]               @ service: runs it
    ldr     r0, [r12, #8]               @ result
    mov     r12, #0
1:  movs    pc, lr
    .ltorg
