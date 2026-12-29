#include "core/space_internal.h"
#include "core/type_sig.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

typedef enum YkCallbackSlotState {
    YKRT_CB_SLOT_FREE = 0,
    YKRT_CB_SLOT_ACTIVE = 1,
    YKRT_CB_SLOT_CLOSING = 2
} YkCallbackSlotState;

typedef struct YkCallbackSlot {
    uint8_t state;
    uint8_t pad0[3];
    uint32_t owner_tid;
    uint32_t active_calls;
    uint32_t pad1;
    YkSpace* space;
    YkCallbackHandle* handle;
    YkClosure* closure;
    YkCallbackSigDesc sig;
    YkCallbackParamDesc params[YK_CALLBACK_MAX_PARAMS];
} YkCallbackSlot;

#if defined(_M_AMD64) || defined(__x86_64__)

typedef struct YkRawCallbackFrame {
    uint64_t gp[4];
    double xmm[4];
    const uint64_t* stack_args;
    uint64_t ret_rax;
    double ret_xmm0;
    uint32_t ret_kind;
    uint32_t pad;
} YkRawCallbackFrame;

_Static_assert(sizeof(YkRawCallbackFrame) == 96u, "YkRawCallbackFrame x64 size mismatch");
_Static_assert(offsetof(YkRawCallbackFrame, gp) == 0u, "YkRawCallbackFrame x64 gp offset mismatch");
_Static_assert(offsetof(YkRawCallbackFrame, xmm) == 32u, "YkRawCallbackFrame x64 xmm offset mismatch");
_Static_assert(offsetof(YkRawCallbackFrame, stack_args) == 64u, "YkRawCallbackFrame x64 stack_args offset mismatch");
_Static_assert(offsetof(YkRawCallbackFrame, ret_rax) == 72u, "YkRawCallbackFrame x64 ret_rax offset mismatch");
_Static_assert(offsetof(YkRawCallbackFrame, ret_xmm0) == 80u, "YkRawCallbackFrame x64 ret_xmm0 offset mismatch");
_Static_assert(offsetof(YkRawCallbackFrame, ret_kind) == 88u, "YkRawCallbackFrame x64 ret_kind offset mismatch");

#elif defined(_M_ARM64) || defined(__aarch64__)

typedef struct YkRawCallbackFrame {
    uint64_t x[8];
    double d[8];
    const uint64_t* stack_args;
    uint64_t ret_x[2];
    double ret_d[4];
    uint32_t ret_kind;
    uint32_t pad;
} YkRawCallbackFrame;

_Static_assert(sizeof(YkRawCallbackFrame) == 192u, "YkRawCallbackFrame arm64 size mismatch");
_Static_assert(offsetof(YkRawCallbackFrame, x) == 0u, "YkRawCallbackFrame arm64 x offset mismatch");
_Static_assert(offsetof(YkRawCallbackFrame, d) == 64u, "YkRawCallbackFrame arm64 d offset mismatch");
_Static_assert(offsetof(YkRawCallbackFrame, stack_args) == 128u, "YkRawCallbackFrame arm64 stack_args offset mismatch");
_Static_assert(offsetof(YkRawCallbackFrame, ret_x) == 136u, "YkRawCallbackFrame arm64 ret_x offset mismatch");
_Static_assert(offsetof(YkRawCallbackFrame, ret_d) == 152u, "YkRawCallbackFrame arm64 ret_d offset mismatch");
_Static_assert(offsetof(YkRawCallbackFrame, ret_kind) == 184u, "YkRawCallbackFrame arm64 ret_kind offset mismatch");

#else
#error "Unsupported architecture for native callback trampoline"
#endif

extern void* const ykrt_cb_stub_table[YKRT_CALLBACK_POOL_CAPACITY];
void ykrt_callback_dispatch(uint32_t slot_id, YkRawCallbackFrame* raw);

#if defined(__clang__)

/* clang-format off */
#define YKRT_CB_STR_INNER(x) #x
#define YKRT_CB_STR(x) YKRT_CB_STR_INNER(x)

