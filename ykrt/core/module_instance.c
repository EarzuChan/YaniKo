#include "core/module_instance.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int allocate_inst_id(YkSpace* space, uint32_t* out_id) {
    uint32_t cap = space->aot_instance_cap;
    uint32_t start = (space->aot_next_id_hint >= 1u && space->aot_next_id_hint < cap) ? space->aot_next_id_hint : 1u;
    for (uint32_t pass = 0u; pass < 2u; ++pass) {
        uint32_t lo = (pass == 0u) ? start : 1u;
        uint32_t hi = (pass == 0u) ? cap : start;
        for (uint32_t id = lo; id < hi; ++id) {
            if (space->aot_instances[id] == NULL) {
                *out_id = id;
                space->aot_next_id_hint = id + 1u;
                return 1;
            }
        }
    }
    uint32_t new_cap = (cap < 8u) ? 8u : cap * 2u;
    if (new_cap <= cap) {
        return 0;
    }
    YkAotModuleInstance** grown = (YkAotModuleInstance**)realloc(space->aot_instances, sizeof(YkAotModuleInstance*) * new_cap);
    if (grown == NULL) {
        return 0;
    }
    memset(grown + cap, 0, sizeof(YkAotModuleInstance*) * (new_cap - cap));
    space->aot_instances = grown;
    space->aot_instance_cap = new_cap;
    *out_id = (cap < 1u) ? 1u : cap;
    space->aot_next_id_hint = *out_id + 1u;
    return 1;
}

static int reserve_active_slot(YkSpace* space) {
    if (space->aot_active_count < space->aot_active_cap) {
        return 1;
    }
    uint32_t new_cap = (space->aot_active_cap == 0u) ? 8u : space->aot_active_cap * 2u;
    YkAotModuleInstance** grown = (YkAotModuleInstance**)realloc(space->aot_active, sizeof(YkAotModuleInstance*) * new_cap);
    if (grown == NULL) {
        return 0;
    }
    space->aot_active = grown;
    space->aot_active_cap = new_cap;
    return 1;
}

static const YkTypeDesc* map_static_desc(const YkModuleDesc* md, YkTypeDesc* clones, const YkTypeDesc* td) {
    if (td != NULL && td->module_td_index < md->type_desc_count && md->type_descs[td->module_td_index] == td) {
        return &clones[td->module_td_index];
    }
    return td;
}

static YkGcSubField* clone_sub_fields(const YkModuleDesc* md, YkTypeDesc* clones, const YkGcSubField* src, uint32_t count, YkGcSubField** io_cursor) {
    YkGcSubField* dst = *io_cursor;
    for (uint32_t si = 0u; si < count; ++si) {
        dst[si] = src[si];
        dst[si].desc = map_static_desc(md, clones, src[si].desc);
    }
    *io_cursor = dst + count;
    return dst;
}

/* 克隆模块全部类型描述符：写入实例号，并把指向本模块描述符的内部指针重定位到副本 */
static int clone_type_descs(YkAotModuleInstance* inst) {
    const YkModuleDesc* md = inst->desc;
    uint32_t n = md->type_desc_count;
    if (n == 0u || md->type_descs == NULL) {
        return 1;
    }
    size_t variant_total = 0u;
    size_t sub_total = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        const YkTypeDesc* td = md->type_descs[i];
        if (td == NULL) {
            continue;
        }
        if (td->sub_fields != NULL) {
            sub_total += td->sub_field_count;
        }
        if (td->enum_variants != NULL) {
            variant_total += td->enum_variant_count;
            for (uint32_t vi = 0u; vi < td->enum_variant_count; ++vi) {
                if (td->enum_variants[vi].sub_fields != NULL) {
                    sub_total += td->enum_variants[vi].sub_field_count;
                }
            }
        }
    }
    size_t bytes = sizeof(YkTypeDesc) * (size_t)n + sizeof(YkEnumVariantGcDesc) * variant_total + sizeof(YkGcSubField) * sub_total;
    uint8_t* arena = (uint8_t*)calloc(1u, bytes);
    if (arena == NULL) {
        return 0;
    }
    YkTypeDesc* clones = (YkTypeDesc*)arena;
    YkEnumVariantGcDesc* var_cursor = (YkEnumVariantGcDesc*)(arena + sizeof(YkTypeDesc) * (size_t)n);
    YkGcSubField* sub_cursor = (YkGcSubField*)(arena + sizeof(YkTypeDesc) * (size_t)n + sizeof(YkEnumVariantGcDesc) * variant_total);
    for (uint32_t i = 0u; i < n; ++i) {
        if (md->type_descs[i] != NULL) {
            clones[i] = *md->type_descs[i];
        }
        clones[i].module_td_index = i;
        clones[i].aot_inst_id = inst->inst_id;
    }
    for (uint32_t i = 0u; i < n; ++i) {
        const YkTypeDesc* src = md->type_descs[i];
        if (src == NULL) {
            continue;
        }
        YkTypeDesc* dst = &clones[i];
        dst->elem_desc = map_static_desc(md, clones, src->elem_desc);
        if (src->sub_fields != NULL && src->sub_field_count > 0u) {
            dst->sub_fields = clone_sub_fields(md, clones, src->sub_fields, src->sub_field_count, &sub_cursor);
        }
        if (src->enum_variants != NULL && src->enum_variant_count > 0u) {
            YkEnumVariantGcDesc* vars = var_cursor;
            var_cursor += src->enum_variant_count;
            for (uint32_t vi = 0u; vi < src->enum_variant_count; ++vi) {
                vars[vi] = src->enum_variants[vi];
                if (src->enum_variants[vi].sub_fields != NULL && src->enum_variants[vi].sub_field_count > 0u) {
                    vars[vi].sub_fields = clone_sub_fields(md, clones, src->enum_variants[vi].sub_fields, src->enum_variants[vi].sub_field_count, &sub_cursor);
                }
            }
            dst->enum_variants = vars;
        }
    }
    inst->type_descs = clones;
    inst->td_arena = arena;
    return 1;
}

