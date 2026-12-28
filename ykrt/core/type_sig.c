#include "core/type_sig.h"
#include "core/host_call.h"
#ifdef YK_M6EX2
#include "core/concrete.h"
#endif
#include "yaniko/detail/type_id.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* ---- 解析：递归下降生成节点树，只接受唯一规范形式 ---- */

typedef struct YkSigParser {
    const char* s;
    uint32_t len;
    uint32_t pos;
    YkTypeSig* out;
} YkSigParser;

static uint32_t sig_new_node(YkSigParser* p, YkSigKind kind, uint32_t start) {
    if (p->out->node_count >= YKRT_SIG_MAX_NODES) {
        return YKRT_SIG_NONE;
    }
    uint32_t idx = p->out->node_count++;
    YkSigNode* n = &p->out->nodes[idx];
    memset(n, 0, sizeof(*n));
    n->kind = (uint8_t)kind;
    n->text_off = (uint16_t)start;
    n->first_child = YKRT_SIG_NONE;
    n->next_sibling = YKRT_SIG_NONE;
    return idx;
}

static void sig_append_child(YkSigParser* p, uint32_t parent, uint32_t child) {
    YkSigNode* pn = &p->out->nodes[parent];
    if (pn->first_child == YKRT_SIG_NONE) {
        pn->first_child = (uint16_t)child;
    } else {
        uint32_t cur = pn->first_child;
        while (p->out->nodes[cur].next_sibling != YKRT_SIG_NONE) {
            cur = p->out->nodes[cur].next_sibling;
        }
        p->out->nodes[cur].next_sibling = (uint16_t)child;
    }
    ++pn->child_count;
}

