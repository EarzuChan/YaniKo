#include "core/concrete.h"
#include "core/type_sig.h"
#include "yaniko/detail/type_id.h"

#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(YkTypeContext) == sizeof(void*), "a concrete context must be a single pointer");
_Static_assert(_Alignof(YkConcreteBinding) >= 8u, "concrete bindings must preserve all object flags");

/* 身份只取决于本空间内的完整结构。type_id 是已知的物理分派提示，不能证明实参相等
 * args 之后紧跟一份规范编码，所有名称和子节点均由空间持有，绝不借用装载实例的地址 */
struct YkConcreteNode {
    YkSpace* space;
    YkConcreteNode* next;
    YkConcreteBinding* bindings;
    uint64_t type_id;
    uint64_t hash;
    uint16_t len;
    uint16_t name_len;
    uint16_t count;
    uint8_t kind;
    uint8_t flags;
    YkTypeContext args[];
};

static const char* encoding(const YkConcreteNode* type) {
    return (const char*)(type->args + type->count);
}

static int reserve(YkSpace* space, size_t extra) {
    if (extra > SIZE_MAX - space->concrete_count)
        return 0;
    size_t need = extra + space->concrete_count;
    if (need <= space->concrete_capacity)
        return 1;
    size_t cap = space->concrete_capacity ? space->concrete_capacity : 16u;
    while (cap < need) {
        if (cap > SIZE_MAX / (2u * sizeof(YkConcreteNode*)))
            return 0;
        cap *= 2u;
    }
    YkConcreteNode** table = (YkConcreteNode**)calloc(cap, sizeof(*table));
    if (!table)
        return 0;
    for (size_t i = 0u; i < space->concrete_capacity; ++i) {
        YkConcreteNode* p = space->concrete_nodes[i];
        while (p) {
            YkConcreteNode* next = p->next;
            size_t j = p->hash & (cap - 1u);
            p->next = table[j];
            table[j] = p;
            p = next;
        }
    }
    free(space->concrete_nodes);
    space->concrete_nodes = table;
    space->concrete_capacity = cap;
    return 1;
}

static YkConcreteNode* find(const YkSpace* space, const char* text, size_t len) {
    if (!space->concrete_capacity)
        return NULL;
    uint64_t hash = yk_type_id_of(text, len);
    for (YkConcreteNode* p = space->concrete_nodes[hash & (space->concrete_capacity - 1u)]; p; p = p->next) {
        if (p->hash == hash && p->len == len && !memcmp(encoding(p), text, len))
            return p;
    }
    return NULL;
}

/* 递归仅沿显式实参，不展开声明字段或接口，避免递归声明产生无限类型 */
static YkConcreteNode* stage(YkSpace* space, const YkTypeSig* sig, const YkSigNode* n, YkConcreteNode** pending, size_t* count) {
    const char* text = sig->text + n->text_off;
    YkConcreteNode* existing = find(space, text, n->text_len);
    if (existing)
        return existing;
    for (YkConcreteNode* p = *pending; p; p = p->next)
        if (p->len == n->text_len && !memcmp(encoding(p), text, n->text_len))
            return p;
    YkConcreteNode* p = (YkConcreteNode*)calloc(1u, sizeof(*p) + sizeof(*p->args) * n->child_count + n->text_len + 1u);
    if (!p)
        return NULL;
    p->space = space;
    p->next = *pending;
    *pending = p;
    ++*count;
    p->kind = n->kind;
    p->flags = n->flags;
    p->count = n->child_count;
    p->len = n->text_len;
    p->name_len = n->name_len;
    p->hash = yk_type_id_of(text, p->len);
    memcpy(p->args + p->count, text, p->len);
    uint16_t child = n->first_child;
    for (uint16_t i = 0u; i < p->count; ++i) {
        p->args[i].node = stage(space, sig, &sig->nodes[child], pending, count);
        if (!p->args[i].node)
            return NULL;
        child = sig->nodes[child].next_sibling;
    }
    return p;
}

