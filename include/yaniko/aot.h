#ifndef YANIKO_AOT_H
#define YANIKO_AOT_H

#include "yaniko/runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__clang__) || defined(__GNUC__)
#define YKRT_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define YKRT_NOINLINE __declspec(noinline)
#else
#define YKRT_NOINLINE
#endif

typedef enum YkTypeKind {
    YK_TYPE_UNIT = 0,
    YK_TYPE_BOOL = 1,
    YK_TYPE_I8 = 2,
    YK_TYPE_I16 = 3,
    YK_TYPE_I32 = 4,
    YK_TYPE_I64 = 5,
    YK_TYPE_U8 = 6,
    YK_TYPE_U16 = 7,
    YK_TYPE_U32 = 8,
    YK_TYPE_U64 = 9,
    YK_TYPE_F32 = 10,
    YK_TYPE_F64 = 11,
    YK_TYPE_CHAR = 12,
    YK_TYPE_STRING = 13,
    YK_TYPE_STRUCT = 14,
    YK_TYPE_ARRAY = 15,
    YK_TYPE_RANGE = 16,
    YK_TYPE_NATIVE_WRAPPER = 17,
    YK_TYPE_ANYREF = 18,
    YK_TYPE_INTERFACE = 19,
    YK_TYPE_CLASS = 20,
    YK_TYPE_ENUM = 21,
    YK_TYPE_ENUM_TAG = 22,
    YK_TYPE_NULLABLE_VALUE = 23,
    YK_TYPE_CLOSURE = 24,
    YK_TYPE_RAW_ARRAY = 25,
    YK_TYPE_HOST_CLOSURE_ENV = 26,
    YK_TYPE_CALLBACK_HANDLE = 27
} YkTypeKind;

/* 公共动态类型与根引用虚表槽位常量 */
#define YK_STRING_TYPE_ID 0x58B4B3ECD4EB6238ULL
#define YK_ANYREF_TYPE_ID 0x47C32D9C7E3804FAULL
#define YK_CLOSURE_TYPE_ID 0x594B5F434C4F5352ULL
#define YK_NATIVE_HANDLE_TYPE_ID 0x1D0D7DF0009F49D4ULL
#define YK_BASE_VSLOT_TO_STRING 0u
#define YK_BASE_VSLOT_HASH_CODE 1u
#define YK_BASE_VSLOT_EQUALS 2u
#define YK_BASE_VTABLE_COUNT 3u

/* 生成函数首参 YkSpace* 后紧跟所属装载实例号（空间内唯一，存活与退役期间不复用） */
typedef void (*YkModuleInitFn)(YkSpace* space, uint32_t inst_id, void* globals);
typedef void (*YkAotFuncFn)(YkSpace* space, uint32_t inst_id, void* args, void* ret);
typedef void (*YkClosureEntryFn)(YkSpace* space, void* env, void* vm_ctx, const void* args, void* ret);

typedef struct YkVMethodEntry {
    YkAotFuncFn aot_fn;
    uint32_t vm_func_idx;
    uint32_t keeps_receiver_local; // 实现未转交、捕获或返回 this，安全点可以仅检查本槽
} YkVMethodEntry;

typedef struct YkITableEntry {
    uint64_t iface_id;
    uint32_t method_count;
    uint32_t reserved;
    const YkVMethodEntry* methods;
} YkITableEntry;

typedef struct YkTypeDesc YkTypeDesc;

typedef struct YkGcSubField {
    uint32_t offset;
    uint32_t count;
    uint32_t stride;
    const YkTypeDesc* desc;
} YkGcSubField;

typedef struct YkEnumVariantGcDesc {
    uint32_t ref_offset_count;
    const uint32_t* ref_offsets;
    uint32_t sub_field_count;
    const YkGcSubField* sub_fields;
} YkEnumVariantGcDesc;

/* 运行时类型描述（GC、动态分派与类型元数据共用） */
struct YkTypeDesc {
    uint64_t type_id;
    const char* name;
    YkTypeKind kind;
    uint32_t size;
    uint32_t align;
    uint32_t ref_offset_count;
    const uint32_t* ref_offsets;
    uint32_t heap_size;
    uint32_t heap_align;
    uint32_t interface_count;
    const uint64_t* interface_ids;
    const YkVMethodEntry* base_vtable;
    uint32_t itable_count;
    const YkITableEntry* itable;
    void* vm_module;
    uint32_t sub_field_count;
    const YkGcSubField* sub_fields;
    uint32_t nullable_has_offset;
    uint32_t elem_stride;
    uint32_t array_len;
    const YkTypeDesc* elem_desc;
    uint32_t enum_variant_count;
    const YkEnumVariantGcDesc* enum_variants;
    uint64_t equality_key;
    uint32_t module_td_index;
    uint32_t aot_inst_id;
    /* 声明该类型的模块：下游特化的上游泛型类型记为上游模块，失败来源按声明归属判定（D9） */
    const char* decl_module;
    const char* projection_sig;
    /* 闭包等对象中的类型上下文槽，首项为数量，随后为各槽相对对象头的偏移。无槽时为 NULL */
    const uint32_t* context_offsets;
    uint64_t equality_param_mask;
};

/*
 * GC 堆对象头（16 字节）：desc_and_mark 的 bit 0 为 GC 标记，bit 1 与 bit 2 为对象状态位，其余位为 8 字节对齐的布局或具体类型绑定入口
 * 状态位：构造失败（D12，panic 回卷越过未完成的构造调用）与来源失败（D9，所属装载或热替换候选失败）
 */
#define YK_OBJ_FLAG_CTOR_FAILED ((uintptr_t)2u)
#define YK_OBJ_FLAG_SOURCE_FAILED ((uintptr_t)4u)
#define YK_OBJ_DESC_MASK (~(uintptr_t)7u)

typedef struct YkObjHeader {
    uintptr_t desc_and_mark;
    uintptr_t gc_link; /* 低位记录描述符入口是否为具体类型绑定 */
} YkObjHeader;