YkStatus ykrt_aot_instance_create(YkSpace* space, YkLoadedImage* image, YkAotModuleInstance** out_inst) {
    *out_inst = NULL;
    const YkModuleDesc* desc = ykrt_image_desc(image);
    uint32_t id = 0u;
    YkAotModuleInstance* inst = (YkAotModuleInstance*)calloc(1u, sizeof(YkAotModuleInstance));
    if (inst == NULL || desc == NULL || !reserve_active_slot(space) || !allocate_inst_id(space, &id)) {
        free(inst);
        ykrt_space_set_error(space, "out of memory allocating module instance");
        return YK_ERR_OOM;
    }
    inst->inst_id = id;
    inst->desc = desc;
    inst->module_name = (char*)malloc(strlen(desc->name) + 1u);
    if (inst->module_name == NULL || !clone_type_descs(inst)) {
        free(inst->module_name);
        free(inst);
        ykrt_space_set_error(space, "out of memory allocating module instance");
        return YK_ERR_OOM;
    }
    memcpy(inst->module_name, desc->name, strlen(desc->name) + 1u);
    inst->image = image;
    space->aot_instances[id] = inst;
    *out_inst = inst;
    return YK_OK;
}

void ykrt_aot_instance_destroy(YkSpace* space, YkAotModuleInstance* inst) {
    if (inst == NULL) {
        return;
    }
    if (space != NULL && inst->inst_id < space->aot_instance_cap && space->aot_instances[inst->inst_id] == inst) {
        space->aot_instances[inst->inst_id] = NULL;
    }
    free(inst->globals_alloc);
    free(inst->global_states);
    if (inst->natives != NULL) {
        ykrt_release_bound_natives(inst->natives, inst->desc->native_count);
        free(inst->natives);
    }
    free(inst->externals);
    free(inst->imports);
    free(inst->import_vm_targets);
    free(inst->singletons);
    free(inst->td_arena);
    free(inst->module_name);
    if (inst->image != NULL) {
        ykrt_image_release(inst->image);
    }
    free(inst);
}

void ykrt_aot_instance_activate(YkSpace* space, YkAotModuleInstance* inst) {
    inst->active = 1u;
    space->aot_active[space->aot_active_count++] = inst;
}

/* 失败实例：描述符属于该实例且类型声明于该模块的对象失去执行资格（下游特化的上游泛型类型按声明归上游，不受影响） */
static int failed_instance_owns_desc(void* ctx, const YkTypeDesc* td) {
    const YkAotModuleInstance* inst = (const YkAotModuleInstance*)ctx;
    return td->aot_inst_id == inst->inst_id && td->decl_module != NULL && strcmp(td->decl_module, inst->module_name) == 0;
}