/* 先完成整棵树的检查和分配，再一次性并入正式表。失败重试不留下半棵树 */
static YKRT_NOINLINE YkStatus intern_new(YkSpace* space, const char* text, size_t len, YkConcreteNode** out) {
    YkTypeSig sig;
    if (!ykrt_type_sig_parse_internal(text, len, &sig)) {
        ykrt_space_set_error(space, "invalid concrete type expression or type exceeds the depth, node or length limit");
        return YK_ERR_BAD_MODULE;
    }
    YkConcreteNode* pending = NULL;
    size_t count = 0u;
    YkConcreteNode* root = stage(space, &sig, &sig.nodes[0], &pending, &count);
    if (!root || !reserve(space, count)) {
        while (pending) {
            YkConcreteNode* p = pending;
            pending = pending->next;
            free(p);
        }
        ykrt_space_set_error(space, "out of memory registering concrete type");
        return YK_ERR_OOM;
    }
    while (pending) {
        YkConcreteNode* p = pending;
        pending = pending->next;
        size_t j = p->hash & (space->concrete_capacity - 1u);
        p->next = space->concrete_nodes[j];
        space->concrete_nodes[j] = p;
    }
    space->concrete_count += count;
    *out = root;
    return YK_OK;
}

YkStatus ykrt_register_concrete(YkSpace* space, const char* text, size_t len, YkConcreteNode** out) {
    if (!space || !text || !out)
        return YK_ERR_INVALID_ARG;
    if (!len || len > YK_TYPE_MAX_BYTES) {
        *out = NULL;
        ykrt_space_set_error(space, "invalid concrete type encoding length (expected 1 to 4096 bytes)");
        return YK_ERR_BAD_MODULE;
    }
    *out = find(space, text, len);
    return *out ? YK_OK : intern_new(space, text, len, out);
}

typedef struct YkTypeBuffer {
    size_t len;
    char text[YK_TYPE_MAX_BYTES + 1u];
} YkTypeBuffer;

static int append(YkTypeBuffer* buf, const char* part, size_t len) {
    if (len > YK_TYPE_MAX_BYTES - buf->len)
        return 0;
    memcpy(buf->text + buf->len, part, len);
    buf->len += len;
    buf->text[buf->len] = '\0';
    return 1;
}

/* @n 是第 n 个形参，@n? 提升为可空，@n! 取非空基型。函数的可空性属于整个函数 */
static int substitute(YkTypeBuffer* buf, const char* text, size_t len, const YkTypeContext* args, uint32_t count) {
    buf->len = 0;
    const char* begin = text;
    const char* end = text + len;
    while (text < end) {
        const char* slot = (const char*)memchr(text, '@', (size_t)(end - text));
        if (!slot)
            return append(buf, text, (size_t)(end - text));
        /* 形参必须占据完整的类型位置，不能拼接出任意标识符 */
        if (slot != begin && slot[-1] != '<' && slot[-1] != ',' && slot[-1] != '(' && !(slot - begin >= 2 && slot[-2] == '-' && slot[-1] == '>'))
            return 0;
        if (!append(buf, text, (size_t)(slot - text)))
            return 0;
        text = slot + 1;
        if (text == end || *text < '0' || *text > '9')
            return 0;
        uint32_t i = 0;
        do {
            i = i * 10u + (uint32_t)(*text++ - '0');
            if (i >= count || i >= YK_TYPE_MAX_NODES)
                return 0;
        } while (text < end && *text >= '0' && *text <= '9');
        int nullable = text < end && *text == '?';
        int non_null = text < end && *text == '!';
        if (nullable || non_null)
            ++text;
        if (text < end && *text != '>' && *text != ',' && *text != ')')
            return 0;
        if (!args) {
            /* 装载前只校验开放表达式，不登记假定的类型 */
            if (!append(buf, "T?", nullable ? 2u : 1u))
                return 0;
            continue;
        }
        const YkConcreteNode* arg = args[i].node;
        if (non_null && arg->kind == YK_SIGK_NULLABLE)
            arg = arg->args[0].node;
        int wrap = nullable && arg->kind == YK_SIGK_FN;
        if ((wrap && !append(buf, "(", 1u)) || !append(buf, encoding(arg), arg->len) || (wrap && !append(buf, ")", 1u)) || (nullable && arg->kind != YK_SIGK_NULLABLE && !append(buf, "?", 1u)))
            return 0;
    }
    return buf->len != 0;
}