/* 不可变字符串对象（UTF-8 合法序列 + 末尾额外 '\0'） */
struct YkString {
    YkObjHeader header;
    uint32_t byte_len;
    char data[1];
};

/* 源码函数静态描述，供调用栈打印使用 */
typedef struct YkFuncInfo {
    const char* name;
    const char* file;
} YkFuncInfo;

typedef struct YkTypedRoot {
    void* ptr;
    const YkTypeDesc* desc;
} YkTypedRoot;

/* 统一调用栈帧（AOT 与解释器共用同一条空间调用链 `YkSpace::top_frame`，兼作 Shadow Stack） */
typedef struct YkFrame {
    struct YkFrame* prev;
    const YkFuncInfo* fn;
    int32_t line;
    uint32_t nroots;
    void** roots;
    uint32_t ntyped_roots;
    uint32_t inst_id;
    const YkTypedRoot* typed_roots;
} YkFrame;

typedef struct YkExportFuncDesc {
    const char* name;
    YkAotFuncFn entry;
    uint8_t ret_kind; /* YkValueKind */
    uint8_t is_suspend;
    uint32_t param_count;
    const char* symbol_key;
    uint64_t sig_hash;
    void* native_entry;
} YkExportFuncDesc;

typedef struct YkImportFuncDesc {
    const char* module_name;
    const char* symbol_key;
    uint64_t sig_hash;
    void* vm_thunk;
} YkImportFuncDesc;

typedef struct YkContractEntryDesc {
    const char* module_name;
    const char* key;
    uint64_t hash;
} YkContractEntryDesc;

typedef enum YkSingletonState {
    YK_SINGLETON_UNINIT = 0,
    YK_SINGLETON_INITIALIZING = 1,
    YK_SINGLETON_READY = 2,
    YK_SINGLETON_FAILED = 3
} YkSingletonState;

typedef struct YkSingletonSlot {
    void* instance;
    const char* name;
    uint8_t state;
} YkSingletonSlot;

typedef struct YkSingletonDesc {
    const char* name;
    YkAotFuncFn init_fn;
} YkSingletonDesc;

#define YK_MODULE_MAGIC 0x0D000721u

typedef struct YkModuleDesc YkModuleDesc;

typedef struct YkExternalImportDesc {
    const char* dll_name;
    const char* symbol_name;
} YkExternalImportDesc;

/* 模块只读宿主类型契约属性标志位 */
#define YK_HOST_TYPE_POD_VALUE (1u << 0)
#define YK_HOST_TYPE_HAS_GC_REFS (1u << 1)
#define YK_HOST_TYPE_HAS_INIT_BLOCK (1u << 2)
#define YK_HOST_TYPE_HAS_FIELD_DEFAULTS (1u << 3)
#define YK_HOST_TYPE_HAS_NON_PUBLIC_FIELDS (1u << 4)
#define YK_HOST_TYPE_HAS_NON_PUBLIC_CTOR (1u << 5)
#define YK_HOST_TYPE_HAS_CUSTOM_ACCESSORS (1u << 6)
#define YK_HOST_TYPE_HAS_NON_POD_FIELD (1u << 7)

typedef struct YkNativeReqDesc {
    const char* name;
    uint8_t is_val;
    uint8_t is_suspend;
    uint32_t param_count;
    const char* const* param_type_sigs;
    const char* ret_type_sig;
    const YkTypeDesc* suspend_result_gc;
} YkNativeReqDesc;

typedef struct YkTypeFieldContractDesc {
    const char* name;
    const char* type_sig;
    uint32_t offset;
    uint32_t size;
    uint32_t align;
    uint8_t is_mutable;
} YkTypeFieldContractDesc;

typedef struct YkEnumVariantContractDesc {
    const char* name;
    uint32_t ordinal;
    uint32_t payload_field_count;
    const YkTypeFieldContractDesc* payload_fields;
} YkEnumVariantContractDesc;

typedef enum YkGlobalState {
    YK_GLOBAL_UNINIT = 0,
    YK_GLOBAL_INITIALIZING = 1,
    YK_GLOBAL_READY = 2,
    YK_GLOBAL_FAILED = 3
} YkGlobalState;

typedef struct YkGlobalSlotDesc {
    const char* name;
    uint32_t byte_offset;
    uint32_t size;
    uint8_t is_native_val;
    uint8_t is_ref;
    uint8_t allows_null;
    const char* native_name;
    const char* type_sig;
    uint64_t ref_type_id;
} YkGlobalSlotDesc;

typedef struct YkTypeCtorContractDesc {
    uint32_t param_count;
    const char* const* param_type_sigs;
    const char* export_symbol_key;
    uint8_t has_hidden_context;
} YkTypeCtorContractDesc;

typedef struct YkTypePropContractDesc {
    const char* name;
    const char* type_sig;
    uint8_t has_public_setter;
    const char* getter_symbol_key;
    const char* setter_symbol_key;
    uint8_t getter_has_hidden_context;
    uint8_t setter_has_hidden_context;
} YkTypePropContractDesc;

typedef struct YkTypeMethodContractDesc {
    const char* name;
    uint32_t param_count;
    const char* const* param_type_sigs;
    const char* ret_type_sig;
    uint8_t is_mutating;
    const char* export_symbol_key;
    uint8_t has_hidden_context;
} YkTypeMethodContractDesc;

typedef struct YkTypeContractDesc {
    /* 普通类型使用完整限定名；公开泛型 class/interface 的声明键为“限定名/元数”，仅用于签名准入，不提供开放成员或构造入口 */
    const char* qualified_name;
    uint8_t kind;
    uint32_t flags;
    uint64_t type_id;
    uint32_t size;
    uint32_t align;
    uint64_t layout_hash;
    uint32_t field_count;
    const YkTypeFieldContractDesc* fields;
    uint32_t enum_payload_offset;
    uint32_t variant_count;
    const YkEnumVariantContractDesc* variants;
    uint32_t ctor_count;
    const YkTypeCtorContractDesc* ctors;
    uint32_t prop_count;
    const YkTypePropContractDesc* props;
    uint32_t method_count;
    const YkTypeMethodContractDesc* methods;
    const YkTypeDesc* value_gc_desc;
    const YkTypeDesc* array_type_desc;
} YkTypeContractDesc;

