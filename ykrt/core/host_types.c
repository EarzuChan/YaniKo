#include "core/host_types.h"
#include "core/type_sig.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 宿主类型绑定：登记表、与模块契约的双向核对（装载时与登记时，D1）及按值嵌入名义类型的布局检查 */

static char* dup_cstr(const char* src) {
    if (src == NULL) {
        return NULL;
    }
    size_t n = strlen(src);
    char* out = (char*)malloc(n + 1u);
    if (out != NULL) {
        memcpy(out, src, n + 1u);
    }
    return out;
}

static int dup_cstr_array(const char* const* src, uint32_t count, char*** out_arr) {
    *out_arr = NULL;
    if (count == 0u) {
        return 1;
    }
    if (src == NULL) {
        return 0;
    }
    char** arr = (char**)calloc(count, sizeof(char*));
    if (arr == NULL) {
        return 0;
    }
    for (uint32_t i = 0u; i < count; ++i) {
        arr[i] = dup_cstr(src[i]);
        if (arr[i] == NULL) {
            for (uint32_t j = 0u; j < i; ++j) {
                free(arr[j]);
            }
            free(arr);
            return 0;
        }
    }
    *out_arr = arr;
    return 1;
}

static YkStatus validate_one_host_type_spec(YkSpace* space, const YkContractScope* scope, const YkHostTypeSpec* spec, const YkTypeContractDesc* mt, const char* owner_mod, uint32_t depth);

/* 所属模块未装载时只登记，待装载阶段 ① 核对 */
static YkStatus validate_against_loaded_module(YkSpace* space, const YkHostTypeSpec* spec) {
    const char* dot = strchr(spec->qualified_name, '.');
    char owner[256];
    size_t olen = (size_t)(dot - spec->qualified_name);
    if (olen >= sizeof(owner)) {
        ykrt_space_format_error(space, "host type qualified_name '%s' has an overly long module prefix", spec->qualified_name);
        return YK_ERR_INVALID_ARG;
    }
    memcpy(owner, spec->qualified_name, olen);
    owner[olen] = '\0';
    if (!ykrt_space_has_module(space, owner)) {
        return YK_OK;
    }
    static const YkContractScope loaded = {NULL, 0u, NULL};
    const YkTypeContractDesc* mt = ykrt_find_type_contract_in_space_or_loading(space, NULL, 0u, NULL, spec->qualified_name, strlen(spec->qualified_name));
    return validate_one_host_type_spec(space, &loaded, spec, mt, owner, 0u);
}

static void free_host_field_specs(const YkHostFieldSpec* fields, uint32_t count) {
    if (fields == NULL) {
        return;
    }
    for (uint32_t i = 0u; i < count; ++i) {
        free((void*)fields[i].name);
        free((void*)fields[i].type_sig);
    }
    free((void*)fields);
}

static void free_host_type_spec_contents(YkHostTypeSpec* spec) {
    if (spec == NULL) {
        return;
    }
    free((void*)spec->qualified_name);
    free_host_field_specs(spec->fields, spec->field_count);
    if (spec->variants != NULL) {
        for (uint32_t vi = 0u; vi < spec->variant_count; ++vi) {
            free((void*)spec->variants[vi].name);
            free_host_field_specs(spec->variants[vi].payload_fields, spec->variants[vi].payload_field_count);
        }
        free((void*)spec->variants);
    }
    if (spec->ctors != NULL) {
        for (uint32_t ci = 0u; ci < spec->ctor_count; ++ci) {
            if (spec->ctors[ci].param_types != NULL) {
                for (uint32_t pi = 0u; pi < spec->ctors[ci].param_count; ++pi) {
                    free((void*)spec->ctors[ci].param_types[pi]);
                }
                free((void*)spec->ctors[ci].param_types);
            }
        }
        free((void*)spec->ctors);
    }
    if (spec->props != NULL) {
        for (uint32_t pi = 0u; pi < spec->prop_count; ++pi) {
            free((void*)spec->props[pi].name);
            free((void*)spec->props[pi].type_sig);
        }
        free((void*)spec->props);
    }
    if (spec->methods != NULL) {
        for (uint32_t mi = 0u; mi < spec->method_count; ++mi) {
            free((void*)spec->methods[mi].name);
            if (spec->methods[mi].param_types != NULL) {
                for (uint32_t pi = 0u; pi < spec->methods[mi].param_count; ++pi) {
                    free((void*)spec->methods[mi].param_types[pi]);
                }
                free((void*)spec->methods[mi].param_types);
            }
            free((void*)spec->methods[mi].return_type);
        }
        free((void*)spec->methods);
    }
    memset(spec, 0, sizeof(*spec));
}

