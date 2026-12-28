#include "core/space_internal.h"
#include "core/concrete.h"
#include "yaniko/detail/type_id.h"

#include <stdlib.h>
#include <string.h>

/*
 * 空间内名义类型的稳定表示（D11、B8-12）：按 TypeId 记录已确定的表示哈希，冷装载、失败后重装与热替换在整批预检中与之核对，
 * 预检通过、进入初始化前才把本次引入的新表示并入记录；之后的初始化回滚与 GC 都不撤销。记录只保存哈希与诊断用名称的副本，
 * 不引用映像、描述符或对象，因此不延长任何执行版本的寿命
 */

#ifndef YK_M6EX2
/* 见证可以随共享泛型的闭包或续体逃逸到其他模块。诊断名按字节驻留，表扩容也不移动字符串 */
typedef struct YkInternedName {
    struct YkInternedName* next;
    uint64_t hash;
    char text[];
} YkInternedName;

const char* ykrt_intern_type_name(YkSpace* space, const char* name) {
    if (!name)
        return NULL;
    size_t length = strlen(name);
    uint64_t hash = yk_type_id_of(name, length);
    if (space->type_name_capacity) {
        for (YkInternedName* p = space->type_names[hash & (space->type_name_capacity - 1)]; p; p = p->next)
            if (p->hash == hash && !strcmp(p->text, name))
                return p->text;
    }
    if (space->type_name_count >= space->type_name_capacity) {
        size_t cap = space->type_name_capacity ? space->type_name_capacity * 2 : 32;
        YkInternedName** table = (YkInternedName**)calloc(cap, sizeof(*table));
        if (!table)
            yk_panic(space, "out of memory interning type name");
        for (size_t i = 0; i < space->type_name_capacity; ++i) {
            YkInternedName* p = space->type_names[i];
            while (p) {
                YkInternedName* next = p->next;
                size_t slot = p->hash & (cap - 1);
                p->next = table[slot];
                table[slot] = p;
                p = next;
            }
        }
        free(space->type_names);
        space->type_names = table;
        space->type_name_capacity = cap;
    }

    size_t slot = hash & (space->type_name_capacity - 1);
    YkInternedName* p = (YkInternedName*)malloc(sizeof(*p) + length + 1);
    if (!p)
        yk_panic(space, "out of memory copying type name");
    p->next = space->type_names[slot];
    p->hash = hash;
    memcpy(p->text, name, length + 1);
    space->type_names[slot] = p;
    ++space->type_name_count;
    return p->text;
}

const void* ykrt_concrete_identity(const void* obj) {
    return ykrt_obj_type_desc((const YkObjHeader*)obj);
}

void ykrt_free_type_names(YkSpace* space) {
    for (size_t i = 0; i < space->type_name_capacity; ++i) {
        YkInternedName* p = space->type_names[i];
        while (p) {
            YkInternedName* next = p->next;
            free(p);
            p = next;
        }
    }
    free(space->type_names);
}
#endif

typedef struct YkTypeRepEntry {
    uint64_t type_id;
    uint64_t rep_hash;
    char* name;
} YkTypeRepEntry;

YkConcreteStats ykrt_concrete_stats(const YkSpace* space) {
    YkConcreteStats stats = {0};
    stats.rep_count = space->type_rep_count;
    stats.rep_table_bytes = sizeof(YkTypeRepEntry) * ((size_t)space->type_rep_cap + space->type_rep_staged_cap);
    for (size_t i = 0u; i < space->type_rep_cap; ++i) {
        if (space->type_reps[i].name)
            stats.rep_name_bytes += strlen(space->type_reps[i].name) + 1u;
    }
#ifdef YK_M6EX2
    ykrt_concrete_measure(space, &stats);
#else
    stats.intern_count = space->type_name_count;
    stats.intern_bytes = space->type_name_capacity * sizeof(*space->type_names);
    for (size_t i = 0u; i < space->type_name_capacity; ++i) {
        for (const YkInternedName* p = space->type_names[i]; p; p = p->next)
            stats.intern_bytes += sizeof(*p) + strlen(p->text) + 1u;
    }
#endif
    return stats;
}

static char* rep_dup(const char* s) {
    const char* src = (s != NULL) ? s : "<type>";
    size_t n = strlen(src);
    char* d = (char*)malloc(n + 1u);
    if (d != NULL) {
        memcpy(d, src, n + 1u);
    }
    return d;
}

static uint32_t rep_slot(uint64_t type_id, uint32_t cap) {
    uint64_t h = type_id * 0x9E3779B97F4A7C15ULL;
    return (uint32_t)(h >> 32u) & (cap - 1u);
}

static const YkTypeRepEntry* rep_find(const YkSpace* space, uint64_t type_id) {
    if (space->type_rep_cap == 0u) {
        return NULL;
    }
    uint32_t i = rep_slot(type_id, space->type_rep_cap);
    for (;;) {
        const YkTypeRepEntry* e = &space->type_reps[i];
        if (e->type_id == 0u) {
            return NULL;
        }
        if (e->type_id == type_id) {
            return e;
        }
        i = (i + 1u) & (space->type_rep_cap - 1u);
    }
}

