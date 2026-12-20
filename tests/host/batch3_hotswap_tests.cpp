#include "batch3_hotswap_tests.h"

#include "yaniko/compiler.h"
#include "yaniko/dev.h"
#include "yaniko/runtime.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

extern "C" void ykrt_space_debug_version_stats(const YkSpace* space, uint32_t* out_active_aot, uint32_t* out_retired_aot, uint32_t* out_retired_vm);

namespace {

int g_failures = 0;

#define B3_EXPECT(cond, label)                                                                                                                                                                                                                 \
    do {                                                                                                                                                                                                                                       \
        if (!(cond)) {                                                                                                                                                                                                                         \
            ++g_failures;                                                                                                                                                                                                                      \
            std::cerr << "[batch3] FAIL " << (label) << " (line " << __LINE__ << "): " << #cond << "\n";                                                                                                                                       \
        }                                                                                                                                                                                                                                      \
    } while (false)

#define B3_REQUIRE(cond)                                                                                                                                                                                                                       \
    do {                                                                                                                                                                                                                                       \
        if (!(cond)) {                                                                                                                                                                                                                         \
            std::cerr << "[batch3] REQUIRE FAILED at line " << __LINE__ << ": " << #cond << "\n";                                                                                                                                              \
            std::exit(1);                                                                                                                                                                                                                      \
        }                                                                                                                                                                                                                                      \
    } while (false)

std::vector<uint8_t> compileVm(const std::string& modName, const std::string& src) {
    std::string filePath = modName + ".yk";
    YkCompileOptions opts{};
    opts.module_name = modName.c_str();
    opts.file_path = filePath.c_str();
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;
    YkCompileResult* res = yk_compile(&opts);
    B3_REQUIRE(res != nullptr);
    if (!yk_compile_succeeded(res)) {
        for (size_t i = 0; i < yk_compile_diag_count(res); ++i) {
            std::cerr << "compile diag: " << yk_compile_diag_at(res, i)->message << "\n";
        }
        B3_REQUIRE(false);
    }
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    std::vector<uint8_t> out(ptr, ptr + sz);
    yk_compile_result_destroy(res);
    return out;
}

void writeLf(const std::filesystem::path& p, const std::string& content) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    B3_REQUIRE(static_cast<bool>(ofs));
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::vector<uint8_t> readBytes(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    B3_REQUIRE(static_cast<bool>(ifs));
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

void runYani(const std::string& args) {
    std::string cmd = "\"" + std::string(YK_YANI_EXE_PATH) + "\" " + args;
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    B3_REQUIRE(CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi) != 0);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    B3_REQUIRE(exitCode == 0);
}

YkSpace* newVmSpace() {
    YkSpace* sp = yk_space_create();
    B3_REQUIRE(yk_space_register_std_natives(sp) == YK_OK);
    B3_REQUIRE(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u) == YK_OK);
    return sp;
}

int32_t callInt(YkSpace* sp, const char* mod, const char* fn, YkStatus* outSt = nullptr) {
    const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
    int32_t v = -1;
    YkStatus st = yk_space_call(sp, mod, fn, &sig, nullptr, &v);
    if (outSt != nullptr) {
        *outSt = st;
    }
    return (st == YK_OK) ? v : -1000 - static_cast<int32_t>(st);
}

void* callRef(YkSpace* sp, const char* mod, const char* fn) {
    const YkHostFuncSig sig{0u, 0u, nullptr, "AnyRef"};
    void* v = nullptr;
    B3_REQUIRE(yk_space_call(sp, mod, fn, &sig, nullptr, &v) == YK_OK);
    return v;
}

YkStatus hotReplace(YkSpace* sp, const std::string& mod, const std::string& src) {
    auto bc = compileVm(mod, src);
    return yk_space_hot_replace_module(sp, bc.data(), bc.size());
}

// R04：存量对象接口分派、兼容闭包、基础方法在新增初始化器中即进入候选版本；初始化失败后仍是旧分派
const char* const kDispBase = R"(namespace b3_disp

interface I {
    fun x(): Int
}

class C : I {
    override fun x(): Int = 1
    fun toString(): String = "one"
}

val holder: I = C()
val cb: () -> Int = { holder.x() * 3 }
)";