static int dup_host_field_specs(const YkHostFieldSpec* src, uint32_t count, const YkHostFieldSpec** out_fields) {
    *out_fields = NULL;
    if (count == 0u) {
        return 1;
    }
    if (src == NULL) {
        return 0;
    }
    YkHostFieldSpec* dst = (YkHostFieldSpec*)calloc(count, sizeof(YkHostFieldSpec));
    if (dst == NULL) {
        return 0;
    }
    for (uint32_t i = 0u; i < count; ++i) {
        dst[i].name = dup_cstr(src[i].name);
        dst[i].type_sig = dup_cstr(src[i].type_sig);
        dst[i].offset = src[i].offset;
        dst[i].size = src[i].size;
        dst[i].align = src[i].align;
        if (dst[i].name == NULL || dst[i].type_sig == NULL) {
            free_host_field_specs(dst, i + 1u);
            return 0;
        }
    }
    *out_fields = dst;
    return 1;
}

/* 仅对 ykrt 内部 std 原语开放的未带显式签名注册入口（装载期严格限制 module_name == "std"） */
YkStatus yk_space_bind_type(YkSpace* space, const YkHostTypeSpec* spec) {
    if (space == NULL) {
        return YK_ERR_INVALID_ARG;
    }
    YKRT_GATE_OR_RETURN(space);
    if (spec == NULL || spec->qualified_name == NULL || spec->qualified_name[0] == '\0') {
        ykrt_space_set_error(space, "invalid arguments for yk_space_bind_type");
        return YK_ERR_INVALID_ARG;
    }
    if (ykrt_space_has_active_frames(space)) {
        ykrt_space_set_error(space, "cannot bind host type while space has active call frames");
        return YK_ERR_INVALID_ARG;
    }
    const char* dot = strchr(spec->qualified_name, '.');
    if (dot == NULL || dot == spec->qualified_name || dot[1] == '\0') {
        ykrt_space_format_error(space, "host type qualified_name '%s' must include module prefix ('<module>.<Type>')", spec->qualified_name);
        return YK_ERR_INVALID_ARG;
    }
    /* 声明元数仅供签名准入使用，不是可直接注册构造或方法的具体类型 */
    if (strpbrk(spec->qualified_name, "</") != NULL) {
        ykrt_space_format_error(space, "host type binding requires a non-generic qualified name, got '%s'", spec->qualified_name);
        return YK_ERR_INVALID_ARG;
    }
    if (spec->kind < YK_HOST_TYPE_STRUCT || spec->kind > YK_HOST_TYPE_INTERFACE) {
        ykrt_space_format_error(space, "invalid host type kind %d for '%s'", (int)spec->kind, spec->qualified_name);
        return YK_ERR_INVALID_ARG;
    }
    if ((spec->field_count > 0u && spec->fields == NULL) || (spec->variant_count > 0u && spec->variants == NULL) || (spec->ctor_count > 0u && spec->ctors == NULL) || (spec->prop_count > 0u && spec->props == NULL) ||
        (spec->method_count > 0u && spec->methods == NULL)) {
        ykrt_space_format_error(space, "null sub-descriptor array in YkHostTypeSpec for '%s'", spec->qualified_name);
        return YK_ERR_INVALID_ARG;
    }
    for (uint32_t fi = 0u; fi < spec->field_count; ++fi) {
        if (spec->fields[fi].name == NULL || spec->fields[fi].name[0] == '\0' || spec->fields[fi].type_sig == NULL || spec->fields[fi].type_sig[0] == '\0') {
            ykrt_space_format_error(space, "invalid field #%u descriptor in YkHostTypeSpec for '%s'", (unsigned)fi, spec->qualified_name);
            return YK_ERR_INVALID_ARG;
        }
    }
    for (uint32_t vi = 0u; vi < spec->variant_count; ++vi) {
        if (spec->variants[vi].name == NULL || spec->variants[vi].name[0] == '\0' || (spec->variants[vi].payload_field_count > 0u && spec->variants[vi].payload_fields == NULL)) {
            ykrt_space_format_error(space, "invalid enum variant #%u descriptor in YkHostTypeSpec for '%s'", (unsigned)vi, spec->qualified_name);
            return YK_ERR_INVALID_ARG;
        }
        for (uint32_t pfi = 0u; pfi < spec->variants[vi].payload_field_count; ++pfi) {
            const YkHostFieldSpec* pf = &spec->variants[vi].payload_fields[pfi];
            if (pf->name == NULL || pf->name[0] == '\0' || pf->type_sig == NULL || pf->type_sig[0] == '\0') {
                ykrt_space_format_error(space, "invalid payload field #%u on enum variant '%s' in '%s'", (unsigned)pfi, spec->variants[vi].name, spec->qualified_name);
                return YK_ERR_INVALID_ARG;
            }
        }
    }
    for (uint32_t ci = 0u; ci < spec->ctor_count; ++ci) {
        if (spec->ctors[ci].param_count > 0u && spec->ctors[ci].param_types == NULL) {
            ykrt_space_format_error(space, "invalid constructor #%u descriptor in YkHostTypeSpec for '%s'", (unsigned)ci, spec->qualified_name);
            return YK_ERR_INVALID_ARG;
        }
        for (uint32_t pi = 0u; pi < spec->ctors[ci].param_count; ++pi) {
            if (spec->ctors[ci].param_types[pi] == NULL || spec->ctors[ci].param_types[pi][0] == '\0') {
                ykrt_space_format_error(space, "invalid parameter #%u on constructor #%u in '%s'", (unsigned)pi, (unsigned)ci, spec->qualified_name);
                return YK_ERR_INVALID_ARG;
            }
        }
    }
    for (uint32_t pi = 0u; pi < spec->prop_count; ++pi) {
        if (spec->props[pi].name == NULL || spec->props[pi].name[0] == '\0' || spec->props[pi].type_sig == NULL || spec->props[pi].type_sig[0] == '\0') {
            ykrt_space_format_error(space, "invalid property #%u descriptor in YkHostTypeSpec for '%s'", (unsigned)pi, spec->qualified_name);
            return YK_ERR_INVALID_ARG;
        }
    }
    for (uint32_t mi = 0u; mi < spec->method_count; ++mi) {
        if (spec->methods[mi].name == NULL || spec->methods[mi].name[0] == '\0' || spec->methods[mi].return_type == NULL || spec->methods[mi].return_type[0] == '\0' ||
            (spec->methods[mi].param_count > 0u && spec->methods[mi].param_types == NULL)) {
            ykrt_space_format_error(space, "invalid method #%u descriptor in YkHostTypeSpec for '%s'", (unsigned)mi, spec->qualified_name);
            return YK_ERR_INVALID_ARG;
        }
        for (uint32_t pi = 0u; pi < spec->methods[mi].param_count; ++pi) {
            if (spec->methods[mi].param_types[pi] == NULL || spec->methods[mi].param_types[pi][0] == '\0') {
                ykrt_space_format_error(space, "invalid parameter #%u on method '%s' in '%s'", (unsigned)pi, spec->methods[mi].name, spec->qualified_name);
                return YK_ERR_INVALID_ARG;
            }
        }
    }

    YkHostTypeSpec copy;
    memset(&copy, 0, sizeof(copy));
    copy.qualified_name = dup_cstr(spec->qualified_name);
    copy.kind = spec->kind;
    copy.flags = spec->flags;
    copy.size = spec->size;
    copy.align = spec->align;
    copy.field_count = spec->field_count;
    if (copy.qualified_name == NULL || !dup_host_field_specs(spec->fields, spec->field_count, &copy.fields)) {
        free_host_type_spec_contents(&copy);
        ykrt_space_format_error(space, "out of memory copying YkHostTypeSpec for '%s'", spec->qualified_name);
        return YK_ERR_OOM;
    }
    if (spec->variant_count > 0u) {
        YkHostEnumVariantSpec* vars = (YkHostEnumVariantSpec*)calloc(spec->variant_count, sizeof(YkHostEnumVariantSpec));
        if (vars == NULL) {
            free_host_type_spec_contents(&copy);
            return YK_ERR_OOM;
        }
        copy.variant_count = spec->variant_count;
        copy.variants = vars;
        for (uint32_t vi = 0u; vi < spec->variant_count; ++vi) {
            vars[vi].name = dup_cstr(spec->variants[vi].name);
            vars[vi].ordinal = spec->variants[vi].ordinal;
            vars[vi].payload_field_count = spec->variants[vi].payload_field_count;
            if (vars[vi].name == NULL || !dup_host_field_specs(spec->variants[vi].payload_fields, spec->variants[vi].payload_field_count, &vars[vi].payload_fields)) {
                free_host_type_spec_contents(&copy);
                return YK_ERR_OOM;
            }
        }
    }
    if (spec->ctor_count > 0u) {
        YkHostCtorSpec* ctors = (YkHostCtorSpec*)calloc(spec->ctor_count, sizeof(YkHostCtorSpec));
        if (ctors == NULL) {
            free_host_type_spec_contents(&copy);
            return YK_ERR_OOM;
        }
        copy.ctor_count = spec->ctor_count;
        copy.ctors = ctors;
        for (uint32_t ci = 0u; ci < spec->ctor_count; ++ci) {
            char** pts = NULL;
            if (!dup_cstr_array(spec->ctors[ci].param_types, spec->ctors[ci].param_count, &pts)) {
                free_host_type_spec_contents(&copy);
                return YK_ERR_OOM;
            }
            ctors[ci].param_count = spec->ctors[ci].param_count;
            ctors[ci].param_types = (const char* const*)pts;
        }
    }
    if (spec->prop_count > 0u) {
        YkHostPropSpec* props = (YkHostPropSpec*)calloc(spec->prop_count, sizeof(YkHostPropSpec));
        if (props == NULL) {
            free_host_type_spec_contents(&copy);
            return YK_ERR_OOM;
        }
        copy.prop_count = spec->prop_count;
        copy.props = props;
        for (uint32_t pi = 0u; pi < spec->prop_count; ++pi) {
            props[pi].name = dup_cstr(spec->props[pi].name);
            props[pi].type_sig = dup_cstr(spec->props[pi].type_sig);
            props[pi].is_writable = (uint8_t)(spec->props[pi].is_writable != 0u ? 1u : 0u);
            if (props[pi].name == NULL || props[pi].type_sig == NULL) {
                free_host_type_spec_contents(&copy);
                return YK_ERR_OOM;
            }
        }
    }
    if (spec->method_count > 0u) {
        YkHostMethodSpec* methods = (YkHostMethodSpec*)calloc(spec->method_count, sizeof(YkHostMethodSpec));
        if (methods == NULL) {
            free_host_type_spec_contents(&copy);
            return YK_ERR_OOM;
        }
        copy.method_count = spec->method_count;
        copy.methods = methods;
        for (uint32_t mi = 0u; mi < spec->method_count; ++mi) {
            char** pts = NULL;
            methods[mi].name = dup_cstr(spec->methods[mi].name);
            methods[mi].return_type = dup_cstr(spec->methods[mi].return_type);
            methods[mi].param_count = spec->methods[mi].param_count;
            if (methods[mi].name == NULL || methods[mi].return_type == NULL || !dup_cstr_array(spec->methods[mi].param_types, spec->methods[mi].param_count, &pts)) {
                free_host_type_spec_contents(&copy);
                return YK_ERR_OOM;
            }
            methods[mi].param_types = (const char* const*)pts;
        }
    }

    /* D1：所属模块已装载时立即与其契约核对（原绑定仍在注册表中，嵌套值类型按现有登记核对），失败不生效并保留原绑定 */
    YkStatus vst = validate_against_loaded_module(space, &copy);
    if (vst != YK_OK) {
        free_host_type_spec_contents(&copy);
        return vst;
    }
    for (uint32_t i = 0u; i < space->host_type_count; ++i) {
        if (strcmp(space->host_types[i].qualified_name, spec->qualified_name) == 0) {
            free_host_type_spec_contents(&space->host_types[i]);
            space->host_types[i] = copy;
            return YK_OK;
        }
    }
    if (space->host_type_count >= space->host_type_cap) {
        uint32_t new_cap = (space->host_type_cap == 0u) ? 16u : (space->host_type_cap * 2u);
        YkHostTypeSpec* grown = (YkHostTypeSpec*)realloc(space->host_types, sizeof(YkHostTypeSpec) * new_cap);
        if (grown == NULL) {
            free_host_type_spec_contents(&copy);
            ykrt_space_format_error(space, "out of memory expanding host type binding table for '%s'", spec->qualified_name);
            return YK_ERR_OOM;
        }
        space->host_types = grown;
        space->host_type_cap = new_cap;
    }
    space->host_types[space->host_type_count++] = copy;
    return YK_OK;
}

