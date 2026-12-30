#include "host_support.hpp"
#include "host_groups.h"

/*
 * T04 / B8-8 / B8-14：热替换 B 下删除变量、单例、函数或修改签名在预检阶段静态拒绝（与是否初始化及 GC 无关）；
 * 兼容替换在候选初始化与提交后按同一执行视图路由；读取未就绪新变量仍触发 panic 并回滚
 */

namespace {

struct ViewCase {
    const char* name;
    std::string oldDecls;
    std::string newDecls;
    std::string oldBody;
    std::string newBody;
    int32_t before;
    int32_t expected;
    bool expectReject;
    bool callBefore = true;
};

std::string viewSrc(const std::string& decls, const std::string& lambda, bool observe) {
    std::string s = "namespace host_v\n\n" + decls + "\npublic fun make(): () -> Int {\n    val n = 10\n";
    s += "    return " + lambda + "\n}\n";
    s += "internal val held = make()\npublic fun read(): Int = held()\n";
    if (observe) {
        s += "internal val seen = held()\npublic fun observed(): Int = seen\n";
    }
    return s;
}

void runCase(const ViewCase& c) {
    for (bool observe : {true, false}) {
        std::string label = std::string("T04 ") + c.name + (observe ? " candidate" : " committed");
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(hosttest::loadVm(sp, "host_v", viewSrc(c.oldDecls, c.oldBody, false)) == YK_OK);
        if (c.callBefore) {
            HOST_EXPECT(hosttest::callInt(sp, "host_v", "read") == c.before, label + " before");
        } else {
            HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
        }
        const std::string& nb = c.newBody.empty() ? c.oldBody : c.newBody;
        YkStatus st = hosttest::hotReplace(sp, "host_v", viewSrc(c.newDecls, nb, observe));
        if (c.expectReject) {
            HOST_EXPECT(st == YK_ERR_BAD_MODULE, label + " rejected statically: " + hosttest::lastError(sp));
            if (c.callBefore) {
                HOST_EXPECT(hosttest::callInt(sp, "host_v", "read") == c.before, label + " old version intact");
            }
        } else {
            HOST_EXPECT(st == YK_OK, label + " replacement: " + hosttest::lastError(sp));
            if (observe) {
                HOST_EXPECT(hosttest::callInt(sp, "host_v", "observed") == c.expected, label + " value seen during candidate init");
            }
            HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
            HOST_EXPECT(hosttest::callInt(sp, "host_v", "read") == c.expected, label + " value after commit");
        }
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void runUnready() {
    std::string label = "T04 unready new state";
    YkSpace* sp = hosttest::newVmSpace();
    HOST_REQUIRE(hosttest::loadVm(sp, "host_v", "namespace host_v\n\npublic fun read(): Int = 1\n") == YK_OK);
    YkStatus st = hosttest::hotReplace(sp, "host_v", "namespace host_v\n\npublic fun read(): Int = 2\ninternal val a = getB()\ninternal val b = 2\ninternal fun getB(): Int = b\n");
    HOST_EXPECT(st == YK_ERR_PANIC, label + " reading a not-yet-initialized new variable panics");
    HOST_EXPECT(hosttest::lastError(sp).find("before initialization") != std::string::npos, label + " diagnostic: " + hosttest::lastError(sp));
    HOST_EXPECT(hosttest::callInt(sp, "host_v", "read") == 1, label + " rollback keeps the old version");
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

/* 旧闭包写已删除的顶层变量：热替换 B 在预检阶段即拒绝且不执行候选初始化 */
void runDeletedWrite() {
    std::string label = "T04 deleted write";
    YkSpace* sp = hosttest::newVmSpace();
    const std::string oldSrc = viewSrc("internal var legacy: Int = 9\npublic fun peek(): Int = legacy\n", "{ legacy = legacy + n; legacy }", false);
    HOST_REQUIRE(hosttest::loadVm(sp, "host_v", oldSrc) == YK_OK);
    YkStatus st = hosttest::hotReplace(sp, "host_v", viewSrc("public fun peek(): Int = 0\n", "{ 0 }", true));
    HOST_EXPECT(st == YK_ERR_BAD_MODULE, label + " rejected statically before init: " + hosttest::lastError(sp));
    HOST_EXPECT(hosttest::callInt(sp, "host_v", "peek") == 9, label + " old storage untouched");
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

} // namespace

int runCandidateViewTests() {
    int before = hosttest::failures();
    const ViewCase cases[] = {
        {"deleted variable", "internal var legacy: Int = 9\n", "", "{ n + legacy }", "{ n }", 19, 19, true},
        {"deleted singleton (never initialized)", "internal object Box {\n    internal var v: Int = 5\n}\n", "", "{ n + Box.v }", "{ n }", 15, 15, true, false},
        {"deleted function", "internal fun gone(): Int = 15\n", "", "{ n + gone() }", "{ n }", 25, 25, true},
        {"incompatible function", "internal fun shape(): Int = 17\n", "internal fun shape(): Long = 1L\n", "{ n + shape() }", "{ n }", 27, 27, true},
        {"compatible function", "internal fun ver(): Int = 1\n", "internal fun ver(): Int = 2\n", "{ n + ver() }", "", 11, 12, false},
        {"shared variable", "internal var count: Int = 100\n", "internal var count: Int = 100\npublic fun bump(): Int {\n    count = count + 1\n    return count\n}\n", "{ n + count }", "", 110, 110, false},
    };
    for (const ViewCase& c : cases) {
        runCase(c);
    }
    runUnready();
    runDeletedWrite();
    int n = hosttest::failures() - before;
    std::cerr << "[host] view failures: " << n << "\n";
    return n;
}
