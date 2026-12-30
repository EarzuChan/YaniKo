#include "host_groups.h"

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

#define ROUTE_EXPECT(cond, label)                                                                                                                                                                                                              \
    do {                                                                                                                                                                                                                                       \
        if (!(cond)) {                                                                                                                                                                                                                         \
            ++g_failures;                                                                                                                                                                                                                      \
            std::cerr << "[hotswap_routing] FAIL " << (label) << " (line " << __LINE__ << "): " << #cond << "\n";                                                                                                                              \
        }                                                                                                                                                                                                                                      \
    } while (false)

#define ROUTE_REQUIRE(cond)                                                                                                                                                                                                                    \
    do {                                                                                                                                                                                                                                       \
        if (!(cond)) {                                                                                                                                                                                                                         \
            std::cerr << "[hotswap_routing] REQUIRE FAILED at line " << __LINE__ << ": " << #cond << "\n";                                                                                                                                     \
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
    ROUTE_REQUIRE(res != nullptr);
    if (!yk_compile_succeeded(res)) {
        for (size_t i = 0; i < yk_compile_diag_count(res); ++i) {
            std::cerr << "compile diag: " << yk_compile_diag_at(res, i)->message << "\n";
        }
        ROUTE_REQUIRE(false);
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
    ROUTE_REQUIRE(static_cast<bool>(ofs));
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::vector<uint8_t> readBytes(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    ROUTE_REQUIRE(static_cast<bool>(ifs));
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

void runYani(const std::string& args) {
    std::string cmd = "\"" + std::string(YK_YANI_EXE_PATH) + "\" " + args;
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    ROUTE_REQUIRE(CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi) != 0);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    ROUTE_REQUIRE(exitCode == 0);
}

YkSpace* newVmSpace() {
    YkSpace* sp = yk_space_create();
    ROUTE_REQUIRE(yk_space_register_std_natives(sp) == YK_OK);
    ROUTE_REQUIRE(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u) == YK_OK);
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
    ROUTE_REQUIRE(yk_space_call(sp, mod, fn, &sig, nullptr, &v) == YK_OK);
    return v;
}

YkStatus hotReplace(YkSpace* sp, const std::string& mod, const std::string& src) {
    auto bc = compileVm(mod, src);
    return yk_space_hot_replace_module(sp, bc.data(), bc.size());
}

// R04：存量对象接口分派、兼容闭包、基础方法在新增初始化器中即进入候选版本；初始化失败后仍是旧分派
const char* const kDispBase = R"(namespace route_disp

internal interface I {
    internal fun x(): Int
}

internal class C : I {
    internal override fun x(): Int = 1
    internal fun toString(): String = "one"
}

internal val holder: I = C()
internal val cb: () -> Int = { holder.x() * 3 }
)";

void runSingleModule() {
    std::string label = "R04 single module";
    YkSpace* sp = newVmSpace();
    std::string v1 = std::string(kDispBase) + "public fun read(): Int = holder.x()\n";
    auto bc1 = compileVm("route_disp", v1);
    ROUTE_REQUIRE(yk_space_load_module(sp, bc1.data(), bc1.size(), nullptr, 0u) == YK_OK);
    ROUTE_EXPECT(callInt(sp, "route_disp", "read") == 1, label + " v1");

    std::string v2Base = kDispBase;
    v2Base.replace(v2Base.find("override fun x(): Int = 1"), std::strlen("override fun x(): Int = 1"), "override fun x(): Int = 2");
    v2Base.replace(v2Base.find("\"one\""), 5, "\"two\"");
    std::string v2Fail = v2Base + "internal val added = holder.x()\ninternal fun boom(): Int = panic(\"candidate init failed\")\ninternal val extra = boom()\npublic fun read(): Int = 10 * added + holder.x()\n";
    ROUTE_EXPECT(hotReplace(sp, "route_disp", v2Fail) == YK_ERR_PANIC, label + " failing candidate rejected");
    ROUTE_EXPECT(callInt(sp, "route_disp", "read") == 1, label + " old dispatch restored after failed init");

    std::string v2 =
        v2Base + "internal val added = holder.x()\ninternal val viaCb = cb()\ninternal val str = holder.toString()\npublic fun read(): Int = 10 * added + holder.x()\npublic fun readCb(): Int = viaCb\npublic fun readStr(): String = str\n";
    YkStatus st = hotReplace(sp, "route_disp", v2);
    if (st != YK_OK) {
        std::cerr << "[hotswap_routing]   " << yk_space_last_error(sp) << "\n";
    }
    ROUTE_EXPECT(st == YK_OK, label + " candidate commits");
    int32_t r = callInt(sp, "route_disp", "read");
    if (r != 22) {
        std::cerr << "[hotswap_routing]   read=" << r << "\n";
    }
    ROUTE_EXPECT(r == 22, label + " initializer sees candidate dispatch (10 * 2 + 2)");
    ROUTE_EXPECT(callInt(sp, "route_disp", "readCb") == 6, label + " compatible closure runs candidate body during init");
    const YkHostFuncSig strSig{0u, 0u, nullptr, "String"};
    YkString* s = nullptr;
    ROUTE_EXPECT(yk_space_call(sp, "route_disp", "readStr", &strSig, nullptr, &s) == YK_OK && s != nullptr && std::string(yk_string_data(s), yk_string_len(s)) == "two", label + " base toString dispatch uses candidate");
    yk_space_destroy(sp);
}

// R04：同批 VM 调用方、未更新 VM 模块与 AOT 调用方在初始化期间全部经候选路由
void runCrossModule(const std::filesystem::path& tmp) {
    std::string label = "R04 cross module";
    const std::string aV1 = "namespace route_a\n\npublic fun ver(): Int = 1\n";
    const std::string aV2 = "namespace route_a\n\npublic fun ver(): Int = 2\n";
    const std::string cSrc = "namespace route_c\n\nimport route_a.*\n\npublic fun viaC(): Int = ver()\n";
    const std::string eSrc = "namespace route_e\n\nimport route_a.*\n\npublic fun viaE(): Int = ver()\n";
    const std::string dV1 = "namespace route_d\n\nimport route_a.*\nimport route_c.*\nimport route_e.*\n\npublic fun readD(): Int = ver()\n";
    const std::string dV2 =
        "namespace route_d\n\nimport route_a.*\nimport route_c.*\nimport route_e.*\n\ninternal val seenC = viaC()\ninternal val seenE = viaE()\ninternal val seenA = ver()\npublic fun readD(): Int = seenA * 100 + seenC * 10 + seenE\n";
    auto writeProj = [&](const std::filesystem::path& root, const std::string& a, const std::string& d) {
        writeLf(root / "route_a/yaniko.module.yaml", "name: route_a\n");
        writeLf(root / "route_a/src/A.yk", a);
        writeLf(root / "route_c/yaniko.module.yaml", "name: route_c\ndependencies:\n  route_a:\n    path: ../route_a\n    api: true\n");
        writeLf(root / "route_c/src/C.yk", cSrc);
        writeLf(root / "route_e/yaniko.module.yaml", "name: route_e\ndependencies:\n  route_a:\n    path: ../route_a\n    api: true\n");
        writeLf(root / "route_e/src/E.yk", eSrc);
        writeLf(root / "route_d/yaniko.module.yaml", "name: route_d\ndependencies:\n  route_a:\n    path: ../route_a\n    api: true\n  route_c:\n    path: ../route_c\n    api: true\n  route_e:\n    path: ../route_e\n    api: true\n");
        writeLf(root / "route_d/src/D.yk", d);
    };
    writeProj(tmp / "p1", aV1, dV1);
    writeProj(tmp / "p2", aV2, dV2);
    std::filesystem::path out1 = tmp / "out1";
    std::filesystem::path out2 = tmp / "out2";
    for (const char* m : {"route_a", "route_c", "route_d"}) {
        runYani("build --bytecode \"" + (tmp / "p1" / m).string() + "\" --out \"" + out1.string() + "\"");
    }
    runYani("build --aot \"" + (tmp / "p1/route_e").string() + "\" --out \"" + out1.string() + "\"");
    for (const char* m : {"route_a", "route_d"}) {
        runYani("build --bytecode \"" + (tmp / "p2" / m).string() + "\" --out \"" + out2.string() + "\"");
    }
    YkSpace* sp = yk_space_create();
    ROUTE_REQUIRE(yk_space_register_std_natives(sp) == YK_OK);
    ROUTE_REQUIRE(yk_space_load_module_file(sp, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
    for (const char* f : {"route_a.ykb", "route_c.ykb", "route_e.ykn", "route_d.ykb"}) {
        YkStatus st = yk_space_load_module_file(sp, (out1 / f).string().c_str(), nullptr, 0u);
        if (st != YK_OK) {
            std::cerr << "[hotswap_routing]   load " << f << ": " << yk_space_last_error(sp) << "\n";
        }
        ROUTE_REQUIRE(st == YK_OK);
    }
    ROUTE_EXPECT(callInt(sp, "route_d", "readD") == 1, label + " v1");
    auto a2 = readBytes(out2 / "route_a.ykb");
    auto d2 = readBytes(out2 / "route_d.ykb");
    YkBytecodePatch patches[2] = {{d2.data(), d2.size()}, {a2.data(), a2.size()}};
    YkStatus st = yk_space_hot_replace_modules(sp, patches, 2u);
    if (st != YK_OK) {
        std::cerr << "[hotswap_routing]   batch replace: " << yk_space_last_error(sp) << "\n";
    }
    ROUTE_EXPECT(st == YK_OK, label + " batch commits");
    int32_t r = callInt(sp, "route_d", "readD");
    if (r != 222) {
        std::cerr << "[hotswap_routing]   readD=" << r << "\n";
    }
    ROUTE_EXPECT(r == 222, label + " batch VM, unpatched VM and AOT importers all reach candidate during init");
    ROUTE_EXPECT(callInt(sp, "route_c", "viaC") == 2 && callInt(sp, "route_e", "viaE") == 2, label + " committed routes");
    yk_space_destroy(sp);
}

// R05：失败回滚恢复模块槽、顶层绑定、单例状态与路由，但保留对已有对象字段与数组元素的写入
const char* const kRollBase = R"(namespace route_roll

@Native("routing.tick")
internal fun tick(): Int

internal class Cell(internal var n: Int)

internal class Holder {
    internal var cb: (() -> Int)? = null
}

internal object Lazy {
    internal val v: Int = tick()
}

internal val box = Cell(1)
internal var box2 = Cell(1)
internal val arr = arrayOf(1, 2, 3)
internal val hold = Holder()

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

void runRollback() {
    std::string label = "R05 rollback";
    g_ticks = 0;
    YkSpace* sp = newVmSpace();
    const YkHostFuncSig tickSig{0u, 0u, nullptr, "Int"};
    ROUTE_REQUIRE(yk_space_bind_native(sp, "routing.tick", nativeTick, &tickSig) == YK_OK);
    std::string v1 = std::string(kRollBase) + "public fun read(): Int = box.n\n";
    auto bc1 = compileVm("route_roll", v1);
    ROUTE_REQUIRE(yk_space_load_module(sp, bc1.data(), bc1.size(), nullptr, 0u) == YK_OK);
    void* boxBefore = callRef(sp, "route_roll", "boxRef");
    void* box2Before = callRef(sp, "route_roll", "box2Ref");
    yk_root_add(sp, boxBefore);
    yk_root_add(sp, box2Before);

    std::string v2 = std::string(kRollBase) + "internal var added = 0\ninternal fun fail(): Int {\n    box.n = 7\n    box2 = Cell(9)\n    arr[0] = 50\n    added = Lazy.v\n    hold.cb = { added + 1000 }\n    "
                                              "panic(\"rollback\")\n}\ninternal val extra = fail()\npublic fun read(): Int = 100 + box.n\n";
    ROUTE_EXPECT(hotReplace(sp, "route_roll", v2) == YK_ERR_PANIC, label + " failing batch rejected");
    yk_gc_collect(sp);
    int32_t r = callInt(sp, "route_roll", "read");
    if (r != 7) {
        std::cerr << "[hotswap_routing]   read=" << r << "\n";
    }
    ROUTE_EXPECT(r == 7, label + " old entry observes preserved field write (7, not 1 or 107)");
    ROUTE_EXPECT(callRef(sp, "route_roll", "boxRef") == boxBefore, label + " object identity unchanged");
    ROUTE_EXPECT(callRef(sp, "route_roll", "box2Ref") == box2Before, label + " reassigned top-level var restored to original object");
    ROUTE_EXPECT(callInt(sp, "route_roll", "readArr") == 50, label + " array element write preserved");
    int ticksBefore = g_ticks;
    ROUTE_EXPECT(callInt(sp, "route_roll", "readLazy") == 100 + ticksBefore + 1 && g_ticks == ticksBefore + 1, label + " singleton first initialized by candidate is UNINIT again");
    YkStatus heldSt = YK_OK;
    callInt(sp, "route_roll", "callHeld", &heldSt);
    ROUTE_EXPECT(heldSt == YK_ERR_PANIC, label + " closure escaped from failed candidate panics on module state");

    std::string v3 = std::string(kRollBase) + "internal fun clearHeld(): Int {\n    hold.cb = null\n    return box.n\n}\ninternal val added = clearHeld()\npublic fun read(): Int = 100 + added\n";
    YkStatus st3 = hotReplace(sp, "route_roll", v3);
    if (st3 != YK_OK) {
        std::cerr << "[hotswap_routing]   next replace: " << yk_space_last_error(sp) << "\n";
    }
    ROUTE_EXPECT(st3 == YK_OK && callInt(sp, "route_roll", "read") == 107, label + " next replacement succeeds");
    yk_root_remove(sp, boxBefore);
    yk_root_remove(sp, box2Before);
    yk_gc_collect(sp);
    uint32_t a = 0u;
    uint32_t ra = 0u;
    uint32_t rv = 99u;
    ykrt_space_debug_version_stats(sp, &a, &ra, &rv);
    ROUTE_EXPECT(rv == 0u, label + " failed candidate and replaced versions reclaimed once unreachable");
    yk_space_destroy(sp);
}

YkSpace* g_reentrySpace = nullptr;
int32_t g_reentryValue = 0;

void nativeReenter(YkSpace*, void*, void* ret) {
    g_reentryValue = callInt(g_reentrySpace, "route_reent", "base");
    std::memcpy(ret, &g_reentryValue, sizeof(g_reentryValue));
}

// R05：候选初始化期间宿主合法重入看到同一候选视图；批量中任一模块失败整批回滚
void runReentryAndBatch() {
    std::string label = "R05 reentry";
    YkSpace* sp = newVmSpace();
    g_reentrySpace = sp;
    const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
    ROUTE_REQUIRE(yk_space_bind_native(sp, "routing.reenter", nativeReenter, &sig) == YK_OK);
    std::string head = "namespace route_reent\n\n@Native(\"routing.reenter\")\ninternal fun reenter(): Int\n\n";
    auto bc1 = compileVm("route_reent", head + "public fun base(): Int = 1\n");
    ROUTE_REQUIRE(yk_space_load_module(sp, bc1.data(), bc1.size(), nullptr, 0u) == YK_OK);
    YkStatus st = hotReplace(sp, "route_reent", head + "public fun base(): Int = 5\ninternal val seen = reenter()\npublic fun read(): Int = seen\n");
    ROUTE_EXPECT(st == YK_OK && callInt(sp, "route_reent", "read") == 5 && g_reentryValue == 5, label + " host reentry during init uses candidate");
    yk_space_destroy(sp);
    g_reentrySpace = nullptr;
}

// R11：同一组新旧产物，ykdev 后台预检与 VM 安全点提交给出相同的静态判定与英文原因
struct Case {
    const char* name;
    const char* v1;
    const char* v2;
};

void runSharedJudge() {
    const Case cases[] = {
        {"class field layout", "internal class P(internal val a: Int)\ninternal val p = P(1)\npublic fun read(): Int = p.a\n",
         "internal class P(internal val a: Int, internal val b: Int)\ninternal val p = P(1, 2)\npublic fun read(): Int = p.a\n"},
        {"interface slot signature", "internal interface I {\n    internal fun f(x: Int): Int\n}\ninternal class Q : I {\n    internal override fun f(x: Int): Int = x\n}\ninternal val q: I = Q()\npublic fun read(): Int = q.f(1)\n",
         "internal interface I {\n    internal fun f(x: Long): Int\n}\ninternal class Q : I {\n    internal override fun f(x: Long): Int = 1\n}\ninternal val q: I = Q()\npublic fun read(): Int = q.f(1L)\n"},
        {"top-level variable type", "internal var g: Int = 1\npublic fun read(): Int = g\n", "internal var g: Long = 1L\npublic fun read(): Int = 1\n"},
        {"implemented interface set", "internal interface I\ninternal interface J\ninternal class R : I\ninternal val r = R()\npublic fun read(): Int = 1\n",
         "internal interface I\ninternal interface J\ninternal class R : I, J\ninternal val r = R()\npublic fun read(): Int = 1\n"},
    };
    for (const Case& c : cases) {
        std::string label = std::string("R11 ") + c.name;
        std::string v1 = std::string("namespace route_judge\n\n") + c.v1;
        std::string v2 = std::string("namespace route_judge\n\n") + c.v2;

        YkSpace* vmSp = newVmSpace();
        auto bc1 = compileVm("route_judge", v1);
        ROUTE_REQUIRE(yk_space_load_module(vmSp, bc1.data(), bc1.size(), nullptr, 0u) == YK_OK);
        YkStatus vmSt = hotReplace(vmSp, "route_judge", v2);
        std::string vmReason = yk_space_last_error(vmSp);
        yk_space_destroy(vmSp);

        YkSpace* devSp = newVmSpace();
        YkDevSession* dev = yk_dev_session_create(devSp, nullptr);
        ROUTE_REQUIRE(dev != nullptr);
        YkSourceFile f1{"route_judge.yk", v1.data(), v1.size()};
        YkDevModuleSpec spec{};
        spec.module_name = "route_judge";
        spec.memory_files = &f1;
        spec.memory_file_count = 1;
        ROUTE_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
        ROUTE_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
        YkSourceFile f2{"route_judge.yk", v2.data(), v2.size()};
        ROUTE_REQUIRE(yk_dev_set_module_sources(dev, "route_judge", &f2, 1) == YK_OK);
        const YkDevEvent* ev = nullptr;
        YkDevStatus ds = yk_dev_wait_and_poll(dev, 10000, &ev);
        std::string devReason = (ev != nullptr && ev->message != nullptr) ? ev->message : "";
        yk_dev_session_destroy(dev);
        yk_space_destroy(devSp);

        if (vmReason != devReason) {
            std::cerr << "[hotswap_routing]   vm='" << vmReason << "' dev='" << devReason << "'\n";
        }
        ROUTE_EXPECT(vmSt == YK_ERR_BAD_MODULE && ds == YK_DEV_STATUS_RESTART_REQUIRED, label + " both paths reject");
        ROUTE_EXPECT(!vmReason.empty() && vmReason == devReason, label + " identical English reason");
    }
}

} // namespace

int runHotswapRoutingTests() {
    g_failures = 0;
    std::error_code ec;
    std::filesystem::path tmp = std::filesystem::temp_directory_path(ec) / ("yk_hotswap_routing_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()));
    std::filesystem::remove_all(tmp, ec);
    std::filesystem::create_directories(tmp, ec);
    runSingleModule();
    runCrossModule(tmp);
    runRollback();
    runReentryAndBatch();
    runSharedJudge();
    std::filesystem::remove_all(tmp, ec);
    std::cerr << "[hotswap_routing] R04/R05/R11 regression failures: " << g_failures << "\n";
    return g_failures;
}