typedef struct YkValueArrayDesc {
    const char* elem_type_sig;
    const YkTypeDesc* array_type_desc;
} YkValueArrayDesc;

/* 顶层非泛型函数宿主解析与契约表项（visibility: 0=public, 1=internal 含 @PublishedApi, 2=private） */
typedef struct YkHostExportFuncDesc {
    const char* qualified_name;
    const char* short_name;
    uint8_t is_root_ns;
    uint8_t visibility;
    uint8_t has_hidden_context;
    uint8_t is_suspend;
    uint32_t param_count;
    const char* const* param_type_sigs;
    const char* ret_type_sig;
    const char* export_symbol_key;
    uint64_t sig_hash;
} YkHostExportFuncDesc;

/* 名义类型表示哈希哨兵：0 表示不参与核对，UINT64_MAX 表示逻辑契约未知/未证（仅允许冷装载，拒绝同空间重装与热替换） */
#define YK_TYPE_REP_UNPROVEN 0xFFFFFFFFFFFFFFFFULL

/* 模块引入的名义类型表示（D11）：type_id 为名义类型身份，rep_hash 覆盖字段、布局、嵌套值、枚举负载、GC 引用分布与接口约束，name 仅用于诊断 */
typedef struct YkTypeRepDesc {
    uint64_t type_id;
    uint64_t rep_hash;
    const char* name;
} YkTypeRepDesc;

/* 专用单元测试注册表入口描述（仅供 yk_space_call_test_entry 调用） */
typedef struct YkTestEntryDesc {
    const char* symbol;
    YkAotFuncFn entry;
} YkTestEntryDesc;

/* 恢复或清理仍要读取的模块状态。槽编号相对于执行入口所属的装载实例 */
typedef enum YkCoroReadKind {
    YK_CORO_READ_GLOBAL = 0,
    YK_CORO_READ_SINGLETON = 1,
    YK_CORO_READ_IMPORT = 2,
    YK_CORO_READ_MODULE = 3,
    YK_CORO_READ_DISPATCH = 4
} YkCoroReadKind;

typedef struct YkCoroRead {
    uint32_t index;
    uint8_t kind;
    uint16_t method;
    union {
        const YkTypeDesc* gc_type;
        uint64_t iface_id; // 仅 DISPATCH 使用，0 表示基础虚表
    };
} YkCoroRead;

/* 仅有读取依赖的可调用入口占表项。entry 是映像入口地址或 VM 函数编号 */
typedef struct YkCoroEntryReads {
    uintptr_t entry;
    uint32_t count;
    const YkCoroRead* reads;
} YkCoroEntryReads;

struct YkModuleDesc {
    uint32_t magic;
    uint32_t abi_version;
    const char* name;
    size_t globals_size;
    size_t globals_align;
    YkModuleInitFn init_fn;
    uint32_t func_count;
    const YkExportFuncDesc* funcs;
    uint32_t global_ref_count;
    const uint32_t* global_ref_offsets;
    uint32_t native_count;
    const YkNativeReqDesc* natives;
    uint32_t singleton_count;
    const YkSingletonDesc* singletons;
    uint32_t global_sub_field_count;
    const YkGcSubField* global_sub_fields;
    uint32_t external_count;
    const YkExternalImportDesc* externals;
    uint32_t dep_count;
    const char* const* dep_names;
    uint32_t import_func_count;
    const YkImportFuncDesc* import_funcs;
    uint32_t export_type_contract_count;
    const YkContractEntryDesc* export_type_contracts;
    uint32_t import_type_contract_count;
    const YkContractEntryDesc* import_type_contracts;
    uint32_t export_body_contract_count;
    const YkContractEntryDesc* export_body_contracts;
    uint32_t import_body_contract_count;
    const YkContractEntryDesc* import_body_contracts;
    uint32_t host_type_count;
    const YkTypeContractDesc* host_types;
    uint32_t global_slot_count;
    const YkGlobalSlotDesc* global_slots;
    uint32_t value_array_desc_count;
    const YkValueArrayDesc* value_array_descs;
    YkAotFuncFn main_entry;
    YkValueKind main_ret_kind;
    uint32_t main_is_suspend;
    uint32_t host_func_count;
    const YkHostExportFuncDesc* host_funcs;
    uint32_t test_entry_count;
    const YkTestEntryDesc* test_entries;
    uint32_t type_desc_count;
    const YkTypeDesc* const* type_descs;
    uint32_t type_rep_count;
    const YkTypeRepDesc* type_reps;
    uint32_t coro_entry_count;
    const YkCoroEntryReads* coro_entries;
};

/* 不透明宿主原生资源句柄对象（兼容内部 YkNativeWrapper 别名，共享唯一释放权） */
struct YkNativeHandle {
    YkObjHeader header;
    uint32_t id_hash;
    uint32_t reserved;
    uint64_t type_tag;
    void* native_ptr;
    YkFinalizerFn finalizer;
};

typedef YkNativeHandle YkNativeWrapper;

/* 闭包来源：AOT 闭包的 vm_ctx 存放所属装载实例号，VM 闭包的 vm_ctx 首成员为所属执行版本 */
#define YK_CLOSURE_ORIGIN_HOST 0u
#define YK_CLOSURE_ORIGIN_AOT 1u
#define YK_CLOSURE_ORIGIN_VM 2u

/* 闭包对象头（AOT 与 VM 共用） */
struct YkClosure {
    YkObjHeader header;
    uint32_t id_hash;
    uint32_t param_count;
    YkClosureEntryFn entry;
    void* env;
    void* vm_ctx;
    const char* type_sig;
    uint32_t origin;
    uint32_t aot_inst_id;
};

