/*
 * AArch64 SysV（AAPCS64）上下文切换，供 Linux 验证目标使用
 *
 * 保存区共 176 字节，按 16 字节对齐压在被挂起的栈顶：
 *   [  0, 80)  x19-x28
 *   [ 80, 96)  x29, x30
 *   [ 96,160)  d8-d15（AAPCS64 只要求保留 v8-v15 的低 64 位）
 *   [160,168)  FPCR
 * x18 是平台寄存器，既不保存也不改写；FPSR 与条件标志按 ABI 在调用间不保留；
 * 返回地址以进入时的 SP 为修饰符签名（paciasp / autiasp 处于提示指令空间，旧处理器按空操作执行），
 * 因此无须关闭指针认证或分支目标识别
 */

    .text

#define SAVE_AREA 176

/* void ykrt_context_swap_aarch64(void** from_sp, void* to_sp) */
    .p2align 4
    .globl ykrt_context_swap_aarch64
    .hidden ykrt_context_swap_aarch64
    .type ykrt_context_swap_aarch64, %function
ykrt_context_swap_aarch64:
    .cfi_startproc
    hint #25                        /* paciasp，同时是合法的 BTI 落点 */
    .cfi_negate_ra_state
    sub sp, sp, #SAVE_AREA
    .cfi_def_cfa_offset SAVE_AREA
    stp x19, x20, [sp, #0]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    .cfi_offset x19, -176
    .cfi_offset x20, -168
    .cfi_offset x21, -160
    .cfi_offset x22, -152
    .cfi_offset x23, -144
    .cfi_offset x24, -136
    .cfi_offset x25, -128
    .cfi_offset x26, -120
    .cfi_offset x27, -112
    .cfi_offset x28, -104
    .cfi_offset x29, -96
    .cfi_offset x30, -88
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    mrs x9, fpcr
    str x9, [sp, #160]

    mov x10, sp
    str x10, [x0]
    mov sp, x1

    ldr x10, [sp, #160]
    cmp x10, x9
    b.eq 1f
    msr fpcr, x10                   /* 写 FPCR 代价高，仅在两侧取值不同时执行 */
1:
    ldp x19, x20, [sp, #0]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    add sp, sp, #SAVE_AREA
    .cfi_def_cfa_offset 0
    .cfi_restore x19
    .cfi_restore x20
    .cfi_restore x21
    .cfi_restore x22
    .cfi_restore x23
    .cfi_restore x24
    .cfi_restore x25
    .cfi_restore x26
    .cfi_restore x27
    .cfi_restore x28
    .cfi_restore x29
    .cfi_restore x30
    hint #29                        /* autiasp */
    .cfi_negate_ra_state
    ret
    .cfi_endproc
    .size ykrt_context_swap_aarch64, . - ykrt_context_swap_aarch64

/*
 * void* ykrt_context_frame_aarch64(void* stack_high, YkContextEntryFn entry, void* arg)
 * 在栈顶摆好一份保存区，使首次切入经 autiasp + ret 到达启动桩；浮点控制状态继承自创建者
 */
    .p2align 4
    .globl ykrt_context_frame_aarch64
    .hidden ykrt_context_frame_aarch64
    .type ykrt_context_frame_aarch64, %function
ykrt_context_frame_aarch64:
    .cfi_startproc
    hint #34                        /* bti c */
    and x16, x0, #-16               /* 签名修饰符：弹出保存区后的 SP */
    adr x17, ykrt_context_start_aarch64
    hint #8                         /* pacia1716 */
    sub x0, x16, #SAVE_AREA
    stp x1, x2, [x0, #0]            /* x19 = entry，x20 = arg */
    stp xzr, xzr, [x0, #16]
    stp xzr, xzr, [x0, #32]
    stp xzr, xzr, [x0, #48]
    stp xzr, xzr, [x0, #64]
    stp xzr, x17, [x0, #80]
    stp xzr, xzr, [x0, #96]
    stp xzr, xzr, [x0, #112]
    stp xzr, xzr, [x0, #128]
    stp xzr, xzr, [x0, #144]
    mrs x9, fpcr
    stp x9, xzr, [x0, #160]
    ret
    .cfi_endproc
    .size ykrt_context_frame_aarch64, . - ykrt_context_frame_aarch64

/* 启动桩：帧指针与返回地址清零作为调用链终点，entry 返回属于契约错误，立即陷入 */
    .p2align 4
    .type ykrt_context_start_aarch64, %function
ykrt_context_start_aarch64:
    .cfi_startproc
    .cfi_undefined x30
    mov x29, xzr
    mov x30, xzr
    mov x0, x20
    blr x19
    brk #0x1
    .cfi_endproc
    .size ykrt_context_start_aarch64, . - ykrt_context_start_aarch64

    .section .note.GNU-stack, "", %progbits

/* 声明本目标文件兼容 BTI 与 PAC，避免链接结果因此失去这两项保护 */
    .section .note.gnu.property, "a", %note
    .p2align 3
    .word 4
    .word 16
    .word 5
    .asciz "GNU"
    .word 0xc0000000                /* GNU_PROPERTY_AARCH64_FEATURE_1_AND */
    .word 4
    .word 3                         /* BTI | PAC */
    .word 0