/* 装载校验只代入语法占位符。真实参数展开后的资源界限在组合时再次核验 */
static int validate_expr(const char* text, size_t len, uint32_t arity, YkTypeSig* sig, YkTypeBuffer* example) {
    if (!text || !len || len > YK_TYPE_MAX_BYTES || arity > YK_TYPE_MAX_NODES)
        return 0;
    if (!arity)
        return ykrt_type_sig_parse_internal(text, len, sig);
    return substitute(example, text, len, NULL, arity) && ykrt_type_sig_parse_internal(example->text, example->len, sig);
}

int ykrt_validate_context_expr(const char* text, size_t len, uint32_t arity) {
    YkTypeSig sig;
    YkTypeBuffer example;
    return validate_expr(text, len, arity, &sig, &example);
}

int ykrt_context_nullable(YkTypeContext context) {
    return context.node && context.node->kind == YK_SIGK_NULLABLE;
}

static YkConcreteNode* base_type(YkTypeContext context) {
    return ykrt_context_nullable(context) ? context.node->args[0].node : context.node;
}

/* 仅在转换失败时格式化，诊断不展示内部模块前缀和私有后缀 */
static void display_type(YkTypeBuffer* buf, const YkConcreteNode* type) {
    if (type->kind == YK_SIGK_NULLABLE) {
        const YkConcreteNode* inner = type->args[0].node;
        if (inner->kind == YK_SIGK_FN)
            append(buf, "(", 1u);
        display_type(buf, inner);
        if (inner->kind == YK_SIGK_FN)
            append(buf, ")", 1u);
        append(buf, "?", 1u);
        return;
    }
    if (type->kind == YK_SIGK_FN) {
        if (type->flags & YKRT_SIG_SUSPEND)
            append(buf, "suspend ", 8u);
        uint16_t first = (type->flags & YKRT_SIG_RECEIVER) ? 1u : 0u;
        if (first) {
            display_type(buf, type->args[0].node);
            append(buf, ".", 1u);
        }
        append(buf, "(", 1u);
        for (uint16_t i = first; i + 1u < type->count; ++i) {
            if (i > first)
                append(buf, ", ", 2u);
            display_type(buf, type->args[i].node);
        }
        append(buf, ") -> ", 5u);
        display_type(buf, type->args[type->count - 1u].node);
        return;
    }
    const char* name = encoding(type);
    size_t start = 0, end = type->name_len;
    for (size_t i = 0; i < end; ++i) {
        if (name[i] == '.' || name[i] == ':')
            start = i + 1u;
        else if (name[i] == '$' && i > start)
            end = i;
    }
    append(buf, name + start, end - start);
    if (type->count) {
        append(buf, "<", 1u);
        for (uint16_t i = 0; i < type->count; ++i) {
            if (i)
                append(buf, ", ", 2u);
            display_type(buf, type->args[i].node);
        }
        if (type->kind == YK_SIGK_INLINE_ARRAY) {
            const char* size = strrchr(name, ',') + 1u;
            append(buf, ", ", 2u);
            append(buf, size, (size_t)(name + type->len - 1u - size));
        }
        append(buf, ">", 1u);
    }
}

void ykrt_context_display(YkTypeContext context, int nullable, char* dst, size_t cap) {
    if (!cap)
        return;
    YkTypeBuffer buf = {0};
    if (context.node)
        display_type(&buf, context.node);
    else
        append(&buf, "<type>", 6u);
    if (nullable && !ykrt_context_nullable(context))
        append(&buf, "?", 1u);
    size_t len = buf.len < cap ? buf.len : cap - 1u;
    memcpy(dst, buf.text, len);
    dst[len] = '\0';
}