const char* ykrt_host_type_kind_name(uint8_t kind) {
    switch (kind) {
    case (uint8_t)YK_HOST_TYPE_STRUCT:
        return "struct";
    case (uint8_t)YK_HOST_TYPE_ENUM:
        return "enum";
    case (uint8_t)YK_HOST_TYPE_CLASS:
        return "class";
    case (uint8_t)YK_HOST_TYPE_INTERFACE:
        return "interface";
    default:
        return "unknown";
    }
}

int ykrt_qualified_name_targets_module(const char* qualified_name, const char* module_name) {
    if (qualified_name == NULL || module_name == NULL) {
        return 0;
    }
    const char* dot = strchr(qualified_name, '.');
    if (dot == NULL) {
        return 0;
    }
    size_t prefix_len = (size_t)(dot - qualified_name);
    return strlen(module_name) == prefix_len && memcmp(qualified_name, module_name, prefix_len) == 0;
}

const YkHostTypeSpec* ykrt_find_registered_host_type_spec(const YkSpace* space, const char* qname, size_t qlen) {
    if (space == NULL || qname == NULL || qlen == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < space->host_type_count; ++i) {
        const char* cur = space->host_types[i].qualified_name;
        if (cur != NULL && strlen(cur) == qlen && memcmp(cur, qname, qlen) == 0) {
            return &space->host_types[i];
        }
    }
    return NULL;
}