void ykrt_aot_instance_fail(YkSpace* space, YkAotModuleInstance* inst) {
    ykrt_host_bindings_fail_load(space, inst->module_name);
    for (uint32_t i = 0u; i < space->aot_active_count; ++i) {
        if (space->aot_active[i] == inst) {
            memmove(&space->aot_active[i], &space->aot_active[i + 1u], sizeof(YkAotModuleInstance*) * (size_t)(space->aot_active_count - i - 1u));
            --space->aot_active_count;
            break;
        }
    }
    const YkModuleDesc* desc = inst->desc;
    inst->active = 0u;
    inst->failed = 1u;
    if (inst->globals != NULL && desc->globals_size > 0u) {
        memset(inst->globals, 0, desc->globals_size);
    }
    if (inst->global_states != NULL && desc->global_slot_count > 0u) {
        memset(inst->global_states, (int)YK_GLOBAL_FAILED, (size_t)desc->global_slot_count);
    }
    if (inst->singletons != NULL) {
        for (uint32_t si = 0u; si < desc->singleton_count; ++si) {
            inst->singletons[si].instance = NULL;
            inst->singletons[si].state = (uint8_t)YK_SINGLETON_FAILED;
        }
    }
    ykrt_mark_failed_source_objects(space, failed_instance_owns_desc, inst);
}

YkAotModuleInstance* ykrt_aot_instance_find_active(const YkSpace* space, const char* module_name) {
    if (space == NULL || module_name == NULL) {
        return NULL;
    }
    for (uint32_t i = 0u; i < space->aot_active_count; ++i) {
        if (strcmp(space->aot_active[i]->module_name, module_name) == 0) {
            return space->aot_active[i];
        }
    }
    return NULL;
}

YkAotModuleInstance* ykrt_aot_instance_find_active_by_desc(const YkSpace* space, const YkModuleDesc* desc) {
    if (space == NULL || desc == NULL) {
        return NULL;
    }
    for (uint32_t i = 0u; i < space->aot_active_count; ++i) {
        if (space->aot_active[i]->desc == desc) {
            return space->aot_active[i];
        }
    }
    return NULL;
}

const YkTypeDesc* ykrt_aot_instance_map_desc(const YkAotModuleInstance* inst, const YkTypeDesc* td) {
    if (inst == NULL || inst->type_descs == NULL) {
        return td;
    }
    return map_static_desc(inst->desc, inst->type_descs, td);
}

_Noreturn void ykrt_aot_instance_panic_failed(YkSpace* space, const YkAotModuleInstance* inst, const char* singleton_name) {
    const char* mname = (inst != NULL && inst->module_name != NULL) ? inst->module_name : "<module>";
    char msg[256];
    if (singleton_name != NULL) {
        snprintf(msg, sizeof(msg), "cannot access singleton '%s' of failed module '%s'", singleton_name, mname);
    } else {
        snprintf(msg, sizeof(msg), "cannot access top-level state of failed module '%s'", mname);
    }
    yk_panic(space, msg);
}

void ykrt_aot_instance_trace(const YkAotModuleInstance* inst, YkVersionVisitFn ver_visitor, void* ctx) {
    const YkModuleDesc* desc = inst->desc;
    for (uint32_t ii = 0u; ii < desc->import_func_count; ++ii) {
        if (inst->imports != NULL && inst->imports[ii].call_inst_id != inst->inst_id) {
            ver_visitor(ctx, NULL, inst->imports[ii].call_inst_id);
        }
        if (inst->import_vm_targets != NULL && inst->import_vm_targets[ii].vm_module != NULL) {
            ver_visitor(ctx, inst->import_vm_targets[ii].vm_module, 0u);
        }
    }
}

void ykrt_aot_instances_release_unmarked(YkSpace* space, uint32_t epoch) {
    for (uint32_t id = 1u; id < space->aot_instance_cap; ++id) {
        YkAotModuleInstance* inst = space->aot_instances[id];
        if (inst != NULL && inst->failed != 0u && inst->active == 0u && inst->gc_epoch != epoch) {
            ykrt_aot_instance_destroy(space, inst);
        }
    }
}

void ykrt_aot_instances_destroy_all(YkSpace* space) {
    for (uint32_t id = 1u; id < space->aot_instance_cap; ++id) {
        ykrt_aot_instance_destroy(space, space->aot_instances[id]);
    }
    free(space->aot_instances);
    free(space->aot_active);
    space->aot_instances = NULL;
    space->aot_instance_cap = 0u;
    space->aot_active = NULL;
    space->aot_active_count = 0u;
    space->aot_active_cap = 0u;
}

uint32_t ykrt_aot_instance_retired_count(const YkSpace* space) {
    uint32_t n = 0u;
    for (uint32_t id = 1u; space != NULL && id < space->aot_instance_cap; ++id) {
        if (space->aot_instances[id] != NULL && space->aot_instances[id]->active == 0u && space->aot_instances[id]->failed != 0u) {
            ++n;
        }
    }
    return n;
}