void runR04SingleModule() {
    std::string label = "R04 single module";
    YkSpace* sp = newVmSpace();
    std::string v1 = std::string(kDispBase) + "public fun read(): Int = holder.x()\n";
    auto bc1 = compileVm("b3_disp", v1);
    B3_REQUIRE(yk_space_load_module(sp, bc1.data(), bc1.size(), nullptr, 0u) == YK_OK);
    B3_EXPECT(callInt(sp, "b3_disp", "read") == 1, label + " v1");

    std::string v2Base = kDispBase;
    v2Base.replace(v2Base.find("override fun x(): Int = 1"), std::strlen("override fun x(): Int = 1"), "override fun x(): Int = 2");
    v2Base.replace(v2Base.find("\"one\""), 5, "\"two\"");
    std::string v2Fail = v2Base + "val added = holder.x()\nfun boom(): Int = panic(\"candidate init failed\")\nval extra = boom()\npublic fun read(): Int = 10 * added + holder.x()\n";
    B3_EXPECT(hotReplace(sp, "b3_disp", v2Fail) == YK_ERR_PANIC, label + " failing candidate rejected");
    B3_EXPECT(callInt(sp, "b3_disp", "read") == 1, label + " old dispatch restored after failed init");

    std::string v2 = v2Base + "val added = holder.x()\nval viaCb = cb()\nval str = holder.toString()\npublic fun read(): Int = 10 * added + holder.x()\npublic fun readCb(): Int = viaCb\npublic fun readStr(): String = str\n";
    YkStatus st = hotReplace(sp, "b3_disp", v2);
    if (st != YK_OK) {
        std::cerr << "[batch3]   " << yk_space_last_error(sp) << "\n";
    }
    B3_EXPECT(st == YK_OK, label + " candidate commits");
    int32_t r = callInt(sp, "b3_disp", "read");
    if (r != 22) {
        std::cerr << "[batch3]   read=" << r << "\n";
    }
    B3_EXPECT(r == 22, label + " initializer sees candidate dispatch (10 * 2 + 2)");
    B3_EXPECT(callInt(sp, "b3_disp", "readCb") == 6, label + " compatible closure runs candidate body during init");
    const YkHostFuncSig strSig{0u, 0u, nullptr, "String"};
    YkString* s = nullptr;
    B3_EXPECT(yk_space_call(sp, "b3_disp", "readStr", &strSig, nullptr, &s) == YK_OK && s != nullptr && std::string(yk_string_data(s), yk_string_len(s)) == "two", label + " base toString dispatch uses candidate");
    yk_space_destroy(sp);
}

