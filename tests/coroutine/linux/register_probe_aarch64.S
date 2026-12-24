/*
 * uint64_t yk_probe_registers(uint64_t seed, void (*call)(void*), void* arg)
 * 把由 seed 派生的值写满全部非易失寄存器，调用 call(arg)，返回后逐个核对；
 * 返回失配位图：0-9 为 x19-x28，10-17 为 d8-d15，18 为 SP；全部一致时返回 0
 */
    .text
    .p2align 4
    .globl yk_probe_registers
    .type yk_probe_registers, %function
yk_probe_registers:
    .cfi_startproc
    hint #25                        /* paciasp */
    .cfi_negate_ra_state
    stp x29, x30, [sp, #-192]!
    .cfi_def_cfa_offset 192
    .cfi_offset x29, -192
    .cfi_offset x30, -184
    mov x29, sp
    stp x19, x20, [sp, #16]
    stp x21, x22, [sp, #32]
    stp x23, x24, [sp, #48]
    stp x25, x26, [sp, #64]
    stp x27, x28, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    str x0, [sp, #160]
    mov x9, sp
    str x9, [sp, #168]

    mov x9, x1
    add x19, x0, #1
    add x20, x0, #2
    add x21, x0, #3
    add x22, x0, #4
    add x23, x0, #5
    add x24, x0, #6
    add x25, x0, #7
    add x26, x0, #8
    add x27, x0, #9
    add x28, x0, #10
    add x10, x0, #11
    fmov d8, x10
    add x10, x0, #12
    fmov d9, x10
    add x10, x0, #13
    fmov d10, x10
    add x10, x0, #14
    fmov d11, x10
    add x10, x0, #15
    fmov d12, x10
    add x10, x0, #16
    fmov d13, x10
    add x10, x0, #17
    fmov d14, x10
    add x10, x0, #18
    fmov d15, x10
    mov x0, x2
    blr x9

    mov x0, #0
    mov x11, sp
    ldr x12, [x11, #168]
    cmp x11, x12
    cset x13, ne
    orr x0, x0, x13, lsl #18
    ldr x9, [x11, #160]
    .macro CHECK_GP reg, delta, bit
    add x10, x9, #\delta
    cmp \reg, x10
    cset x13, ne
    orr x0, x0, x13, lsl #\bit
    .endm
    .macro CHECK_FP reg, delta, bit
    fmov x12, \reg
    CHECK_GP x12, \delta, \bit
    .endm
    CHECK_GP x19, 1, 0
    CHECK_GP x20, 2, 1
    CHECK_GP x21, 3, 2
    CHECK_GP x22, 4, 3
    CHECK_GP x23, 5, 4
    CHECK_GP x24, 6, 5
    CHECK_GP x25, 7, 6
    CHECK_GP x26, 8, 7
    CHECK_GP x27, 9, 8
    CHECK_GP x28, 10, 9
    CHECK_FP d8, 11, 10
    CHECK_FP d9, 12, 11
    CHECK_FP d10, 13, 12
    CHECK_FP d11, 14, 13
    CHECK_FP d12, 15, 14
    CHECK_FP d13, 16, 15
    CHECK_FP d14, 17, 16
    CHECK_FP d15, 18, 17

    ldp x19, x20, [sp, #16]
    ldp x21, x22, [sp, #32]
    ldp x23, x24, [sp, #48]
    ldp x25, x26, [sp, #64]
    ldp x27, x28, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    ldp x29, x30, [sp], #192
    .cfi_def_cfa_offset 0
    .cfi_restore x29
    .cfi_restore x30
    hint #29                        /* autiasp */
    .cfi_negate_ra_state
    ret
    .cfi_endproc
    .size yk_probe_registers, . - yk_probe_registers

    .section .note.GNU-stack, "", %progbits