/* 跨模块导入槽：目标为 AOT 时填目标实例号，目标为 VM 时填导入方自身实例号（经转接函数进入 VM） */
typedef struct YkAotImportSlot {
    void* fn;
    uint32_t call_inst_id;
    uint32_t reserved;
} YkAotImportSlot;

/* 动态连续 GC 数组对象头（元素区紧随 data_offset 之后按 elem_align 平铺，与 runtime.h 的 YkArray 共用底层结构） */
struct YkArray {
    YkObjHeader header;
    uint32_t length;
    uint32_t data_offset;
};

typedef YkArray YkRawArray;

/* 内部按需类型见证（编译器与运行时内部 ABI，不暴露反射接口，零 GC 引用） */

typedef struct YkTypeContext {
    struct YkConcreteNode* node;
} YkTypeContext;

/* std.ffi 原生回调静态签名描述符（编译器在具体函数类型明确处静态生成，零运行期反射） */
#define YK_CALLBACK_MAX_PARAMS 24u
#define YK_CB_HFA_NONE 0u
#define YK_CB_HFA_F32 1u
#define YK_CB_HFA_F64 2u

typedef struct YkCallbackParamDesc {
    uint8_t kind;
    uint8_t hfa_kind;
    uint8_t hfa_count;
    uint8_t align;
    uint16_t size;
    uint16_t frame_offset;
} YkCallbackParamDesc;

typedef struct YkCallbackSigDesc {
    uint8_t param_count;
    uint8_t ret_kind;
    uint8_t ret_hfa_kind;
    uint8_t ret_hfa_count;
    uint8_t ret_align;
    uint8_t reserved;
    uint16_t ret_size;
    uint16_t args_frame_size;
    uint16_t args_frame_align;
    const YkCallbackParamDesc* params;
} YkCallbackSigDesc;

/* 两端共用的挂起点布局，普通函数没有续体 */
#define YK_CORO_MAX_ALIGN 4096u

typedef enum YkCoroSignal {
    YK_CORO_RETURNED = 1,
    YK_CORO_SUSPENDED = 2,
    YK_CORO_CANCELLING = 3,
    YK_CORO_PANIC = 4
} YkCoroSignal;

/* 值的物理布局和扫描方式由同一份 LIR 产生。纯值的 gc_type 为空 */
typedef struct YkCoroValue {
    uint32_t size;
    uint32_t align;
    const YkTypeDesc* gc_type;
} YkCoroValue;

typedef struct YkCoroSlot {
    uint32_t local;
    uint32_t offset;
    YkCoroValue value;
    uint32_t is_witness;
} YkCoroSlot;

typedef void (*YkCoroResumeFn)(YkSpace* space, uint32_t inst_id, uint32_t state, const void* payload, YkCoroSignal mode, void* ret);

typedef struct YkCoroFrameDesc {
    uint32_t function_id;
    uint32_t state;
    uint32_t payload_size;
    uint32_t payload_align;
    uint32_t slot_count;
    int32_t line;
    const YkCoroSlot* slots;
    /* 被等待表达式的返回槽，子级退出时直接写入父级的缓冲区 */
    uint32_t result_offset;
    YkCoroValue result;
    /* 本函数最终返回给父级或宿主的值，拼接续体时核对写入布局 */
    YkCoroValue return_value;
    uint32_t dependency_count;
    uint32_t read_count;
    const char* const* dependencies;
    const YkCoroRead* reads;
    YkCoroResumeFn resume;
    /* 同一挂起点复用源码位置，不在每次挂起时额外保存 */
    const YkFuncInfo* fn;
} YkCoroFrameDesc;