static int sig_is_ident_start(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

static int sig_is_ident_char(char c) {
    return sig_is_ident_start(c) || (c >= '0' && c <= '9');
}

static int sig_name_is(const char* s, uint32_t len, const char* lit) {
    size_t n = strlen(lit);
    return len == n && memcmp(s, lit, n) == 0;
}

static uint32_t sig_parse_type(YkSigParser* p, uint32_t depth);

static uint32_t sig_wrap_nullable(YkSigParser* p, uint32_t inner, uint32_t start) {
    uint32_t nn = sig_new_node(p, YK_SIGK_NULLABLE, start);
    if (nn == YKRT_SIG_NONE) {
        return YKRT_SIG_NONE;
    }
    sig_append_child(p, nn, inner);
    ++p->pos;
    p->out->nodes[nn].text_len = (uint16_t)(p->pos - start);
    return nn;
}

static uint32_t sig_parse_fn(YkSigParser* p, uint32_t start, uint32_t depth) {
    uint32_t fn = sig_new_node(p, YK_SIGK_FN, start);
    if (fn == YKRT_SIG_NONE) {
        return YKRT_SIG_NONE;
    }
    p->pos += 3u;
    if (p->pos < p->len && p->s[p->pos] != ')') {
        for (;;) {
            uint32_t param = sig_parse_type(p, depth + 1u);
            if (param == YKRT_SIG_NONE) {
                return YKRT_SIG_NONE;
            }
            sig_append_child(p, fn, param);
            if (p->pos < p->len && p->s[p->pos] == ',') {
                ++p->pos;
                continue;
            }
            break;
        }
    }
    if (p->pos + 3u > p->len || p->s[p->pos] != ')' || p->s[p->pos + 1u] != '-' || p->s[p->pos + 2u] != '>') {
        return YKRT_SIG_NONE;
    }
    p->pos += 3u;
    uint32_t ret = sig_parse_type(p, depth + 1u);
    if (ret == YKRT_SIG_NONE) {
        return YKRT_SIG_NONE;
    }
    sig_append_child(p, fn, ret);
    p->out->nodes[fn].text_len = (uint16_t)(p->pos - start);
    return fn;
}

static uint32_t sig_parse_named(YkSigParser* p, uint32_t start, uint32_t depth) {
    for (;;) {
        if (p->pos >= p->len || !sig_is_ident_start(p->s[p->pos])) {
            return YKRT_SIG_NONE;
        }
        while (p->pos < p->len && sig_is_ident_char(p->s[p->pos])) {
            ++p->pos;
        }
        if (p->pos < p->len && p->s[p->pos] == '.') {
            ++p->pos;
            continue;
        }
        break;
    }
    const char* name = p->s + start;
    uint32_t name_len = p->pos - start;
    int qualified = memchr(name, '.', name_len) != NULL;
    uint32_t node = YKRT_SIG_NONE;
    if (p->pos < p->len && p->s[p->pos] == '<') {
        YkSigKind kind = YK_SIGK_GENERIC;
        if (sig_name_is(name, name_len, "Array")) {
            kind = YK_SIGK_ARRAY;
        } else if (sig_name_is(name, name_len, "RawArray")) {
            kind = YK_SIGK_RAW_ARRAY;
        } else if (sig_name_is(name, name_len, "InlineArray")) {
            kind = YK_SIGK_INLINE_ARRAY;
        } else if (sig_name_is(name, name_len, "Range")) {
            kind = YK_SIGK_RANGE;
        } else if (!qualified) {
            return YKRT_SIG_NONE;
        }
        node = sig_new_node(p, kind, start);
        if (node == YKRT_SIG_NONE) {
            return YKRT_SIG_NONE;
        }
        p->out->nodes[node].name_len = (uint16_t)name_len;
        ++p->pos;
        int has_len = 0;
        for (;;) {
            if (kind == YK_SIGK_INLINE_ARRAY && p->out->nodes[node].child_count == 1u) {
                /* 长度是最后一个实参，规范形式为不小于 1 且无前导零的十进制数 */
                uint32_t first = p->pos;
                uint64_t n = 0u;
                uint32_t digits = 0u;
                while (p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9') {
                    n = n * 10u + (uint64_t)(p->s[p->pos] - '0');
                    ++p->pos;
                    if (++digits > 9u) {
                        return YKRT_SIG_NONE;
                    }
                }
                if (digits == 0u || n == 0u || n > 100000000ULL || (digits > 1u && p->s[first] == '0')) {
                    return YKRT_SIG_NONE;
                }
                p->out->nodes[node].array_len = (uint32_t)n;
                has_len = 1;
                break;
            } else {
                uint32_t arg = sig_parse_type(p, depth + 1u);
                if (arg == YKRT_SIG_NONE) {
                    return YKRT_SIG_NONE;
                }
                sig_append_child(p, node, arg);
            }
            if (p->pos < p->len && p->s[p->pos] == ',') {
                ++p->pos;
                continue;
            }
            break;
        }
        if (p->pos >= p->len || p->s[p->pos] != '>') {
            return YKRT_SIG_NONE;
        }
        ++p->pos;
        uint32_t args = p->out->nodes[node].child_count;
        if ((kind == YK_SIGK_ARRAY || kind == YK_SIGK_RAW_ARRAY || kind == YK_SIGK_RANGE) && args != 1u) {
            return YKRT_SIG_NONE;
        }
        if (kind == YK_SIGK_INLINE_ARRAY && (args != 1u || !has_len)) {
            return YKRT_SIG_NONE;
        }
    } else {
        YkSigKind kind = YK_SIGK_NOMINAL;
        uint32_t sz = 0u;
        uint32_t al = 0u;
        if (ykrt_is_builtin_pure_value_prim_sig(name, name_len, &sz, &al)) {
            kind = YK_SIGK_PRIM;
        } else if (sig_name_is(name, name_len, "Unit")) {
            kind = YK_SIGK_UNIT;
        } else if (sig_name_is(name, name_len, "Nothing")) {
            kind = YK_SIGK_NOTHING;
        } else if (sig_name_is(name, name_len, "String")) {
            kind = YK_SIGK_STRING;
        } else if (sig_name_is(name, name_len, "AnyRef")) {
            kind = YK_SIGK_ANYREF;
        } else if (sig_name_is(name, name_len, "NativeHandle")) {
            kind = YK_SIGK_NATIVE_HANDLE;
        } else if (!qualified) {
            return YKRT_SIG_NONE;
        }
        node = sig_new_node(p, kind, start);
        if (node == YKRT_SIG_NONE) {
            return YKRT_SIG_NONE;
        }
        p->out->nodes[node].name_len = (uint16_t)name_len;
        p->out->nodes[node].prim_size = (uint8_t)sz;
        p->out->nodes[node].prim_align = (uint8_t)al;
    }
    p->out->nodes[node].text_len = (uint16_t)(p->pos - start);
    if (p->pos < p->len && p->s[p->pos] == '?') {
        return sig_wrap_nullable(p, node, start);
    }
    return node;
}

static uint32_t sig_parse_type(YkSigParser* p, uint32_t depth) {
    if (depth > 32u || p->pos >= p->len) {
        return YKRT_SIG_NONE;
    }
    uint32_t start = p->pos;
    if (p->s[p->pos] == '(') {
        /* 可空函数类型 (Fn(...)->R)? 是唯一允许的括号形式 */
        ++p->pos;
        if (p->pos + 3u > p->len || memcmp(p->s + p->pos, "Fn(", 3u) != 0) {
            return YKRT_SIG_NONE;
        }
        uint32_t inner = sig_parse_fn(p, p->pos, depth + 1u);
        if (inner == YKRT_SIG_NONE || p->pos + 2u > p->len || p->s[p->pos] != ')' || p->s[p->pos + 1u] != '?') {
            return YKRT_SIG_NONE;
        }
        ++p->pos;
        return sig_wrap_nullable(p, inner, start);
    }
    if (p->pos + 3u <= p->len && memcmp(p->s + p->pos, "Fn(", 3u) == 0) {
        return sig_parse_fn(p, start, depth);
    }
    return sig_parse_named(p, start, depth);
}

int ykrt_type_sig_parse(const char* text, size_t len, YkTypeSig* out) {
    if (text == NULL || out == NULL || len == 0u || len > 4096u) {
        return 0;
    }
    out->text = text;
    out->len = (uint32_t)len;
    out->node_count = 0u;
    YkSigParser p = {text, (uint32_t)len, 0u, out};
    uint32_t root = sig_parse_type(&p, 0u);
    if (root == YKRT_SIG_NONE || p.pos != p.len) {
        out->node_count = 0u;
        return 0;
    }
    /* 根节点固定置于 0 号：解析按前序分配，嵌套前缀（如可空包装）在子节点之后分配，因此单独记录 */
    if (root != 0u) {
        YkSigNode tmp = out->nodes[0];
        out->nodes[0] = out->nodes[root];
        out->nodes[root] = tmp;
        for (uint32_t i = 0u; i < out->node_count; ++i) {
            YkSigNode* n = &out->nodes[i];
            if (n->first_child == 0u) {
                n->first_child = (uint16_t)root;
            } else if (n->first_child == root) {
                n->first_child = 0u;
            }
            if (n->next_sibling == 0u) {
                n->next_sibling = (uint16_t)root;
            } else if (n->next_sibling == root) {
                n->next_sibling = 0u;
            }
        }
    }
    return 1;
}

int ykrt_type_sig_well_formed(const char* text, size_t len) {
    YkTypeSig sig;
    return ykrt_type_sig_parse(text, len, &sig);
}

int ykrt_type_sig_same(const char* a, size_t a_len, const char* b, size_t b_len) {
    return a != NULL && b != NULL && a_len == b_len && memcmp(a, b, a_len) == 0 && ykrt_type_sig_well_formed(a, a_len);
}

int ykrt_is_valid_fn_type_sig(const char* sig, size_t sig_len, const char** out_ret_sig, size_t* out_ret_len) {
    YkTypeSig ts;
    if (!ykrt_type_sig_parse(sig, sig_len, &ts) || ts.nodes[0].kind != YK_SIGK_FN || ts.nodes[0].child_count == 0u) {
        return 0;
    }
    const YkSigNode* ret = ykrt_type_sig_child(&ts, &ts.nodes[0], ts.nodes[0].child_count - 1u);
    if (out_ret_sig != NULL) {
        *out_ret_sig = sig + ret->text_off;
    }
    if (out_ret_len != NULL) {
        *out_ret_len = ret->text_len;
    }
    return 1;
}

/* ---- ABI 布局 ---- */

static size_t sig_align_up(size_t v, size_t a) {
    return (a <= 1u) ? v : ((v + a - 1u) & ~(a - 1u));
}

static void sig_set_ref(YkSigAbiLayout* out, uint64_t ref_type_id) {
    out->size = (uint32_t)sizeof(void*);
    out->align = (uint32_t)_Alignof(void*);
    out->is_ref = 1u;
    out->ref_type_id = ref_type_id;
}

static const YkTypeContractDesc* sig_find_contract(const YkSpace* space, const YkContractScope* scope, const char* qname, size_t qlen) {
    if (scope != NULL) {
        return ykrt_find_type_contract_in_space_or_loading(space, scope->loading_mod, scope->loading_type_count, scope->loading_types, qname, qlen);
    }
    return ykrt_find_type_contract_in_space_or_loading(space, NULL, 0u, NULL, qname, qlen);
}

/*
 * 泛型实例的运行时身份：值类型实参按具体类型生成专用实例，运行时标识由限定名与实参的修饰名确定（与编译器的实例修饰规则一致）；
 * 引用类型实参在运行时被擦除，无法由宿主一侧证明。返回 1 并写出修饰名时表示所有实参都可核验
 */
typedef struct YkSigMangle {
    char buf[512];
    size_t len;
    int ok;
} YkSigMangle;

static void sig_mangle_put(YkSigMangle* m, const char* s, size_t n) {
    if (!m->ok || m->len + n >= sizeof(m->buf)) {
        m->ok = 0;
        return;
    }
    memcpy(m->buf + m->len, s, n);
    m->len += n;
    m->buf[m->len] = '\0';
}

static YkAdmitResult admit_combine(YkAdmitResult a, YkAdmitResult b) {
    return (a >= b) ? a : b;
}

static int sig_nominal_owner_unloaded(const YkSpace* space, const YkContractScope* scope, const char* qname, size_t qlen) {
    if (space == NULL || scope != NULL || qname == NULL || qlen == 0u) {
        return 0;
    }
    const char* dot = (const char*)memchr(qname, '.', qlen);
    if (dot == NULL || dot == qname) {
        return 0;
    }
    size_t mod_len = (size_t)(dot - qname);
    char owner_buf[256];
    if (mod_len >= sizeof(owner_buf)) {
        return 0;
    }
    memcpy(owner_buf, qname, mod_len);
    owner_buf[mod_len] = '\0';
    return !ykrt_space_has_module(space, owner_buf);
}

static YkAdmitResult sig_mangle_value_arg_status(const YkSpace* space, const YkContractScope* scope, const YkTypeSig* sig, const YkSigNode* arg, YkSigMangle* m, int allow_pending, uint32_t depth) {
    if (arg == NULL || depth > 16u) {
        return YK_ADMIT_REJECT;
    }
    const char* t = sig->text + arg->text_off;
    switch ((YkSigKind)arg->kind) {
    case YK_SIGK_PRIM:
        sig_mangle_put(m, t, arg->text_len);
        return m->ok ? YK_ADMIT_ALLOW : YK_ADMIT_REJECT;
    case YK_SIGK_NULLABLE: {
        YkAdmitResult r = sig_mangle_value_arg_status(space, scope, sig, ykrt_type_sig_child(sig, arg, 0u), m, allow_pending, depth + 1u);
        if (r == YK_ADMIT_ALLOW) {
            sig_mangle_put(m, "?", 1u);
            return m->ok ? YK_ADMIT_ALLOW : YK_ADMIT_REJECT;
        }
        return r;
    }
    case YK_SIGK_NOMINAL: {
        const YkTypeContractDesc* mt = sig_find_contract(space, scope, t, arg->text_len);
        if (mt == NULL) {
            return (allow_pending && sig_nominal_owner_unloaded(space, scope, t, arg->text_len)) ? YK_ADMIT_PENDING : YK_ADMIT_REJECT;
        }
        if (mt->kind != (uint8_t)YK_HOST_TYPE_STRUCT && mt->kind != (uint8_t)YK_HOST_TYPE_ENUM) {
            return YK_ADMIT_REJECT;
        }
        sig_mangle_put(m, t, arg->text_len);
        return m->ok ? YK_ADMIT_ALLOW : YK_ADMIT_REJECT;
    }
    default:
        /* 引用类型（String、类、接口、函数、数组与泛型集合）在共享实例中被擦除，其余形式没有可核验的运行时身份 */
        return YK_ADMIT_REJECT;
    }
}

static YkAdmitResult sig_instance_mangle_status(const YkSpace* space, const YkContractScope* scope, const YkTypeSig* sig, const YkSigNode* node, YkSigMangle* m, int allow_pending) {
    m->len = 0u;
    m->ok = 1;
    m->buf[0] = '\0';
    if (node->kind == YK_SIGK_ARRAY) {
        sig_mangle_put(m, "std.Array", 9u);
    } else if (node->kind == YK_SIGK_GENERIC) {
        if (!(node->name_len > 4u && memcmp(sig->text + node->text_off, "std.", 4u) == 0)) {
            return YK_ADMIT_REJECT;
        }
        sig_mangle_put(m, sig->text + node->text_off, node->name_len);
    } else {
        return YK_ADMIT_REJECT;
    }
    sig_mangle_put(m, "$", 1u);
    YkAdmitResult worst = YK_ADMIT_ALLOW;
    for (uint32_t i = 0u; i < node->child_count; ++i) {
        if (i > 0u) {
            sig_mangle_put(m, "_", 1u);
        }
        YkAdmitResult r = sig_mangle_value_arg_status(space, scope, sig, ykrt_type_sig_child(sig, node, i), m, allow_pending, 0u);
        if (r == YK_ADMIT_REJECT) {
            return YK_ADMIT_REJECT;
        }
        worst = admit_combine(worst, r);
    }
    if (worst == YK_ADMIT_ALLOW && !m->ok) {
        return YK_ADMIT_REJECT;
    }
    return worst;
}

static int sig_instance_mangle(const YkSpace* space, const YkContractScope* scope, const YkTypeSig* sig, const YkSigNode* node, YkSigMangle* m) {
    return sig_instance_mangle_status(space, scope, sig, node, m, 0) == YK_ADMIT_ALLOW;
}

static uint64_t sig_prefixed_type_hash(const char* prefix, const YkSigMangle* m) {
    return yk_type_id_append(yk_type_id_of(prefix, strlen(prefix)), m->buf, m->len);
}

/* 值类型元素数组的运行时类型标识（引用元素数组返回 0：元素类型被擦除） */
static uint64_t sig_value_array_type_id(const YkSpace* space, const YkContractScope* scope, const YkTypeSig* sig, const YkSigNode* array_node) {
    YkSigMangle m;
    if (!sig_instance_mangle(space, scope, sig, array_node, &m)) {
        return 0ULL;
    }
    uint64_t h = sig_prefixed_type_hash("class:", &m);
    return (h == 0ULL) ? 1ULL : h;
}

int ykrt_type_sig_node_layout(const YkSpace* space, const YkContractScope* scope, const YkTypeSig* sig, const YkSigNode* node, uint32_t depth, YkSigAbiLayout* out) {
    if (node == NULL || out == NULL || depth > 32u) {
        return 0;
    }
    memset(out, 0, sizeof(*out));
    switch ((YkSigKind)node->kind) {
    case YK_SIGK_UNIT:
    case YK_SIGK_NOTHING:
        out->size = 0u;
        out->align = 1u;
        return 1;
    case YK_SIGK_PRIM:
        out->size = node->prim_size;
        out->align = node->prim_align;
        return 1;
    case YK_SIGK_STRING:
        sig_set_ref(out, YK_STRING_TYPE_ID);
        return 1;
    case YK_SIGK_ANYREF:
        sig_set_ref(out, YK_ANYREF_TYPE_ID);
        return 1;
    case YK_SIGK_NATIVE_HANDLE:
        sig_set_ref(out, YK_NATIVE_HANDLE_TYPE_ID);
        return 1;
    case YK_SIGK_FN:
        sig_set_ref(out, YK_CLOSURE_TYPE_ID);
        return 1;
    case YK_SIGK_NULLABLE: {
        const YkSigNode* inner = ykrt_type_sig_child(sig, node, 0u);
        if (inner->kind == YK_SIGK_NOTHING) {
            sig_set_ref(out, 0ULL);
            out->allows_null = 1u;
            return 1;
        }
        YkSigAbiLayout il;
        if (!ykrt_type_sig_node_layout(space, scope, sig, inner, depth + 1u, &il)) {
            return 0;
        }
        if (il.is_ref != 0u) {
            *out = il;
            out->allows_null = 1u;
            return 1;
        }
        uint32_t isz = il.size > 0u ? il.size : 1u;
        uint32_t ial = il.align > 0u ? il.align : 1u;
        out->size = (uint32_t)sig_align_up((size_t)isz + 1u, (size_t)ial);
        out->align = ial;
        out->allows_null = 1u;
        return 1;
    }
    case YK_SIGK_ARRAY:
        sig_set_ref(out, sig_value_array_type_id(space, scope, sig, node));
        return 1;
    case YK_SIGK_RAW_ARRAY:
        sig_set_ref(out, 0ULL);
        return 1;
    case YK_SIGK_INLINE_ARRAY: {
        YkSigAbiLayout el;
        if (!ykrt_type_sig_node_layout(space, scope, sig, ykrt_type_sig_child(sig, node, 0u), depth + 1u, &el)) {
            return 0;
        }
        uint32_t eal = el.align > 0u ? el.align : 1u;
        size_t stride = sig_align_up((size_t)(el.size > 0u ? el.size : 1u), (size_t)eal);
        out->size = (uint32_t)((node->array_len > 0u) ? stride * (size_t)node->array_len : 1u);
        out->align = eal;
        return 1;
    }
    case YK_SIGK_RANGE: {
        const YkSigNode* elem = ykrt_type_sig_child(sig, node, 0u);
        if (elem->kind != YK_SIGK_PRIM || elem->prim_size == 0u) {
            return 0;
        }
        uint32_t esz = elem->prim_size;
        uint32_t eal = elem->prim_align;
        uint32_t max_al = (eal > 8u) ? eal : 8u;
        size_t off = sig_align_up(0u, eal) + esz;
        off = sig_align_up(off, eal) + esz;
        off = sig_align_up(off, 8u) + 8u;
        off += 2u;
        out->size = (uint32_t)sig_align_up(off, max_al);
        out->align = max_al;
        return 1;
    }
    case YK_SIGK_GENERIC:
        /* std 泛型集合与序列接口及类实例均为引用；其他泛型类型不支持跨界 */
        if (node->name_len > 4u && memcmp(sig->text + node->text_off, "std.", 4u) == 0) {
            sig_set_ref(out, 0ULL);
            return 1;
        }
        return 0;
    case YK_SIGK_NOMINAL: {
        const YkTypeContractDesc* mt = sig_find_contract(space, scope, sig->text + node->text_off, node->text_len);
        if (mt == NULL) {
            return 0;
        }
        if (mt->kind == (uint8_t)YK_HOST_TYPE_CLASS || mt->kind == (uint8_t)YK_HOST_TYPE_INTERFACE) {
            sig_set_ref(out, mt->type_id);
            return 1;
        }
        out->size = mt->size > 0u ? mt->size : 1u;
        out->align = mt->align > 0u ? mt->align : 1u;
        return 1;
    }
    }
    return 0;
}

int ykrt_resolve_sig_abi_layout(const YkSpace* space, const char* loading_mod, uint32_t loading_type_count, const YkTypeContractDesc* loading_types, const char* sig, size_t sig_len, uint32_t depth, YkSigAbiLayout* out) {
    YkTypeSig ts;
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (!ykrt_type_sig_parse(sig, sig_len, &ts)) {
        return 0;
    }
    YkContractScope scope = {loading_mod, loading_type_count, loading_types};
    return ykrt_type_sig_node_layout(space, &scope, &ts, &ts.nodes[0], depth, out);
}

/* ---- 值核验：参数、返回值、值类型接收者、字段、嵌套值与闭包共用 ---- */

static YkStatus sig_fail(char* err_buf, size_t err_cap, const char* fmt, ...) {
    if (err_buf != NULL && err_cap > 0u) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err_buf, err_cap, fmt, ap);
        va_end(ap);
    }
    return YK_ERR_INVALID_ARG;
}

