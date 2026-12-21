#pragma once

#include "yaniko/dev.h"

#include <cstdint>

namespace yk::dev {

/* 仅供测试链接的确定性同步点：后台编译线程在不持有会话锁时调用，默认未安装（不属于公开 dev.h） */
struct DevTestHooks {
    void* user = nullptr;
    void (*beforeCompile)(void* user, uint64_t requestSeq) = nullptr;
    void (*beforePublish)(void* user, uint64_t requestSeq) = nullptr;
    void (*afterPublish)(void* user, uint64_t requestSeq, bool published) = nullptr;
};

void setDevTestHooks(YkDevSession* session, const DevTestHooks* hooks);

/* 仅供测试：等待后台没有进行中或待处理的工作；outConverged 报告此时最新保存是否已生效、已有对应候选或结果已交付（D4 不变式） */
bool waitDevSessionQuiescent(YkDevSession* session, uint32_t timeoutMs, bool* outConverged);

} // namespace yk::dev