static int rep_grow(YkSpace* space, uint32_t need) {
    if ((uint64_t)need * 2u <= (uint64_t)space->type_rep_cap) {
        return 1;
    }
    uint32_t new_cap = (space->type_rep_cap == 0u) ? 64u : space->type_rep_cap;
    while ((uint64_t)need * 2u > (uint64_t)new_cap) {
        new_cap *= 2u;
    }
    YkTypeRepEntry* fresh = (YkTypeRepEntry*)calloc(new_cap, sizeof(YkTypeRepEntry));
    if (fresh == NULL) {
        return 0;
    }
    for (uint32_t i = 0u; i < space->type_rep_cap; ++i) {
        YkTypeRepEntry* e = &space->type_reps[i];
        if (e->type_id != 0u) {
            uint32_t j = rep_slot(e->type_id, new_cap);
            while (fresh[j].type_id != 0u) {
                j = (j + 1u) & (new_cap - 1u);
            }
            fresh[j] = *e;
        }
    }
    free(space->type_reps);
    space->type_reps = fresh;
    space->type_rep_cap = new_cap;
    return 1;
}

static const YkTypeRepEntry* staged_find(const YkSpace* space, uint64_t type_id) {
    for (uint32_t i = 0u; i < space->type_rep_staged_count; ++i) {
        if (space->type_reps_staged[i].type_id == type_id) {
            return &space->type_reps_staged[i];
        }
    }
    return NULL;
}

static YkStatus rep_reject(YkSpace* space, const char* module_name, const char* type_name) {
    ykrt_space_format_error(space, "type '%s' in module '%s' has a representation incompatible with the one already established for it in this space; load the module into a new space", type_name != NULL ? type_name : "<type>",
                            module_name != NULL ? module_name : "<module>");
    return YK_ERR_BAD_MODULE;
}

YkStatus ykrt_type_rep_stage(YkSpace* space, const char* module_name, const YkTypeRepDesc* reps, uint32_t count) {
    for (uint32_t i = 0u; i < count; ++i) {
        const YkTypeRepDesc* r = &reps[i];
        if (r->type_id == 0u || r->rep_hash == 0u) {
            continue;
        }
        const YkTypeRepEntry* known = rep_find(space, r->type_id);
        if (known == NULL) {
            known = staged_find(space, r->type_id);
        }
        if (known != NULL) {
            if (known->rep_hash == YK_TYPE_REP_UNPROVEN || r->rep_hash == YK_TYPE_REP_UNPROVEN) {
                ykrt_space_format_error(space, "type '%s' in module '%s' has an unproven representation contract and cannot be reloaded into this space; load the module into a new space", r->name != NULL ? r->name : "<type>",
                                        module_name != NULL ? module_name : "<module>");
                return YK_ERR_BAD_MODULE;
            }
            if (known->rep_hash != r->rep_hash) {
                return rep_reject(space, module_name, r->name);
            }
            continue;
        }
        if (space->type_rep_staged_count >= space->type_rep_staged_cap) {
            uint32_t new_cap = (space->type_rep_staged_cap == 0u) ? 32u : space->type_rep_staged_cap * 2u;
            YkTypeRepEntry* grown = (YkTypeRepEntry*)realloc(space->type_reps_staged, sizeof(YkTypeRepEntry) * (size_t)new_cap);
            if (grown == NULL) {
                ykrt_space_set_error(space, "out of memory recording type representations");
                return YK_ERR_OOM;
            }
            space->type_reps_staged = grown;
            space->type_rep_staged_cap = new_cap;
        }
        char* name = rep_dup(r->name);
        if (name == NULL) {
            ykrt_space_set_error(space, "out of memory recording type representations");
            return YK_ERR_OOM;
        }
        YkTypeRepEntry* e = &space->type_reps_staged[space->type_rep_staged_count++];
        e->type_id = r->type_id;
        e->rep_hash = r->rep_hash;
        e->name = name;
    }
    /* 预先为提交留足容量，使进入初始化前的提交不会失败 */
    if (!rep_grow(space, space->type_rep_count + space->type_rep_staged_count)) {
        ykrt_space_set_error(space, "out of memory recording type representations");
        return YK_ERR_OOM;
    }
    return YK_OK;
}

void ykrt_type_rep_discard_staged(YkSpace* space) {
    for (uint32_t i = 0u; i < space->type_rep_staged_count; ++i) {
        free(space->type_reps_staged[i].name);
    }
    space->type_rep_staged_count = 0u;
}

/* 进入初始化前调用：容量已在暂存时预留，因此不会失败 */
void ykrt_type_rep_commit_staged(YkSpace* space) {
    for (uint32_t i = 0u; i < space->type_rep_staged_count; ++i) {
        YkTypeRepEntry* e = &space->type_reps_staged[i];
        uint32_t j = rep_slot(e->type_id, space->type_rep_cap);
        while (space->type_reps[j].type_id != 0u) {
            j = (j + 1u) & (space->type_rep_cap - 1u);
        }
        space->type_reps[j] = *e;
        ++space->type_rep_count;
    }
    space->type_rep_staged_count = 0u;
}

void ykrt_type_rep_destroy_space(YkSpace* space) {
#ifdef YK_M6EX2
    ykrt_concrete_destroy(space);
#endif
    ykrt_type_rep_discard_staged(space);
    free(space->type_reps_staged);
    space->type_reps_staged = NULL;
    space->type_rep_staged_cap = 0u;
    for (uint32_t i = 0u; i < space->type_rep_cap; ++i) {
        free(space->type_reps[i].name);
    }
    free(space->type_reps);
    space->type_reps = NULL;
    space->type_rep_cap = 0u;
    space->type_rep_count = 0u;
}