typedef struct YkSpaceOwnScanCtx {
    const YkSpace* space;
    int ok;
} YkSpaceOwnScanCtx;

static void check_space_own_visitor(void* ctx_ptr, void* obj) {
    YkSpaceOwnScanCtx* ctx = (YkSpaceOwnScanCtx*)ctx_ptr;
    if (ctx->ok && obj != NULL && !ykrt_gc_owns_object(ctx->space, obj)) {
        ctx->ok = 0;
    }
}

static void* sig_load_ref(const void* val_ptr) {
    void* obj = NULL;
    memcpy(&obj, val_ptr, sizeof(void*));
    return obj;
}

/* 契约中记录的成员签名单独解析后继续按同一规则核验 */
static YkStatus sig_validate_text(YkSpace* space, const YkContractScope* scope, const char* text, const void* val_ptr, uint32_t flags, char* err_buf, size_t err_cap, uint32_t depth) {
    YkTypeSig ts;
    if (text == NULL || !ykrt_type_sig_parse(text, strlen(text), &ts)) {
        return sig_fail(err_buf, err_cap, "malformed member type signature '%s'", text != NULL ? text : "<null>");
    }
    return ykrt_type_sig_validate_node(space, scope, &ts, &ts.nodes[0], val_ptr, flags, err_buf, err_cap, depth);
}