/* 原生模块映像（.ykn）装载握手时由 ykrt 注入的进程级运行时函数表 */
typedef struct YkRuntimeApi {
    uint32_t abi_version;
    uint32_t table_size;
    uint32_t reserved0;
    uint32_t reserved;
    const void* runtime_token;

    void* (*rt_memcpy)(void* dst, const void* src, size_t n);
    void* (*rt_memset)(void* dst, int ch, size_t n);
    double (*rt_fmod)(double x, double y);
    float (*rt_fmodf)(float x, float y);

    YkString* (*string_new)(YkSpace* space, const char* utf8, uint32_t byte_len);
    YkString* (*string_from_cstr)(YkSpace* space, const char* cstr);
    const char* (*string_data)(const YkString* str);
    uint32_t (*string_len)(const YkString* str);
    void (*panic)(YkSpace* space, const char* message);

    void* (*aot_alloc)(YkSpace* space, uint32_t inst_id, const YkTypeDesc* type_desc, size_t size);
    void* (*aot_alloc_context)(YkSpace* space, uint32_t inst_id, const YkTypeDesc* type_desc, size_t size, YkTypeContext arg);
    YkTypeContext (*type_context)(YkSpace* space, uint64_t target_type_id, const char* base_type_name, uint8_t allows_null);
    YkTypeContext (*compose_context)(YkSpace* space, uint64_t target_type_id, const char* template_sig, const YkTypeContext* args, uint32_t count);
    YkTypeContext (*owner_context)(YkSpace* space, const void* obj, uint64_t owner_type_id, uint32_t index);
    YkTypeContext (*project_context)(YkSpace* space, YkTypeContext parent, uint32_t index);
    void (*bind_context)(YkSpace* space, void* obj, YkTypeContext instance);
    YkTypeContext (*nullable_context)(YkSpace* space, YkTypeContext context);
    YkRawArray* (*aot_raw_array_new)(YkSpace* space, uint32_t inst_id, const YkTypeDesc* type_desc, int32_t length);
    int32_t (*raw_array_len)(const YkRawArray* arr);
    void* (*raw_array_data)(YkRawArray* arr);
    void (*raw_array_copy)(YkSpace* space, YkRawArray* dst, int32_t dst_off, const YkRawArray* src, int32_t src_off, int32_t count);
    void (*raw_array_clear)(YkSpace* space, YkRawArray* arr, int32_t off, int32_t count);
    YkNativeWrapper* (*native_wrapper_new)(YkSpace* space, void* native_ptr, YkFinalizerFn finalizer);
    void* (*native_wrapper_ptr)(const YkNativeWrapper* wrapper);
    YkString* (*string_concat)(YkSpace* space, const YkString* a, const YkString* b);
    int32_t (*string_equals)(const YkString* a, const YkString* b);
    int32_t (*string_hash)(const YkString* str);
    int32_t (*string_decode_next)(const YkString* str, uint32_t* cursor, uint32_t* out_codepoint);
    YkString* (*string_trim_indent)(YkSpace* space, const YkString* str);

    YkString* (*fmt_i32)(YkSpace* space, int32_t v);
    YkString* (*fmt_i64)(YkSpace* space, int64_t v);
    YkString* (*fmt_u32)(YkSpace* space, uint32_t v);
    YkString* (*fmt_u64)(YkSpace* space, uint64_t v);
    YkString* (*fmt_f32)(YkSpace* space, float v);
    YkString* (*fmt_f64)(YkSpace* space, double v);
    YkString* (*fmt_bool)(YkSpace* space, uint8_t v);
    YkString* (*fmt_char)(YkSpace* space, uint32_t codepoint);
    YkString* (*fmt_unit)(YkSpace* space);

    int8_t (*f64_to_i8)(double v);
    int16_t (*f64_to_i16)(double v);
    int32_t (*f64_to_i32)(double v);
    int64_t (*f64_to_i64)(double v);
    uint8_t (*f64_to_u8)(double v);
    uint16_t (*f64_to_u16)(double v);
    uint32_t (*f64_to_u32)(double v);
    uint64_t (*f64_to_u64)(double v);

    int32_t (*hash_f32)(float v);
    int32_t (*hash_f64)(double v);

    uint32_t (*char_from_i32)(YkSpace* space, int32_t code);
    uint32_t (*char_add_i32)(YkSpace* space, uint32_t ch, int32_t delta);
    uint32_t (*char_sub_i32)(YkSpace* space, uint32_t ch, int32_t delta);
    void (*bounds_check)(YkSpace* space, int32_t index, uint32_t size);

    YkClosure* (*aot_closure_new)(YkSpace* space, uint32_t inst_id, YkClosureEntryFn entry, void* env, uint32_t param_count, const char* type_sig);
    void (*closure_invoke)(YkSpace* space, YkClosure* closure, const void* args, void* ret);
    int32_t (*object_identity_hash)(YkSpace* space, void* obj);
    YkString* (*default_to_string)(YkSpace* space, void* obj);
    int32_t (*is_instance)(const void* obj, uint64_t target_type_id);
    void* (*check_cast)(YkSpace* space, void* obj, uint64_t target_type_id, const char* target_type_name);
    void* (*check_cast_nullable)(YkSpace* space, void* obj, uint64_t target_type_id, const char* target_type_name);
    int32_t (*is_instance_witness)(const void* obj, YkTypeContext witness, uint8_t site_nullable);
    void* (*check_cast_witness)(YkSpace* space, void* obj, YkTypeContext witness, uint8_t site_nullable);
    void* (*try_cast_witness)(const void* obj, YkTypeContext witness);
    const YkVMethodEntry* (*itable_lookup)(const YkObjHeader* obj, uint64_t iface_id, uint32_t slot_idx);
    void (*vcall)(YkSpace* space, void* obj, uint64_t iface_id, uint32_t slot_idx, void* args, void* ret);
    YkString* (*any_to_string)(YkSpace* space, void* obj);
    int32_t (*any_hash_code)(YkSpace* space, void* obj);
    uint8_t (*any_equals)(YkSpace* space, void* a, void* b);

    void (*panic_null_assertion)(YkSpace* space);
    void (*panic_cast)(YkSpace* space, const char* actual_type_name, const char* target_type_name);
    void (*panic_lateinit)(YkSpace* space, const char* prop_name);
    void (*panic_str)(YkSpace* space, const YkString* message);

    void* (*space_module_globals)(YkSpace* space, uint32_t inst_id);
    void* (*space_singleton_get)(YkSpace* space, uint32_t inst_id, uint32_t singleton_idx);
    void (*space_call_native)(YkSpace* space, uint32_t inst_id, uint32_t native_idx, void* args, void* ret);
    void* (*space_external_get)(YkSpace* space, uint32_t inst_id, uint32_t external_idx);
    const YkAotImportSlot* (*space_import_get)(YkSpace* space, uint32_t inst_id, uint32_t import_idx);
    void (*space_call_import_vm)(YkSpace* space, uint32_t inst_id, uint32_t import_idx, void* args, void* ret);
    void (*external_enter)(YkSpace* space);
    void (*external_leave)(YkSpace* space);
    const uint16_t* (*external_wstr_begin)(YkSpace* space, const YkString* str, uint16_t* stack_buf, uint32_t stack_cap, uint16_t** out_heap_buf);
    void (*external_wstr_end)(uint16_t* heap_buf);
    void (*call_native)(YkSpace* space, YkNativeFn fn, void* args, void* ret);
    void (*frame_push)(YkSpace* space, YkFrame* frame);
    void (*frame_pop)(YkSpace* space, YkFrame* frame);
    void (*check_stack_margin)(YkSpace* space, size_t needed_bytes);
    void (*space_global_begin_init)(YkSpace* space, uint32_t inst_id, uint32_t global_idx);
    void (*space_global_finish_init)(YkSpace* space, uint32_t inst_id, uint32_t global_idx);
    void (*space_global_check_ready)(YkSpace* space, uint32_t inst_id, uint32_t global_idx);
    void* (*callback_alloc)(YkSpace* space, YkClosure* closure, const YkCallbackSigDesc* sig, uint8_t try_mode);
    void (*ctor_enter)(YkSpace* space, void* obj);
    void (*ctor_leave)(YkSpace* space);
    void (*obj_guard_failed)(YkSpace* space, const void* obj, const char* member);
    YkCoroSignal (*coro_checkpoint)(YkSpace* space, uint32_t inst_id, const YkCoroFrameDesc* desc, void** payload);
} YkRuntimeApi;