static YkStatus validate_one_host_type_spec(YkSpace* space, const YkContractScope* scope, const YkHostTypeSpec* spec, const YkTypeContractDesc* mt, const char* owner_mod, uint32_t depth);

typedef struct YkValueNominalCheck {
    YkSpace* space;
    const YkContractScope* scope;
    const char* context_kind;
    const char* context_name;
    uint32_t depth;
} YkValueNominalCheck;

/* 按值嵌入的公开 struct / enum 须已登记原始布局，并与模块契约逐项一致 */
static YkStatus check_value_nominal(void* ctx_ptr, const char* qname, size_t qlen) {
    const YkValueNominalCheck* ctx = (const YkValueNominalCheck*)ctx_ptr;
    YkSpace* space = ctx->space;
    const YkContractScope* scope = ctx->scope;
    const YkTypeContractDesc* mt = ykrt_find_type_contract_in_space_or_loading(space, scope->loading_mod, scope->loading_type_count, scope->loading_types, qname, qlen);
    if (mt == NULL || (mt->kind != (uint8_t)YK_HOST_TYPE_STRUCT && mt->kind != (uint8_t)YK_HOST_TYPE_ENUM)) {
        return YK_OK;
    }
    const YkHostTypeSpec* spec = ykrt_find_registered_host_type_spec(space, qname, qlen);
    if (spec == NULL || (spec->flags & YK_HOST_BIND_CONTRACT_ONLY) != 0u) {
        ykrt_space_format_error(space, "%s '%s' uses value %s '%.*s' without a registered raw layout YkHostTypeSpec (call yk_space_bind_type first)", ctx->context_kind, ctx->context_name, ykrt_host_type_kind_name(mt->kind), (int)qlen,
                                qname);
        return YK_ERR_BAD_MODULE;
    }
    const char* dot = (const char*)memchr(qname, '.', qlen);
    char owner_buf[128];
    size_t olen = (dot != NULL && (size_t)(dot - qname) < sizeof(owner_buf) - 1u) ? (size_t)(dot - qname) : 0u;
    memcpy(owner_buf, qname, olen);
    owner_buf[olen] = '\0';
    return validate_one_host_type_spec(space, scope, spec, mt, owner_buf, ctx->depth + 1u);
}