static YkStatus sig_validate_closure(YkSpace* space, const YkTypeSig* sig, const YkSigNode* node, const void* val_ptr, char* err_buf, size_t err_cap) {
    const char* text = sig->text + node->text_off;
    int tl = (int)node->text_len;
    void* obj = sig_load_ref(val_ptr);
    if (obj == NULL) {
        return sig_fail(err_buf, err_cap, "null closure passed for non-nullable function type '%.*s'", tl, text);
    }
    if (!ykrt_gc_owns_object(space, obj) || !yk_is_instance(obj, YK_CLOSURE_TYPE_ID)) {
        return sig_fail(err_buf, err_cap, "object is not a valid closure belonging to this space (expected '%.*s')", tl, text);
    }
    const YkClosure* clo = (const YkClosure*)obj;
    uint32_t params = node->child_count > 0u ? node->child_count - 1u : 0u;
    if (clo->entry == NULL || clo->type_sig == NULL || clo->param_count != params || !ykrt_type_sig_same(clo->type_sig, strlen(clo->type_sig), text, node->text_len)) {
        return sig_fail(err_buf, err_cap, "closure signature mismatch: expected '%.*s', got '%s'", tl, text, (clo->type_sig != NULL) ? clo->type_sig : "<untyped>");
    }
    return YK_OK;
}

static YkStatus sig_validate_gc_owned(YkSpace* space, const YkTypeContractDesc* mt, const void* val_ptr, const char* what, char* err_buf, size_t err_cap) {
    if ((mt->flags & YK_HOST_TYPE_HAS_GC_REFS) == 0u || mt->value_gc_desc == NULL) {
        return YK_OK;
    }
    YkSpaceOwnScanCtx own_ctx = {space, 1};
    ykrt_gc_scan_value(val_ptr, mt->value_gc_desc, check_space_own_visitor, &own_ctx);
    return own_ctx.ok ? YK_OK : sig_fail(err_buf, err_cap, "%s '%s' contains a GC reference not owned by this space", what, mt->qualified_name);
}