static _Noreturn void panic_context(YkSpace* space) {
    if (!space || !space->last_error[0])
        yk_panic(space, "invalid concrete type context");
    /* panic 会回写错误缓冲区，先保存具体的登记或投影错误 */
    char message[sizeof(space->last_error)];
    memcpy(message, space->last_error, sizeof(message));
    yk_panic(space, message);
}

YkTypeContext yk_type_context(YkSpace* space, uint64_t target_type_id, const char* name, uint8_t allows_null) {
    YkTypeContext context = {NULL};
    if (!name || !*name)
        yk_panic(space, "missing concrete type context");
    if (ykrt_register_concrete(space, name, strlen(name), &context.node) != YK_OK)
        panic_context(space);
    YkConcreteNode* base = base_type(context);
    if (target_type_id && !base->type_id)
        base->type_id = target_type_id;
    return allows_null ? yk_nullable_context(space, context) : context;
}

YkTypeContext yk_compose_context(YkSpace* space, uint64_t target_type_id, const char* template_sig, const YkTypeContext* args, uint32_t count) {
    if (!template_sig || count > YK_TYPE_MAX_NODES || (count && !args))
        yk_panic(space, "invalid concrete type expression");
    for (uint32_t i = 0u; i < count; ++i)
        if (!args[i].node || args[i].node->space != space)
            yk_panic(space, "missing or foreign concrete type argument");
    YkTypeBuffer result;
    if (!substitute(&result, template_sig, strlen(template_sig), args, count))
        yk_panic(space, "invalid concrete type argument index or type exceeds 4096 bytes");
    /* 根就是形参时沿用实参的分派提示，不能将共享体中的 AnyRef 编号写入实参 */
    return yk_type_context(space, *template_sig == '@' ? 0u : target_type_id, result.text, 0u);
}

YkTypeContext yk_nullable_context(YkSpace* space, YkTypeContext context) {
    if (!context.node || context.node->space != space)
        yk_panic(space, "missing or foreign concrete type context");
    if (ykrt_context_nullable(context))
        return context;
    return yk_compose_context(space, 0u, "@0?", &context, 1u);
}

YkTypeContext yk_project_context(YkSpace* space, YkTypeContext parent, uint32_t index) {
    const YkConcreteNode* base = base_type(parent);
    if (!base || base->space != space || index >= base->count)
        yk_panic(space, "invalid type argument projection");
    return base->args[index];
}

/* 每份执行绑定后按接口顺序存放代换好的类型节点。兼容换代只更换绑定，不改写身份 */
static YkTypeContext* projections(YkConcreteBinding* b) {
    return (YkTypeContext*)(b + 1);
}

static uint32_t projection_count(const YkTypeDesc* td) {
    if (!td->interface_count || !td->projection_sig)
        return 0;
    const char* sep = strchr(td->projection_sig, ';');
    return sep && sep[1] ? td->interface_count : 0u;
}

static const char* next_entry(const char* start, size_t* len) {
    const char* sep = strchr(start, ';');
    *len = sep ? (size_t)(sep - start) : strlen(start);
    return sep ? sep + 1 : start + *len;
}

/* 表头为 声明名/元数; 或 !非泛型声明名; 。接口投影紧随其后并与物理接口表同序 */
static const char* projection_header(const char* text, size_t* name_len, uint32_t* arity) {
    if (!text)
        return NULL;
    *arity = 0;
    const char* end = strchr(text, ';');
    if (!end)
        return NULL;
    if (*text == '!') {
        *name_len = (size_t)(end - text - 1);
        return end + 1;
    }
    const char* slash = (const char*)memchr(text, '/', (size_t)(end - text));
    if (!slash || slash == text || slash[1] == '0')
        return NULL;
    *name_len = (size_t)(slash - text);
    for (const char* p = slash + 1; p < end; ++p) {
        if (*p < '0' || *p > '9')
            return NULL;
        *arity = *arity * 10u + (uint32_t)(*p - '0');
        if (*arity >= YK_TYPE_MAX_NODES)
            return NULL;
    }
    return *arity ? end + 1 : NULL;
}