#define YKRT_CB_HEX16(M, hi, mid) \
    M(0x##hi##mid##0) M(0x##hi##mid##1) M(0x##hi##mid##2) M(0x##hi##mid##3) \
    M(0x##hi##mid##4) M(0x##hi##mid##5) M(0x##hi##mid##6) M(0x##hi##mid##7) \
    M(0x##hi##mid##8) M(0x##hi##mid##9) M(0x##hi##mid##a) M(0x##hi##mid##b) \
    M(0x##hi##mid##c) M(0x##hi##mid##d) M(0x##hi##mid##e) M(0x##hi##mid##f)

#define YKRT_CB_HEX256(M, hi) \
    YKRT_CB_HEX16(M, hi, 0) YKRT_CB_HEX16(M, hi, 1) YKRT_CB_HEX16(M, hi, 2) YKRT_CB_HEX16(M, hi, 3) \
    YKRT_CB_HEX16(M, hi, 4) YKRT_CB_HEX16(M, hi, 5) YKRT_CB_HEX16(M, hi, 6) YKRT_CB_HEX16(M, hi, 7) \
    YKRT_CB_HEX16(M, hi, 8) YKRT_CB_HEX16(M, hi, 9) YKRT_CB_HEX16(M, hi, a) YKRT_CB_HEX16(M, hi, b) \
    YKRT_CB_HEX16(M, hi, c) YKRT_CB_HEX16(M, hi, d) YKRT_CB_HEX16(M, hi, e) YKRT_CB_HEX16(M, hi, f)

#define YKRT_CB_HEX512(M) YKRT_CB_HEX256(M, 0) YKRT_CB_HEX256(M, 1)

#define YKRT_CB_TABLE_ENTRY(id) ".quad .Lykrt_cb_stub_" YKRT_CB_STR(id) "\n"

#if defined(__x86_64__)

#define YKRT_CB_STUB_X64(id) \
    ".p2align 4\n" \
    ".Lykrt_cb_stub_" YKRT_CB_STR(id) ":\n" \
    "    movl $" YKRT_CB_STR(id) ", %eax\n" \
    "    jmp ykrt_cb_common_entry\n"

__extension__ __asm__(
    ".att_syntax prefix\n"
    ".text\n"
    ".p2align 4\n"
    ".globl ykrt_cb_common_entry\n"
    ".def ykrt_cb_common_entry; .scl 2; .type 32; .endef\n"
    ".seh_proc ykrt_cb_common_entry\n"
    "ykrt_cb_common_entry:\n"
    "    subq $136, %rsp\n"
    "    .seh_stackalloc 136\n"
    "    .seh_endprologue\n"
    "    movq %rcx, 32(%rsp)\n"
    "    movq %rdx, 40(%rsp)\n"
    "    movq %r8, 48(%rsp)\n"
    "    movq %r9, 56(%rsp)\n"
    "    movsd %xmm0, 64(%rsp)\n"
    "    movsd %xmm1, 72(%rsp)\n"
    "    movsd %xmm2, 80(%rsp)\n"
    "    movsd %xmm3, 88(%rsp)\n"
    "    leaq 176(%rsp), %r10\n"
    "    movq %r10, 96(%rsp)\n"
    "    movq $0, 104(%rsp)\n"
    "    movq $0, 112(%rsp)\n"
    "    movq $0, 120(%rsp)\n"
    "    movl %eax, %ecx\n"
    "    leaq 32(%rsp), %rdx\n"
    "    callq ykrt_callback_dispatch\n"
    "    movl 120(%rsp), %ecx\n"
    "    cmpl $1, %ecx\n"
    "    je .Lykrt_cb_x64_f32\n"
    "    cmpl $2, %ecx\n"
    "    je .Lykrt_cb_x64_f64\n"
    "    movq 104(%rsp), %rax\n"
    "    addq $136, %rsp\n"
    "    retq\n"
    ".Lykrt_cb_x64_f32:\n"
    "    movss 112(%rsp), %xmm0\n"
    "    addq $136, %rsp\n"
    "    retq\n"
    ".Lykrt_cb_x64_f64:\n"
    "    movsd 112(%rsp), %xmm0\n"
    "    addq $136, %rsp\n"
    "    retq\n"
    ".seh_endproc\n"
    YKRT_CB_HEX512(YKRT_CB_STUB_X64)
    ".section .rdata,\"dr\"\n"
    ".p2align 3\n"
    ".globl ykrt_cb_stub_table\n"
    "ykrt_cb_stub_table:\n"
    YKRT_CB_HEX512(YKRT_CB_TABLE_ENTRY)
    ".text\n");

#elif defined(__aarch64__)

#define YKRT_CB_STUB_ARM64(id) \
    ".p2align 2\n" \
    ".Lykrt_cb_stub_" YKRT_CB_STR(id) ":\n" \
    "    mov w9, #" YKRT_CB_STR(id) "\n" \
    "    b ykrt_cb_common_entry\n"

__extension__ __asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl ykrt_cb_common_entry\n"
    ".def ykrt_cb_common_entry; .scl 2; .type 32; .endef\n"
    ".seh_proc ykrt_cb_common_entry\n"
    "ykrt_cb_common_entry:\n"
    "    sub sp, sp, #208\n"
    "    .seh_stackalloc 208\n"
    "    stp x29, x30, [sp]\n"
    "    .seh_save_fplr 0\n"
    "    mov x29, sp\n"
    "    .seh_set_fp\n"
    "    .seh_endprologue\n"
    "    stp x0, x1, [sp, #16]\n"
    "    stp x2, x3, [sp, #32]\n"
    "    stp x4, x5, [sp, #48]\n"
    "    stp x6, x7, [sp, #64]\n"
    "    stp d0, d1, [sp, #80]\n"
    "    stp d2, d3, [sp, #96]\n"
    "    stp d4, d5, [sp, #112]\n"
    "    stp d6, d7, [sp, #128]\n"
    "    add x10, sp, #208\n"
    "    str x10, [sp, #144]\n"
    "    stp xzr, xzr, [sp, #152]\n"
    "    stp xzr, xzr, [sp, #168]\n"
    "    stp xzr, xzr, [sp, #184]\n"
    "    str xzr, [sp, #200]\n"
    "    mov w0, w9\n"
    "    add x1, sp, #16\n"
    "    bl ykrt_callback_dispatch\n"
    "    ldr w9, [sp, #200]\n"
    "    cmp w9, #1\n"
    "    b.eq .Lykrt_cb_arm64_f32\n"
    "    cmp w9, #2\n"
    "    b.eq .Lykrt_cb_arm64_f64\n"
    "    ldp x0, x1, [sp, #152]\n"
    "    b .Lykrt_cb_arm64_epilogue\n"
    ".Lykrt_cb_arm64_f32:\n"
    "    ldr s0, [sp, #168]\n"
    "    ldr s1, [sp, #176]\n"
    "    ldr s2, [sp, #184]\n"
    "    ldr s3, [sp, #192]\n"
    "    b .Lykrt_cb_arm64_epilogue\n"
    ".Lykrt_cb_arm64_f64:\n"
    "    ldp d0, d1, [sp, #168]\n"
    ".Lykrt_cb_arm64_epilogue:\n"
    "    .seh_startepilogue\n"
    "    ldp x29, x30, [sp]\n"
    "    .seh_save_fplr 0\n"
    "    add sp, sp, #208\n"
    "    .seh_stackalloc 208\n"
    "    .seh_endepilogue\n"
    "    ret\n"
    ".seh_endproc\n"
    YKRT_CB_HEX512(YKRT_CB_STUB_ARM64)
    ".section .rdata,\"dr\"\n"
    ".p2align 3\n"
    ".globl ykrt_cb_stub_table\n"
    "ykrt_cb_stub_table:\n"
    YKRT_CB_HEX512(YKRT_CB_TABLE_ENTRY)
    ".text\n");

#endif
/* clang-format on */

#else
#error "ykrt_core native callback trampoline requires Clang / clang-cl toolchain"
#endif

static SRWLOCK g_cb_pool_lock = SRWLOCK_INIT;
static YkCallbackSlot g_cb_slots[YKRT_CALLBACK_POOL_CAPACITY];
static const YkFuncInfo g_yk_callback_alloc_frame_info = {"<yk_callback_alloc>", "<ffi>"};

static _Noreturn void cb_fatal_abort(const char* msg, uint32_t a, uint32_t b, int has_two_ids) {
    if (has_two_ids) {
        fprintf(stderr, "fatal: %s (expected thread %u, got %u)\n", msg, (unsigned)a, (unsigned)b);
    } else if (a != UINT32_MAX) {
        fprintf(stderr, "fatal: %s (slot %u)\n", msg, (unsigned)a);
    } else {
        fprintf(stderr, "fatal: %s\n", msg);
    }
    fflush(stderr);
#ifdef _MSC_VER
    _set_abort_behavior(0u, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    abort();
}

static void reset_slot_locked(YkCallbackSlot* slot) {
    memset(slot, 0, sizeof(*slot));
    slot->state = (uint8_t)YKRT_CB_SLOT_FREE;
}

void* yk_callback_alloc(YkSpace* space, YkClosure* closure, const YkCallbackSigDesc* sig, uint8_t try_mode) {
    if (space == NULL) {
        yk_panic(NULL, "cannot allocate NativeCallback without active space");
    }
    if (!ykrt_space_external_enabled(space)) {
        yk_panic(space, "external interop is disabled in this space");
    }
    if (closure == NULL || closure->entry == NULL) {
        yk_panic(space, "null closure in nativeCallback");
    }
    if (sig == NULL || sig->param_count > YK_CALLBACK_MAX_PARAMS || (sig->param_count > 0u && sig->params == NULL)) {
        yk_panic(space, "invalid callback signature descriptor");
    }
    /* 跳板只有同步调用约定，物理参数布局不能证明实际闭包没有挂起能力或接收者 */
    YkTypeSig type;
    if (closure->param_count != sig->param_count || !closure->type_sig || !ykrt_type_sig_parse_internal(closure->type_sig, strlen(closure->type_sig), &type) || type.nodes[0].kind != YK_SIGK_FN || type.nodes[0].flags ||
        type.nodes[0].child_count != sig->param_count + 1u) {
        yk_panic(space, "nativeCallback requires a matching non-suspend function without a receiver");
    }

    /* 先在未持池锁状态下分配 GC 句柄并保护 closure 根，防止 YK_GC_STRESS=1 触发清扫重入池锁 */
    void* roots[1] = {closure};
    YkFrame alloc_frame;
    memset(&alloc_frame, 0, sizeof(alloc_frame));
    alloc_frame.fn = &g_yk_callback_alloc_frame_info;
    alloc_frame.nroots = 1u;
    alloc_frame.roots = roots;
    alloc_frame.prev = space->top_frame;
    space->top_frame = &alloc_frame;

    YkCallbackHandle* handle = (YkCallbackHandle*)yk_alloc(space, &g_yk_callback_handle_type_desc, sizeof(YkCallbackHandle));
    space->top_frame = alloc_frame.prev;

    handle->closure = (YkClosure*)roots[0];
    handle->slot_id = -1;
    handle->closed = 1u;

    int32_t chosen = -1;
    uint32_t cur_tid = (uint32_t)GetCurrentThreadId();
    AcquireSRWLockExclusive(&g_cb_pool_lock);
    for (uint32_t i = 0u; i < YKRT_CALLBACK_POOL_CAPACITY; ++i) {
        if (g_cb_slots[i].state == (uint8_t)YKRT_CB_SLOT_FREE) {
            chosen = (int32_t)i;
            break;
        }
    }
    if (chosen < 0) {
        ReleaseSRWLockExclusive(&g_cb_pool_lock);
        handle->closure = NULL;
        if (try_mode != 0u) {
            return NULL;
        }
        yk_panic(space, "native callback trampoline pool exhausted");
    }

    YkCallbackSlot* slot = &g_cb_slots[chosen];
    memset(slot, 0, sizeof(*slot));
    slot->state = (uint8_t)YKRT_CB_SLOT_ACTIVE;
    slot->owner_tid = cur_tid;
    slot->active_calls = 0u;
    slot->space = space;
    slot->handle = handle;
    slot->closure = handle->closure;
    slot->sig = *sig;
    if (sig->param_count > 0u) {
        memcpy(slot->params, sig->params, sizeof(YkCallbackParamDesc) * (size_t)sig->param_count);
        slot->sig.params = slot->params;
    } else {
        slot->sig.params = NULL;
    }
    handle->slot_id = chosen;
    handle->closed = 0u;
    ReleaseSRWLockExclusive(&g_cb_pool_lock);
    return handle;
}

int64_t ykrt_callback_address(YkSpace* space, YkCallbackHandle* handle) {
    if (space == NULL || !ykrt_space_external_enabled(space)) {
        yk_panic(space, "external interop is disabled in this space");
    }
    if (handle == NULL) {
        yk_panic(space, "null NativeCallback handle");
    }
    int32_t sid = -1;
    uint8_t closed = 1u;
    AcquireSRWLockShared(&g_cb_pool_lock);
    closed = handle->closed;
    sid = handle->slot_id;
    ReleaseSRWLockShared(&g_cb_pool_lock);
    if (closed != 0u || sid < 0 || (uint32_t)sid >= YKRT_CALLBACK_POOL_CAPACITY) {
        yk_panic(space, "NativeCallback has already been closed");
    }
    return (int64_t)(intptr_t)ykrt_cb_stub_table[sid];
}

uint8_t ykrt_callback_is_closed(const YkCallbackHandle* handle) {
    if (handle == NULL) {
        return 1u;
    }
    uint8_t closed = 1u;
    AcquireSRWLockShared(&g_cb_pool_lock);
    closed = handle->closed;
    ReleaseSRWLockShared(&g_cb_pool_lock);
    return (uint8_t)(closed != 0u ? 1u : 0u);
}

void ykrt_callback_close(YkSpace* space, YkCallbackHandle* handle) {
    if (handle == NULL) {
        yk_panic(space, "null NativeCallback handle");
    }
    AcquireSRWLockExclusive(&g_cb_pool_lock);
    if (handle->closed != 0u || handle->slot_id < 0) {
        handle->closed = 1u;
        handle->slot_id = -1;
        handle->closure = NULL;
        ReleaseSRWLockExclusive(&g_cb_pool_lock);
        return;
    }
    int32_t sid = handle->slot_id;
    handle->closed = 1u;
    handle->slot_id = -1;
    handle->closure = NULL;
    if (sid >= 0 && (uint32_t)sid < YKRT_CALLBACK_POOL_CAPACITY) {
        YkCallbackSlot* slot = &g_cb_slots[sid];
        if (slot->space == space && slot->handle == handle) {
            if (slot->active_calls > 0u) {
                /* 活跃回调自关闭：立即转入 CLOSING 拒绝重入并防止当前调用返回前槽位被新回调抢占 */
                slot->state = (uint8_t)YKRT_CB_SLOT_CLOSING;
                slot->handle = NULL;
                slot->closure = NULL;
            } else {
                reset_slot_locked(slot);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_cb_pool_lock);
}

void ykrt_callback_sweep_orphan(YkSpace* space, YkCallbackHandle* handle) {
    if (handle == NULL) {
        return;
    }
    AcquireSRWLockExclusive(&g_cb_pool_lock);
    int32_t sid = handle->slot_id;
    handle->closed = 1u;
    handle->slot_id = -1;
    handle->closure = NULL;
    if (sid >= 0 && (uint32_t)sid < YKRT_CALLBACK_POOL_CAPACITY) {
        YkCallbackSlot* slot = &g_cb_slots[sid];
        if (slot->space == space && slot->handle == handle) {
            if (slot->active_calls > 0u) {
                slot->state = (uint8_t)YKRT_CB_SLOT_CLOSING;
                slot->handle = NULL;
                slot->closure = NULL;
            } else {
                reset_slot_locked(slot);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_cb_pool_lock);
}

void ykrt_callback_destroy_space(YkSpace* space) {
    if (space == NULL) {
        return;
    }
    AcquireSRWLockExclusive(&g_cb_pool_lock);
    for (uint32_t i = 0u; i < YKRT_CALLBACK_POOL_CAPACITY; ++i) {
        YkCallbackSlot* slot = &g_cb_slots[i];
        if (slot->space == space && slot->state != (uint8_t)YKRT_CB_SLOT_FREE) {
            if (slot->handle != NULL) {
                slot->handle->closed = 1u;
                slot->handle->slot_id = -1;
                slot->handle->closure = NULL;
            }
            if (slot->active_calls > 0u) {
                slot->state = (uint8_t)YKRT_CB_SLOT_CLOSING;
                slot->handle = NULL;
                slot->closure = NULL;
                slot->space = NULL;
            } else {
                reset_slot_locked(slot);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_cb_pool_lock);
}

#if defined(_M_AMD64) || defined(__x86_64__)

static int cb_x64_is_reg_struct_size(uint16_t sz) {
    return sz == 1u || sz == 2u || sz == 4u || sz == 8u;
}

static uint64_t cb_scalar_ret_to_u64(uint8_t kind, const uint8_t* src) {
    switch ((YkTypeKind)kind) {
    case YK_TYPE_BOOL:
        return (uint64_t)(src[0] != 0u ? 1u : 0u);
    case YK_TYPE_I8: {
        int8_t v = 0;
        memcpy(&v, src, sizeof(v));
        return (uint64_t)(int64_t)v;
    }
    case YK_TYPE_I16: {
        int16_t v = 0;
        memcpy(&v, src, sizeof(v));
        return (uint64_t)(int64_t)v;
    }
    case YK_TYPE_I32: {
        int32_t v = 0;
        memcpy(&v, src, sizeof(v));
        return (uint64_t)(int64_t)v;
    }
    case YK_TYPE_I64: {
        int64_t v = 0;
        memcpy(&v, src, sizeof(v));
        return (uint64_t)v;
    }
    case YK_TYPE_U8:
        return (uint64_t)src[0];
    case YK_TYPE_U16: {
        uint16_t v = 0u;
        memcpy(&v, src, sizeof(v));
        return (uint64_t)v;
    }
    case YK_TYPE_U32:
    case YK_TYPE_CHAR: {
        uint32_t v = 0u;
        memcpy(&v, src, sizeof(v));
        return (uint64_t)v;
    }
    case YK_TYPE_U64: {
        uint64_t v = 0u;
        memcpy(&v, src, sizeof(v));
        return v;
    }
    default:
        return 0u;
    }
}

static void* cb_unpack_args_x64(const YkCallbackSigDesc* sig, const YkRawCallbackFrame* raw, uint8_t* args_buf) {
    int ret_is_hidden_ptr = (sig->ret_kind == (uint8_t)YK_TYPE_STRUCT && !cb_x64_is_reg_struct_size(sig->ret_size));
    void* sret_ptr = ret_is_hidden_ptr ? (void*)(uintptr_t)raw->gp[0] : NULL;
    uint32_t slot = ret_is_hidden_ptr ? 1u : 0u;

    for (uint32_t pi = 0u; pi < (uint32_t)sig->param_count; ++pi, ++slot) {
        const YkCallbackParamDesc* p = &sig->params[pi];
        uint8_t* dst = args_buf + p->frame_offset;
        uint64_t slot_u64 = (slot < 4u) ? raw->gp[slot] : raw->stack_args[slot - 4u];

        if (p->kind == (uint8_t)YK_TYPE_F32) {
            if (slot < 4u) {
                memcpy(dst, &raw->xmm[slot], sizeof(float));
            } else {
                memcpy(dst, &slot_u64, sizeof(float));
            }
        } else if (p->kind == (uint8_t)YK_TYPE_F64) {
            if (slot < 4u) {
                memcpy(dst, &raw->xmm[slot], sizeof(double));
            } else {
                memcpy(dst, &slot_u64, sizeof(double));
            }
        } else if (p->kind == (uint8_t)YK_TYPE_STRUCT) {
            if (cb_x64_is_reg_struct_size(p->size)) {
                memcpy(dst, &slot_u64, p->size);
            } else {
                const void* src_ptr = (const void*)(uintptr_t)slot_u64;
                if (src_ptr == NULL) {
                    cb_fatal_abort("null struct pointer argument in x64 native callback", UINT32_MAX, 0u, 0);
                }
                memcpy(dst, src_ptr, p->size);
            }
        } else if (p->kind == (uint8_t)YK_TYPE_BOOL) {
            dst[0] = (uint8_t)((slot_u64 & 0xFFu) != 0u ? 1u : 0u);
        } else if (p->size > 0u && p->size <= 8u) {
            memcpy(dst, &slot_u64, p->size);
        }
    }
    return sret_ptr;
}

static void cb_pack_ret_x64(const YkCallbackSigDesc* sig, void* sret_ptr, const uint8_t* ret_buf, YkRawCallbackFrame* raw) {
    if (sig->ret_kind == (uint8_t)YK_TYPE_UNIT) {
        raw->ret_rax = 0u;
        raw->ret_kind = 0u;
        return;
    }
    if (sig->ret_kind == (uint8_t)YK_TYPE_F32) {
        raw->ret_xmm0 = 0.0;
        memcpy(&raw->ret_xmm0, ret_buf, sizeof(float));
        raw->ret_kind = 1u;
        return;
    }
    if (sig->ret_kind == (uint8_t)YK_TYPE_F64) {
        memcpy(&raw->ret_xmm0, ret_buf, sizeof(double));
        raw->ret_kind = 2u;
        return;
    }
    if (sig->ret_kind == (uint8_t)YK_TYPE_STRUCT) {
        if (!cb_x64_is_reg_struct_size(sig->ret_size)) {
            if (sret_ptr == NULL) {
                cb_fatal_abort("null hidden sret pointer in x64 native callback", UINT32_MAX, 0u, 0);
            }
            memcpy(sret_ptr, ret_buf, sig->ret_size);
            raw->ret_rax = (uint64_t)(uintptr_t)sret_ptr;
            raw->ret_kind = 0u;
        } else {
            uint64_t bits = 0u;
            memcpy(&bits, ret_buf, sig->ret_size);
            raw->ret_rax = bits;
            raw->ret_kind = 0u;
        }
        return;
    }
    raw->ret_rax = cb_scalar_ret_to_u64(sig->ret_kind, ret_buf);
    raw->ret_kind = 0u;
}

#elif defined(_M_ARM64) || defined(__aarch64__)

static uint64_t cb_scalar_ret_to_u64(uint8_t kind, const uint8_t* src) {
    switch ((YkTypeKind)kind) {
    case YK_TYPE_BOOL:
        return (uint64_t)(src[0] != 0u ? 1u : 0u);
    case YK_TYPE_I8: {
        int8_t v = 0;
        memcpy(&v, src, sizeof(v));
        return (uint64_t)(int64_t)v;
    }
    case YK_TYPE_I16: {
        int16_t v = 0;
        memcpy(&v, src, sizeof(v));
        return (uint64_t)(int64_t)v;
    }
    case YK_TYPE_I32: {
        int32_t v = 0;
        memcpy(&v, src, sizeof(v));
        return (uint64_t)(int64_t)v;
    }
    case YK_TYPE_I64: {
        int64_t v = 0;
        memcpy(&v, src, sizeof(v));
        return (uint64_t)v;
    }
    case YK_TYPE_U8:
        return (uint64_t)src[0];
    case YK_TYPE_U16: {
        uint16_t v = 0u;
        memcpy(&v, src, sizeof(v));
        return (uint64_t)v;
    }
    case YK_TYPE_U32:
    case YK_TYPE_CHAR: {
        uint32_t v = 0u;
        memcpy(&v, src, sizeof(v));
        return (uint64_t)v;
    }
    case YK_TYPE_U64: {
        uint64_t v = 0u;
        memcpy(&v, src, sizeof(v));
        return v;
    }
    default:
        return 0u;
    }
}

static void cb_unpack_args_arm64(const YkCallbackSigDesc* sig, const YkRawCallbackFrame* raw, uint8_t* args_buf) {
    uint32_t nx = 0u;
    uint32_t nd = 0u;
    uint32_t nstk = 0u;

    for (uint32_t pi = 0u; pi < (uint32_t)sig->param_count; ++pi) {
        const YkCallbackParamDesc* p = &sig->params[pi];
        uint8_t* dst = args_buf + p->frame_offset;

        if (p->kind == (uint8_t)YK_TYPE_F32) {
            if (nd < 8u) {
                memcpy(dst, &raw->d[nd++], sizeof(float));
            } else {
                memcpy(dst, &raw->stack_args[nstk++], sizeof(float));
            }
        } else if (p->kind == (uint8_t)YK_TYPE_F64) {
            if (nd < 8u) {
                memcpy(dst, &raw->d[nd++], sizeof(double));
            } else {
                memcpy(dst, &raw->stack_args[nstk++], sizeof(double));
            }
        } else if (p->kind == (uint8_t)YK_TYPE_STRUCT) {
            if (p->hfa_kind == YK_CB_HFA_F32 && p->hfa_count > 0u) {
                uint32_t cnt = (uint32_t)p->hfa_count;
                if (nd + cnt <= 8u) {
                    for (uint32_t hi = 0u; hi < cnt; ++hi) {
                        memcpy(dst + (hi * 4u), &raw->d[nd++], sizeof(float));
                    }
                } else {
                    nd = 8u;
                    uint32_t slots = (cnt + 1u) / 2u;
                    memcpy(dst, &raw->stack_args[nstk], cnt * 4u);
                    nstk += slots;
                }
            } else if (p->hfa_kind == YK_CB_HFA_F64 && p->hfa_count > 0u) {
                uint32_t cnt = (uint32_t)p->hfa_count;
                if (nd + cnt <= 8u) {
                    for (uint32_t hi = 0u; hi < cnt; ++hi) {
                        memcpy(dst + (hi * 8u), &raw->d[nd++], sizeof(double));
                    }
                } else {
                    nd = 8u;
                    memcpy(dst, &raw->stack_args[nstk], cnt * 8u);
                    nstk += cnt;
                }
            } else {
                uint32_t nwords = (p->size <= 8u) ? 1u : 2u;
                uint64_t w[2] = {0u, 0u};
                if (p->align >= 16u && (nx & 1u) != 0u && nx < 8u) {
                    ++nx;
                }
                if (nx + nwords <= 8u) {
                    for (uint32_t wi = 0u; wi < nwords; ++wi) {
                        w[wi] = raw->x[nx++];
                    }
                } else {
                    nx = 8u;
                    if (p->align >= 16u && (nstk & 1u) != 0u) {
                        ++nstk;
                    }
                    for (uint32_t wi = 0u; wi < nwords; ++wi) {
                        w[wi] = raw->stack_args[nstk++];
                    }
                }
                memcpy(dst, w, p->size);
            }
        } else {
            uint64_t uv = (nx < 8u) ? raw->x[nx++] : raw->stack_args[nstk++];
            if (p->kind == (uint8_t)YK_TYPE_BOOL) {
                dst[0] = (uint8_t)((uv & 0xFFu) != 0u ? 1u : 0u);
            } else if (p->size > 0u && p->size <= 8u) {
                memcpy(dst, &uv, p->size);
            }
        }
    }
}

static void cb_pack_ret_arm64(const YkCallbackSigDesc* sig, const uint8_t* ret_buf, YkRawCallbackFrame* raw) {
    if (sig->ret_kind == (uint8_t)YK_TYPE_UNIT) {
        raw->ret_x[0] = 0u;
        raw->ret_x[1] = 0u;
        raw->ret_kind = 0u;
        return;
    }
    if (sig->ret_kind == (uint8_t)YK_TYPE_F32) {
        raw->ret_d[0] = 0.0;
        memcpy(&raw->ret_d[0], ret_buf, sizeof(float));
        raw->ret_kind = 1u;
        return;
    }
    if (sig->ret_kind == (uint8_t)YK_TYPE_F64) {
        memcpy(&raw->ret_d[0], ret_buf, sizeof(double));
        raw->ret_kind = 2u;
        return;
    }
    if (sig->ret_kind == (uint8_t)YK_TYPE_STRUCT) {
        if (sig->ret_hfa_kind == YK_CB_HFA_F32 && sig->ret_hfa_count > 0u) {
            for (uint32_t hi = 0u; hi < (uint32_t)sig->ret_hfa_count && hi < 4u; ++hi) {
                raw->ret_d[hi] = 0.0;
                memcpy(&raw->ret_d[hi], ret_buf + (hi * 4u), sizeof(float));
            }
            raw->ret_kind = 1u;
        } else if (sig->ret_hfa_kind == YK_CB_HFA_F64 && sig->ret_hfa_count > 0u) {
            for (uint32_t hi = 0u; hi < (uint32_t)sig->ret_hfa_count && hi < 2u; ++hi) {
                memcpy(&raw->ret_d[hi], ret_buf + (hi * 8u), sizeof(double));
            }
            raw->ret_kind = 2u;
        } else {
            raw->ret_x[0] = 0u;
            raw->ret_x[1] = 0u;
            memcpy(raw->ret_x, ret_buf, sig->ret_size);
            raw->ret_kind = 0u;
        }
        return;
    }
    raw->ret_x[0] = cb_scalar_ret_to_u64(sig->ret_kind, ret_buf);
    raw->ret_x[1] = 0u;
    raw->ret_kind = 0u;
}

#endif

void ykrt_callback_dispatch(uint32_t slot_id, YkRawCallbackFrame* raw) {
    DWORD incoming_err = GetLastError();
    if (slot_id >= YKRT_CALLBACK_POOL_CAPACITY || raw == NULL) {
        cb_fatal_abort("native callback invoked with out-of-range slot index", slot_id, 0u, 0);
    }

    uint32_t cur_tid = (uint32_t)GetCurrentThreadId();
    YkSpace* space = NULL;
    YkCallbackHandle* handle = NULL;
    YkClosure* closure = NULL;
    YkCallbackSigDesc sig;
    YkCallbackParamDesc params_copy[YK_CALLBACK_MAX_PARAMS];

    AcquireSRWLockExclusive(&g_cb_pool_lock);
    YkCallbackSlot* slot = &g_cb_slots[slot_id];
    if (slot->state != (uint8_t)YKRT_CB_SLOT_ACTIVE || slot->space == NULL || slot->handle == NULL || slot->closure == NULL || slot->closure->entry == NULL) {
        ReleaseSRWLockExclusive(&g_cb_pool_lock);
        cb_fatal_abort("native callback invoked on inactive or closed trampoline slot", slot_id, 0u, 0);
    }
    if (cur_tid != slot->owner_tid) {
        uint32_t expected_tid = slot->owner_tid;
        ReleaseSRWLockExclusive(&g_cb_pool_lock);
        cb_fatal_abort("native callback invoked on non-registered thread", expected_tid, cur_tid, 1);
    }
    uint32_t expected_tid = ykrt_space_bound_thread(slot->space);
    if (expected_tid != 0u && expected_tid != cur_tid) {
        ReleaseSRWLockExclusive(&g_cb_pool_lock);
        cb_fatal_abort("native callback invoked on non-registered thread", expected_tid, cur_tid, 1);
    }
    if (slot->space->in_finalizer || slot->space->in_host_cleanup) {
        ReleaseSRWLockExclusive(&g_cb_pool_lock);
        cb_fatal_abort("native callback re-entry is forbidden inside a finalizer", slot_id, 0u, 0);
    }

    space = slot->space;
    handle = slot->handle;
    closure = slot->closure;
    sig = slot->sig;
    if (sig.param_count > 0u) {
        memcpy(params_copy, slot->params, sizeof(YkCallbackParamDesc) * (size_t)sig.param_count);
        sig.params = params_copy;
    } else {
        sig.params = NULL;
    }
    ++slot->active_calls;
    ReleaseSRWLockExclusive(&g_cb_pool_lock);

    _Alignas(16) uint8_t args_buf[512];
    _Alignas(16) uint8_t ret_buf[32];
    if (sig.args_frame_size > 0u) {
        memset(args_buf, 0, sig.args_frame_size <= sizeof(args_buf) ? (size_t)sig.args_frame_size : sizeof(args_buf));
    }
    memset(ret_buf, 0, sizeof(ret_buf));

#if defined(_M_AMD64) || defined(__x86_64__)
    void* sret_ptr = cb_unpack_args_x64(&sig, raw, args_buf);
#elif defined(_M_ARM64) || defined(__aarch64__)
    cb_unpack_args_arm64(&sig, raw, args_buf);
#endif

    /* 进入所属空间并抬高 native_depth（不压入 setjmp 回卷点，使未捕获 panic 打印源码栈并调 panic_hook 后直接 abort） */
    ykrt_space_enter(space);
    ++space->native_depth;

    YkActiveCallbackCall active_node;
    active_node.prev = space->active_callbacks;
    active_node.handle = handle;
    active_node.closure = closure;
    space->active_callbacks = &active_node;

    const void* args_ptr = (sig.param_count > 0u) ? (const void*)args_buf : NULL;
    void* ret_ptr = (sig.ret_kind != (uint8_t)YK_TYPE_UNIT) ? (void*)ret_buf : NULL;

    SetLastError(incoming_err);
    ykrt_closure_check_eligible(space, closure);
    closure->entry(space, closure->env, closure->vm_ctx, args_ptr, ret_ptr);
    DWORD outgoing_err = GetLastError();

    space->active_callbacks = active_node.prev;
    if (space->native_depth > 0u) {
        --space->native_depth;
    }
    ykrt_space_leave(space);

    AcquireSRWLockExclusive(&g_cb_pool_lock);
    YkCallbackSlot* post_slot = &g_cb_slots[slot_id];
    if (post_slot->active_calls > 0u) {
        --post_slot->active_calls;
    }
    if (post_slot->active_calls == 0u && post_slot->state == (uint8_t)YKRT_CB_SLOT_CLOSING) {
        reset_slot_locked(post_slot);
    }
    ReleaseSRWLockExclusive(&g_cb_pool_lock);

#if defined(_M_AMD64) || defined(__x86_64__)
    cb_pack_ret_x64(&sig, sret_ptr, ret_buf, raw);
#elif defined(_M_ARM64) || defined(__aarch64__)
    cb_pack_ret_arm64(&sig, ret_buf, raw);
#endif

    SetLastError(outgoing_err);
}