static YkStatus sig_validate_nominal(YkSpace* space, const YkContractScope* scope, const YkTypeSig* sig, const YkSigNode* node, const void* val_ptr, uint32_t flags, char* err_buf, size_t err_cap, uint32_t depth) {
    const char* text = sig->text + node->text_off;
    int tl = (int)node->text_len;
    const YkTypeContractDesc* mt = sig_find_contract(space, scope, text, node->text_len);
    if (mt == NULL) {
        if ((flags & YKRT_SIG_ALLOW_UNLOADED) == 0u) {
            return sig_fail(err_buf, err_cap, "type '%.*s' is not loaded as a public host-bindable type in space", tl, text);
        }
        if ((flags & YKRT_SIG_REF_SLOT_ONLY) != 0u) {
            void* obj = sig_load_ref(val_ptr);
            if (obj == NULL || !ykrt_gc_owns_object(space, obj)) {
                return sig_fail(err_buf, err_cap, "provided object for '%.*s' is null or does not belong to this space", tl, text);
            }
            const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
            if (td == NULL || td->kind != YK_TYPE_CLASS) {
                return sig_fail(err_buf, err_cap, "provided object is not a nominal class/interface instance for '%.*s'", tl, text);
            }
        }
        return YK_OK;
    }
    if (mt->kind == (uint8_t)YK_HOST_TYPE_CLASS || mt->kind == (uint8_t)YK_HOST_TYPE_INTERFACE) {
        void* obj = sig_load_ref(val_ptr);
        if (obj == NULL || !ykrt_gc_owns_object(space, obj) || !yk_is_instance(obj, mt->type_id)) {
            return sig_fail(err_buf, err_cap, "object is not a valid instance of '%.*s' in this space", tl, text);
        }
        return YK_OK;
    }
    if ((flags & YKRT_SIG_REF_SLOT_ONLY) != 0u) {
        return sig_fail(err_buf, err_cap, "value type '%.*s' cannot be provided as an object reference", tl, text);
    }
    uint32_t sub_flags = flags & ~YKRT_SIG_REF_SLOT_ONLY;
    if (mt->kind == (uint8_t)YK_HOST_TYPE_STRUCT) {
        if ((mt->flags & YK_HOST_TYPE_POD_VALUE) != 0u) {
            return YK_OK;
        }
        YkStatus gst = sig_validate_gc_owned(space, mt, val_ptr, "struct", err_buf, err_cap);
        if (gst != YK_OK) {
            return gst;
        }
        if ((mt->flags & YK_HOST_TYPE_HAS_NON_PUBLIC_FIELDS) != 0u) {
            /* 非公开字段没有契约签名：不含引用时只是字节，含引用时无法由宿主一侧证明其类型 */
            if ((mt->flags & YK_HOST_TYPE_HAS_GC_REFS) != 0u) {
                return sig_fail(err_buf, err_cap, "struct '%.*s' has non-public reference fields whose types cannot be verified from the host side", tl, text);
            }
            return YK_OK;
        }
        for (uint32_t fi = 0u; mt->fields != NULL && fi < mt->field_count; ++fi) {
            const YkTypeFieldContractDesc* mf = &mt->fields[fi];
            if (mf->type_sig == NULL) {
                continue;
            }
            YkStatus fst = sig_validate_text(space, scope, mf->type_sig, (const uint8_t*)val_ptr + mf->offset, sub_flags, err_buf, err_cap, depth + 1u);
            if (fst != YK_OK) {
                return fst;
            }
        }
        return YK_OK;
    }
    if (mt->kind == (uint8_t)YK_HOST_TYPE_ENUM) {
        uint32_t tag = 0u;
        memcpy(&tag, val_ptr, sizeof(uint32_t));
        if (tag >= mt->variant_count) {
            return sig_fail(err_buf, err_cap, "enum '%.*s' tag %u is out of range (variant_count=%u)", tl, text, (unsigned)tag, (unsigned)mt->variant_count);
        }
        if ((mt->flags & YK_HOST_TYPE_POD_VALUE) != 0u || mt->variants == NULL) {
            return YK_OK;
        }
        YkStatus gst = sig_validate_gc_owned(space, mt, val_ptr, "enum", err_buf, err_cap);
        if (gst != YK_OK) {
            return gst;
        }
        const YkEnumVariantContractDesc* mv = NULL;
        for (uint32_t vi = 0u; vi < mt->variant_count; ++vi) {
            if (mt->variants[vi].ordinal == tag) {
                mv = &mt->variants[vi];
                break;
            }
        }
        if (mv == NULL) {
            return sig_fail(err_buf, err_cap, "enum '%.*s' has no variant with tag %u", tl, text, (unsigned)tag);
        }
        for (uint32_t pfi = 0u; pfi < mv->payload_field_count; ++pfi) {
            const YkTypeFieldContractDesc* pf = &mv->payload_fields[pfi];
            if (pf->type_sig == NULL) {
                continue;
            }
            YkStatus pst = sig_validate_text(space, scope, pf->type_sig, (const uint8_t*)val_ptr + pf->offset, sub_flags, err_buf, err_cap, depth + 1u);
            if (pst != YK_OK) {
                return pst;
            }
        }
    }
    return YK_OK;
}

#ifdef YK_M6EX2
/* 只将能在本次实验中从对象取得完整证据的引用列表送入新判据，保留值特化与缺声明处理 */
static int sig_uses_context(const YkSpace* space, const YkContractScope* scope, const YkTypeSig* sig, const YkSigNode* node) {
    const char* name = sig->text + node->text_off;
    if (node->kind != YK_SIGK_GENERIC || node->child_count != 1u || !(sig_name_is(name, node->name_len, "std.List") || sig_name_is(name, node->name_len, "std.ArrayList")))
        return 0;
    const YkSigNode* arg = ykrt_type_sig_child(sig, node, 0u);
    if (arg->kind == YK_SIGK_NULLABLE)
        arg = ykrt_type_sig_child(sig, arg, 0u);
    if (arg->kind == YK_SIGK_NOMINAL) {
        const YkTypeContractDesc* mt = sig_find_contract(space, scope, sig->text + arg->text_off, arg->text_len);
        return mt && (mt->kind == YK_HOST_TYPE_CLASS || mt->kind == YK_HOST_TYPE_INTERFACE);
    }
    return arg->kind == YK_SIGK_STRING || arg->kind == YK_SIGK_ANYREF || sig_uses_context(space, scope, sig, arg);
}
#endif

/* 容器当前内容不是实参证据，未切换的擦除实例仍拒绝回传 */
static YkStatus sig_validate_instance(YkSpace* space, const YkContractScope* scope, const YkTypeSig* sig, const YkSigNode* node, const void* val_ptr, uint32_t flags, char* err_buf, size_t err_cap, uint32_t depth) {
    const char* text = sig->text + node->text_off;
    int tl = (int)node->text_len;
#ifdef YK_M6EX2
    if (sig_uses_context(space, scope, sig, node)) {
        void* obj = sig_load_ref(val_ptr);
        if (!obj || !ykrt_gc_owns_object(space, obj) || !ykrt_is_concrete_node(space, obj, sig, node))
            return sig_fail(err_buf, err_cap, "object is not an instance of '%.*s' in this space", tl, text);
        return YK_OK;
    }
#endif
    YkSigMangle m;
    YkAdmitResult mst = (node->kind == YK_SIGK_RAW_ARRAY) ? YK_ADMIT_REJECT : sig_instance_mangle_status(space, scope, sig, node, &m, (flags & YKRT_SIG_ALLOW_UNLOADED) != 0u);
    if (mst == YK_ADMIT_REJECT) {
        return sig_fail(err_buf, err_cap, "'%.*s' has a type argument that is erased at run time; such values can only flow from script to host", tl, text);
    }
    if (mst == YK_ADMIT_PENDING) {
        return YK_OK;
    }
    void* obj = sig_load_ref(val_ptr);
    if (obj == NULL || !ykrt_gc_owns_object(space, obj)) {
        return sig_fail(err_buf, err_cap, "value is not a valid non-null '%.*s' belonging to this space", tl, text);
    }
    const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
    if (node->kind == YK_SIGK_GENERIC) {
        if (td == NULL || (!yk_is_instance(obj, sig_prefixed_type_hash("interface:", &m)) && !yk_is_instance(obj, sig_prefixed_type_hash("class:", &m)))) {
            return sig_fail(err_buf, err_cap, "object is not an instance of '%.*s'", tl, text);
        }
        return YK_OK;
    }
    if (td == NULL || td->kind != YK_TYPE_RAW_ARRAY || td->type_id != sig_value_array_type_id(space, scope, sig, node)) {
        return sig_fail(err_buf, err_cap, "object is not an instance of '%.*s'", tl, text);
    }
    /* 类型已由数组身份证明；含引用的值元素再逐个核对引用归属，保证内存安全 */
    const YkSigNode* elem = ykrt_type_sig_child(sig, node, 0u);
    const YkRawArray* arr = (const YkRawArray*)obj;
    if (arr->length == 0u || td->elem_stride == 0u || td->elem_desc == NULL || elem->kind == YK_SIGK_PRIM) {
        return YK_OK;
    }
    YkSigAbiLayout el;
    if (!ykrt_type_sig_node_layout(space, scope, sig, elem, depth + 1u, &el)) {
        return sig_fail(err_buf, err_cap, "cannot resolve the element layout of '%.*s'", tl, text);
    }
    uint32_t need_stride = (uint32_t)sig_align_up(el.size > 0u ? el.size : 1u, el.align > 0u ? el.align : 1u);
    if (td->elem_stride != need_stride || (el.is_ref != 0u && td->elem_desc == NULL)) {
        return sig_fail(err_buf, err_cap, "Array element layout mismatch for '%.*s'", tl, text);
    }
    const uint8_t* base = (const uint8_t*)arr + arr->data_offset;
    for (uint32_t i = 0u; i < arr->length; ++i) {
        YkStatus est = ykrt_type_sig_validate_node(space, scope, sig, elem, base + (size_t)i * td->elem_stride, flags & ~YKRT_SIG_REF_SLOT_ONLY, err_buf, err_cap, depth + 1u);
        if (est != YK_OK) {
            return est;
        }
    }
    return YK_OK;
}