int ykrt_validate_projection(const YkTypeDesc* td) {
    const char* p = td->projection_sig;
    if (!p || !*p)
        return 1;
    YkTypeSig sig;
    size_t len;
    uint32_t arity;
    const char* owner = *p == '!' ? p + 1 : p;
    p = projection_header(p, &len, &arity);
    if (!p || !ykrt_type_sig_parse_internal(owner, len, &sig) || (sig.nodes[0].kind != YK_SIGK_NOMINAL && sig.nodes[0].kind != YK_SIGK_STRING))
        return 0;
    if (!*p)
        return arity != 0u;
    if (!td->interface_ids)
        return 0;
    for (uint32_t i = 0u; i < td->interface_count; ++i) {
        const char* expr = p;
        p = next_entry(expr, &len);
        YkTypeBuffer example;
        if (!td->interface_ids[i] || *expr == '@' || !validate_expr(expr, len, arity, &sig, &example))
            return 0;
        if (sig.nodes[0].kind != YK_SIGK_GENERIC && sig.nodes[0].kind != YK_SIGK_NOMINAL)
            return 0;
    }
    return !*p;
}

static YkStatus project_interfaces(YkSpace* space, YkConcreteBinding* b) {
    const YkTypeDesc* td = b->layout;
    size_t len;
    uint32_t arity;
    const char* p = projection_header(td->projection_sig, &len, &arity);
    const YkConcreteNode* owner = b->type;
    if (!p || !arity || arity != owner->count || len != owner->name_len || memcmp(td->projection_sig, encoding(owner), len) != 0 ||
        (td->kind == YK_TYPE_CLASS ? owner->kind != YK_SIGK_GENERIC : (td->kind != YK_TYPE_RAW_ARRAY || (owner->kind != YK_SIGK_ARRAY && owner->kind != YK_SIGK_RAW_ARRAY)))) {
        ykrt_space_format_error(space, "concrete type '%s' does not match the declaration of '%s'", encoding(owner), td->name ? td->name : "<object>");
        return YK_ERR_BAD_MODULE;
    }
    if (!*p)
        return YK_OK;
    for (uint32_t i = 0u; i < td->interface_count; ++i) {
        const char* expr = p;
        p = next_entry(expr, &len);
        YkTypeBuffer result;
        if (!substitute(&result, expr, len, b->type->args, b->type->count)) {
            ykrt_space_set_error(space, "invalid concrete interface projection");
            return YK_ERR_BAD_MODULE;
        }
        YkConcreteNode* target = NULL;
        YkStatus status = ykrt_register_concrete(space, result.text, result.len, &target);
        if (status != YK_OK)
            return status;
        if (!target->type_id)
            target->type_id = td->interface_ids[i];
        projections(b)[i].node = target;
    }
    return YK_OK;
}

YkStatus ykrt_acquire_binding(YkSpace* space, YkConcreteNode* type, const YkTypeDesc* layout, YkConcreteBinding** out) {
    if (!out)
        return YK_ERR_INVALID_ARG;
    *out = NULL;
    if (!space || !type || type->space != space || !layout)
        return YK_ERR_INVALID_ARG;
    for (YkConcreteBinding* b = type->bindings; b; b = b->next) {
        if (b->layout == layout) {
            ++b->refs;
            *out = b;
            return YK_OK;
        }
    }
    YkConcreteBinding* b = (YkConcreteBinding*)malloc(sizeof(*b) + sizeof(YkTypeContext) * projection_count(layout));
    if (!b) {
        ykrt_space_set_error(space, "out of memory binding concrete type");
        return YK_ERR_OOM;
    }
    *b = (YkConcreteBinding){layout, type, type->bindings, 1u};
    YkStatus status = project_interfaces(space, b);
    if (status != YK_OK) {
        free(b);
        return status;
    }
    type->bindings = b;
    *out = b;
    return YK_OK;
}

void ykrt_release_binding(YkConcreteBinding* b) {
    if (!b || --b->refs)
        return;
    YkConcreteBinding** link = &b->type->bindings;
    while (*link != b)
        link = &(*link)->next;
    *link = b->next;
    free(b);
}

