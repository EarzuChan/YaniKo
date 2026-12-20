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

} // namespace yk::dev
