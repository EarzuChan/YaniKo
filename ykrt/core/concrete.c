#include "core/concrete.h"

#ifdef YK_M6EX2
#include "core/type_sig.h"
#include "yaniko/detail/type_id.h"

#include <stdlib.h>

_Static_assert(sizeof(YkTypeWitness) == sizeof(void*), "a concrete context must be a single pointer");

/* 仅试验 ArrayList<T> : List<T> 这一条声明代换。外层允许接口投影，实参始终不变 */
typedef enum YkConcreteKind {
    YKRT_LEAF,
    YKRT_NULLABLE,
    YKRT_ARRAY_LIST,
    YKRT_LIST
} YkConcreteKind;

struct YkConcreteNode {
    YkConcreteNode* next;
    YkConcreteBinding* bindings;
    YkConcreteNode* arg;
    YkConcreteNode* array_list;
    uint64_t type_id;
    uint64_t hash;
    YkConcreteKind kind;
    uint32_t len;
    char text[];
};

static uint64_t list_class_id(void) {
    const char key[] = "class:std.ArrayList$AnyRef";
    return yk_type_id_of(key, sizeof(key) - 1u);
}

static uint64_t list_interface_id(void) {
    const char key[] = "interface:std.List$AnyRef";
    return yk_type_id_of(key, sizeof(key) - 1u);
}

static void grow(YkSpace* space) {
    size_t cap = space->concrete_capacity ? space->concrete_capacity * 2u : 16u;
    YkConcreteNode** table = (YkConcreteNode**)calloc(cap, sizeof(*table));
    if (!table)
        yk_panic(space, "out of memory growing concrete type table");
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
}

/* 只以通过语法核验的规范编码索引。哈希相同时仍逐字节比较 */
static YkConcreteNode* find(const YkSpace* space, const char* text, size_t len) {
    if (!space->concrete_capacity)
        return NULL;
    uint64_t hash = yk_type_id_of(text, len);
    for (YkConcreteNode* p = space->concrete_nodes[hash & (space->concrete_capacity - 1u)]; p; p = p->next) {
        if (p->hash == hash && p->len == len && !memcmp(p->text, text, len))
            return p;
    }
    return NULL;
}

static YkConcreteNode* insert(YkSpace* space, YkConcreteKind kind, YkConcreteNode* arg, const char* text, size_t len) {
    if (space->concrete_count >= space->concrete_capacity)
        grow(space);
    YkConcreteNode* p = (YkConcreteNode*)calloc(1u, sizeof(*p) + len + 1u);
    if (!p)
        yk_panic(space, "out of memory interning concrete type");
    p->hash = yk_type_id_of(text, len);
    size_t j = p->hash & (space->concrete_capacity - 1u);
    p->next = space->concrete_nodes[j];
    p->kind = kind;
    p->len = (uint32_t)len;
    memcpy(p->text, text, len);
    p->arg = arg;
    if (kind == YKRT_ARRAY_LIST) {
        arg->array_list = p;
        p->type_id = list_class_id();
    } else if (kind == YKRT_LIST) {
        p->type_id = list_interface_id();
    }
    space->concrete_nodes[j] = p;
    ++space->concrete_count;
    return p;
}

static int classify(const YkTypeSig* sig, const YkSigNode* n, YkConcreteKind* kind) {
    if (n->kind == YK_SIGK_NULLABLE) {
        *kind = YKRT_NULLABLE;
    } else if (n->kind == YK_SIGK_STRING || n->kind == YK_SIGK_ANYREF || n->kind == YK_SIGK_NOMINAL) {
        *kind = YKRT_LEAF;
    } else if (n->kind == YK_SIGK_GENERIC && n->child_count == 1u) {
        const char* name = sig->text + n->text_off;
        if (n->name_len == sizeof("std.ArrayList") - 1u && !memcmp(name, "std.ArrayList", n->name_len))
            *kind = YKRT_ARRAY_LIST;
        else if (n->name_len == sizeof("std.List") - 1u && !memcmp(name, "std.List", n->name_len))
            *kind = YKRT_LIST;
        else
            return 0;
    } else {
        return 0;
    }
    return 1;
}

static YkConcreteNode* intern_arg(YkSpace* space, const YkTypeSig* sig, const YkSigNode* n) {
    const char* text = sig->text + n->text_off;
    YkConcreteNode* existing = find(space, text, n->text_len);
    if (existing)
        return existing;
    YkConcreteKind kind = YKRT_LEAF;
    if (!classify(sig, n, &kind))
        yk_panic(space, "unsupported concrete list argument");
    YkConcreteNode* arg = kind != YKRT_LEAF ? intern_arg(space, sig, ykrt_type_sig_child(sig, n, 0u)) : NULL;
    YkConcreteNode* type = insert(space, kind, arg, text, n->text_len);
    if (n->kind == YK_SIGK_STRING)
        type->type_id = YK_STRING_TYPE_ID;
    if (n->kind == YK_SIGK_ANYREF)
        type->type_id = YK_ANYREF_TYPE_ID;
    return type;
}

/* 只有首次遇到这个编码时建立解析树。组合出的类型与模块常量走同一个入口 */
static YKRT_NOINLINE YkConcreteNode* parse_new(YkSpace* space, const char* text, size_t len) {
    YkTypeSig sig;
    if (!ykrt_type_sig_parse(text, len, &sig))
        yk_panic(space, "invalid concrete type context");
    return intern_arg(space, &sig, &sig.nodes[0]);
}