YkStatus ykrt_type_sig_validate_node(YkSpace* space, const YkContractScope* scope, const YkTypeSig* sig, const YkSigNode* node, const void* val_ptr, uint32_t flags, char* err_buf, size_t err_cap, uint32_t depth) {
    if (space == NULL || node == NULL || depth > 32u) {
        return sig_fail(err_buf, err_cap, "invalid type signature in value validation");
    }
    const char* text = sig->text + node->text_off;
    int tl = (int)node->text_len;
    int ref_only = (flags & YKRT_SIG_REF_SLOT_ONLY) != 0u;
    switch ((YkSigKind)node->kind) {
    case YK_SIGK_UNIT:
        return ref_only ? sig_fail(err_buf, err_cap, "value type 'Unit' cannot be provided as an object reference") : YK_OK;
    case YK_SIGK_NOTHING:
        return sig_fail(err_buf, err_cap, "uninhabited type 'Nothing' cannot have a runtime value");
    case YK_SIGK_PRIM:
        if (ref_only) {
            return sig_fail(err_buf, err_cap, "primitive value type '%.*s' cannot be provided as an object reference", tl, text);
        }
        return (val_ptr != NULL) ? YK_OK : YK_ERR_INVALID_ARG;
    default:
        break;
    }
    if (val_ptr == NULL) {
        return sig_fail(err_buf, err_cap, "null value buffer for type '%.*s'", tl, text);
    }
    switch ((YkSigKind)node->kind) {
    case YK_SIGK_NULLABLE: {
        const YkSigNode* inner = ykrt_type_sig_child(sig, node, 0u);
        if (inner->kind == YK_SIGK_NOTHING) {
            return (sig_load_ref(val_ptr) == NULL) ? YK_OK : sig_fail(err_buf, err_cap, "expected null for type 'Nothing?'");
        }
        YkSigAbiLayout il;
        if (!ykrt_type_sig_node_layout(space, scope, sig, inner, depth + 1u, &il)) {
            if ((flags & YKRT_SIG_ALLOW_UNLOADED) != 0u && inner->kind == YK_SIGK_NOMINAL) {
                if (ref_only && sig_load_ref(val_ptr) != NULL) {
                    return ykrt_type_sig_validate_node(space, scope, sig, inner, val_ptr, flags, err_buf, err_cap, depth + 1u);
                }
                return YK_OK;
            }
            return sig_fail(err_buf, err_cap, "unknown or non-public nullable target type '%.*s'", tl, text);
        }
        if (il.is_ref != 0u) {
            return (sig_load_ref(val_ptr) == NULL) ? YK_OK : ykrt_type_sig_validate_node(space, scope, sig, inner, val_ptr, flags, err_buf, err_cap, depth + 1u);
        }
        if (ref_only) {
            return sig_fail(err_buf, err_cap, "nullable value type '%.*s' cannot be provided as an object reference", tl, text);
        }
        uint8_t has = *((const uint8_t*)val_ptr + (il.size > 0u ? il.size : 1u));
        return (has == 0u) ? YK_OK : ykrt_type_sig_validate_node(space, scope, sig, inner, val_ptr, flags, err_buf, err_cap, depth + 1u);
    }
    case YK_SIGK_FN:
        return sig_validate_closure(space, sig, node, val_ptr, err_buf, err_cap);
    case YK_SIGK_STRING: {
        void* obj = sig_load_ref(val_ptr);
        if (obj == NULL || !ykrt_gc_owns_object(space, obj) || !yk_is_instance(obj, YK_STRING_TYPE_ID)) {
            return sig_fail(err_buf, err_cap, "value is not a valid non-null 'String' belonging to this space");
        }
        return YK_OK;
    }
    case YK_SIGK_ANYREF: {
        void* obj = sig_load_ref(val_ptr);
        if (obj == NULL || !ykrt_gc_owns_object(space, obj)) {
            return sig_fail(err_buf, err_cap, "value is not a valid non-null 'AnyRef' belonging to this space");
        }
        return YK_OK;
    }
    case YK_SIGK_NATIVE_HANDLE: {
        void* obj = sig_load_ref(val_ptr);
        if (obj == NULL || !ykrt_gc_owns_object(space, obj) || !yk_is_instance(obj, YK_NATIVE_HANDLE_TYPE_ID)) {
            return sig_fail(err_buf, err_cap, "value is not a valid non-null 'NativeHandle' belonging to this space");
        }
        return YK_OK;
    }
    case YK_SIGK_ARRAY:
    case YK_SIGK_RAW_ARRAY:
    case YK_SIGK_GENERIC:
        return sig_validate_instance(space, scope, sig, node, val_ptr, flags, err_buf, err_cap, depth);
    case YK_SIGK_INLINE_ARRAY: {
        if (ref_only) {
            return sig_fail(err_buf, err_cap, "value type '%.*s' cannot be provided as an object reference", tl, text);
        }
        const YkSigNode* elem = ykrt_type_sig_child(sig, node, 0u);
        if (elem->kind == YK_SIGK_PRIM) {
            return YK_OK;
        }
        YkSigAbiLayout el;
        if (!ykrt_type_sig_node_layout(space, scope, sig, elem, depth + 1u, &el)) {
            return ((flags & YKRT_SIG_ALLOW_UNLOADED) != 0u) ? YK_OK : sig_fail(err_buf, err_cap, "cannot resolve the element layout of '%.*s'", tl, text);
        }
        size_t stride = sig_align_up(el.size > 0u ? el.size : 1u, el.align > 0u ? el.align : 1u);
        for (uint32_t i = 0u; i < node->array_len; ++i) {
            YkStatus est = ykrt_type_sig_validate_node(space, scope, sig, elem, (const uint8_t*)val_ptr + (size_t)i * stride, flags, err_buf, err_cap, depth + 1u);
            if (est != YK_OK) {
                return est;
            }
        }
        return YK_OK;
    }
    case YK_SIGK_RANGE:
        return ref_only ? YK_ERR_INVALID_ARG : YK_OK;
    case YK_SIGK_NOMINAL:
        return sig_validate_nominal(space, scope, sig, node, val_ptr, flags, err_buf, err_cap, depth);
    default:
        break;
    }
    return sig_fail(err_buf, err_cap, "invalid type signature '%.*s'", tl, text);
}