typedef const YkModuleDesc* (*YkGetModuleDescFn)(const YkRuntimeApi* api);

/* 支持对象与生成 C 必须在链接时匹配，避免不兼容的握手代码进入映像 */
#define YK_AOT_IMAGE_DESC_INNER(version) ykc_image_module_desc_abi##version
#define YK_AOT_IMAGE_DESC(version) YK_AOT_IMAGE_DESC_INNER(version)

#ifdef YK_AOT_IMAGE

/* 零 Windows SDK / freestanding 映像编译模式下直接声明 memcpy / memset 原型（由 ykimage_support 提供转发） */
void* memcpy(void* dst, const void* src, size_t n);
void* memset(void* dst, int ch, size_t n);

extern YkRuntimeApi ykc_rt;

#define fmod (ykc_rt.rt_fmod)
#define fmodf (ykc_rt.rt_fmodf)

#define yk_string_new (ykc_rt.string_new)
#define yk_string_from_cstr (ykc_rt.string_from_cstr)
#define yk_string_data (ykc_rt.string_data)
#define yk_string_len (ykc_rt.string_len)

#define yk_aot_alloc (ykc_rt.aot_alloc)
#define yk_aot_alloc_context (ykc_rt.aot_alloc_context)
#define yk_type_context (ykc_rt.type_context)
#define yk_compose_context (ykc_rt.compose_context)
#define yk_owner_context (ykc_rt.owner_context)
#define yk_project_context (ykc_rt.project_context)
#define yk_bind_context (ykc_rt.bind_context)
#define yk_nullable_context (ykc_rt.nullable_context)
#define yk_aot_raw_array_new (ykc_rt.aot_raw_array_new)
#define yk_raw_array_len (ykc_rt.raw_array_len)
#define yk_raw_array_data (ykc_rt.raw_array_data)
#define yk_raw_array_copy (ykc_rt.raw_array_copy)
#define yk_raw_array_clear (ykc_rt.raw_array_clear)
#define yk_native_wrapper_new (ykc_rt.native_wrapper_new)
#define yk_native_wrapper_ptr (ykc_rt.native_wrapper_ptr)
#define yk_string_concat (ykc_rt.string_concat)
#define yk_string_equals (ykc_rt.string_equals)
#define yk_string_hash (ykc_rt.string_hash)
#define yk_string_decode_next (ykc_rt.string_decode_next)
#define yk_string_trim_indent (ykc_rt.string_trim_indent)

#define yk_fmt_i32 (ykc_rt.fmt_i32)
#define yk_fmt_i64 (ykc_rt.fmt_i64)
#define yk_fmt_u32 (ykc_rt.fmt_u32)
#define yk_fmt_u64 (ykc_rt.fmt_u64)
#define yk_fmt_f32 (ykc_rt.fmt_f32)
#define yk_fmt_f64 (ykc_rt.fmt_f64)
#define yk_fmt_bool (ykc_rt.fmt_bool)
#define yk_fmt_char (ykc_rt.fmt_char)
#define yk_fmt_unit (ykc_rt.fmt_unit)

#define yk_f64_to_i8 (ykc_rt.f64_to_i8)
#define yk_f64_to_i16 (ykc_rt.f64_to_i16)
#define yk_f64_to_i32 (ykc_rt.f64_to_i32)
#define yk_f64_to_i64 (ykc_rt.f64_to_i64)
#define yk_f64_to_u8 (ykc_rt.f64_to_u8)
#define yk_f64_to_u16 (ykc_rt.f64_to_u16)
#define yk_f64_to_u32 (ykc_rt.f64_to_u32)
#define yk_f64_to_u64 (ykc_rt.f64_to_u64)

#define yk_hash_f32 (ykc_rt.hash_f32)
#define yk_hash_f64 (ykc_rt.hash_f64)

#define yk_char_from_i32 (ykc_rt.char_from_i32)
#define yk_char_add_i32 (ykc_rt.char_add_i32)
#define yk_char_sub_i32 (ykc_rt.char_sub_i32)
#define yk_bounds_check (ykc_rt.bounds_check)

#define yk_aot_closure_new (ykc_rt.aot_closure_new)
#define yk_closure_invoke (ykc_rt.closure_invoke)
#define yk_object_identity_hash (ykc_rt.object_identity_hash)
#define yk_default_to_string (ykc_rt.default_to_string)
#define yk_is_instance (ykc_rt.is_instance)
#define yk_check_cast (ykc_rt.check_cast)
#define yk_check_cast_nullable (ykc_rt.check_cast_nullable)
#define yk_is_instance_witness (ykc_rt.is_instance_witness)
#define yk_check_cast_witness (ykc_rt.check_cast_witness)
#define yk_try_cast_witness (ykc_rt.try_cast_witness)
#define yk_itable_lookup (ykc_rt.itable_lookup)
#define yk_vcall (ykc_rt.vcall)
#define yk_any_to_string (ykc_rt.any_to_string)
#define yk_any_hash_code (ykc_rt.any_hash_code)
#define yk_any_equals (ykc_rt.any_equals)