static YkStatus check_value_types_in_sig(YkSpace* space, const YkContractScope* scope, const char* context_kind, const char* context_name, const char* sig, size_t sig_len, uint32_t depth) {
    if (sig == NULL || sig_len == 0u || depth > 32u) {
        return YK_OK;
    }
    YkValueNominalCheck ctx = {space, scope, context_kind, context_name, depth};
    YkTypeSig ts;
    if (!ykrt_type_sig_parse(sig, sig_len, &ts))
        return YK_OK;
    return ykrt_type_sig_visit_value_nominals(&ts, &ts.nodes[0], check_value_nominal, &ctx);
}

YkStatus ykrt_host_types_check_value_node(YkSpace* space, const YkContractScope* scope, const char* kind, const char* name, const YkTypeSig* sig, const YkSigNode* node) {
    const YkContractScope empty = {NULL, 0u, NULL};
    YkValueNominalCheck ctx = {space, scope ? scope : &empty, kind, name, 0u};
    return ykrt_type_sig_visit_value_nominals(sig, node, check_value_nominal, &ctx);
}

YkStatus ykrt_host_types_check_value_sig(YkSpace* space, const YkContractScope* scope, const char* context_kind, const char* context_name, const char* sig, size_t sig_len) {
    static const YkContractScope empty = {NULL, 0u, NULL};
    return check_value_types_in_sig(space, scope != NULL ? scope : &empty, context_kind, context_name, sig, sig_len, 0u);
}