YkTypeContext yk_owner_context(YkSpace* space, const void* obj, uint64_t owner_type_id, uint32_t index) {
    YkConcreteBinding* b = ykrt_obj_binding((const YkObjHeader*)obj);
    if (b) {
        if (b->layout->type_id == owner_type_id) {
            YkTypeContext parent = {b->type};
            return yk_project_context(space, parent, index);
        }
        for (uint32_t i = 0; i < projection_count(b->layout); ++i)
            if (b->layout->interface_ids[i] == owner_type_id)
                return yk_project_context(space, projections(b)[i], index);
    } else {
        const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
        if (td && td->projection_sig && *td->projection_sig == '!') {
            size_t len;
            const char* p = next_entry(td->projection_sig + 1, &len);
            for (uint32_t i = 0u; i < td->interface_count; ++i) {
                const char* expr = p;
                p = next_entry(p, &len);
                YkTypeContext parent = {NULL};
                if (td->interface_ids[i] == owner_type_id && ykrt_register_concrete(space, expr, len, &parent.node) == YK_OK)
                    return yk_project_context(space, parent, index);
            }
        }
    }
    yk_panic(space, "receiver has no concrete type arguments for this owner");
}

static YkStatus bind_instance(YkSpace* space, YkObjHeader* obj, YkConcreteNode* type) {
    const YkTypeDesc* td = ykrt_obj_type_desc(obj);
    if (!td || !type || type->space != space || type->kind == YK_SIGK_NULLABLE || (td->kind != YK_TYPE_CLASS && td->kind != YK_TYPE_RAW_ARRAY) || ykrt_obj_binding(obj)) {
        ykrt_space_set_error(space, "invalid concrete allocation");
        return YK_ERR_BAD_MODULE;
    }
    YkConcreteBinding* b = NULL;
    YkStatus status = ykrt_acquire_binding(space, type, td, &b);
    if (status == YK_OK)
        ykrt_obj_set_binding(obj, b);
    return status;
}

void yk_bind_context(YkSpace* space, void* obj, YkTypeContext instance) {
    if (bind_instance(space, (YkObjHeader*)obj, instance.node) != YK_OK)
        panic_context(space);
}

void* ykrt_alloc_context(YkSpace* space, const YkTypeDesc* td, size_t size, YkTypeContext instance) {
    /* 先分配对象再取得执行绑定，避免分配期间的 GC 回收最后一个同型对象 */
    void* obj = yk_alloc(space, td, size);
    yk_bind_context(space, obj, instance);
    return obj;
}

const void* ykrt_concrete_identity(const void* obj) {
    const YkConcreteBinding* b = ykrt_obj_binding((const YkObjHeader*)obj);
    return b ? b->type : NULL;
}

/* 先核验实现，再只比较 equals 与 hashCode 实际依赖的实参。自动内容相等没有附加要求 */
int ykrt_equality_compatible(const YkTypeDesc* ta, const YkTypeDesc* tb, const void* a, const void* b) {
    if (!ta || !tb || ta->type_id != tb->type_id || ta->equality_key != tb->equality_key || ta->equality_param_mask != tb->equality_param_mask)
        return 0;
    const uint64_t mask = ta->equality_param_mask;
    if (!mask)
        return 1;
    const YkConcreteNode* left = (const YkConcreteNode*)ykrt_concrete_identity(a);
    const YkConcreteNode* right = (const YkConcreteNode*)ykrt_concrete_identity(b);
    if (!left || !right || left->count != right->count || left->count >= 64u || (mask >> left->count) != 0)
        return 0;
    for (uint16_t i = 0; i < left->count; ++i)
        if ((mask & (1ULL << i)) && left->args[i].node != right->args[i].node)
            return 0;
    return 1;
}

/* 宿主拼写不携带内部模块前缀。按 LANG §8，公开名义类型的命名空间首段即所属模块
 * 只在正规签名树的名义节点处补上归属，函数括号、问号和数组长度均保持原位置 */