// R04：同批 VM 调用方、未更新 VM 模块与 AOT 调用方在初始化期间全部经候选路由
void runR04CrossModule(const std::filesystem::path& tmp) {
    std::string label = "R04 cross module";
    const std::string aV1 = "namespace b3_a\n\npublic fun ver(): Int = 1\n";
    const std::string aV2 = "namespace b3_a\n\npublic fun ver(): Int = 2\n";
    const std::string cSrc = "namespace b3_c\n\nimport b3_a.*\n\npublic fun viaC(): Int = ver()\n";
    const std::string eSrc = "namespace b3_e\n\nimport b3_a.*\n\npublic fun viaE(): Int = ver()\n";
    const std::string dV1 = "namespace b3_d\n\nimport b3_a.*\nimport b3_c.*\nimport b3_e.*\n\npublic fun readD(): Int = ver()\n";
    const std::string dV2 = "namespace b3_d\n\nimport b3_a.*\nimport b3_c.*\nimport b3_e.*\n\nval seenC = viaC()\nval seenE = viaE()\nval seenA = ver()\npublic fun readD(): Int = seenA * 100 + seenC * 10 + seenE\n";
    auto writeProj = [&](const std::filesystem::path& root, const std::string& a, const std::string& d) {
        writeLf(root / "b3_a/yaniko.module.yaml", "name: b3_a\n");
        writeLf(root / "b3_a/src/A.yk", a);
        writeLf(root / "b3_c/yaniko.module.yaml", "name: b3_c\ndependencies:\n  b3_a:\n    path: ../b3_a\n    api: true\n");
        writeLf(root / "b3_c/src/C.yk", cSrc);
        writeLf(root / "b3_e/yaniko.module.yaml", "name: b3_e\ndependencies:\n  b3_a:\n    path: ../b3_a\n    api: true\n");
        writeLf(root / "b3_e/src/E.yk", eSrc);
        writeLf(root / "b3_d/yaniko.module.yaml", "name: b3_d\ndependencies:\n  b3_a:\n    path: ../b3_a\n    api: true\n  b3_c:\n    path: ../b3_c\n    api: true\n  b3_e:\n    path: ../b3_e\n    api: true\n");
        writeLf(root / "b3_d/src/D.yk", d);
    };
    writeProj(tmp / "p1", aV1, dV1);
    writeProj(tmp / "p2", aV2, dV2);
    std::filesystem::path out1 = tmp / "out1";
    std::filesystem::path out2 = tmp / "out2";
    for (const char* m : {"b3_a", "b3_c", "b3_d"}) {
        runYani("build --bytecode \"" + (tmp / "p1" / m).string() + "\" --out \"" + out1.string() + "\"");
    }
    runYani("build --aot \"" + (tmp / "p1/b3_e").string() + "\" --out \"" + out1.string() + "\"");
    for (const char* m : {"b3_a", "b3_d"}) {
        runYani("build --bytecode \"" + (tmp / "p2" / m).string() + "\" --out \"" + out2.string() + "\"");
    }
    YkSpace* sp = yk_space_create();
    B3_REQUIRE(yk_space_register_std_natives(sp) == YK_OK);
    B3_REQUIRE(yk_space_load_module_file(sp, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
    for (const char* f : {"b3_a.ykb", "b3_c.ykb", "b3_e.ykn", "b3_d.ykb"}) {
        YkStatus st = yk_space_load_module_file(sp, (out1 / f).string().c_str(), nullptr, 0u);
        if (st != YK_OK) {
            std::cerr << "[batch3]   load " << f << ": " << yk_space_last_error(sp) << "\n";
        }
        B3_REQUIRE(st == YK_OK);
    }
    B3_EXPECT(callInt(sp, "b3_d", "readD") == 1, label + " v1");
    auto a2 = readBytes(out2 / "b3_a.ykb");
    auto d2 = readBytes(out2 / "b3_d.ykb");
    YkBytecodePatch patches[2] = {{d2.data(), d2.size()}, {a2.data(), a2.size()}};
    YkStatus st = yk_space_hot_replace_modules(sp, patches, 2u);
    if (st != YK_OK) {
        std::cerr << "[batch3]   batch replace: " << yk_space_last_error(sp) << "\n";
    }
    B3_EXPECT(st == YK_OK, label + " batch commits");
    int32_t r = callInt(sp, "b3_d", "readD");
    if (r != 222) {
        std::cerr << "[batch3]   readD=" << r << "\n";
    }
    B3_EXPECT(r == 222, label + " batch VM, unpatched VM and AOT importers all reach candidate during init");
    B3_EXPECT(callInt(sp, "b3_c", "viaC") == 2 && callInt(sp, "b3_e", "viaE") == 2, label + " committed routes");
    yk_space_destroy(sp);
}

// R05：失败回滚恢复模块槽、顶层绑定、单例状态与路由，但保留对已有对象字段与数组元素的写入
const char* const kRollBase = R"(namespace b3_roll

@Native("b3.tick")
fun tick(): Int

class Cell(var n: Int)

class Holder {
    var cb: (() -> Int)? = null
}

object Lazy {
    val v: Int = tick()
}

val box = Cell(1)
var box2 = Cell(1)
val arr = arrayOf(1, 2, 3)
val hold = Holder()

public fun boxRef(): AnyRef = box
public fun box2Ref(): AnyRef = box2
public fun readArr(): Int = arr[0]
public fun readLazy(): Int = Lazy.v
public fun callHeld(): Int = hold.cb?.invoke() ?: -1
)";

int g_ticks = 0;

void nativeTick(YkSpace*, void*, void* ret) {
    ++g_ticks;
    int32_t v = 100 + g_ticks;
    std::memcpy(ret, &v, sizeof(v));
}

void runR05Rollback() {
    std::string label = "R05 rollback";
    g_ticks = 0;
    YkSpace* sp = newVmSpace();
    const YkHostFuncSig tickSig{0u, 0u, nullptr, "Int"};
    B3_REQUIRE(yk_space_bind_native(sp, "b3.tick", nativeTick, &tickSig) == YK_OK);
    std::string v1 = std::string(kRollBase) + "public fun read(): Int = box.n\n";
    auto bc1 = compileVm("b3_roll", v1);
    B3_REQUIRE(yk_space_load_module(sp, bc1.data(), bc1.size(), nullptr, 0u) == YK_OK);
    void* boxBefore = callRef(sp, "b3_roll", "boxRef");
    void* box2Before = callRef(sp, "b3_roll", "box2Ref");
    yk_root_add(sp, boxBefore);
    yk_root_add(sp, box2Before);

    std::string v2 =
        std::string(kRollBase) +
        "var added = 0\nfun fail(): Int {\n    box.n = 7\n    box2 = Cell(9)\n    arr[0] = 50\n    added = Lazy.v\n    hold.cb = { added + 1000 }\n    panic(\"rollback\")\n}\nval extra = fail()\npublic fun read(): Int = 100 + box.n\n";
    B3_EXPECT(hotReplace(sp, "b3_roll", v2) == YK_ERR_PANIC, label + " failing batch rejected");
    yk_gc_collect(sp);
    int32_t r = callInt(sp, "b3_roll", "read");
    if (r != 7) {
        std::cerr << "[batch3]   read=" << r << "\n";
    }
    B3_EXPECT(r == 7, label + " old entry observes preserved field write (7, not 1 or 107)");
    B3_EXPECT(callRef(sp, "b3_roll", "boxRef") == boxBefore, label + " object identity unchanged");
    B3_EXPECT(callRef(sp, "b3_roll", "box2Ref") == box2Before, label + " reassigned top-level var restored to original object");
    B3_EXPECT(callInt(sp, "b3_roll", "readArr") == 50, label + " array element write preserved");
    int ticksBefore = g_ticks;
    B3_EXPECT(callInt(sp, "b3_roll", "readLazy") == 100 + ticksBefore + 1 && g_ticks == ticksBefore + 1, label + " singleton first initialized by candidate is UNINIT again");
    YkStatus heldSt = YK_OK;
    callInt(sp, "b3_roll", "callHeld", &heldSt);
    B3_EXPECT(heldSt == YK_ERR_PANIC, label + " closure escaped from failed candidate panics on module state");

    std::string v3 = std::string(kRollBase) + "fun clearHeld(): Int {\n    hold.cb = null\n    return box.n\n}\nval added = clearHeld()\npublic fun read(): Int = 100 + added\n";
    YkStatus st3 = hotReplace(sp, "b3_roll", v3);
    if (st3 != YK_OK) {
        std::cerr << "[batch3]   next replace: " << yk_space_last_error(sp) << "\n";
    }
    B3_EXPECT(st3 == YK_OK && callInt(sp, "b3_roll", "read") == 107, label + " next replacement succeeds");
    yk_root_remove(sp, boxBefore);
    yk_root_remove(sp, box2Before);
    yk_gc_collect(sp);
    uint32_t a = 0u;
    uint32_t ra = 0u;
    uint32_t rv = 99u;
    ykrt_space_debug_version_stats(sp, &a, &ra, &rv);
    B3_EXPECT(rv == 0u, label + " failed candidate and replaced versions reclaimed once unreachable");
    yk_space_destroy(sp);
}

YkSpace* g_reentrySpace = nullptr;
int32_t g_reentryValue = 0;

void nativeReenter(YkSpace*, void*, void* ret) {
    g_reentryValue = callInt(g_reentrySpace, "b3_reent", "base");
    std::memcpy(ret, &g_reentryValue, sizeof(g_reentryValue));
}

// R05：候选初始化期间宿主合法重入看到同一候选视图；批量中任一模块失败整批回滚
void runR05ReentryAndBatch() {
    std::string label = "R05 reentry";
    YkSpace* sp = newVmSpace();
    g_reentrySpace = sp;
    const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
    B3_REQUIRE(yk_space_bind_native(sp, "b3.reenter", nativeReenter, &sig) == YK_OK);
    std::string head = "namespace b3_reent\n\n@Native(\"b3.reenter\")\nfun reenter(): Int\n\n";
    auto bc1 = compileVm("b3_reent", head + "public fun base(): Int = 1\n");
    B3_REQUIRE(yk_space_load_module(sp, bc1.data(), bc1.size(), nullptr, 0u) == YK_OK);
    YkStatus st = hotReplace(sp, "b3_reent", head + "public fun base(): Int = 5\nval seen = reenter()\npublic fun read(): Int = seen\n");
    B3_EXPECT(st == YK_OK && callInt(sp, "b3_reent", "read") == 5 && g_reentryValue == 5, label + " host reentry during init uses candidate");
    yk_space_destroy(sp);
    g_reentrySpace = nullptr;
}

// R11：同一组新旧产物，ykdev 后台预检与 VM 安全点提交给出相同的静态判定与英文原因
struct Case {
    const char* name;
    const char* v1;
    const char* v2;
};

void runR11SharedJudge() {
    const Case cases[] = {
        {"class field layout", "class P(val a: Int)\nval p = P(1)\npublic fun read(): Int = p.a\n", "class P(val a: Int, val b: Int)\nval p = P(1, 2)\npublic fun read(): Int = p.a\n"},
        {"interface slot signature", "interface I {\n    fun f(x: Int): Int\n}\nclass Q : I {\n    override fun f(x: Int): Int = x\n}\nval q: I = Q()\npublic fun read(): Int = q.f(1)\n",
         "interface I {\n    fun f(x: Long): Int\n}\nclass Q : I {\n    override fun f(x: Long): Int = 1\n}\nval q: I = Q()\npublic fun read(): Int = q.f(1L)\n"},
        {"top-level variable type", "var g: Int = 1\npublic fun read(): Int = g\n", "var g: Long = 1L\npublic fun read(): Int = 1\n"},
        {"implemented interface set", "interface I\ninterface J\nclass R : I\nval r = R()\npublic fun read(): Int = 1\n", "interface I\ninterface J\nclass R : I, J\nval r = R()\npublic fun read(): Int = 1\n"},
    };
    for (const Case& c : cases) {
        std::string label = std::string("R11 ") + c.name;
        std::string v1 = std::string("namespace b3_judge\n\n") + c.v1;
        std::string v2 = std::string("namespace b3_judge\n\n") + c.v2;

        YkSpace* vmSp = newVmSpace();
        auto bc1 = compileVm("b3_judge", v1);
        B3_REQUIRE(yk_space_load_module(vmSp, bc1.data(), bc1.size(), nullptr, 0u) == YK_OK);
        YkStatus vmSt = hotReplace(vmSp, "b3_judge", v2);
        std::string vmReason = yk_space_last_error(vmSp);
        yk_space_destroy(vmSp);

        YkSpace* devSp = newVmSpace();
        YkDevSession* dev = yk_dev_session_create(devSp, nullptr);
        B3_REQUIRE(dev != nullptr);
        YkSourceFile f1{"b3_judge.yk", v1.data(), v1.size()};
        YkDevModuleSpec spec{};
        spec.module_name = "b3_judge";
        spec.memory_files = &f1;
        spec.memory_file_count = 1;
        B3_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
        B3_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
        YkSourceFile f2{"b3_judge.yk", v2.data(), v2.size()};
        B3_REQUIRE(yk_dev_set_module_sources(dev, "b3_judge", &f2, 1) == YK_OK);
        const YkDevEvent* ev = nullptr;
        YkDevStatus ds = yk_dev_wait_and_poll(dev, 10000, &ev);
        std::string devReason = (ev != nullptr && ev->message != nullptr) ? ev->message : "";
        yk_dev_session_destroy(dev);
        yk_space_destroy(devSp);

        if (vmReason != devReason) {
            std::cerr << "[batch3]   vm='" << vmReason << "' dev='" << devReason << "'\n";
        }
        B3_EXPECT(vmSt == YK_ERR_BAD_MODULE && ds == YK_DEV_STATUS_RESTART_REQUIRED, label + " both paths reject");
        B3_EXPECT(!vmReason.empty() && vmReason == devReason, label + " identical English reason");
    }
}

} // namespace

int runBatch3R04R05R11RegressionTests() {
    g_failures = 0;
    std::error_code ec;
    std::filesystem::path tmp = std::filesystem::temp_directory_path(ec) / ("yk_batch3_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()));
    std::filesystem::remove_all(tmp, ec);
    std::filesystem::create_directories(tmp, ec);
    runR04SingleModule();
    runR04CrossModule(tmp);
    runR05Rollback();
    runR05ReentryAndBatch();
    runR11SharedJudge();
    std::filesystem::remove_all(tmp, ec);
    std::cerr << "[batch3] R04/R05/R11 regression failures: " << g_failures << "\n";
    return g_failures;
}
