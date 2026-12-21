#include "core/module_instance.h"
#include "core/space_internal.h"
#include "core/vm_bridge.h"

#include <stdio.h>

/*
 * 成员实例解析（S01）：类成员的代码按接收者对象所属的执行实例运行，与调用来自直接调用、
 * 接口或基础方法分派、属性访问器、成员引用闭包还是宿主成员入口无关；名义类型身份不受影响
 */

uint32_t yk_member_enter(YkSpace* space, uint32_t inst_id, const void* receiver) {
    const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)receiver);
    uint32_t owner = (td != NULL) ? td->aot_inst_id : 0u;
    if (owner == inst_id || owner == 0u) {
        return owner;
    }
    /* 同一映像的另一实例（例如失败装载留下的实例）：直接改用其实例号执行同一份代码 */
    const YkAotModuleInstance* own = ykrt_aot_instance_at(space, owner);
    const YkAotModuleInstance* cur = ykrt_aot_instance_at(space, inst_id);
    return (own != NULL && cur != NULL && own->desc == cur->desc) ? owner : 0u;
}

static _Noreturn void member_unavailable(YkSpace* space, const YkTypeDesc* td, const YkMemberKey* key) {
    char msg[384];
    snprintf(msg, sizeof(msg), "member '%s' is not available in the module instance that owns this '%s' object", (key != NULL && key->name != NULL) ? key->name : "<member>", (td != NULL && td->name != NULL) ? td->name : "<object>");
    yk_panic(space, msg);
}

void yk_member_forward(YkSpace* space, const void* receiver, const YkMemberKey* key, void* args, void* ret) {
    const YkTypeDesc* td = ykrt_obj_type_desc((const YkObjHeader*)receiver);
    if (td == NULL || key == NULL) {
        member_unavailable(space, td, key);
    }
    if (td->aot_inst_id != 0u) {
        for (uint32_t i = 0u; td->members != NULL && i < td->member_count; ++i) {
            const YkMemberEntry* e = &td->members[i];
            if (e->key_hash == key->key_hash && e->sig_hash == key->sig_hash && e->invoke != NULL) {
                e->invoke(space, td->aot_inst_id, args, ret);
                return;
            }
        }
        member_unavailable(space, td, key);
    }
    if (td->vm_module != NULL) {
        ykrt_vm_call_member(space, td->vm_module, key, args, ret);
        return;
    }
    member_unavailable(space, td, key);
}