YkStatus ykrt_validate_value_against_sig(YkSpace* space, const char* loading_mod, uint32_t loading_type_count, const YkTypeContractDesc* loading_types, const char* sig, size_t sig_len, const void* val_ptr, int allow_unloaded_nominal,
                                         int ref_slot_only, char* err_buf, size_t err_cap, uint32_t depth) {
    YkTypeSig ts;
    if (space == NULL || !ykrt_type_sig_parse(sig, sig_len, &ts)) {
        return sig_fail(err_buf, err_cap, "malformed type signature '%.*s'", (int)(sig != NULL ? sig_len : 0u), sig != NULL ? sig : "");
    }
    YkContractScope scope = {loading_mod, loading_type_count, loading_types};
    uint32_t flags = (allow_unloaded_nominal ? YKRT_SIG_ALLOW_UNLOADED : 0u) | (ref_slot_only ? YKRT_SIG_REF_SLOT_ONLY : 0u);
    return ykrt_type_sig_validate_node(space, &scope, &ts, &ts.nodes[0], val_ptr, flags, err_buf, err_cap, depth);
}

YkStatus ykrt_validate_host_arg_or_error(YkSpace* space, const char* context_label, const char* sig, size_t sig_len, const void* val_ptr) {
    char err_buf[320];
    err_buf[0] = '\0';
    YkStatus st = ykrt_validate_value_against_sig(space, NULL, 0u, NULL, sig, sig_len, val_ptr, 0, 0, err_buf, sizeof(err_buf), 0u);
    if (st != YK_OK) {
        if (context_label != NULL && context_label[0] != '\0') {
            ykrt_space_format_error(space, "%s: %s", context_label, err_buf[0] != '\0' ? err_buf : "argument contract mismatch");
        } else {
            ykrt_space_set_error(space, err_buf[0] != '\0' ? err_buf : "argument contract mismatch");
        }
    }
    return st;
}

YkStatus ykrt_check_native_return(YkSpace* space, const char* module_name, const char* func_label, const char* ret_sig, size_t ret_sig_len, const void* ret_ptr, char* err_buf, size_t err_cap) {
    if (ret_sig == NULL || ret_sig_len == 0u || (module_name != NULL && strcmp(module_name, "std") == 0)) {
        return YK_OK;
    }
    if ((ret_sig_len == 4u && memcmp(ret_sig, "Unit", 4u) == 0) || (ret_sig_len == 7u && memcmp(ret_sig, "Nothing", 7u) == 0) || ykrt_is_builtin_pure_value_prim_sig(ret_sig, ret_sig_len, NULL, NULL)) {
        return YK_OK;
    }
    char detail[256];
    detail[0] = '\0';
    YkStatus st = ykrt_validate_value_against_sig(space, NULL, 0u, NULL, ret_sig, ret_sig_len, ret_ptr, 0, 0, detail, sizeof(detail), 0u);
    if (st != YK_OK && err_buf != NULL && err_cap > 0u) {
        snprintf(err_buf, err_cap, "invalid return value from '%s': %s", (func_label != NULL) ? func_label : "<native>", detail[0] != '\0' ? detail : "signature mismatch");
    }
    return st;
}

/* ---- 宿主类型绑定：按值嵌入的名义类型 ---- */

static YkStatus sig_visit_value_nominals_rec(const YkTypeSig* sig, const YkSigNode* node, YkSigValueNominalFn fn, void* ctx, uint32_t depth) {
    if (node == NULL || depth > 32u) {
        return YK_OK;
    }
    switch ((YkSigKind)node->kind) {
    case YK_SIGK_NULLABLE: {
        const YkSigNode* inner = ykrt_type_sig_child(sig, node, 0u);
        /* 可空函数是闭包指针，其余可空类型的内层按值或按引用由名义类型自身决定 */
        return (inner->kind == YK_SIGK_FN) ? YK_OK : sig_visit_value_nominals_rec(sig, inner, fn, ctx, depth + 1u);
    }
    case YK_SIGK_INLINE_ARRAY:
        return sig_visit_value_nominals_rec(sig, ykrt_type_sig_child(sig, node, 0u), fn, ctx, depth + 1u);
    case YK_SIGK_NOMINAL:
        return fn(ctx, sig->text + node->text_off, node->text_len);
    default:
        return YK_OK;
    }
}

YkStatus ykrt_type_sig_visit_value_nominals(const char* text, size_t len, YkSigValueNominalFn fn, void* ctx) {
    YkTypeSig ts;
    if (!ykrt_type_sig_parse(text, len, &ts)) {
        return YK_OK;
    }
    return sig_visit_value_nominals_rec(&ts, &ts.nodes[0], fn, ctx, 0u);
}

/* ---- 跨界签名准入：按流向递归判定每个位置能否跨界 ---- */

static uint32_t sig_flip_flow(uint32_t flow) {
    return (flow == YKRT_FLOW_HOST_TO_SCRIPT) ? YKRT_FLOW_SCRIPT_TO_HOST : YKRT_FLOW_HOST_TO_SCRIPT;
}

typedef struct SigAdmitPath {
    const YkTypeContractDesc* type;
    uint32_t flow;
    const struct SigAdmitPath* parent;
} SigAdmitPath;

static YkAdmitResult sig_admit_node_in_scope(const YkSpace* space, const YkContractScope* scope, const YkTypeSig* sig, const YkSigNode* node, uint32_t flow, const SigAdmitPath* path, int allow_pending, char* err_buf, size_t err_cap,
                                             uint32_t depth);

static YkAdmitResult sig_admit_fields_in_scope(const YkSpace* space, const YkContractScope* scope, const YkTypeFieldContractDesc* fields, uint32_t count, uint32_t flow, const SigAdmitPath* path, int allow_pending, char* err_buf,
                                               size_t err_cap, uint32_t depth) {
    YkAdmitResult worst = YK_ADMIT_ALLOW;
    for (uint32_t fi = 0u; fields != NULL && fi < count; ++fi) {
        YkTypeSig fs;
        if (fields[fi].type_sig == NULL || !ykrt_type_sig_parse(fields[fi].type_sig, strlen(fields[fi].type_sig), &fs)) {
            continue;
        }
        YkAdmitResult r = sig_admit_node_in_scope(space, scope, &fs, &fs.nodes[0], flow, path, allow_pending, err_buf, err_cap, depth + 1u);
        if (r == YK_ADMIT_REJECT) {
            return YK_ADMIT_REJECT;
        }
        worst = admit_combine(worst, r);
    }
    return worst;
}