#define yk_space_module_globals (ykc_rt.space_module_globals)
#define yk_space_singleton_get (ykc_rt.space_singleton_get)
#define yk_space_call_native (ykc_rt.space_call_native)
#define yk_space_external_get (ykc_rt.space_external_get)
#define yk_space_import_get (ykc_rt.space_import_get)
#define yk_space_call_import_vm (ykc_rt.space_call_import_vm)
#define yk_external_enter (ykc_rt.external_enter)
#define yk_external_leave (ykc_rt.external_leave)
#define yk_external_wstr_begin (ykc_rt.external_wstr_begin)
#define yk_external_wstr_end (ykc_rt.external_wstr_end)
#define yk_call_native (ykc_rt.call_native)
#define yk_frame_push (ykc_rt.frame_push)
#define yk_frame_pop (ykc_rt.frame_pop)
#define yk_check_stack_margin (ykc_rt.check_stack_margin)
#define yk_space_global_begin_init (ykc_rt.space_global_begin_init)
#define yk_space_global_finish_init (ykc_rt.space_global_finish_init)
#define yk_space_global_check_ready (ykc_rt.space_global_check_ready)
#define yk_callback_alloc (ykc_rt.callback_alloc)
#define yk_ctor_enter (ykc_rt.ctor_enter)
#define yk_ctor_leave (ykc_rt.ctor_leave)

#if defined(__cplusplus)
#define YK_AOT_NORETURN [[noreturn]]
#else
#define YK_AOT_NORETURN _Noreturn
#endif

static inline YK_AOT_NORETURN void ykc_rt_panic(YkSpace* space, const char* message) {
    ykc_rt.panic(space, message);
    for (;;) {
    }
}

static inline YK_AOT_NORETURN void ykc_rt_panic_str(YkSpace* space, const YkString* message) {
    ykc_rt.panic_str(space, message);
    for (;;) {
    }
}

static inline YK_AOT_NORETURN void ykc_rt_panic_null_assertion(YkSpace* space) {
    ykc_rt.panic_null_assertion(space);
    for (;;) {
    }
}

static inline YK_AOT_NORETURN void ykc_rt_panic_cast(YkSpace* space, const char* actual_type_name, const char* target_type_name) {
    ykc_rt.panic_cast(space, actual_type_name, target_type_name);
    for (;;) {
    }
}

static inline YK_AOT_NORETURN void ykc_rt_panic_lateinit(YkSpace* space, const char* prop_name) {
    ykc_rt.panic_lateinit(space, prop_name);
    for (;;) {
    }
}

#define yk_panic ykc_rt_panic
#define yk_panic_str ykc_rt_panic_str
#define yk_panic_null_assertion ykc_rt_panic_null_assertion
#define yk_panic_cast ykc_rt_panic_cast
#define yk_panic_lateinit ykc_rt_panic_lateinit

#else

/* 堆分配、原生包装对象与字符串运行时支持接口 */
void* yk_alloc(YkSpace* space, const YkTypeDesc* type_desc, size_t size);
YkRawArray* yk_raw_array_new(YkSpace* space, const YkTypeDesc* type_desc, int32_t length);
void* yk_aot_alloc(YkSpace* space, uint32_t inst_id, const YkTypeDesc* type_desc, size_t size);
void* yk_aot_alloc_context(YkSpace* space, uint32_t inst_id, const YkTypeDesc* type_desc, size_t size, YkTypeContext arg);
YkTypeContext yk_type_context(YkSpace* space, uint64_t target_type_id, const char* base_type_name, uint8_t allows_null);
YkTypeContext yk_compose_context(YkSpace* space, uint64_t target_type_id, const char* template_sig, const YkTypeContext* args, uint32_t count);
YkTypeContext yk_owner_context(YkSpace* space, const void* obj, uint64_t owner_type_id, uint32_t index);
YkTypeContext yk_project_context(YkSpace* space, YkTypeContext parent, uint32_t index);
void yk_bind_context(YkSpace* space, void* obj, YkTypeContext instance);
YkTypeContext yk_nullable_context(YkSpace* space, YkTypeContext context);
YkRawArray* yk_aot_raw_array_new(YkSpace* space, uint32_t inst_id, const YkTypeDesc* type_desc, int32_t length);
int32_t yk_raw_array_len(const YkRawArray* arr);
void* yk_raw_array_data(YkRawArray* arr);
void yk_raw_array_copy(YkSpace* space, YkRawArray* dst, int32_t dst_off, const YkRawArray* src, int32_t src_off, int32_t count);
void yk_raw_array_clear(YkSpace* space, YkRawArray* arr, int32_t off, int32_t count);
YkNativeWrapper* yk_native_wrapper_new(YkSpace* space, void* native_ptr, YkFinalizerFn finalizer);
void* yk_native_wrapper_ptr(const YkNativeWrapper* wrapper);
YkString* yk_string_concat(YkSpace* space, const YkString* a, const YkString* b);
int32_t yk_string_equals(const YkString* a, const YkString* b);
int32_t yk_string_hash(const YkString* str);
int32_t yk_string_decode_next(const YkString* str, uint32_t* cursor, uint32_t* out_codepoint);
YkString* yk_string_trim_indent(YkSpace* space, const YkString* str);

/* 数值与基础类型转字符串（VM 与 AOT 共用同一份实现以保证逐字节一致） */
YkString* yk_fmt_i32(YkSpace* space, int32_t v);
YkString* yk_fmt_i64(YkSpace* space, int64_t v);
YkString* yk_fmt_u32(YkSpace* space, uint32_t v);
YkString* yk_fmt_u64(YkSpace* space, uint64_t v);
YkString* yk_fmt_f32(YkSpace* space, float v);
YkString* yk_fmt_f64(YkSpace* space, double v);
YkString* yk_fmt_bool(YkSpace* space, uint8_t v);
YkString* yk_fmt_char(YkSpace* space, uint32_t codepoint);
YkString* yk_fmt_unit(YkSpace* space);

/* 浮点转整数饱和转换（向零取整并饱和到目标范围，NaN 得 0） */
int8_t yk_f64_to_i8(double v);
int16_t yk_f64_to_i16(double v);
int32_t yk_f64_to_i32(double v);
int64_t yk_f64_to_i64(double v);
uint8_t yk_f64_to_u8(double v);
uint16_t yk_f64_to_u16(double v);
uint32_t yk_f64_to_u32(double v);
uint64_t yk_f64_to_u64(double v);