static int qualify(YkTypeBuffer* buf, const YkTypeSig* sig, const YkSigNode* node) {
    const char* p = sig->text + node->text_off;
    const char* end = p + node->text_len;
    if (node->kind == YK_SIGK_NOMINAL || node->kind == YK_SIGK_GENERIC) {
        const char* dot = (const char*)memchr(p, '.', node->name_len);
        if (!dot || !append(buf, p, (size_t)(dot - p)) || !append(buf, "::", 2u))
            return 0;
    }
    for (uint16_t i = node->first_child; i != YKRT_SIG_NONE; i = sig->nodes[i].next_sibling) {
        const YkSigNode* arg = &sig->nodes[i];
        const char* child = sig->text + arg->text_off;
        if (!append(buf, p, (size_t)(child - p)) || !qualify(buf, sig, arg))
            return 0;
        p = child + arg->text_len;
    }
    return append(buf, p, (size_t)(end - p));
}

/* 固定接口的实参不依赖对象，直接查声明的闭合投影，普通对象不需要额外执行绑定 */
static int match_bound(const void* obj, const YkConcreteNode* target, const char* text, size_t len) {
    YkConcreteBinding* b = ykrt_obj_binding((const YkObjHeader*)obj);
    if (!b) {
        const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
        if (!td || !td->projection_sig || *td->projection_sig != '!')
            return 0;
        size_t n;
        const char* p = next_entry(td->projection_sig + 1, &n);
        for (uint32_t i = 0u; i < td->interface_count; ++i) {
            const char* expr = p;
            p = next_entry(p, &n);
            if (n == len && memcmp(expr, text, n) == 0)
                return td->interface_ids[i] && (!target || !target->type_id || target->type_id == td->interface_ids[i]);
        }
        return 0;
    }
    if (!target)
        return 0;
    if (b->type == target)
        return 1;
    for (uint32_t i = 0; i < projection_count(b->layout); ++i)
        if (projections(b)[i].node == target)
            return target->type_id == b->layout->interface_ids[i];
    return 0;
}

int ykrt_is_concrete_node(const YkSpace* space, const void* obj, const YkTypeSig* sig, const YkSigNode* node) {
    YkTypeBuffer key = {0};
    if (!qualify(&key, sig, node))
        return 0;
    return match_bound(obj, find(space, key.text, key.len), key.text, key.len);
}

YkStatus ykrt_bind_host_array(YkSpace* space, void* obj, const YkTypeSig* sig, const YkSigNode* node) {
    YkTypeBuffer key = {0};
    if (node->kind != YK_SIGK_ARRAY || !qualify(&key, sig, node)) {
        ykrt_space_set_error(space, "invalid host array element type");
        return YK_ERR_INVALID_ARG;
    }
    YkConcreteNode* type = NULL;
    YkStatus status = ykrt_register_concrete(space, key.text, key.len, &type);
    return status == YK_OK ? bind_instance(space, (YkObjHeader*)obj, type) : status;
}

/* 嵌套形参的名义叶子可能从未单独作为模块常量出现，不能要求它已有分派编号 */
static int match_nominal(const void* obj, const YkConcreteNode* type) {
    const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)obj);
    const char* name = encoding(type);
    const char* split = strstr(name, "::");
    if (split)
        name = split + 2;
    size_t len = strlen(name);
    uint64_t class_id = yk_type_id_append(yk_type_id_of("class:", 6u), name, len);
    if (td && td->type_id == class_id) {
        if (split && td->decl_module && td->decl_module[0]) {
            size_t n = (size_t)(split - encoding(type));
            return strlen(td->decl_module) == n && !memcmp(encoding(type), td->decl_module, n);
        }
        return 1;
    }
    uint64_t iface_id = yk_type_id_append(yk_type_id_of("interface:", 10u), name, len);
    return yk_is_instance(obj, iface_id);
}

int ykrt_matches_context(const void* obj, YkTypeContext witness) {
    const YkConcreteNode* target = base_type(witness);
    if (!obj || !target)
        return 0;
    switch (target->kind) {
    case YK_SIGK_GENERIC:
    case YK_SIGK_ARRAY:
    case YK_SIGK_RAW_ARRAY:
        return match_bound(obj, target, encoding(target), target->len);
    case YK_SIGK_NOMINAL:
        return match_nominal(obj, target);
    case YK_SIGK_ANYREF:
        return 1;
    case YK_SIGK_STRING:
        return yk_is_instance(obj, YK_STRING_TYPE_ID);
    case YK_SIGK_NATIVE_HANDLE:
        return yk_is_instance(obj, YK_NATIVE_HANDLE_TYPE_ID);
    default:
        return 0;
    }
}