static YKRT_NOINLINE YkConcreteNode* compose(YkSpace* space, YkConcreteNode* arg, int nullable) {
    char text[4097];
    size_t prefix = nullable ? 0u : sizeof("std.ArrayList<") - 1u;
    size_t len = prefix + arg->len + 1u;
    if (len >= sizeof(text))
        yk_panic(space, "concrete type too long");
    memcpy(text, "std.ArrayList<", prefix);
    memcpy(text + prefix, arg->text, arg->len);
    text[len - 1u] = nullable ? '?' : '>';
    YkConcreteNode* type = find(space, text, len);
    return type ? type : parse_new(space, text, len);
}

YkTypeWitness yk_nullable_context(YkSpace* space, YkTypeWitness context) {
    if (!context.node)
        yk_panic(space, "missing type context");
    if (context.node->kind != YKRT_NULLABLE)
        context.node = compose(space, context.node, 1);
    return context;
}

YkTypeWitness yk_type_context(YkSpace* space, uint64_t target_type_id, const char* base_type_name, uint8_t allows_null) {
    if (!base_type_name || !target_type_id)
        yk_panic(space, "missing type context");
    size_t len = strlen(base_type_name);
    YkConcreteNode* type = find(space, base_type_name, len);
    if (!type)
        type = parse_new(space, base_type_name, len);
    if (type->kind == YKRT_NULLABLE || (type->type_id && type->type_id != target_type_id))
        yk_panic(space, "inconsistent type context");
    type->type_id = target_type_id;
    YkTypeWitness context = {type};
    return allows_null ? yk_nullable_context(space, context) : context;
}

int ykrt_context_nullable(YkTypeWitness context) {
    return context.node && context.node->kind == YKRT_NULLABLE;
}

static const YkConcreteNode* base_type(YkTypeWitness context) {
    return ykrt_context_nullable(context) ? context.node->arg : context.node;
}

const char* ykrt_context_base_name(YkTypeWitness context) {
    const YkConcreteNode* base = base_type(context);
    return base ? base->text : "<type>";
}

uint64_t ykrt_context_type_id(YkTypeWitness context) {
    const YkConcreteNode* base = base_type(context);
    return base ? base->type_id : 0u;
}

YkConcreteBinding* ykrt_acquire_binding(YkConcreteNode* type, const YkTypeDesc* layout) {
    for (YkConcreteBinding* b = type->bindings; b; b = b->next) {
        if (b->layout == layout) {
            ++b->refs;
            return b;
        }
    }
    YkConcreteBinding* b = (YkConcreteBinding*)malloc(sizeof(*b));
    if (b) {
        *b = (YkConcreteBinding){layout, type, type->bindings, 1u};
        type->bindings = b;
    }
    return b;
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

void* ykrt_alloc_context(YkSpace* space, const YkTypeDesc* td, size_t size, YkTypeWitness arg) {
    if (!td || td->kind != YK_TYPE_CLASS || td->type_id != list_class_id() || !arg.node)
        yk_panic(space, "invalid concrete list allocation");
    YkConcreteNode* type = arg.node->array_list;
    if (!type)
        type = compose(space, arg.node, 0);
    /* yk_alloc 可能触发 GC，先取对象，随后取得与执行版本关联的绑定 */
    YkObjHeader* obj = (YkObjHeader*)yk_alloc(space, td, size);
    YkConcreteBinding* binding = ykrt_acquire_binding(type, td);
    if (!binding)
        yk_panic(space, "out of memory binding concrete type");
    ykrt_obj_set_binding(obj, binding);
    return obj;
}

const void* ykrt_concrete_identity(const void* obj) {
    const YkConcreteBinding* b = ykrt_obj_binding((const YkObjHeader*)obj);
    return b ? b->type : NULL;
}

static int matches_list(const void* obj, YkConcreteKind kind, const YkConcreteNode* arg) {
    const YkConcreteNode* type = (const YkConcreteNode*)ykrt_concrete_identity(obj);
    if (!type || type->kind != YKRT_ARRAY_LIST || type->arg != arg)
        return 0;
    return kind == YKRT_ARRAY_LIST || (kind == YKRT_LIST && yk_is_instance(obj, list_interface_id()));
}

int ykrt_is_concrete_node(const YkSpace* space, const void* obj, const YkTypeSig* sig, const YkSigNode* node) {
    YkConcreteKind kind;
    if (!classify(sig, node, &kind) || (kind != YKRT_LIST && kind != YKRT_ARRAY_LIST))
        return 0;
    const YkSigNode* arg = ykrt_type_sig_child(sig, node, 0u);
    return matches_list(obj, kind, find(space, sig->text + arg->text_off, arg->text_len));
}

int ykrt_matches_context(const void* obj, YkTypeWitness witness) {
    const YkConcreteNode* target = base_type(witness);
    if (!target)
        return 0;
    if (target->kind == YKRT_LEAF)
        return yk_is_instance(obj, target->type_id);
    return matches_list(obj, target->kind, target->arg);
}

void ykrt_concrete_measure(const YkSpace* space, YkConcreteStats* stats) {
    stats->table_bytes = sizeof(*space->concrete_nodes) * space->concrete_capacity;
    stats->node_count = space->concrete_count;
    stats->node_bytes = space->concrete_count * sizeof(YkConcreteNode);
    for (size_t i = 0u; i < space->concrete_capacity; ++i) {
        for (const YkConcreteNode* p = space->concrete_nodes[i]; p; p = p->next) {
            stats->name_bytes += (size_t)p->len + 1u;
            for (const YkConcreteBinding* b = p->bindings; b; b = b->next)
                ++stats->binding_count;
        }
    }
    stats->binding_bytes = stats->binding_count * sizeof(YkConcreteBinding);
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
#endif