/* 浮点哈希辅助（规范化 -0.0 与 NaN） */
int32_t yk_hash_f32(float v);
int32_t yk_hash_f64(double v);

/* Char 校验与运行时辅助接口 */
uint32_t yk_char_from_i32(YkSpace* space, int32_t code);
uint32_t yk_char_add_i32(YkSpace* space, uint32_t ch, int32_t delta);
uint32_t yk_char_sub_i32(YkSpace* space, uint32_t ch, int32_t delta);
void yk_bounds_check(YkSpace* space, int32_t index, uint32_t size);

/* 引用类型身份哈希、默认 toString 与动态分派、三期类型检查及四期闭包接口 */
YkClosure* yk_closure_new(YkSpace* space, YkClosureEntryFn entry, void* env, uint32_t param_count, const char* type_sig);
YkClosure* yk_aot_closure_new(YkSpace* space, uint32_t inst_id, YkClosureEntryFn entry, void* env, uint32_t param_count, const char* type_sig);
void yk_closure_invoke(YkSpace* space, YkClosure* closure, const void* args, void* ret);
int32_t yk_object_identity_hash(YkSpace* space, void* obj);
YkString* yk_default_to_string(YkSpace* space, void* obj);
int32_t yk_is_instance(const void* obj, uint64_t target_type_id);
void* yk_check_cast(YkSpace* space, void* obj, uint64_t target_type_id, const char* target_type_name);
void* yk_check_cast_nullable(YkSpace* space, void* obj, uint64_t target_type_id, const char* target_type_name);
int32_t yk_is_instance_witness(const void* obj, YkTypeContext witness, uint8_t site_nullable);
void* yk_check_cast_witness(YkSpace* space, void* obj, YkTypeContext witness, uint8_t site_nullable);
void* yk_try_cast_witness(const void* obj, YkTypeContext witness);
const YkVMethodEntry* yk_itable_lookup(const YkObjHeader* obj, uint64_t iface_id, uint32_t slot_idx);
void yk_vcall(YkSpace* space, void* obj, uint64_t iface_id, uint32_t slot_idx, void* args, void* ret);
YkString* yk_any_to_string(YkSpace* space, void* obj);
int32_t yk_any_hash_code(YkSpace* space, void* obj);
uint8_t yk_any_equals(YkSpace* space, void* a, void* b);

#if defined(__cplusplus)
[[noreturn]]
#else
_Noreturn
#endif
void yk_panic_null_assertion(YkSpace* space);

#if defined(__cplusplus)
[[noreturn]]
#else
_Noreturn
#endif
void yk_panic_cast(YkSpace* space, const char* actual_type_name, const char* target_type_name);

#if defined(__cplusplus)
[[noreturn]]
#else
_Noreturn
#endif
void yk_panic_lateinit(YkSpace* space, const char* prop_name);

/* AOT 与 VM 共同使用的底层运行时支持接口 */
void* yk_space_module_globals(YkSpace* space, uint32_t inst_id);
void* yk_space_singleton_get(YkSpace* space, uint32_t inst_id, uint32_t singleton_idx);
void yk_space_call_native(YkSpace* space, uint32_t inst_id, uint32_t native_idx, void* args, void* ret);
void* yk_space_external_get(YkSpace* space, uint32_t inst_id, uint32_t external_idx);
const YkAotImportSlot* yk_space_import_get(YkSpace* space, uint32_t inst_id, uint32_t import_idx);
void yk_space_call_import_vm(YkSpace* space, uint32_t inst_id, uint32_t import_idx, void* args, void* ret);
void yk_external_enter(YkSpace* space);
void yk_external_leave(YkSpace* space);
const uint16_t* yk_external_wstr_begin(YkSpace* space, const YkString* str, uint16_t* stack_buf, uint32_t stack_cap, uint16_t** out_heap_buf);
void yk_external_wstr_end(uint16_t* heap_buf);
void yk_call_native(YkSpace* space, YkNativeFn fn, void* args, void* ret);
void yk_frame_push(YkSpace* space, YkFrame* frame);
void yk_frame_pop(YkSpace* space, YkFrame* frame);
void yk_check_stack_margin(YkSpace* space, size_t needed_bytes);
void yk_space_global_begin_init(YkSpace* space, uint32_t inst_id, uint32_t global_idx);
void yk_space_global_finish_init(YkSpace* space, uint32_t inst_id, uint32_t global_idx);
void yk_space_global_check_ready(YkSpace* space, uint32_t inst_id, uint32_t global_idx);
void* yk_callback_alloc(YkSpace* space, YkClosure* closure, const YkCallbackSigDesc* sig, uint8_t try_mode);
/* 构造边界（D12）：构造分配或委托构造返回后登记对象，构造函数正常返回时撤下；panic 回卷越过登记时对象标记为构造失败 */
void yk_ctor_enter(YkSpace* space, void* obj);
void yk_ctor_leave(YkSpace* space);

#if defined(__cplusplus)
[[noreturn]]
#else
_Noreturn
#endif
void yk_panic_str(YkSpace* space, const YkString* message);

#endif

/*
 * 对象守卫失败：生成代码在成员入口与 inline 成员展开点核验构造与来源状态位，字段访问只核验构造状态位，VM 读取同一组位；
 * 状态位只在回卷或装载失败时设置，那时观察过该对象的帧都已退出，所以同一帧内已核验过的引用可以省略重复检查
 */
#ifdef YK_AOT_IMAGE
static inline YK_AOT_NORETURN void yk_obj_guard_failed(YkSpace* space, const void* obj, const char* member) {
    ykc_rt.obj_guard_failed(space, obj, member);
    for (;;) {
    }
}
#else
#if defined(__cplusplus)
[[noreturn]]
#else
_Noreturn
#endif
void yk_obj_guard_failed(YkSpace* space, const void* obj, const char* member);
#endif

#ifdef __cplusplus
}
#endif

#endif