static YKRT_NOINLINE void visit_module(const char* name, uint16_t len, uint64_t id, YkContextVisitFn visit, void* ctx) {
    const char* colon = (const char*)memchr(name, ':', len);
    if (colon) {
        char module[YK_TYPE_MAX_BYTES + 1u];
        size_t n = (size_t)(colon - name);
        memcpy(module, name, n);
        module[n] = '\0';
        visit(ctx, module, id);
    } else if (id)
        visit(ctx, NULL, id);
}

/* 暂停执行需逐层核查隐藏的实参，即使容器为空也不能丢失内层模块依赖 */
void ykrt_visit_context(YkTypeContext context, YkContextVisitFn visit, void* ctx) {
    const YkConcreteNode* type = context.node;
    if (!type)
        return;
    if (type->kind == YK_SIGK_NOMINAL || type->kind == YK_SIGK_GENERIC)
        visit_module(encoding(type), type->name_len, type->type_id, visit, ctx);
    for (uint16_t i = 0; i < type->count; ++i)
        ykrt_visit_context(type->args[i], visit, ctx);
}

void ykrt_visit_object_context(const YkObjHeader* obj, YkContextVisitFn visit, void* ctx) {
    YkConcreteBinding* b = ykrt_obj_binding(obj);
    if (b) {
        YkTypeContext owner = {b->type};
        ykrt_visit_context(owner, visit, ctx);
        for (uint32_t i = 0; i < projection_count(b->layout); ++i)
            ykrt_visit_context(projections(b)[i], visit, ctx);
        return;
    }
    const YkTypeDesc* td = ykrt_obj_type_desc(obj);
    if (!td || !td->projection_sig || *td->projection_sig != '!')
        return;
    /* 预检只读固定投影，不向空间表加入候选的类型 */
    const char* p = td->projection_sig + 1;
    while (*p) {
        YkTypeSig sig;
        size_t len;
        const char* expr = p;
        p = next_entry(p, &len);
        if (!ykrt_type_sig_parse_internal(expr, len, &sig)) {
            visit(ctx, NULL, 0u);
            return;
        }
        for (uint32_t i = 0; i < sig.node_count; ++i) {
            const YkSigNode* n = &sig.nodes[i];
            if (n->kind == YK_SIGK_NOMINAL || n->kind == YK_SIGK_GENERIC)
                visit_module(expr + n->text_off, n->name_len, 0u, visit, ctx);
        }
    }
}

void ykrt_concrete_measure(const YkSpace* space, YkConcreteStats* stats) {
    stats->table_bytes = sizeof(*space->concrete_nodes) * space->concrete_capacity;
    stats->node_count = space->concrete_count;
    for (size_t i = 0u; i < space->concrete_capacity; ++i) {
        for (const YkConcreteNode* p = space->concrete_nodes[i]; p; p = p->next) {
            stats->node_bytes += sizeof(*p) + sizeof(*p->args) * p->count;
            stats->name_bytes += (size_t)p->len + 1u;
            for (const YkConcreteBinding* b = p->bindings; b; b = b->next) {
                ++stats->binding_count;
                stats->binding_bytes += sizeof(*b) + sizeof(YkTypeContext) * projection_count(b->layout);
            }
        }
    }
}

void ykrt_concrete_destroy(YkSpace* space) {
    for (size_t i = 0u; i < space->concrete_capacity; ++i) {
        YkConcreteNode* p = space->concrete_nodes[i];
        while (p) {
            YkConcreteNode* next = p->next;
            while (p->bindings) {
                YkConcreteBinding* b = p->bindings;
                p->bindings = b->next;
                free(b);
            }
            free(p);
            p = next;
        }
    }
    free(space->concrete_nodes);
}
