#ifndef YKRT_CORE_MODULE_INSTANCE_H
#define YKRT_CORE_MODULE_INSTANCE_H

#include "core/space_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 空间内一次 .ykn 装载的实例：映像只读共享，全局区、单例、导入表与类型描述符副本按实例独立 */
struct YkAotModuleInstance {
    uint32_t inst_id;
    uint8_t active;
    uint8_t failed;
    uint8_t reserved[2];
    uint32_t gc_epoch;
    YkLoadedImage* image;
    const YkModuleDesc* desc;
    char* module_name;
    void* globals;
    void* globals_alloc;
    uint8_t* global_states;
    YkBoundNative* natives;
    void** externals;
    YkAotImportSlot* imports;
    YkVmImportTarget* import_vm_targets;
    YkSingletonSlot* singletons;
    YkTypeDesc* type_descs;
    void* td_arena;
};

static inline YkAotModuleInstance* ykrt_aot_instance_at(const YkSpace* space, uint32_t inst_id) {
    return (space != NULL && inst_id != 0u && inst_id < space->aot_instance_cap) ? space->aot_instances[inst_id] : NULL;
}

/* 分配实例号与实例外壳并克隆类型描述符表（映像所有权在成功时转入实例） */
YkStatus ykrt_aot_instance_create(YkSpace* space, YkLoadedImage* image, YkAotModuleInstance** out_inst);
/* 阶段 ①/② 之前的外壳不可能被引用，可直接销毁 */
void ykrt_aot_instance_destroy(YkSpace* space, YkAotModuleInstance* inst);
void ykrt_aot_instance_activate(YkSpace* space, YkAotModuleInstance* inst);
/* 阶段 ②/③ 失败：撤出活跃表并永久隔离，状态访问一律 panic，物理释放等待可达性回收 */
void ykrt_aot_instance_fail(YkSpace* space, YkAotModuleInstance* inst);
YkAotModuleInstance* ykrt_aot_instance_find_active(const YkSpace* space, const char* module_name);
YkAotModuleInstance* ykrt_aot_instance_find_active_by_desc(const YkSpace* space, const YkModuleDesc* desc);
/* 把映像内静态描述符映射为实例副本（不属于该模块的描述符原样返回） */
const YkTypeDesc* ykrt_aot_instance_map_desc(const YkAotModuleInstance* inst, const YkTypeDesc* td);
#if defined(__cplusplus)
[[noreturn]]
#else
_Noreturn
#endif
void ykrt_aot_instance_panic_failed(YkSpace* space, const YkAotModuleInstance* inst, const char* singleton_name);

/* GC：追踪实例依赖的其他执行版本，并在清扫与清理队列排空后释放未标记的退役实例 */
void ykrt_aot_instance_trace(const YkAotModuleInstance* inst, YkVersionVisitFn ver_visitor, void* ctx);
void ykrt_aot_instances_release_unmarked(YkSpace* space, uint32_t epoch);
void ykrt_aot_instances_destroy_all(YkSpace* space);
uint32_t ykrt_aot_instance_retired_count(const YkSpace* space);

#ifdef __cplusplus
}
#endif

#endif