static YkStatus validate_one_host_type_spec(YkSpace* space, const YkContractScope* scope, const YkHostTypeSpec* spec, const YkTypeContractDesc* mt, const char* owner_mod, uint32_t depth) {
    if (depth > 32u) {
        return YK_OK;
    }
    if (mt == NULL) {
        ykrt_space_format_error(space, "host bound type '%s' was not found as a public non-generic type in module '%s'", spec->qualified_name, owner_mod != NULL ? owner_mod : "");
        return YK_ERR_BAD_MODULE;
    }
    if ((uint8_t)spec->kind != mt->kind) {
        ykrt_space_format_error(space, "host bound type '%s' kind mismatch: host registered %s, module '%s' declares %s", spec->qualified_name, ykrt_host_type_kind_name((uint8_t)spec->kind), owner_mod != NULL ? owner_mod : "",
                                ykrt_host_type_kind_name(mt->kind));
        return YK_ERR_BAD_MODULE;
    }

    if (spec->kind == YK_HOST_TYPE_STRUCT && (spec->flags & YK_HOST_BIND_CONTRACT_ONLY) == 0u) {
        if ((mt->flags & YK_HOST_TYPE_POD_VALUE) == 0u) {
            if ((mt->flags & YK_HOST_TYPE_HAS_INIT_BLOCK) != 0u) {
                ykrt_space_format_error(space, "struct '%s' has an init block and cannot be bound as a direct host struct", spec->qualified_name);
            } else if ((mt->flags & YK_HOST_TYPE_HAS_FIELD_DEFAULTS) != 0u) {
                ykrt_space_format_error(space, "struct '%s' has field default values and cannot be bound as a direct host struct", spec->qualified_name);
            } else if ((mt->flags & YK_HOST_TYPE_HAS_NON_PUBLIC_FIELDS) != 0u) {
                ykrt_space_format_error(space, "struct '%s' has non-public fields and cannot be bound as a direct host struct", spec->qualified_name);
            } else if ((mt->flags & YK_HOST_TYPE_HAS_NON_PUBLIC_CTOR) != 0u) {
                ykrt_space_format_error(space, "struct '%s' does not have a public direct value constructor and cannot be bound as a direct host struct", spec->qualified_name);
            } else if ((mt->flags & YK_HOST_TYPE_HAS_CUSTOM_ACCESSORS) != 0u) {
                ykrt_space_format_error(space, "struct '%s' has custom or delegated property accessors and cannot be bound as a direct host struct", spec->qualified_name);
            } else if ((mt->flags & YK_HOST_TYPE_HAS_GC_REFS) != 0u) {
                ykrt_space_format_error(space, "struct '%s' contains GC reference fields and cannot be bound as a direct host struct", spec->qualified_name);
            } else {
                ykrt_space_format_error(space, "struct '%s' contains a non-POD field type and cannot be bound as a direct host struct", spec->qualified_name);
            }
            return YK_ERR_BAD_MODULE;
        }
        if (spec->size != mt->size || spec->align != mt->align) {
            ykrt_space_format_error(space, "host struct '%s' layout mismatch: host size=%u align=%u, module size=%u align=%u", spec->qualified_name, (unsigned)spec->size, (unsigned)spec->align, (unsigned)mt->size, (unsigned)mt->align);
            return YK_ERR_BAD_MODULE;
        }
        if (spec->field_count != mt->field_count) {
            ykrt_space_format_error(space, "host struct '%s' field count mismatch: host has %u field(s), module has %u", spec->qualified_name, (unsigned)spec->field_count, (unsigned)mt->field_count);
            return YK_ERR_BAD_MODULE;
        }
        for (uint32_t fi = 0u; fi < mt->field_count; ++fi) {
            const YkHostFieldSpec* hf = &spec->fields[fi];
            const YkTypeFieldContractDesc* mf = &mt->fields[fi];
            if (strcmp(hf->name, mf->name) != 0) {
                ykrt_space_format_error(space, "host struct '%s' field #%u name mismatch: host has '%s', module has '%s'", spec->qualified_name, (unsigned)fi, hf->name, mf->name);
                return YK_ERR_BAD_MODULE;
            }
            if (!ykrt_type_sig_same_cstr(hf->type_sig, mf->type_sig)) {
                ykrt_space_format_error(space, "host struct '%s' field '%s' type mismatch: host has '%s', module has '%s'", spec->qualified_name, mf->name, hf->type_sig, mf->type_sig);
                return YK_ERR_BAD_MODULE;
            }
            if (hf->offset != mf->offset || hf->size != mf->size || hf->align != mf->align) {
                ykrt_space_format_error(space, "host struct '%s' field '%s' layout mismatch: host offset=%u size=%u align=%u, module offset=%u size=%u align=%u", spec->qualified_name, mf->name, (unsigned)hf->offset, (unsigned)hf->size,
                                        (unsigned)hf->align, (unsigned)mf->offset, (unsigned)mf->size, (unsigned)mf->align);
                return YK_ERR_BAD_MODULE;
            }
            YkStatus nst = check_value_types_in_sig(space, scope, "struct", spec->qualified_name, mf->type_sig, strlen(mf->type_sig), depth + 1u);
            if (nst != YK_OK) {
                return nst;
            }
        }
    } else if (spec->kind == YK_HOST_TYPE_ENUM && (spec->flags & YK_HOST_BIND_CONTRACT_ONLY) == 0u) {
        if ((mt->flags & YK_HOST_TYPE_HAS_GC_REFS) != 0u) {
            ykrt_space_format_error(space, "enum '%s' contains GC references in variant payloads and cannot be bound as a direct host enum", spec->qualified_name);
            return YK_ERR_BAD_MODULE;
        }
        if (spec->size != mt->size || spec->align != mt->align) {
            ykrt_space_format_error(space, "host enum '%s' layout mismatch: host size=%u align=%u, module size=%u align=%u", spec->qualified_name, (unsigned)spec->size, (unsigned)spec->align, (unsigned)mt->size, (unsigned)mt->align);
            return YK_ERR_BAD_MODULE;
        }
        if (spec->variant_count != mt->variant_count) {
            ykrt_space_format_error(space, "host enum '%s' variant count mismatch: host has %u variant(s), module has %u", spec->qualified_name, (unsigned)spec->variant_count, (unsigned)mt->variant_count);
            return YK_ERR_BAD_MODULE;
        }
        for (uint32_t vi = 0u; vi < mt->variant_count; ++vi) {
            const YkHostEnumVariantSpec* hv = &spec->variants[vi];
            const YkEnumVariantContractDesc* mv = &mt->variants[vi];
            if (strcmp(hv->name, mv->name) != 0) {
                ykrt_space_format_error(space, "host enum '%s' variant #%u name mismatch: host has '%s', module has '%s'", spec->qualified_name, (unsigned)vi, hv->name, mv->name);
                return YK_ERR_BAD_MODULE;
            }
            if (hv->ordinal != mv->ordinal) {
                ykrt_space_format_error(space, "host enum '%s' variant '%s' ordinal mismatch: host has %u, module has %u", spec->qualified_name, mv->name, (unsigned)hv->ordinal, (unsigned)mv->ordinal);
                return YK_ERR_BAD_MODULE;
            }
            if (hv->payload_field_count != mv->payload_field_count) {
                ykrt_space_format_error(space, "host enum '%s' variant '%s' payload field count mismatch: host has %u, module has %u", spec->qualified_name, mv->name, (unsigned)hv->payload_field_count, (unsigned)mv->payload_field_count);
                return YK_ERR_BAD_MODULE;
            }
            for (uint32_t pfi = 0u; pfi < mv->payload_field_count; ++pfi) {
                const YkHostFieldSpec* hf = &hv->payload_fields[pfi];
                const YkTypeFieldContractDesc* mf = &mv->payload_fields[pfi];
                if (strcmp(hf->name, mf->name) != 0) {
                    ykrt_space_format_error(space, "host enum '%s.%s' payload field #%u name mismatch: host has '%s', module has '%s'", spec->qualified_name, mv->name, (unsigned)pfi, hf->name, mf->name);
                    return YK_ERR_BAD_MODULE;
                }
                if (!ykrt_type_sig_same_cstr(hf->type_sig, mf->type_sig)) {
                    ykrt_space_format_error(space, "host enum '%s.%s' payload field '%s' type mismatch: host has '%s', module has '%s'", spec->qualified_name, mv->name, mf->name, hf->type_sig, mf->type_sig);
                    return YK_ERR_BAD_MODULE;
                }
                if (hf->offset != mf->offset || hf->size != mf->size || hf->align != mf->align) {
                    ykrt_space_format_error(space, "host enum '%s.%s' payload field '%s' layout mismatch: host offset=%u size=%u align=%u, module offset=%u size=%u align=%u", spec->qualified_name, mv->name, mf->name, (unsigned)hf->offset,
                                            (unsigned)hf->size, (unsigned)hf->align, (unsigned)mf->offset, (unsigned)mf->size, (unsigned)mf->align);
                    return YK_ERR_BAD_MODULE;
                }
                YkStatus nst = check_value_types_in_sig(space, scope, "enum", spec->qualified_name, mf->type_sig, strlen(mf->type_sig), depth + 1u);
                if (nst != YK_OK) {
                    return nst;
                }
            }
        }
    }

    for (uint32_t ci = 0u; ci < spec->ctor_count; ++ci) {
        const YkHostCtorSpec* hc = &spec->ctors[ci];
        int matched = 0;
        for (uint32_t mci = 0u; mci < mt->ctor_count; ++mci) {
            const YkTypeCtorContractDesc* mc = &mt->ctors[mci];
            if (hc->param_count != mc->param_count) {
                continue;
            }
            int params_eq = 1;
            for (uint32_t pi = 0u; pi < hc->param_count; ++pi) {
                if (!ykrt_type_sig_same_cstr(hc->param_types[pi], mc->param_type_sigs[pi])) {
                    params_eq = 0;
                    break;
                }
            }
            if (params_eq) {
                matched = 1;
                break;
            }
        }
        if (!matched) {
            ykrt_space_format_error(space, "host bound constructor #%u (%u parameter(s)) on '%s' does not match any public constructor in module '%s'", (unsigned)ci, (unsigned)hc->param_count, spec->qualified_name,
                                    owner_mod != NULL ? owner_mod : "");
            return YK_ERR_BAD_MODULE;
        }
    }

    for (uint32_t pi = 0u; pi < spec->prop_count; ++pi) {
        const YkHostPropSpec* hp = &spec->props[pi];
        const YkTypePropContractDesc* found_prop = NULL;
        for (uint32_t mpi = 0u; mpi < mt->prop_count; ++mpi) {
            if (strcmp(mt->props[mpi].name, hp->name) == 0) {
                found_prop = &mt->props[mpi];
                break;
            }
        }
        if (found_prop == NULL) {
            ykrt_space_format_error(space, "host bound property '%s.%s' was not found as a public property in module '%s'", spec->qualified_name, hp->name, owner_mod != NULL ? owner_mod : "");
            return YK_ERR_BAD_MODULE;
        }
        if (!ykrt_type_sig_same_cstr(hp->type_sig, found_prop->type_sig)) {
            ykrt_space_format_error(space, "host bound property '%s.%s' type mismatch: host bound '%s', module declares '%s'", spec->qualified_name, hp->name, hp->type_sig, found_prop->type_sig);
            return YK_ERR_BAD_MODULE;
        }
        if (hp->is_writable != 0u && found_prop->has_public_setter == 0u) {
            ykrt_space_format_error(space, "host bound property '%s.%s' as writable, but module declares it read-only ('val' or non-public setter)", spec->qualified_name, hp->name);
            return YK_ERR_BAD_MODULE;
        }
    }

    for (uint32_t mi = 0u; mi < spec->method_count; ++mi) {
        const YkHostMethodSpec* hm = &spec->methods[mi];
        int matched = 0;
        for (uint32_t mmi = 0u; mmi < mt->method_count; ++mmi) {
            const YkTypeMethodContractDesc* mm = &mt->methods[mmi];
            if (strcmp(hm->name, mm->name) != 0 || hm->param_count != mm->param_count || !ykrt_type_sig_same_cstr(hm->return_type, mm->ret_type_sig)) {
                continue;
            }
            int params_eq = 1;
            for (uint32_t pi = 0u; pi < hm->param_count; ++pi) {
                if (!ykrt_type_sig_same_cstr(hm->param_types[pi], mm->param_type_sigs[pi])) {
                    params_eq = 0;
                    break;
                }
            }
            if (params_eq) {
                matched = 1;
                break;
            }
        }
        if (!matched) {
            ykrt_space_format_error(space, "host bound method '%s.%s' does not match any public method signature in module '%s'", spec->qualified_name, hm->name, owner_mod != NULL ? owner_mod : "");
            return YK_ERR_BAD_MODULE;
        }
    }

    return YK_OK;
}

