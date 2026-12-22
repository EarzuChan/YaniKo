#include "batch7_common.hpp"
#include "batch7r_tests.h"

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
    std::string s = "namespace b7v\n\n" + decls + "\npublic fun make(): () -> Int {\n    val n = 10\n";
    s += "    return " + lambda + "\n}\n";
    s += "val held = make()\npublic fun read(): Int = held()\n";
    if (observe) {
        s += "val seen = held()\npublic fun observed(): Int = seen\n";
    }
    return s;
}

void runCase(const ViewCase& c) {
    for (bool observe : {true, false}) {
        std::string label = std::string("T04 ") + c.name + (observe ? " candidate" : " committed");
        YkSpace* sp = b7::newVmSpace();
        B7_REQUIRE(b7::loadVm(sp, "b7v", viewSrc(c.oldDecls, c.oldBody, false)) == YK_OK);
        if (c.callBefore) {
            B7_EXPECT(b7::callInt(sp, "b7v", "read") == c.before, label + " before");
        } else {
            B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
        }
        const std::string& nb = c.newBody.empty() ? c.oldBody : c.newBody;
        YkStatus st = b7::hotReplace(sp, "b7v", viewSrc(c.newDecls, nb, observe));
        if (c.expectReject) {
            B7_EXPECT(st == YK_ERR_BAD_MODULE, label + " rejected statically: " + b7::lastError(sp));
            if (c.callBefore) {
                B7_EXPECT(b7::callInt(sp, "b7v", "read") == c.before, label + " old version intact");
            }
        } else {
            B7_EXPECT(st == YK_OK, label + " replacement: " + b7::lastError(sp));
            if (observe) {
                B7_EXPECT(b7::callInt(sp, "b7v", "observed") == c.expected, label + " value seen during candidate init");
            }
            B7_REQUIRE(yk_gc_collect(sp) == YK_OK);
            B7_EXPECT(b7::callInt(sp, "b7v", "read") == c.expected, label + " value after commit");
        }
        B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

void runUnready() {
    std::string label = "T04 unready new state";
    YkSpace* sp = b7::newVmSpace();
    B7_REQUIRE(b7::loadVm(sp, "b7v", "namespace b7v\n\npublic fun read(): Int = 1\n") == YK_OK);
    YkStatus st = b7::hotReplace(sp, "b7v", "namespace b7v\n\npublic fun read(): Int = 2\nval a = getB()\nval b = 2\nfun getB(): Int = b\n");
    B7_EXPECT(st == YK_ERR_PANIC, label + " reading a not-yet-initialized new variable panics");
    B7_EXPECT(b7::lastError(sp).find("before initialization") != std::string::npos, label + " diagnostic: " + b7::lastError(sp));
    B7_EXPECT(b7::callInt(sp, "b7v", "read") == 1, label + " rollback keeps the old version");
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

/* 旧闭包写已删除的顶层变量：热替换 B 在预检阶段即拒绝且不执行候选初始化 */
void runDeletedWrite() {
    std::string label = "T04 deleted write";
    YkSpace* sp = b7::newVmSpace();
    const std::string oldSrc = viewSrc("var legacy: Int = 9\npublic fun peek(): Int = legacy\n", "{ legacy = legacy + n; legacy }", false);
    B7_REQUIRE(b7::loadVm(sp, "b7v", oldSrc) == YK_OK);
    YkStatus st = b7::hotReplace(sp, "b7v", viewSrc("public fun peek(): Int = 0\n", "{ 0 }", true));
    B7_EXPECT(st == YK_ERR_BAD_MODULE, label + " rejected statically before init: " + b7::lastError(sp));
    B7_EXPECT(b7::callInt(sp, "b7v", "peek") == 9, label + " old storage untouched");
    B7_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

} // namespace

int runBatch7rViewTests() {
    int before = b7::failures();
    const ViewCase cases[] = {
        {"deleted variable", "var legacy: Int = 9\n", "", "{ n + legacy }", "{ n }", 19, 19, true},
        {"deleted singleton (never initialized)", "object Box {\n    var v: Int = 5\n}\n", "", "{ n + Box.v }", "{ n }", 15, 15, true, false},
        {"deleted function", "fun gone(): Int = 15\n", "", "{ n + gone() }", "{ n }", 25, 25, true},
        {"incompatible function", "fun shape(): Int = 17\n", "fun shape(): Long = 1L\n", "{ n + shape() }", "{ n }", 27, 27, true},
        {"compatible function", "fun ver(): Int = 1\n", "fun ver(): Int = 2\n", "{ n + ver() }", "", 11, 12, false},
        {"shared variable", "var count: Int = 100\n", "var count: Int = 100\npublic fun bump(): Int {\n    count = count + 1\n    return count\n}\n", "{ n + count }", "", 110, 110, false},
    };
    for (const ViewCase& c : cases) {
        runCase(c);
    }
    runUnready();
    runDeletedWrite();
    int n = b7::failures() - before;
    std::cerr << "[batch7r] view failures: " << n << "\n";
    return n;
}