static YkAdmitResult sig_admit_node_in_scope(const YkSpace* space, const YkContractScope* scope, const YkTypeSig* sig, const YkSigNode* node, uint32_t flow, const SigAdmitPath* path, int allow_pending, char* err_buf, size_t err_cap,
                                             uint32_t depth) {
    if (node == NULL || depth > 32u) {
        (void)sig_fail(err_buf, err_cap, "type signature is nested too deeply");
        return YK_ADMIT_REJECT;
    }
    const char* text = sig->text + node->text_off;
    int tl = (int)node->text_len;
    switch ((YkSigKind)node->kind) {
    case YK_SIGK_NULLABLE:
    case YK_SIGK_INLINE_ARRAY:
        return sig_admit_node_in_scope(space, scope, sig, ykrt_type_sig_child(sig, node, 0u), flow, path, allow_pending, err_buf, err_cap, depth + 1u);
    case YK_SIGK_FN: {
        YkAdmitResult worst = YK_ADMIT_ALLOW;
        for (uint32_t i = 0u; i < node->child_count; ++i) {
            uint32_t f = (i + 1u < node->child_count) ? sig_flip_flow(flow) : flow;
            YkAdmitResult r = sig_admit_node_in_scope(space, scope, sig, ykrt_type_sig_child(sig, node, i), f, path, allow_pending, err_buf, err_cap, depth + 1u);
            if (r == YK_ADMIT_REJECT) {
                return YK_ADMIT_REJECT;
            }
            worst = admit_combine(worst, r);
        }
        return worst;
    }
    case YK_SIGK_ARRAY:
    case YK_SIGK_RAW_ARRAY:
    case YK_SIGK_GENERIC: {
        if (flow != YKRT_FLOW_HOST_TO_SCRIPT) {
            return YK_ADMIT_ALLOW;
        }
#ifdef YK_M6EX2
        if (sig_uses_context(space, scope, sig, node))
            return sig_admit_node_in_scope(space, scope, sig, ykrt_type_sig_child(sig, node, 0u), flow, path, allow_pending, err_buf, err_cap, depth + 1u);
#endif
        YkSigMangle m;
        YkAdmitResult worst = (node->kind == YK_SIGK_RAW_ARRAY) ? YK_ADMIT_REJECT : sig_instance_mangle_status(space, scope, sig, node, &m, allow_pending);
        if (worst == YK_ADMIT_REJECT) {
            (void)sig_fail(err_buf, err_cap, "'%.*s' has a type argument that is erased at run time; it can only flow from script to host", tl, text);
            return YK_ADMIT_REJECT;
        }
        /* 按值实参本身还须递归满足流向准入（如 List<Wrap> / Array<Wrap> 中 Wrap 含擦除字段或非公开引用字段） */
        for (uint32_t i = 0u; i < node->child_count; ++i) {
            YkAdmitResult r = sig_admit_node_in_scope(space, scope, sig, ykrt_type_sig_child(sig, node, i), flow, path, allow_pending, err_buf, err_cap, depth + 1u);
            if (r == YK_ADMIT_REJECT) {
                return YK_ADMIT_REJECT;
            }
            worst = admit_combine(worst, r);
        }
        return worst;
    }
    case YK_SIGK_NOMINAL: {
        const YkTypeContractDesc* mt = sig_find_contract(space, scope, text, node->text_len);
        if (mt == NULL) {
            if (allow_pending && sig_nominal_owner_unloaded(space, scope, text, node->text_len)) {
                return YK_ADMIT_PENDING;
            }
            (void)sig_fail(err_buf, err_cap, "unknown or non-public type '%.*s'", tl, text);
            return YK_ADMIT_REJECT;
        }
        /* 同一声明沿同一流向回到当前路径时，只结束这一条边，其余字段和变体仍须核对 */
        for (const SigAdmitPath* p = path; p != NULL; p = p->parent) {
            if (p->type == mt && p->flow == flow) {
                return YK_ADMIT_ALLOW;
            }
        }
        const SigAdmitPath here = {mt, flow, path};
        if (mt->kind == (uint8_t)YK_HOST_TYPE_STRUCT) {
            if (flow == YKRT_FLOW_HOST_TO_SCRIPT && (mt->flags & YK_HOST_TYPE_HAS_NON_PUBLIC_FIELDS) != 0u && (mt->flags & YK_HOST_TYPE_HAS_GC_REFS) != 0u) {
                (void)sig_fail(err_buf, err_cap, "struct '%.*s' has non-public reference fields whose types cannot be verified from the host side", tl, text);
                return YK_ADMIT_REJECT;
            }
            return sig_admit_fields_in_scope(space, scope, mt->fields, mt->field_count, flow, &here, allow_pending, err_buf, err_cap, depth);
        }
        if (mt->kind == (uint8_t)YK_HOST_TYPE_ENUM) {
            YkAdmitResult worst = YK_ADMIT_ALLOW;
            for (uint32_t vi = 0u; mt->variants != NULL && vi < mt->variant_count; ++vi) {
                YkAdmitResult r = sig_admit_fields_in_scope(space, scope, mt->variants[vi].payload_fields, mt->variants[vi].payload_field_count, flow, &here, allow_pending, err_buf, err_cap, depth);
                if (r == YK_ADMIT_REJECT) {
                    return YK_ADMIT_REJECT;
                }
                worst = admit_combine(worst, r);
            }
            return worst;
        }
        return YK_ADMIT_ALLOW;
    }
    default:
        return YK_ADMIT_ALLOW;
    }
}

static YkStatus sig_admit_text_in_scope(YkSpace* space, const char* context_label, const YkContractScope* scope, const char* text, size_t len, uint32_t flow, int allow_pending) {
    YkTypeSig ts;
    if (text == NULL || !ykrt_type_sig_parse(text, len, &ts)) {
        ykrt_space_format_error(space, "%s: malformed type signature '%.*s'", context_label != NULL ? context_label : "<signature>", (int)(text != NULL ? len : 0u), text != NULL ? text : "");
        return YK_ERR_INVALID_ARG;
    }
    char err_buf[320];
    err_buf[0] = '\0';
    YkAdmitResult res = sig_admit_node_in_scope(space, scope, &ts, &ts.nodes[0], flow, NULL, allow_pending, err_buf, sizeof(err_buf), 0u);
    if (res == YK_ADMIT_ALLOW || (allow_pending && res == YK_ADMIT_PENDING)) {
        return YK_OK;
    }
    ykrt_space_format_error(space, "%s: %s", context_label != NULL ? context_label : "<signature>", err_buf);
    return YK_ERR_INVALID_ARG;
}

YkStatus ykrt_admit_value_sig_in_scope(YkSpace* space, const char* context_label, const YkContractScope* scope, const char* sig, size_t sig_len, uint32_t flow, int allow_pending) {
    return sig_admit_text_in_scope(space, context_label, scope, sig, sig_len, flow, allow_pending);
}

YkStatus ykrt_admit_func_sig_in_scope(YkSpace* space, const char* context_label, const YkContractScope* scope, uint32_t param_count, const char* const* param_types, const char* return_type, int host_calls, int allow_pending) {
    uint32_t param_flow = host_calls ? YKRT_FLOW_HOST_TO_SCRIPT : YKRT_FLOW_SCRIPT_TO_HOST;
    for (uint32_t pi = 0u; pi < param_count; ++pi) {
        YkStatus st = sig_admit_text_in_scope(space, context_label, scope, param_types[pi], strlen(param_types[pi]), param_flow, allow_pending);
        if (st != YK_OK) {
            return st;
        }
    }
    return (return_type != NULL) ? sig_admit_text_in_scope(space, context_label, scope, return_type, strlen(return_type), sig_flip_flow(param_flow), allow_pending) : YK_OK;
}

YkStatus ykrt_admit_value_sig(YkSpace* space, const char* context_label, const char* sig, size_t sig_len, uint32_t flow) {
    return ykrt_admit_value_sig_in_scope(space, context_label, NULL, sig, sig_len, flow, 0);
}

YkStatus ykrt_admit_func_sig(YkSpace* space, const char* context_label, uint32_t param_count, const char* const* param_types, const char* return_type, int host_calls) {
    return ykrt_admit_func_sig_in_scope(space, context_label, NULL, param_count, param_types, return_type, host_calls, 0);
}