YkStatus ykrt_host_types_validate_module(YkSpace* space, const YkContractScope* scope) {
    for (uint32_t i = 0u; i < space->host_type_count; ++i) {
        const YkHostTypeSpec* spec = &space->host_types[i];
        if (!ykrt_qualified_name_targets_module(spec->qualified_name, scope->loading_mod)) {
            continue;
        }
        const YkTypeContractDesc* found_mt = NULL;
        for (uint32_t ti = 0u; scope->loading_types != NULL && ti < scope->loading_type_count; ++ti) {
            if (scope->loading_types[ti].qualified_name != NULL && strcmp(scope->loading_types[ti].qualified_name, spec->qualified_name) == 0) {
                found_mt = &scope->loading_types[ti];
                break;
            }
        }
        YkStatus tst = validate_one_host_type_spec(space, scope, spec, found_mt, scope->loading_mod, 0u);
        if (tst != YK_OK) {
            return tst;
        }
    }
    return YK_OK;
}

void ykrt_host_types_destroy_space(YkSpace* space) {
    if (space->host_types != NULL) {
        for (uint32_t i = 0u; i < space->host_type_count; ++i) {
            free_host_type_spec_contents(&space->host_types[i]);
        }
        free(space->host_types);
    }
    space->host_types = NULL;
    space->host_type_count = 0u;
    space->host_type_cap = 0u;
}
