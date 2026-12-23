#include "backend/bytecode_emitter.hpp"
#include "core/dev_bridge.h"
#include "core/image_meta.h"
#include "core/yklib_format.h"
#include "frontend/hir_visit.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "frontend/plugin_host.hpp"
#include "frontend/sym_type.hpp"
#include "frontend/typechecker.hpp"
#include "lowering/lowering.hpp"
#include "test_framework.hpp"
#include "vm/vm_compat.h"
#include "vm/ykb_internal.h"
#include "yaniko/aot.h"
#include "yaniko/bind.hpp"
#include "yaniko/compiler.h"
#include "yaniko/dev.h"
#include "yaniko/plugin.h"
#include "yaniko/runtime.h"
#include "yk_std_sources.hpp"
#include "yklib_archive.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace yk;

extern "C" const YkPluginPass* yk_memory_context();

namespace {

namespace fs = std::filesystem;

static_assert(YK_RUNTIME_ABI_VERSION == 28u, "R13 keeps YK_RUNTIME_ABI_VERSION == 28 (AOT layout unchanged)");
static_assert(YK_BYTECODE_MAJOR_VERSION == 11u, "R14 transitive shared generic body update gate requires bytecode major version 11");
static_assert(YK_YKB_FORMAT_MAJOR == 11u && YK_YKB_FORMAT_MINOR == 0u, "R14 transitive shared generic body update gate requires .ykb format 11.0");
static_assert(sizeof(YkTypeWitness) == 24u, "YkTypeWitness must remain 24 bytes");

YkStatus m6Call0(YkSpace* sp, const char* mod, const char* fn, const char* retSig, void* ret) {
    const YkHostFuncSig sig{0u, 0u, nullptr, retSig};
    return yk_space_call(sp, mod, fn, &sig, nullptr, ret);
}

YkStatus m6Call(YkSpace* sp, const char* mod, const char* fn, std::initializer_list<const char*> params, const char* retSig, void* args, void* ret) {
    const YkHostFuncSig sig{0u, static_cast<uint32_t>(params.size()), params.size() > 0u ? params.begin() : nullptr, retSig};
    return yk_space_call(sp, mod, fn, &sig, args, ret);
}

struct ProcOut {
    int exitCode = -1;
    std::string out;
    std::string err;
};

void writeLfFile(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::string lf;
    lf.reserve(content.size());
    for (size_t i = 0; i < content.size(); ++i) {
        if (content[i] == '\r' && i + 1 < content.size() && content[i + 1] == '\n') {
            continue;
        }
        lf.push_back(content[i]);
    }
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    YK_ASSERT_TRUE(static_cast<bool>(ofs));
    ofs.write(lf.data(), static_cast<std::streamsize>(lf.size()));
}

ProcOut runCmdCapture(const std::wstring& cmdLine) {
    ProcOut res;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE outR = nullptr;
    HANDLE outW = nullptr;
    HANDLE errR = nullptr;
    HANDLE errW = nullptr;
    if (!CreatePipe(&outR, &outW, &sa, 0) || !CreatePipe(&errR, &errW, &sa, 0)) {
        return res;
    }
    SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(errR, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = outW;
    si.hStdError = errW;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmdLine;
    BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
    CloseHandle(outW);
    CloseHandle(errW);
    if (!ok) {
        CloseHandle(outR);
        CloseHandle(errR);
        return res;
    }

    auto drain = [](HANDLE h, std::string& dst) {
        char buf[4096];
        DWORD n = 0;
        while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n > 0) {
            dst.append(buf, n);
        }
    };
    std::thread tErr([&]() { drain(errR, res.err); });
    drain(outR, res.out);
    tErr.join();
    CloseHandle(outR);
    CloseHandle(errR);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    res.exitCode = static_cast<int>(code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return res;
}

struct TempDirGuard {
    fs::path dir;
    explicit TempDirGuard(const std::string& tag) {
        wchar_t tmpBuf[MAX_PATH];
        GetTempPathW(MAX_PATH, tmpBuf);
        dir = fs::path(tmpBuf) / ("yk_m6_" + tag + "_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()));
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir);
    }
    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

struct ParsedUnit {
    std::string moduleName;
    std::string filePath;
    bool isDep = false;
    bool isApiDep = true;
    AstModule ast;
};

HirModule checkWithStd(const std::string& modName, const std::string& primaryFile, const std::vector<std::tuple<std::string, std::string, bool, bool, std::string>>& units, DiagnosticEngine& diag) {
    std::vector<ParsedUnit> parsed;
    parsed.reserve(builtinStdSourceFiles().size() + units.size());
    for (const auto& ef : builtinStdSourceFiles()) {
        Lexer lex(std::string(ef.sourceUtf8, ef.sourceLen), diag);
        Parser par(lex.tokenize(), diag, true);
        parsed.push_back(ParsedUnit{"std", ef.filePath, true, true, par.parseModule()});
    }
    for (const auto& [m, path, isDep, isApi, src] : units) {
        Lexer lex(src, diag);
        Parser par(lex.tokenize(), diag);
        parsed.push_back(ParsedUnit{m, path, isDep, isApi, par.parseModule()});
    }
    std::vector<ModuleFileInput> inputs;
    inputs.reserve(parsed.size());
    for (const auto& pu : parsed) {
        inputs.push_back(ModuleFileInput{pu.moduleName, pu.filePath, pu.isDep, pu.isApiDep, &pu.ast});
    }
    TypeChecker checker(modName, primaryFile, diag);
    return checker.checkFiles(inputs);
}

size_t countLocalBodiesForTemplate(const HirModule& mod, const std::string& tmplName, bool includeDepTemplates = true) {
    size_t count = 0;
    for (const auto& t : mod.templates) {
        if (t.typeDeclaration || t.name != tmplName) {
            continue;
        }
        if (!includeDepTemplates && t.dependency) {
            continue;
        }
        for (uint32_t fid : t.instances) {
            if (fid < mod.functions.size() && mod.functions[fid].body != nullptr && !mod.functions[fid].isImported) {
                ++count;
            }
        }
    }
    return count;
}

} // namespace

YK_TEST(m6_1_cross_module_multihop_witness_sharing_and_cast_messages) {
    const std::string libaSrc = R"(
namespace liba

public interface Greeter {
    public fun greet(): String
}

public class Person(public val name: String) : Greeter {
    public override fun greet(): String = name
}

public class Other

public fun <T> isInst(x: AnyRef?): Boolean = x is T
public fun <T> isNotInst(x: AnyRef?): Boolean = x !is T
public fun <T> castInst(x: AnyRef?): T = x as T
public fun <T> tryCastInst(x: AnyRef?): T? = x as? T
public fun <T> whenInst(x: AnyRef?): Int = when (x) {
    is T -> 11
    else -> 22
}
public fun <T> checkSiteNullable(x: AnyRef?): Boolean = x is T?
public fun <T> castSiteNullable(x: AnyRef?): T? = x as T?
public fun <T> checkOnFinal(p: Person): Boolean = p is T
public fun <T> isListInst(xs: List<String>): Boolean = xs is T
public fun <T> castListInst(xs: List<String>): T = xs as T

public class Holder {
    public fun <U> matchMethod(x: AnyRef?): Boolean = x is U
    public fun <U> castMethod(x: AnyRef?): U = x as U
}

public class SharedBox<T>(public val item: T) {
    public fun <U> matchWithBox(x: AnyRef?): Boolean = x is U
}

public class SpecClassBox<T>(public val item: AnyRef?) {
    public fun checkClassParam(): Boolean = item is T
}
)";

    const std::string libbSrc = R"(
namespace libb
import liba.*

public fun <T> hopCheck(x: AnyRef?): Boolean = isInst<T>(x)
public fun <T> hopForwardNullable(x: AnyRef?): Boolean = isInst<T?>(x)
public fun <T> hopCastNullable(x: AnyRef?): T? = castInst<T?>(x)
)";

    const std::string appSrc = R"(
import liba.*
import libb.*

fun main(): Int {
    var score = 0
    if (hopCheck<String>("abc")) score += 1
    if (!hopCheck<String>(null)) score += 1
    if (hopCheck<String?>(null)) score += 1
    if (hopForwardNullable<String>(null)) score += 1
    if (hopForwardNullable<String?>(null)) score += 1
    if (hopCastNullable<String?>(null) == null) score += 1
    if (hopCastNullable<String>("ok") == "ok") score += 1
    if (isNotInst<String>(Other())) score += 1
    if (tryCastInst<Greeter>(Person("ada"))?.greet() == "ada") score += 1
    if (tryCastInst<Greeter>(Other()) == null) score += 1
    if (whenInst<Greeter>(Person("grace")) == 11) score += 1
    if (whenInst<Greeter>(Other()) == 22) score += 1
    if (checkSiteNullable<Person>(null)) score += 1
    if (castSiteNullable<Person>(null) == null) score += 1
    if (!checkOnFinal<Other>(Person("x"))) score += 1
    if (checkOnFinal<Greeter>(Person("x"))) score += 1

    val h = Holder()
    if (h.matchMethod<Greeter>(Person("m")) && h.castMethod<String>("hm") == "hm") score += 1
    val sb = SharedBox<String>("box")
    if (sb.matchWithBox<Person>(Person("sb"))) score += 1

    val cb1 = SpecClassBox<String>("str")
    val cb2 = SpecClassBox<Person>("str")
    if (cb1.checkClassParam() && !cb2.checkClassParam()) score += 1

    val listRef: List<String> = arrayListOf("u", "v", "w")
    if (isListInst<ArrayList<String>>(listRef) && castListInst<ArrayList<String>>(listRef).size == 3) score += 1

    return score
}
)";

    // 1. 核对三模块 HIR 实例归属与见证槽数量：liba 与 libb 仅各导出 1 份共享实现，app 中 0 份引用克隆
    {
        DiagnosticEngine diagA("LibA.yk");
        auto modA = checkWithStd("liba", "LibA.yk", {{"liba", "LibA.yk", false, true, libaSrc}}, diagA);
        if (diagA.hasErrors()) {
            throw test::TestFailure(diagA.items().front().message);
        }
        for (const char* fnName : {"isInst", "isNotInst", "castInst", "tryCastInst", "whenInst", "checkSiteNullable", "castSiteNullable", "checkOnFinal", "isListInst", "castListInst", "matchMethod", "castMethod", "matchWithBox"}) {
            YK_ASSERT_EQ(countLocalBodiesForTemplate(modA, fnName, false), 1u);
            bool checkedSlot = false;
            for (const auto& t : modA.templates) {
                if (!t.typeDeclaration && !t.dependency && t.name == fnName) {
                    YK_ASSERT_EQ(t.instances.size(), 1u);
                    const auto& fn = modA.functions[t.instances[0]];
                    YK_ASSERT_TRUE(fn.isExported);
                    YK_ASSERT_EQ(fn.witnessSlots.size(), 1u);
                    YK_ASSERT_EQ(fn.witnessSlots[0].logicalTypeParamIndex, 0u);
                    checkedSlot = true;
                }
            }
            YK_ASSERT_TRUE(checkedSlot);
        }

        DiagnosticEngine diagB("LibB.yk");
        auto modB = checkWithStd("libb", "LibB.yk", {{"liba", "LibA.yk", true, true, libaSrc}, {"libb", "LibB.yk", false, true, libbSrc}}, diagB);
        if (diagB.hasErrors()) {
            throw test::TestFailure(diagB.items().front().message);
        }
        for (const char* fnName : {"hopCheck", "hopForwardNullable", "hopCastNullable"}) {
            YK_ASSERT_EQ(countLocalBodiesForTemplate(modB, fnName, false), 1u);
        }
        YK_ASSERT_EQ(countLocalBodiesForTemplate(modB, "isInst", true), 0u);
        YK_ASSERT_EQ(countLocalBodiesForTemplate(modB, "castInst", true), 0u);

        DiagnosticEngine diagApp("Main.yk");
        auto modApp = checkWithStd("app", "Main.yk", {{"liba", "LibA.yk", true, true, libaSrc}, {"libb", "LibB.yk", true, true, libbSrc}, {"app", "Main.yk", false, true, appSrc}}, diagApp);
        if (diagApp.hasErrors()) {
            throw test::TestFailure(diagApp.items().front().message);
        }
        for (const char* fnName : {"isInst", "isNotInst", "castInst", "tryCastInst", "whenInst", "checkSiteNullable", "castSiteNullable", "checkOnFinal", "isListInst", "castListInst", "matchMethod", "castMethod", "matchWithBox", "hopCheck",
                                   "hopForwardNullable", "hopCastNullable"}) {
            YK_ASSERT_EQ(countLocalBodiesForTemplate(modApp, fnName, true), 0u);
        }
        // SpecClassBox<T> 的类级类型参数保持特化（B8-1 第 5 点）
        size_t specBoxChecks = 0;
        for (const auto& fn : modApp.functions) {
            if (fn.name.find("SpecClassBox$") != std::string::npos && fn.name.find(".checkClassParam") != std::string::npos && fn.body != nullptr) {
                ++specBoxChecks;
            }
        }
        YK_ASSERT_EQ(specBoxChecks, 2u);
    }

    // 2. 构建 .ykb 与 .ykn 并在 yani-host 中验证跨模块混合运行及失败转换诊断（绝不产生 String??）
    TempDirGuard tmp("multihop");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";
    fs::path hostExe = binDir / "yani-host.exe";
    fs::path stdYkb = fs::path(YK_STD_YKB_PATH);

    writeLfFile(tmp.dir / "liba/yaniko.module.yaml", "name: liba\n");
    writeLfFile(tmp.dir / "liba/src/LibA.yk", libaSrc);
    writeLfFile(tmp.dir / "libb/yaniko.module.yaml", "name: libb\ndependencies:\n  liba:\n    path: ../liba\n    api: true\n");
    writeLfFile(tmp.dir / "libb/src/LibB.yk", libbSrc);
    writeLfFile(tmp.dir / "app/yaniko.module.yaml", "name: app\ndependencies:\n  libb:\n    path: ../libb\n");
    writeLfFile(tmp.dir / "app/src/Main.yk", appSrc);

    fs::path outDir = tmp.dir / "out";
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);

    const wchar_t* exts[] = {L".ykb", L".ykn"};
    for (const wchar_t* extA : exts) {
        for (const wchar_t* extB : exts) {
            for (const wchar_t* extApp : exts) {
                std::wstring cmd =
                    L"\"" + hostExe.wstring() + L"\" \"" + stdYkb.wstring() + L"\" \"" + (outDir / "liba").wstring() + extA + L"\" \"" + (outDir / "libb").wstring() + extB + L"\" \"" + (outDir / "app").wstring() + extApp + L"\"";
                ProcOut r = runCmdCapture(cmd);
                YK_ASSERT_EQ(r.exitCode, 20);
            }
        }
    }

    // 验证 T = String? 再派生 T? 时转换失败报错为 'String?' 而非 'String??'
    const std::string failSrc = R"(
import liba.*
import libb.*

fun main(): Int {
    val bad = hopCastNullable<String?>(Other())
    return if (bad == null) 0 else 1
}
)";
    writeLfFile(tmp.dir / "app/src/Main.yk", failSrc);
    fs::path failOut = tmp.dir / "fail_out";
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + failOut.wstring() + L"\"").exitCode, 0);
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + failOut.wstring() + L"\"").exitCode, 0);

    for (const wchar_t* ext : exts) {
        std::wstring cmd = L"\"" + hostExe.wstring() + L"\" \"" + stdYkb.wstring() + L"\" \"" + (failOut / "liba").wstring() + ext + L"\" \"" + (failOut / "libb").wstring() + ext + L"\" \"" + (failOut / "app").wstring() + ext + L"\"";
        ProcOut r = runCmdCapture(cmd);
        YK_ASSERT_EQ(r.exitCode, 102);
        YK_ASSERT_CONTAINS(r.err, "cannot cast 'Other' to 'String?'");
        YK_ASSERT_TRUE(r.err.find("String??") == std::string::npos);
    }
}

YK_TEST(m6_1_plugin_hidden_context_and_type_witness_coexistence) {
    const std::string libaSrc = R"(
namespace liba

public annotation class Trace
public var traceAcc: Int = 0
public fun context(): Int = 5
public fun enter(v: Int) {
    traceAcc += v
}
public fun leave(v: Int) {
    traceAcc += v * 2
}

@Trace
public fun <T> tracedMatch(x: AnyRef?, bonus: Int = 3): Int = if (x is T) (100 + bonus) else bonus

@Trace
public fun <T> tracedCast(x: AnyRef?): T = x as T
)";

    const std::string appSrc = R"(
import liba.*

class BoxItem

@Trace
fun <U> appForward(x: AnyRef?): Int {
    val fnRef: (AnyRef?) -> String? = ::tracedCast
    val lam = { v: AnyRef? -> tracedMatch<U?>(v) }
    val s = fnRef("ok")
    val base = if (s == "ok") tracedMatch<U>(x) else 0
    return base + lam(null)
}

fun main(): Int {
    val r1 = appForward<BoxItem>(BoxItem())
    val r2 = tracedMatch<String>("hi", 7)
    return r1 + r2 + traceAcc
}
)";

    TempDirGuard tmp("plugin_witness");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";
    fs::path hostExe = binDir / "yani-host.exe";
    fs::path stdYkb = fs::path(YK_STD_YKB_PATH);
    std::wstring pluginFlag = L"--plugin=" + (binDir / "yk_plugin_context.dll").wstring();

    writeLfFile(tmp.dir / "liba/yaniko.module.yaml", "name: liba\n");
    writeLfFile(tmp.dir / "liba/src/LibA.yk", libaSrc);
    writeLfFile(tmp.dir / "app/yaniko.module.yaml", "name: app\ndependencies:\n  liba:\n    path: ../liba\n");
    writeLfFile(tmp.dir / "app/src/Main.yk", appSrc);

    fs::path outDir = tmp.dir / "out";
    ProcOut b1 = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + pluginFlag + L"\" \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + outDir.wstring() + L"\"");
    if (b1.exitCode != 0) {
        throw test::TestFailure("bytecode plugin build failed: " + b1.err);
    }
    ProcOut b2 = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + pluginFlag + L"\" \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + outDir.wstring() + L"\"");
    if (b2.exitCode != 0) {
        throw test::TestFailure("aot plugin build failed: " + b2.err);
    }

    // 计算期望值：
    // r1 = appForward<BoxItem>(BoxItem()):
    //   appForward 1 次追踪 (+15)
    //   fnRef("ok") -> tracedCast 1 次追踪 (+15)
    //   tracedMatch<BoxItem>(BoxItem()) 默认参数 bonus=3 -> 103 (+15)
    //   lam(null) -> tracedMatch<BoxItem?>(null) 默认参数 bonus=3 -> 103 (+15)
    //   r1 = 206, traceAcc = 60
    // r2 = tracedMatch<String>("hi", 7) -> 107 (+15), traceAcc = 75
    // 总和 = 206 + 107 + 75 = 388
    const wchar_t* exts[] = {L".ykb", L".ykn"};
    for (const wchar_t* extA : exts) {
        for (const wchar_t* extApp : exts) {
            std::wstring cmd = L"\"" + hostExe.wstring() + L"\" \"" + stdYkb.wstring() + L"\" \"" + (outDir / "liba").wstring() + extA + L"\" \"" + (outDir / "app").wstring() + extApp + L"\"";
            ProcOut r = runCmdCapture(cmd);
            YK_ASSERT_EQ(r.exitCode, 388);
        }
    }
}

YK_TEST(m6_1_overload_divergence_compound_fallback_and_static_checks) {
    const std::string src = R"(
class Alpha
class Beta

fun pick(x: AnyRef): Int = 10
fun pick(x: String): Int = 40

fun <T : AnyRef> checkAndPick(x: T, probe: AnyRef?): Int = (if (probe is T) 1 else 0) + pick(x)

fun <U> castTarget(x: List<String>): U = x as U
fun <T> forwardCompound(xs: List<T>): ArrayList<T> = xs as ArrayList<T>

fun main(): Int {
    val a = checkAndPick(Alpha(), Alpha())
    val b = checkAndPick(Beta(), Alpha())
    val s = checkAndPick("str", "str")
    val l1: List<String> = arrayListOf("p", "q")
    val l2: List<Alpha> = arrayListOf(Alpha())
    return a + b + s + forwardCompound(l1).size + forwardCompound(l2).size
}
)";

    DiagnosticEngine diag("Fallback.yk");
    auto mod = checkWithStd("probe", "Fallback.yk", {{"probe", "Fallback.yk", false, true, src}}, diag);
    if (diag.hasErrors()) {
        throw test::TestFailure(diag.items().front().message);
    }

    // checkAndPick：Alpha 与 Beta 共享 1 份带见证实现，String 因重载绑定差异回退特化为无见证实现（共 2 份实例）
    size_t capShared = 0;
    size_t capSpecString = 0;
    // forwardCompound：复合类型实参 ArrayList<T> 保守标记 T 为强制特化（Alpha 与 String 各 1 份特化，或共享视图规范化后按 paramForceSpecialize 特化）
    size_t compoundInsts = 0;
    for (const auto& t : mod.templates) {
        if (t.typeDeclaration || t.dependency) {
            continue;
        }
        if (t.name == "checkAndPick") {
            YK_ASSERT_EQ(t.instances.size(), 2u);
            for (uint32_t fid : t.instances) {
                const auto& fn = mod.functions[fid];
                if (fn.canonicalArguments.at(0) == mod.types.anyRefType()) {
                    ++capShared;
                    YK_ASSERT_EQ(fn.witnessSlots.size(), 1u);
                } else if (fn.canonicalArguments.at(0) == mod.types.stringType()) {
                    ++capSpecString;
                    YK_ASSERT_TRUE(fn.witnessSlots.empty());
                }
            }
        } else if (t.name == "forwardCompound") {
            YK_ASSERT_TRUE(!t.paramNeedsRuntimeType.empty() && t.paramNeedsRuntimeType[0]);
            compoundInsts = t.instances.size();
            for (uint32_t fid : t.instances) {
                YK_ASSERT_TRUE(mod.functions[fid].witnessSlots.empty());
            }
        }
    }
    YK_ASSERT_EQ(capShared, 1u);
    YK_ASSERT_EQ(capSpecString, 1u);
    YK_ASSERT_EQ(compoundInsts, 2u);

    Lowering lowering;
    auto bytes = emitBytecode(lowering.lower(mod), diag);
    YK_ASSERT_FALSE(diag.hasErrors());
    yk_vm_install();
    std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> space(yk_space_create(), yk_space_destroy);
    yk_space_register_std_natives(space.get());
    YK_ASSERT_EQ(yk_space_load_module_file(space.get(), YK_STD_YKB_PATH, nullptr, 0), YK_OK);
    YK_ASSERT_EQ(yk_space_load_module(space.get(), bytes.data(), bytes.size(), nullptr, 0), YK_OK);
    int32_t ret = 0;
    YK_ASSERT_EQ(yk_space_call_main(space.get(), "probe", &ret), YK_OK);
    // a = 11, b = 10, s = 41, l1.size = 2, l2.size = 1 => 65
    YK_ASSERT_EQ(ret, 65);

    // 静态检查依旧严格生效：函数类型禁止 is/as、擦除泛型禁止从 AnyRef 反推、不相容 final 类转换禁止
    {
        DiagnosticEngine d1("Err1.yk");
        checkWithStd("e1", "Err1.yk", {{"e1", "Err1.yk", false, true, "fun <T> m(x: AnyRef?): Boolean = x is T\nfun main(): Int = if (m<(Int) -> Int>(null)) 1 else 0"}}, d1);
        YK_ASSERT_TRUE(d1.hasErrors());
        YK_ASSERT_CONTAINS(d1.items().front().message, "function type");
    }
    {
        DiagnosticEngine d2("Err2.yk");
        checkWithStd("e2", "Err2.yk", {{"e2", "Err2.yk", false, true, "fun <T> m(x: AnyRef): Boolean = x is T\nfun main(): Int = if (m<ArrayList<String>>(\"a\")) 1 else 0"}}, d2);
        YK_ASSERT_TRUE(d2.hasErrors());
        YK_ASSERT_CONTAINS(d2.items().front().message, "erased generic type");
    }
    {
        DiagnosticEngine d3("Err3.yk");
        checkWithStd("e3", "Err3.yk", {{"e3", "Err3.yk", false, true, "class A\nclass B\nfun <T> c(a: A): T = a as T\nfun main(): Int { val b = c<B>(A()); return 0 }"}}, d3);
        YK_ASSERT_TRUE(d3.hasErrors());
        YK_ASSERT_CONTAINS(d3.items().front().message, "impossible cast");
    }
}

YK_TEST(m6_1_witness_slot_sighash_contract_rejection) {
    const std::string libV1 = R"(
namespace liba
public fun <A, B> pickWitness(x: AnyRef?): Boolean = x is A
)";
    const std::string libV2 = R"(
namespace liba
public fun <A, B> pickWitness(x: AnyRef?): Boolean = x is B
)";
    const std::string appSrc = R"(
import liba.*
class Marker
fun main(): Int = if (pickWitness<String, Marker>("abc")) 17 else 3
)";

    // 1. 验证 <A, B> 从 x is A 改为 x is B 后，尽管物理参数列表同为 (AnyRef?, $TypeWitness)，sigHash 必须改变
    DiagnosticEngine d1("Lib1.yk");
    auto mod1 = checkWithStd("liba", "Lib1.yk", {{"liba", "Lib1.yk", false, true, libV1}}, d1);
    YK_ASSERT_FALSE(d1.hasErrors());
    DiagnosticEngine d2("Lib2.yk");
    auto mod2 = checkWithStd("liba", "Lib2.yk", {{"liba", "Lib2.yk", false, true, libV2}}, d2);
    YK_ASSERT_FALSE(d2.hasErrors());

    uint64_t hash1 = 0;
    uint64_t hash2 = 0;
    for (const auto& fn : mod1.functions) {
        if (fn.isExported && fn.name.find("pickWitness") != std::string::npos) {
            YK_ASSERT_EQ(fn.witnessSlots.size(), 1u);
            YK_ASSERT_EQ(fn.witnessSlots[0].logicalTypeParamIndex, 0u);
            hash1 = fn.sigHash;
        }
    }
    for (const auto& fn : mod2.functions) {
        if (fn.isExported && fn.name.find("pickWitness") != std::string::npos) {
            YK_ASSERT_EQ(fn.witnessSlots.size(), 1u);
            YK_ASSERT_EQ(fn.witnessSlots[0].logicalTypeParamIndex, 1u);
            hash2 = fn.sigHash;
        }
    }
    YK_ASSERT_TRUE(hash1 != 0u && hash2 != 0u);
    YK_ASSERT_TRUE(hash1 != hash2);

    // 2. 验证冷装载四向组合（ykb/ykn）下未重编下游混装全部被拒绝
    TempDirGuard tmp("sighash_slot");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";
    fs::path hostExe = binDir / "yani-host.exe";
    fs::path stdYkb = fs::path(YK_STD_YKB_PATH);

    writeLfFile(tmp.dir / "liba/yaniko.module.yaml", "name: liba\n");
    writeLfFile(tmp.dir / "app/yaniko.module.yaml", "name: app\ndependencies:\n  liba:\n    path: ../liba\n");
    writeLfFile(tmp.dir / "app/src/Main.yk", appSrc);

    writeLfFile(tmp.dir / "liba/src/Lib.yk", libV1);
    fs::path outV1 = tmp.dir / "v1";
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + outV1.wstring() + L"\"").exitCode, 0);
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + outV1.wstring() + L"\"").exitCode, 0);

    writeLfFile(tmp.dir / "liba/src/Lib.yk", libV2);
    fs::path outV2 = tmp.dir / "v2";
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + outV2.wstring() + L"\"").exitCode, 0);
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "app").wstring() + L"\" --out \"" + outV2.wstring() + L"\"").exitCode, 0);

    const wchar_t* exts[] = {L".ykb", L".ykn"};
    for (const wchar_t* extLib : exts) {
        for (const wchar_t* extApp : exts) {
            // 配对版本正常运行：v1 返回 17，v2 返回 3
            ProcOut ok1 = runCmdCapture(L"\"" + hostExe.wstring() + L"\" \"" + stdYkb.wstring() + L"\" \"" + (outV1 / "liba").wstring() + extLib + L"\" \"" + (outV1 / "app").wstring() + extApp + L"\"");
            YK_ASSERT_EQ(ok1.exitCode, 17);
            ProcOut ok2 = runCmdCapture(L"\"" + hostExe.wstring() + L"\" \"" + stdYkb.wstring() + L"\" \"" + (outV2 / "liba").wstring() + extLib + L"\" \"" + (outV2 / "app").wstring() + extApp + L"\"");
            YK_ASSERT_EQ(ok2.exitCode, 3);
            // 未重编混装（v2 liba + v1 app）必须因签名/契约不匹配返回 100
            ProcOut mix = runCmdCapture(L"\"" + hostExe.wstring() + L"\" \"" + stdYkb.wstring() + L"\" \"" + (outV2 / "liba").wstring() + extLib + L"\" \"" + (outV1 / "app").wstring() + extApp + L"\"");
            YK_ASSERT_EQ(mix.exitCode, 100);
        }
    }
}

YK_TEST(m6_1_fine_grained_dependency_classification_and_const_granularity) {
    const std::string libaV1 = R"(
namespace liba

public const val USED_TOP: Int = 10
public const val UNUSED_TOP: Int = 999

public object Cfg {
    public const val USED_OBJ: Int = 20
    public const val UNUSED_OBJ: Int = 888
}

public class Host {
    public companion {
        public const val USED_COMP: Int = 30
        public const val UNUSED_COMP: Int = 777
    }
}

public fun <T> sharedMatch(x: AnyRef?): Boolean = x is T
public fun <T> polyId(x: T): T = x

public fun tag(x: AnyRef): Int = 1
public fun tag(x: String): Int = 2
public fun <T : AnyRef> routeRef(x: T): Int = tag(x)

public inline fun inlAdd(x: Int): Int = x + 5
public inline fun unusedInl(x: Int): Int = x + 100
public fun withDef(x: Int = 7, y: Int = 99): Int = x + y
)";

    const std::string appSrc = R"(
import liba.*

fun main(): Int {
    val c = USED_TOP + Cfg.USED_OBJ + Host.USED_COMP
    val m1 = if (sharedMatch<String>("a")) 1 else 0
    val m2 = if (sharedMatch<String?>(null)) 1 else 0
    val pStr = polyId<String>("hello").length
    val pInt = polyId<Int>(4)
    val rShared = routeRef(Host())
    val rSpec = routeRef("s")
    val inl = inlAdd(2)
    val defVal = withDef(y = 3)
    return c + m1 + m2 + pStr + pInt + rShared + rSpec + inl + defVal
}
)";

    YkSourceFile depSf{"LibA.yk", libaV1.data(), libaV1.size()};
    YkDepModule depMod{"liba", 1, &depSf, 1u};
    YkSourceFile appSf{"Main.yk", appSrc.data(), appSrc.size()};
    YkCompileModuleOptions appOpts{"app", &appSf, 1u, &depMod, 1u, YK_COMPILE_BYTECODE, YK_ARCH_X64};

    std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> appRes(yk_compile_module(&appOpts), yk_compile_result_destroy);
    YK_ASSERT_TRUE(appRes != nullptr);
    if (!yk_compile_succeeded(appRes.get())) {
        throw test::TestFailure(yk_compile_diag_at(appRes.get(), 0)->message);
    }
    const ModulePlan& plan = compileResultPlan(*appRes);

    // 1. 共享泛型调用分类：包含 sharedMatch<String>、sharedMatch<String?>、polyId<String>、routeRef<liba.Host>，不含值特化与绑定差异特化
    auto hasSharedCall = [&](const std::string& nameSubstr, const std::string& arg0) {
        for (const auto& d : plan.sharedGenericCallDeps) {
            if (d.moduleName == "liba" && d.templateKey.find(nameSubstr) != std::string::npos && d.logicalTypeArgs.size() == 1u && d.logicalTypeArgs[0] == arg0) {
                YK_ASSERT_TRUE(!d.exportSymbolKey.empty() && d.sigHash != 0u && d.bodyHash != 0u);
                return true;
            }
        }
        return false;
    };
    YK_ASSERT_TRUE(hasSharedCall("gfunc:liba::sharedMatch#", "String"));
    YK_ASSERT_TRUE(hasSharedCall("gfunc:liba::sharedMatch#", "String?"));
    YK_ASSERT_TRUE(hasSharedCall("gfunc:liba::polyId#", "String"));
    YK_ASSERT_TRUE(hasSharedCall("gfunc:liba::routeRef#", "liba::liba.Host"));
    YK_ASSERT_FALSE(hasSharedCall("gfunc:liba::polyId#", "Int"));
    YK_ASSERT_FALSE(hasSharedCall("gfunc:liba::routeRef#", "String"));

    // 2. 嵌入特化实现分类：包含 polyId<Int>（值特化）与 routeRef<String>（引用绑定差异特化），不含共享实例或 inline
    auto hasSpecDep = [&](const std::string& nameSubstr, const std::string& arg0) {
        for (const auto& d : plan.specializedGenericDeps) {
            if (d.moduleName == "liba" && d.templateKey.find(nameSubstr) != std::string::npos && d.logicalTypeArgs.size() == 1u && d.logicalTypeArgs[0] == arg0 && !d.isTypeSpecialization) {
                YK_ASSERT_TRUE(d.bodyHash != 0u);
                return true;
            }
        }
        return false;
    };
    YK_ASSERT_TRUE(hasSpecDep("gfunc:liba::polyId#", "Int"));
    YK_ASSERT_TRUE(hasSpecDep("gfunc:liba::routeRef#", "String"));
    YK_ASSERT_FALSE(hasSpecDep("gfunc:liba::sharedMatch#", "String"));
    YK_ASSERT_FALSE(hasSpecDep("gfunc:liba::polyId#", "String"));
    YK_ASSERT_FALSE(hasSpecDep("gfunc:liba::routeRef#", "liba::liba.Host"));

    // 3. 嵌入展开体与编译期常量分类：仅记录实际调用的 inline、实际省略的默认参数槽及实际消费的 const val
    auto hasEmbedded = [&](HirEmbeddedBodyDep::Kind kind, const std::string& keySubstr) {
        for (const auto& d : plan.embeddedBodyDeps) {
            if (d.moduleName == "liba" && d.kind == kind && d.contractKey.find(keySubstr) != std::string::npos) {
                YK_ASSERT_TRUE(d.hash != 0u);
                return true;
            }
        }
        return false;
    };
    YK_ASSERT_TRUE(hasEmbedded(HirEmbeddedBodyDep::Kind::InlineFunc, "inline:liba::inlAdd(Int)->Int"));
    YK_ASSERT_FALSE(hasEmbedded(HirEmbeddedBodyDep::Kind::InlineFunc, "unusedInl"));
    YK_ASSERT_TRUE(hasEmbedded(HirEmbeddedBodyDep::Kind::DefaultArg, "default:liba::withDef(Int,Int)->Int:0"));
    YK_ASSERT_FALSE(hasEmbedded(HirEmbeddedBodyDep::Kind::DefaultArg, "default:liba::withDef(Int,Int)->Int:1"));
    YK_ASSERT_TRUE(hasEmbedded(HirEmbeddedBodyDep::Kind::ConstVal, "USED_TOP"));
    YK_ASSERT_TRUE(hasEmbedded(HirEmbeddedBodyDep::Kind::ConstVal, "USED_OBJ"));
    YK_ASSERT_TRUE(hasEmbedded(HirEmbeddedBodyDep::Kind::ConstVal, "USED_COMP"));
    YK_ASSERT_FALSE(hasEmbedded(HirEmbeddedBodyDep::Kind::ConstVal, "UNUSED_TOP"));
    YK_ASSERT_FALSE(hasEmbedded(HirEmbeddedBodyDep::Kind::ConstVal, "UNUSED_OBJ"));
    YK_ASSERT_FALSE(hasEmbedded(HirEmbeddedBodyDep::Kind::ConstVal, "UNUSED_COMP"));

    // 4. 冷装载验证：修改未消费的 const val、未调用的 inline 与未省略的默认参数槽不会阻塞旧下游装载；修改已消费的 companion const val 必须拒载
    size_t appLen = 0;
    const uint8_t* appBytes = yk_compile_output_bytes(appRes.get(), &appLen);

    std::string libaUnconsumedChanged = libaV1;
    libaUnconsumedChanged.replace(libaUnconsumedChanged.find("999"), 3, "111");
    libaUnconsumedChanged.replace(libaUnconsumedChanged.find("888"), 3, "222");
    libaUnconsumedChanged.replace(libaUnconsumedChanged.find("777"), 3, "333");
    libaUnconsumedChanged.replace(libaUnconsumedChanged.find("x + 100"), 7, "x + 250");
    libaUnconsumedChanged.replace(libaUnconsumedChanged.find("y: Int = 99"), 11, "y: Int = 44");

    YkSourceFile libOkSf{"LibA.yk", libaUnconsumedChanged.data(), libaUnconsumedChanged.size()};
    YkCompileModuleOptions libOkOpts{"liba", &libOkSf, 1u, nullptr, 0u, YK_COMPILE_BYTECODE, YK_ARCH_X64};
    std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> libOkRes(yk_compile_module(&libOkOpts), yk_compile_result_destroy);
    YK_ASSERT_TRUE(libOkRes && yk_compile_succeeded(libOkRes.get()));
    size_t libOkLen = 0;
    const uint8_t* libOkBytes = yk_compile_output_bytes(libOkRes.get(), &libOkLen);

    yk_vm_install();
    {
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> space(yk_space_create(), yk_space_destroy);
        yk_space_register_std_natives(space.get());
        YK_ASSERT_EQ(yk_space_load_module_file(space.get(), YK_STD_YKB_PATH, nullptr, 0), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(space.get(), libOkBytes, libOkLen, nullptr, 0), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(space.get(), appBytes, appLen, nullptr, 0), YK_OK);
        int32_t ret = 0;
        YK_ASSERT_EQ(yk_space_call_main(space.get(), "app", &ret), YK_OK);
        // c=60, m1=1, m2=1, pStr=5, pInt=4, rShared=1, rSpec=2, inl=7, defVal=10 => 91
        YK_ASSERT_EQ(ret, 91);
    }

    std::string libaConsumedChanged = libaV1;
    libaConsumedChanged.replace(libaConsumedChanged.find("USED_COMP: Int = 30"), 19, "USED_COMP: Int = 31");
    YkSourceFile libBadSf{"LibA.yk", libaConsumedChanged.data(), libaConsumedChanged.size()};
    YkCompileModuleOptions libBadOpts{"liba", &libBadSf, 1u, nullptr, 0u, YK_COMPILE_BYTECODE, YK_ARCH_X64};
    std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> libBadRes(yk_compile_module(&libBadOpts), yk_compile_result_destroy);
    YK_ASSERT_TRUE(libBadRes && yk_compile_succeeded(libBadRes.get()));
    size_t libBadLen = 0;
    const uint8_t* libBadBytes = yk_compile_output_bytes(libBadRes.get(), &libBadLen);
    {
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> space(yk_space_create(), yk_space_destroy);
        yk_space_register_std_natives(space.get());
        YK_ASSERT_EQ(yk_space_load_module_file(space.get(), YK_STD_YKB_PATH, nullptr, 0), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(space.get(), libBadBytes, libBadLen, nullptr, 0), YK_OK);
        YK_ASSERT_TRUE(yk_space_load_module(space.get(), appBytes, appLen, nullptr, 0) != YK_OK);
        const char* lastErr = yk_space_last_error(space.get());
        YK_ASSERT_TRUE(lastErr != nullptr);
        YK_ASSERT_CONTAINS(std::string(lastErr), "USED_COMP");
    }
}

YK_TEST(m6_2a_compile_time_native_visibility_and_contract_privacy) {
    auto expectCompileFail = [&](const char* tag, const std::string& src, const std::string& expectedSubstr) {
        DiagnosticEngine diag(tag);
        (void)checkWithStd("vis_mod", tag, {{"vis_mod", tag, false, true, src}}, diag);
        YK_ASSERT_TRUE(diag.hasErrors());
        bool matched = false;
        for (const auto& it : diag.items()) {
            if (it.message.find(expectedSubstr) != std::string::npos) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            throw test::TestFailure(std::string(tag) + ": expected '" + expectedSubstr + "', got '" + diag.items().front().message + "'");
        }
    };

    // 1. 非 public 自定义类型出现在 @Native 签名（直接、可空、Array、InlineArray、函数类型、嵌套外层非 public）一律编译期报错
    expectCompileFail("DirectInternalStruct.yk", "struct S(val x: Int)\n@Native(\"h.f\") fun f(s: S): Int", "non-public type");
    expectCompileFail("DirectPrivateClass.yk", "private class C(val x: Int)\n@Native(\"h.f\") fun f(): C", "non-public type");
    expectCompileFail("InternalEnum.yk", "enum E { A, B }\n@Native(\"h.f\") fun f(e: E)", "non-public type");
    expectCompileFail("PrivateIface.yk", "private interface I { fun run(): Int }\n@Native(\"h.f\") fun f(i: I?): Int", "non-public type");
    expectCompileFail("NullableInternal.yk", "struct S(val x: Int)\n@Native(\"h.f\") fun f(s: S?)", "non-public type");
    expectCompileFail("ArrayOfInternalClass.yk", "class Node(val id: Int)\n@Native(\"h.f\") fun f(xs: Array<Node>)", "non-public type");
    expectCompileFail("InlineArrayOfInternal.yk", "struct S(val x: Int)\n@Native(\"h.f\") fun f(xs: InlineArray<S, 4>)", "non-public type");
    expectCompileFail("FnParamInternal.yk", "struct S(val x: Int)\n@Native(\"h.f\") fun f(cb: (S) -> Int): Int", "non-public type");
    expectCompileFail("FnRetPrivate.yk", "private class C\n@Native(\"h.f\") fun f(cb: (Int) -> C): Int", "non-public type");
    expectCompileFail("NestedInInternalOuter.yk", "class Outer { public struct Inner(public val x: Int) }\n@Native(\"h.f\") fun f(v: Outer.Inner)", "non-public type");
    expectCompileFail("GenericNative.yk", "@Native(\"h.f\") fun <T> f(x: T): T", "type parameters");
    expectCompileFail("ConflictingNativeKey.yk", "@Native(\"h.dup\") fun f1(x: Int): Int\n@Native(\"h.dup\") fun f2(x: String): Int", "conflicting @Native");

    // 2. @Native 声明本身允许 private / internal，只要其引用的自定义类型全部为 public；同时核对只读契约表绝不导出非 public 类型或私有字段
    const std::string metaSrc = R"(
public struct PodVec(public var x: Int, public val y: Float)
public struct PartialPubVec(public val x: Int, private val secret: Long)
public struct InitVec(public val x: Int) {
    init {
        val t = x + 1
    }
}
public struct DefaultVec(public val x: Int = 5)
public struct RefVec(public val name: String)
internal struct HiddenInternalVec(public val a: Int, public val b: Int)
private class HiddenPrivateClass(val secretToken: String)

public enum PublicTag {
    Alpha,
    Beta(code: Int)
}

public class PublicWidget(public val id: Int, public var label: String) {
    private val hiddenKey: String = "k"
    public var computedDouble: Int
        public get() = id * 2
        private set(v) {}
    public fun ping(delta: Int): Int = id + delta
    private fun internalHelper(): Int = 0
}

@Native("m6.priv_op")
private fun privNativeOp(v: PodVec, w: PublicWidget?, arr: Array<PublicWidget>, cb: ((Int) -> Boolean)?): PublicTag

@Native("m6.inl_arr")
internal fun internalNativeArr(xs: InlineArray<Float, 4>): Int?
)";
    DiagnosticEngine okDiag("MetaCheck.yk");
    HirModule mod = checkWithStd("meta_mod", "MetaCheck.yk", {{"meta_mod", "MetaCheck.yk", false, true, metaSrc}}, okDiag);
    if (okDiag.hasErrors()) {
        throw test::TestFailure(okDiag.items().front().message);
    }

    auto findType = [&](const std::string& qname) -> const HostTypeContract* {
        for (const auto& ht : mod.hostTypeContracts) {
            if (ht.qualifiedName == qname) {
                return &ht;
            }
        }
        return nullptr;
    };

    // internal / private 类型不得进入只读宿主类型契约表
    YK_ASSERT_TRUE(findType("meta_mod.HiddenInternalVec") == nullptr);
    YK_ASSERT_TRUE(findType("meta_mod.HiddenPrivateClass") == nullptr);

    const HostTypeContract* pod = findType("meta_mod.PodVec");
    YK_ASSERT_TRUE(pod != nullptr);
    YK_ASSERT_TRUE((pod->flags & HOST_TYPE_FLAG_POD_VALUE) != 0u);
    YK_ASSERT_EQ(pod->fields.size(), 2u);
    YK_ASSERT_EQ(pod->fields[0].name, std::string("x"));
    YK_ASSERT_EQ(pod->fields[0].typeSig, std::string("Int"));
    YK_ASSERT_TRUE(pod->fields[0].isMutable);
    YK_ASSERT_EQ(pod->fields[1].name, std::string("y"));
    YK_ASSERT_EQ(pod->fields[1].typeSig, std::string("Float"));
    YK_ASSERT_FALSE(pod->fields[1].isMutable);

    // 含私有字段的 public struct 必须标记 HAS_NON_PUBLIC_FIELDS 并省略全部物理字段细节（零私有字段泄露）
    const HostTypeContract* partial = findType("meta_mod.PartialPubVec");
    YK_ASSERT_TRUE(partial != nullptr);
    YK_ASSERT_EQ(partial->flags & HOST_TYPE_FLAG_POD_VALUE, 0u);
    YK_ASSERT_TRUE((partial->flags & HOST_TYPE_FLAG_HAS_NON_PUBLIC_FIELDS) != 0u);
    YK_ASSERT_TRUE(partial->fields.empty());

    const HostTypeContract* initV = findType("meta_mod.InitVec");
    YK_ASSERT_TRUE(initV != nullptr && (initV->flags & HOST_TYPE_FLAG_POD_VALUE) == 0u && (initV->flags & HOST_TYPE_FLAG_HAS_INIT_BLOCK) != 0u);

    const HostTypeContract* defV = findType("meta_mod.DefaultVec");
    YK_ASSERT_TRUE(defV != nullptr && (defV->flags & HOST_TYPE_FLAG_POD_VALUE) == 0u && (defV->flags & HOST_TYPE_FLAG_HAS_FIELD_DEFAULTS) != 0u);

    const HostTypeContract* refV = findType("meta_mod.RefVec");
    YK_ASSERT_TRUE(refV != nullptr && (refV->flags & HOST_TYPE_FLAG_POD_VALUE) == 0u && (refV->flags & HOST_TYPE_FLAG_HAS_GC_REFS) != 0u);

    const HostTypeContract* widget = findType("meta_mod.PublicWidget");
    YK_ASSERT_TRUE(widget != nullptr);
    YK_ASSERT_EQ(widget->ctors.size(), 1u);
    YK_ASSERT_EQ(widget->props.size(), 3u); // id(ro), label(rw), computedDouble(ro, private set)，不含 hiddenKey
    for (const auto& p : widget->props) {
        YK_ASSERT_TRUE(p.name != "hiddenKey");
        YK_ASSERT_TRUE(!p.getterSymbolKey.empty());
        if (p.name == "label") {
            YK_ASSERT_TRUE(p.hasPublicSetter && !p.setterSymbolKey.empty());
        } else {
            YK_ASSERT_TRUE(!p.hasPublicSetter && p.setterSymbolKey.empty());
        }
    }
    YK_ASSERT_EQ(widget->methods.size(), 1u);
    YK_ASSERT_EQ(widget->methods[0].name, std::string("ping"));

    // 核对 @Native 规范类型签名（含 Array<T> 保留具体元素类型与可空函数类型括号消歧）
    YK_ASSERT_EQ(mod.nativeRequirements.size(), 2u);
    YK_ASSERT_EQ(mod.nativeRequirements[0].name, std::string("m6.priv_op"));
    YK_ASSERT_EQ(mod.nativeRequirements[0].paramTypeSigs.size(), 4u);
    YK_ASSERT_EQ(mod.nativeRequirements[0].paramTypeSigs[0], std::string("meta_mod.PodVec"));
    YK_ASSERT_EQ(mod.nativeRequirements[0].paramTypeSigs[1], std::string("meta_mod.PublicWidget?"));
    YK_ASSERT_EQ(mod.nativeRequirements[0].paramTypeSigs[2], std::string("Array<meta_mod.PublicWidget>"));
    YK_ASSERT_EQ(mod.nativeRequirements[0].paramTypeSigs[3], std::string("(Fn(Int)->Boolean)?"));
    YK_ASSERT_EQ(mod.nativeRequirements[0].retTypeSig, std::string("meta_mod.PublicTag"));
    YK_ASSERT_EQ(mod.nativeRequirements[1].name, std::string("m6.inl_arr"));
    YK_ASSERT_EQ(mod.nativeRequirements[1].paramTypeSigs[0], std::string("InlineArray<Float,4>"));
    YK_ASSERT_EQ(mod.nativeRequirements[1].retTypeSig, std::string("Int?"));
}

namespace {

int32_t g_hijackInitCount = 0;

int32_t m6HijackBootTrack() {
    ++g_hijackInitCount;
    return 1;
}

} // namespace

YK_TEST(m6_2a_legacy_version_and_std_internal_native_rejection) {
    yk_vm_install();

    // 1. 旧版无契约字节码（0.17）必须被干净拒绝并返回 YK_ERR_BAD_BYTECODE
    {
        const std::string simpleSrc = "fun main(): Int = 7\n";
        YkCompileOptions opts{};
        opts.module_name = "ver_probe";
        opts.file_path = "VerProbe.yk";
        opts.source_utf8 = simpleSrc.data();
        opts.source_len = simpleSrc.size();
        opts.mode = YK_COMPILE_BYTECODE;
        opts.arch = YK_ARCH_X64;
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> res(yk_compile(&opts), yk_compile_result_destroy);
        YK_ASSERT_TRUE(res && yk_compile_succeeded(res.get()));
        size_t sz = 0;
        const uint8_t* ptr = yk_compile_output_bytes(res.get(), &sz);
        std::vector<uint8_t> legacyYkb(ptr, ptr + sz);
        YK_ASSERT_TRUE(legacyYkb.size() > 8u);
        // 校验当前产物头版本号为 11.0（共享泛型体关系未证门控），再篡改为旧 0.17
        YK_ASSERT_EQ(legacyYkb[4], 11u);
        YK_ASSERT_EQ(legacyYkb[5], 0u);
        YK_ASSERT_EQ(legacyYkb[6], 0u);
        YK_ASSERT_EQ(legacyYkb[7], 0u);
        legacyYkb[4] = 0u;
        legacyYkb[5] = 0u;
        legacyYkb[6] = 17u;
        legacyYkb[7] = 0u;

        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
        yk_space_register_std_natives(sp.get());
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp.get(), legacyYkb.data(), legacyYkb.size(), nullptr, 0u), YK_ERR_BAD_BYTECODE);
        YK_ASSERT_CONTAINS(std::string(yk_space_last_error(sp.get())), "version");
    }

    // 2. 非 std 模块企图直接绑定内部 std 原语（如 "yk.print"）在 VM 与 AOT 双模式下均须在 init_fn 前被拒绝
    {
        const std::string hijackSrc = R"(
@Native("m6.hijack_boot")
fun trackBoot(): Int

@Native("yk.print")
fun illegalDirectStdPrint(s: String)

val bootGuard: Int = trackBoot()
fun main(): Int = bootGuard
)";
        TempDirGuard tmp("std_hijack");
        fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
        fs::path yaniExe = binDir / "yani.exe";
        writeLfFile(tmp.dir / "hijack_mod/yaniko.module.yaml", "name: hijack_mod\n");
        writeLfFile(tmp.dir / "hijack_mod/src/Main.yk", hijackSrc);
        fs::path outDir = tmp.dir / "out";
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "hijack_mod").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "hijack_mod").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);

        for (bool isAot : {false, true}) {
            g_hijackInitCount = 0;
            std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
            yk_space_register_std_natives(sp.get());
            YK_ASSERT_EQ(yk::bind_native<&m6HijackBootTrack>(sp.get(), "m6.hijack_boot"), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), isAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            fs::path modPath = outDir / (isAot ? "hijack_mod.ykn" : "hijack_mod.ykb");
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), modPath.string().c_str(), nullptr, 0u), YK_ERR_BAD_MODULE);
            YK_ASSERT_CONTAINS(std::string(yk_space_last_error(sp.get())), "internal std runtime primitive");
            YK_ASSERT_EQ(g_hijackInitCount, 0);
        }
    }
}

static_assert(YK_RUNTIME_ABI_VERSION >= 13u, "M6.2b requires bumped YK_RUNTIME_ABI_VERSION");

YK_TEST(m6_2b_native_val_compile_time_checks_and_struct_accessor_contracts) {
    auto expectCompileFail = [&](const char* tag, const std::string& src, const std::string& expectedSubstr) {
        DiagnosticEngine diag(tag);
        (void)checkWithStd("nv_mod", tag, {{"nv_mod", tag, false, true, src}}, diag);
        YK_ASSERT_TRUE(diag.hasErrors());
        bool matched = false;
        for (const auto& it : diag.items()) {
            if (it.message.find(expectedSubstr) != std::string::npos) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            throw test::TestFailure(std::string(tag) + ": expected '" + expectedSubstr + "', got '" + diag.items().front().message + "'");
        }
    };

    // 1. @Native val 语法与修饰符编译期拒绝矩阵
    expectCompileFail("NativeVar.yk", "@Native(\"h.v\") var x: Int", "only top-level 'val' is supported");
    expectCompileFail("NativeValInit.yk", "@Native(\"h.v\") val x: Int = 1", "must not have an initializer");
    expectCompileFail("NativeConstVal.yk", "@Native(\"h.v\") const val x: Int = 1", "@Native");
    expectCompileFail("NativeLateinit.yk", "@Native(\"h.v\") lateinit var x: String", "@Native");
    expectCompileFail("NativeDelegated.yk", "class D { operator fun getValue(): Int = 1 }\n@Native(\"h.v\") val x: Int by D()", "property delegation");
    expectCompileFail("NativeNoType.yk", "@Native(\"h.v\") val x", "explicit type");
    expectCompileFail("NativeTypeParamVal.yk", "@Native(\"h.v\") val <T> x: T", "type parameters");
    expectCompileFail("NativeUnitVal.yk", "@Native(\"h.v\") val x: Unit", "unsupported type");
    expectCompileFail("NativeExtProp.yk", "@Native(\"h.v\") val String.x: Int\n    get() = 1", "@Native");

    // 2. 非顶层位置使用 @Native 必须全部报错
    expectCompileFail("InClassBody.yk", "public class C {\n    @Native(\"h.v\") public val x: Int = 1\n}", "@Native");
    expectCompileFail("InStructBody.yk", "public struct S(public val a: Int) {\n    @Native(\"h.v\") public val x: Int = 1\n}", "@Native");
    expectCompileFail("InObjectBody.yk", "object O {\n    @Native(\"h.v\") val x: Int = 1\n}", "@Native");
    expectCompileFail("InCompanion.yk", "public class C {\n    companion {\n        @Native(\"h.v\") val x: Int = 1\n    }\n}", "@Native");
    expectCompileFail("InInterface.yk", "public interface I {\n    @Native(\"h.v\") val x: Int\n}", "@Native");
    expectCompileFail("InCtorParam.yk", "public class C(@Native(\"h.v\") public val x: Int)", "@Native");
    expectCompileFail("InLocalVal.yk", "fun f(): Int { @Native(\"h.v\") val x: Int = 1; return x }", "@Native");

    // 3. @Native val 引用非 public 自定义类型或重名冲突必须全部报错
    expectCompileFail("InternalStructVal.yk", "struct S(val x: Int)\n@Native(\"h.v\") val v: S", "non-public type");
    expectCompileFail("PrivateClassVal.yk", "private class C(val x: Int)\n@Native(\"h.v\") val v: C", "non-public type");
    expectCompileFail("NullableInternalVal.yk", "struct S(val x: Int)\n@Native(\"h.v\") val v: S?", "non-public type");
    expectCompileFail("ArrayInternalVal.yk", "class C(val x: Int)\n@Native(\"h.v\") val v: Array<C>", "non-public type");
    expectCompileFail("InlineArrayInternalVal.yk", "struct S(val x: Int)\n@Native(\"h.v\") val v: InlineArray<S, 2>", "non-public type");
    expectCompileFail("FnInternalVal.yk", "struct S(val x: Int)\n@Native(\"h.v\") val v: (S) -> Int", "non-public type");
    expectCompileFail("DupValAndFun.yk", "@Native(\"h.dup\") val a: Int\n@Native(\"h.dup\") fun b(): Int", "conflicting @Native");
    expectCompileFail("DupValAndVal.yk", "@Native(\"h.dup\") val a: Int\n@Native(\"h.dup\") val b: String", "conflicting @Native");
    expectCompileFail("CyclicInferredGlobals.yk", "val a = b\nval b = a", "cyclic");

    // 4. 合法 @Native val 契约输出及 public struct 存储属性导出 getter/setter 校验
    const std::string okSrc = R"(
public struct BoundedCounter(public var count: Int, private val limit: Int) {
    public val remaining: Int
        get() = limit - count
}

public class AppConfig(public val title: String, public var port: Int)

@Native("nv.cfg")
public val CONFIG: AppConfig

@Native("nv.counter")
private val COUNTER: BoundedCounter
)";
    DiagnosticEngine okDiag("OkNativeVal.yk");
    HirModule mod = checkWithStd("nv_ok", "OkNativeVal.yk", {{"nv_ok", "OkNativeVal.yk", false, true, okSrc}}, okDiag);
    if (okDiag.hasErrors()) {
        throw test::TestFailure(okDiag.items().front().message);
    }

    YK_ASSERT_EQ(mod.nativeRequirements.size(), 2u);
    YK_ASSERT_EQ(mod.nativeRequirements[0].name, std::string("nv.cfg"));
    YK_ASSERT_TRUE(mod.nativeRequirements[0].isVal);
    YK_ASSERT_TRUE(mod.nativeRequirements[0].paramTypeSigs.empty());
    YK_ASSERT_EQ(mod.nativeRequirements[0].retTypeSig, std::string("nv_ok.AppConfig"));
    YK_ASSERT_EQ(mod.nativeRequirements[1].name, std::string("nv.counter"));
    YK_ASSERT_TRUE(mod.nativeRequirements[1].isVal);
    YK_ASSERT_EQ(mod.nativeRequirements[1].retTypeSig, std::string("nv_ok.BoundedCounter"));

    const HostTypeContract* bc = nullptr;
    for (const auto& ht : mod.hostTypeContracts) {
        if (ht.qualifiedName == "nv_ok.BoundedCounter") {
            bc = &ht;
            break;
        }
    }
    YK_ASSERT_TRUE(bc != nullptr);
    YK_ASSERT_EQ(bc->props.size(), 2u);
    for (const auto& p : bc->props) {
        YK_ASSERT_TRUE(!p.getterSymbolKey.empty());
        if (p.name == "count") {
            YK_ASSERT_TRUE(p.hasPublicSetter && !p.setterSymbolKey.empty());
        } else if (p.name == "remaining") {
            YK_ASSERT_TRUE(!p.hasPublicSetter && p.setterSymbolKey.empty());
        }
    }
}

namespace {

std::vector<std::string> g_m62bStageTrace;

void m62bRecordStage(std::string_view step) {
    g_m62bStageTrace.emplace_back(step);
}

} // namespace

YK_TEST(m6_2b_multifile_three_stage_order_and_unready_global_panics) {
    yk_vm_install();

    // 1. 多文件三阶段顺序验证：即便以逆序传入文件，Stage ② 也必须先按文件路径字典序与文件内声明序物化全部 @Native val，随后 Stage ③ 再按同样顺序初始化普通顶层变量（且 Stage ③ 早前文件可合法读取较后文件的 @Native val）
    {
        const std::string fileZ = R"(
@Native("m62b.trace")
fun recordTrace(step: String)

public class Token(public val tag: String, public val weight: Int) {
    init {
        recordTrace("stage2:" + tag)
    }
}

@Native("m62b.z1")
val Z_TOK_1: Token

@Native("m62b.z2")
val Z_TOK_2: Token

val zOrd1: Int = runZ1()
fun runZ1(): Int {
    recordTrace("stage3:z1:" + A_TOK_1.tag + ":" + Z_TOK_2.tag)
    return A_TOK_1.weight + Z_TOK_2.weight
}
)";
        const std::string fileA = R"(
@Native("m62b.a1")
val A_TOK_1: Token

@Native("m62b.a2")
val A_TOK_2: Token

// 在 a_first.yk 的 Stage ③ 中直接读取 z_last.yk 的 @Native val（Stage ② 已全部完成，必须合法就绪）
val aOrd1: Int = runA1()
val aOrd2: Int = runA2()

fun runA1(): Int {
    recordTrace("stage3:a1:" + Z_TOK_1.tag)
    return A_TOK_1.weight + Z_TOK_1.weight
}

fun runA2(): Int {
    recordTrace("stage3:a2:" + A_TOK_2.tag)
    return aOrd1 + A_TOK_2.weight
}

fun main(): Int = aOrd2 + zOrd1
)";

        TempDirGuard tmp("stage_order");
        fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
        fs::path yaniExe = binDir / "yani.exe";
        writeLfFile(tmp.dir / "ord_mod/yaniko.module.yaml", "name: ord_mod\n");
        writeLfFile(tmp.dir / "ord_mod/src/z_last.yk", fileZ);
        writeLfFile(tmp.dir / "ord_mod/src/a_first.yk", fileA);
        fs::path outDir = tmp.dir / "out";
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "ord_mod").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "ord_mod").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);

        // 同时验证内存编译 API 逆序传入 files 数组时的字节码产物
        YkSourceFile revFiles[2] = {
            {"src/z_last.yk", fileZ.data(), fileZ.size()},
            {"src/a_first.yk", fileA.data(), fileA.size()},
        };
        YkCompileModuleOptions memOpts{"ord_mod", revFiles, 2u, nullptr, 0u, YK_COMPILE_BYTECODE, YK_ARCH_X64};
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> memRes(yk_compile_module(&memOpts), yk_compile_result_destroy);
        YK_ASSERT_TRUE(memRes && yk_compile_succeeded(memRes.get()));
        size_t memSz = 0;
        const uint8_t* memPtr = yk_compile_output_bytes(memRes.get(), &memSz);

        for (int variant = 0; variant < 3; ++variant) {
            g_m62bStageTrace.clear();
            bool isAot = (variant == 1);
            std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
            yk_space_register_std_natives(sp.get());
            YK_ASSERT_EQ(yk::bind_native<&m62bRecordStage>(sp.get(), "m62b.trace"), YK_OK);
            // 以打乱的顺序向 space 注册延迟构造计划，验证运行时仍严格按模块声明序物化
            YK_ASSERT_EQ(yk::provide_construct_args(sp.get(), "m62b.z2", "ord_mod.Token", "Z2", 40), YK_OK);
            YK_ASSERT_EQ(yk::provide_construct_args(sp.get(), "m62b.a2", "ord_mod.Token", "A2", 20), YK_OK);
            YK_ASSERT_EQ(yk::provide_construct_args(sp.get(), "m62b.z1", "ord_mod.Token", "Z1", 30), YK_OK);
            YK_ASSERT_EQ(yk::provide_construct_args(sp.get(), "m62b.a1", "ord_mod.Token", "A1", 10), YK_OK);

            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), isAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            if (variant == 2) {
                YK_ASSERT_EQ(yk_space_load_module(sp.get(), memPtr, memSz, nullptr, 0u), YK_OK);
            } else {
                fs::path modPath = outDir / (isAot ? "ord_mod.ykn" : "ord_mod.ykb");
                YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), modPath.string().c_str(), nullptr, 0u), YK_OK);
            }

            const std::vector<std::string> expectedOrder = {"stage2:A1", "stage2:A2", "stage2:Z1", "stage2:Z2", "stage3:a1:Z1", "stage3:a2:A2", "stage3:z1:A1:Z2"};
            YK_ASSERT_EQ(g_m62bStageTrace.size(), expectedOrder.size());
            for (size_t i = 0; i < expectedOrder.size(); ++i) {
                YK_ASSERT_EQ(g_m62bStageTrace[i], expectedOrder[i]);
            }

            int32_t ret = 0;
            YK_ASSERT_EQ(yk_space_call_main(sp.get(), "ord_mod", &ret), YK_OK);
            // aOrd1 = 10 + 30 = 40, aOrd2 = 40 + 20 = 60, zOrd1 = 10 + 40 = 50 => 110
            YK_ASSERT_EQ(ret, 110);
        }
    }

    // 2. 直接与间接未初始化顶层读写及循环依赖在 VM 与 AOT 双模式下均统一触发运行期确定性 panic
    struct UnreadyCase {
        const char* tag;
        std::string src;
        bool useDeferredConstruct;
        const char* expectedErrSubstr;
    };
    const std::vector<UnreadyCase> panicCases = {
        {
            "direct_forward_inferred",
            "val early = late\nval late = 42\nfun main(): Int = early\n",
            false,
            "top-level variable 'late' referenced before initialization",
        },
        {
            "indirect_forward_read_via_fn",
            "fun readLate(): Int = late\nval early: Int = readLate()\nval late: Int = 99\nfun main(): Int = early\n",
            false,
            "top-level variable 'late' referenced before initialization",
        },
        {
            "indirect_forward_write_before_decl",
            "fun writeLate(): Int { lateVar = 7; return 1 }\nval early: Int = writeLate()\nvar lateVar: Int = 3\nfun main(): Int = lateVar\n",
            false,
            "top-level variable 'lateVar' referenced before initialization",
        },
        {
            "lateinit_read_before_decl_point",
            "fun peekLv(): String = lv\nval early: String = peekLv()\nlateinit var lv: String\nfun main(): Int = early.length\n",
            false,
            "top-level variable 'lv' referenced before initialization",
        },
        {
            "lateinit_read_after_decl_point_uses_lateinit_message",
            "lateinit var lv: String\nval afterDecl: String = lv\nfun main(): Int = afterDecl.length\n",
            false,
            "lateinit property 'lv' has not been initialized",
        },
        {
            "self_referential_top_level_initializer",
            "fun readA(): Int = a\nval a: Int = readA() + 1\nfun main(): Int = a\n",
            false,
            "top-level variable 'a' referenced during its own initialization",
        },
        {
            "cyclic_top_level_initializers",
            "fun readA(): Int = a\nfun readB(): Int = b\nval a: Int = readB()\nval b: Int = readA()\nfun main(): Int = a\n",
            false,
            "top-level variable 'b' referenced before initialization",
        },
        {
            "stage2_ctor_reads_later_native_val",
            "public class Box(public val x: Int) {\n    init {\n        val leak = SECOND.x\n    }\n}\n@Native(\"p.first\") val FIRST: Box\n@Native(\"p.second\") val SECOND: Box\nfun main(): Int = FIRST.x\n",
            true,
            "top-level variable 'SECOND' referenced before initialization",
        },
        {
            "stage2_ctor_reads_stage3_ordinary_val",
            "public class Box(public val x: Int) {\n    init {\n        val leak = ordinaryVal\n    }\n}\n@Native(\"p.first\") val FIRST: Box\n@Native(\"p.second\") val SECOND: Box\nval ordinaryVal: Int = 123\nfun main(): Int = FIRST.x\n",
            true,
            "top-level variable 'ordinaryVal' referenced before initialization",
        },
    };

    TempDirGuard tmp("unready_cases");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";

    for (const auto& tc : panicCases) {
        fs::path modDir = tmp.dir / tc.tag;
        fs::path outDir = tmp.dir / (std::string(tc.tag) + "_out");
        writeLfFile(modDir / "yaniko.module.yaml", std::string("name: ") + tc.tag + "\n");
        writeLfFile(modDir / "src/Main.yk", tc.src);
        ProcOut bBc = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + modDir.wstring() + L"\" --out \"" + outDir.wstring() + L"\"");
        if (bBc.exitCode != 0) {
            throw test::TestFailure(std::string(tc.tag) + " bytecode build failed: " + bBc.err);
        }
        ProcOut bAot = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + modDir.wstring() + L"\" --out \"" + outDir.wstring() + L"\"");
        if (bAot.exitCode != 0) {
            throw test::TestFailure(std::string(tc.tag) + " aot build failed: " + bAot.err);
        }

        for (bool isAot : {false, true}) {
            std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
            yk_space_register_std_natives(sp.get());
            if (tc.useDeferredConstruct) {
                std::string boxType = std::string(tc.tag) + ".Box";
                YK_ASSERT_EQ(yk::provide_construct_args(sp.get(), "p.first", boxType.c_str(), 1), YK_OK);
                YK_ASSERT_EQ(yk::provide_construct_args(sp.get(), "p.second", boxType.c_str(), 2), YK_OK);
            }
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), isAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            fs::path modPath = outDir / (std::string(tc.tag) + (isAot ? ".ykn" : ".ykb"));
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), modPath.string().c_str(), nullptr, 0u), YK_ERR_PANIC);
            std::string err = yk_space_last_error(sp.get());
            if (err.find(tc.expectedErrSubstr) == std::string::npos) {
                throw test::TestFailure(std::string(tc.tag) + (isAot ? " [AOT]" : " [VM]") + ": expected '" + tc.expectedErrSubstr + "', got '" + err + "'");
            }
            // 失败后模块必须已从活跃表回滚
            int32_t dummy = 0;
            YK_ASSERT_EQ(yk_space_call_main(sp.get(), tc.tag, &dummy), YK_ERR_NOT_FOUND);
        }
    }
}

YK_TEST(m6_2b_plugin_hidden_context_host_direct_call_rejection) {
    yk_vm_install();

    const std::string src = R"(
public annotation class Trace
public fun context(): Int = 7
public fun enter(v: Int) {}
public fun leave(v: Int) {}

public class CtxWidget(public val base: Int) {
    public fun plainAdd(x: Int): Int = base + x

    @Trace
    public fun tracedAdd(x: Int): Int = base + x

    public fun callTracedInsideModule(x: Int): Int = tracedAdd(x)
}

fun main(): Int = 0
)";

    TempDirGuard tmp("ctx_host_reject");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";
    std::wstring pluginFlag = L"--plugin=" + (binDir / "yk_plugin_context.dll").wstring();

    writeLfFile(tmp.dir / "ctx_mod/yaniko.module.yaml", "name: ctx_mod\n");
    writeLfFile(tmp.dir / "ctx_mod/src/Main.yk", src);
    fs::path outDir = tmp.dir / "out";
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + pluginFlag + L"\" \"" + (tmp.dir / "ctx_mod").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + pluginFlag + L"\" \"" + (tmp.dir / "ctx_mod").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);

    for (bool isAot : {false, true}) {
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
        yk_space_register_std_natives(sp.get());
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), isAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        fs::path modPath = outDir / (isAot ? "ctx_mod.ykn" : "ctx_mod.ykb");
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), modPath.string().c_str(), nullptr, 0u), YK_OK);

        // 未被插件加隐藏 $context 的主构造器与普通方法可正常由宿主调用
        void* obj = nullptr;
        const char* p1[1] = {"Int"};
        int32_t baseArg = 25;
        YK_ASSERT_EQ(yk_space_construct(sp.get(), "ctx_mod.CtxWidget", 1u, p1, &baseArg, &obj), YK_OK);
        YK_ASSERT_TRUE(obj != nullptr);
        yk_root_add(sp.get(), obj);

        int32_t xArg = 5;
        int32_t plainOut = 0;
        YK_ASSERT_EQ(yk_space_call_method(sp.get(), "ctx_mod.CtxWidget", obj, "plainAdd", 1u, p1, "Int", &xArg, &plainOut), YK_OK);
        YK_ASSERT_EQ(plainOut, 30);

        // 模块内经编译器自动注入 $context 的桥接调用正常工作，而被插件注入隐藏 $context 的方法由宿主直接裸调时必须被干净拒绝（绝不错位破坏参数）
        int32_t insideOut = 0;
        YK_ASSERT_EQ(yk_space_call_method(sp.get(), "ctx_mod.CtxWidget", obj, "callTracedInsideModule", 1u, p1, "Int", &xArg, &insideOut), YK_OK);
        YK_ASSERT_EQ(insideOut, 30);

        int32_t tracedOut = 0;
        YK_ASSERT_EQ(yk_space_call_method(sp.get(), "ctx_mod.CtxWidget", obj, "tracedAdd", 1u, p1, "Int", &xArg, &tracedOut), YK_ERR_INVALID_ARG);
        YK_ASSERT_CONTAINS(std::string(yk_space_last_error(sp.get())), "compiler plugin hidden context");

        yk_root_remove(sp.get(), obj);
    }
}

YK_TEST(m6_2c_native_handle_frontend_ctor_prohibition_and_anyref_semantics) {
    yk_vm_install();

    auto expectCompileError = [](const std::string& code, const std::string& expectedSubstr) {
        YkCompileOptions opts{};
        opts.module_name = "nh_bad";
        opts.file_path = "Main.yk";
        opts.source_utf8 = code.c_str();
        opts.source_len = code.size();
        opts.mode = YK_COMPILE_BYTECODE;
        opts.arch = YK_ARCH_X64;
        YkCompileResult* res = yk_compile(&opts);
        YK_ASSERT_TRUE(res != nullptr);
        YK_ASSERT_EQ(yk_compile_succeeded(res), 0);
        std::string allMsgs;
        size_t n = yk_compile_diag_count(res);
        for (size_t i = 0; i < n; ++i) {
            const YkDiagnostic* d = yk_compile_diag_at(res, i);
            if (d != nullptr && d->message != nullptr) {
                allMsgs += d->message;
                allMsgs += "\n";
            }
        }
        yk_compile_result_destroy(res);
        YK_ASSERT_CONTAINS(allMsgs, expectedSubstr);
    };

    expectCompileError("fun main(): Int { val h = NativeHandle(); return 0 }\n", "type 'NativeHandle' has no accessible constructor");
    expectCompileError("fun main(): Int { val h = std.NativeHandle(); return 0 }\n", "type 'NativeHandle' has no accessible constructor");
    expectCompileError("fun main(): Int { val f = ::NativeHandle; return 0 }\n", "type 'NativeHandle' has no accessible constructor");

    const std::string validSrc = R"(
import std.NativeHandle

@Native("nh.make")
fun makeHandle(seed: Int): NativeHandle

@Native("nh.read")
fun readHandle(h: NativeHandle): Int

public fun exerciseNativeHandle(): String {
    val h1: NativeHandle = makeHandle(11)
    val h2: std.NativeHandle = makeHandle(22)
    val optNull: NativeHandle? = null
    val optSome: NativeHandle? = h1

    val a1: AnyRef = h1
    val a2: AnyRef = h2
    if (!(a1 is NativeHandle) || (optNull is NativeHandle)) {
        return "bad_is"
    }
    val back: NativeHandle = a1 as NativeHandle
    if (back !== h1 || back != h1 || h1 == h2 || h1 === h2 || a1 == a2 || !(a1 == h1) || optSome != h1 || optNull == h1) {
        return "bad_eq"
    }
    if (h1.hashCode() != a1.hashCode() || h1.hashCode() == 0) {
        return "bad_hash"
    }
    val s1 = h1.toString()
    val sa = a1.toString()
    if (s1 != sa || s1.length <= 13 || s1.encodeToUtf8().decodeToUtf8(0, 13) != "NativeHandle@") {
        return "bad_str:" + s1
    }

    val list = ArrayList<NativeHandle>()
    list.add(h1)
    list.add(h2)
    val map = HashMap<NativeHandle, Int>()
    map[h1] = 100
    map[h2] = 200
    val total = readHandle(list[0]) + readHandle(list[1]) + (map[h1] ?: 0) + (map[h2] ?: 0)
    return s1.encodeToUtf8().decodeToUtf8(0, 13) + total.toString()
}

fun main(): Int = 0
)";

    TempDirGuard tmp("m6_2c_nh_unit");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";
    writeLfFile(tmp.dir / "nh_mod/yaniko.module.yaml", "name: nh_mod\n");
    writeLfFile(tmp.dir / "nh_mod/src/Main.yk", validSrc);
    fs::path outDir = tmp.dir / "out";
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "nh_mod").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "nh_mod").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);

    struct DummyHandleObj {
        int32_t seed;
        int* freed;
    };
    static int s_freedHandles = 0;
    s_freedHandles = 0;

    struct NhCallbacks {
        static YkNativeHandle* make(YkSpace* sp, int32_t seed) {
            auto* d = new DummyHandleObj{seed, &s_freedHandles};
            YkFinalizerFn fin = +[](void* raw) noexcept {
                auto* p = static_cast<DummyHandleObj*>(raw);
                if (p != nullptr) {
                    if (p->freed != nullptr) {
                        ++(*p->freed);
                    }
                    delete p;
                }
            };
            return yk_native_handle_new(sp, yk::native_type_tag<DummyHandleObj>(), d, fin);
        }

        static int32_t read(YkSpace* sp, YkNativeHandle* h) {
            auto* d = yk::get_native_handle<DummyHandleObj>(sp, h);
            return d != nullptr ? d->seed : -999;
        }
    };

    for (bool isAot : {false, true}) {
        int beforeFreed = s_freedHandles;
        {
            std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
            YK_ASSERT_EQ(yk_space_get_external_enabled(sp.get()), 0);
            yk_space_register_std_natives(sp.get());
            YK_ASSERT_EQ(yk::bind_native<&NhCallbacks::make>(sp.get(), "nh.make"), YK_OK);
            YK_ASSERT_EQ(yk::bind_native<&NhCallbacks::read>(sp.get(), "nh.read"), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), isAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            fs::path modPath = outDir / (isAot ? "nh_mod.ykn" : "nh_mod.ykb");
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), modPath.string().c_str(), nullptr, 0u), YK_OK);

            YkString* outStr = nullptr;
            YK_ASSERT_EQ(m6Call0(sp.get(), "nh_mod", "exerciseNativeHandle", "String", &outStr), YK_OK);
            YK_ASSERT_TRUE(outStr != nullptr);
            YK_ASSERT_EQ(std::string(yk_string_data(outStr), yk_string_len(outStr)), "NativeHandle@333");
        }
        YK_ASSERT_EQ(s_freedHandles - beforeFreed, 2);
    }
}

YK_TEST(m6_2_host_closure_signature_ownership_and_active_capture) {
    struct Context {
        YkClosure* closure = nullptr;
        int cleanups = 0;
    } ctx;
    yk::Space owner;
    yk::Space other;
    auto identity = owner.closure<float(float)>([](float x) { return x; });
    auto answer = owner.closure<float()>([]() { return 42; });
    YK_ASSERT_EQ(identity(42), 42.0f);
    YK_ASSERT_EQ(answer(), 42.0f);
    float out = 0.0f;
    const YkHostFuncSig float0Sig{0u, 0u, nullptr, "Float"};
    YK_ASSERT_EQ(yk_closure_call(other, answer, &float0Sig, nullptr, &out), YK_ERR_INVALID_ARG);
    YK_ASSERT_EQ(out, 0.0f);

    YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
    auto call = [](YkSpace* space, void* data, const void* const*, uint32_t, void*, void* ret) {
        auto& capture = *static_cast<Context*>(data);
        yk_root_remove(space, capture.closure);
        yk_gc_collect(space);
        *static_cast<int32_t*>(ret) = capture.cleanups;
    };
    auto cleanup = [](void* data) { ++static_cast<Context*>(data)->cleanups; };
    YK_ASSERT_EQ(yk_closure_from_host(owner, &sig, call, &ctx, cleanup, 0u, nullptr, &ctx.closure), YK_OK);
    yk_root_add(owner, ctx.closure);
    int32_t during = -1;
    YK_ASSERT_EQ(yk_closure_call(owner, ctx.closure, &sig, nullptr, &during), YK_OK);
    YK_ASSERT_EQ(during, 0);
    yk_gc_collect(owner);
    YK_ASSERT_EQ(ctx.cleanups, 1);
}

YK_TEST(m6_3_native_callback_frontend_validation_and_permission_guards) {
    yk_vm_install();

    auto expectCompileError = [](const std::string& code, const std::string& expectedSubstr) {
        for (YkCompileMode mode : {YK_COMPILE_BYTECODE, YK_COMPILE_C11}) {
            YkCompileOptions opts{};
            opts.module_name = "cb_bad";
            opts.file_path = "Main.yk";
            opts.source_utf8 = code.c_str();
            opts.source_len = code.size();
            opts.mode = mode;
            opts.arch = YK_ARCH_X64;
            YkCompileResult* res = yk_compile(&opts);
            YK_ASSERT_TRUE(res != nullptr);
            YK_ASSERT_EQ(yk_compile_succeeded(res), 0);
            std::string allMsgs;
            size_t n = yk_compile_diag_count(res);
            for (size_t i = 0; i < n; ++i) {
                const YkDiagnostic* d = yk_compile_diag_at(res, i);
                if (d != nullptr && d->message != nullptr) {
                    allMsgs += d->message;
                    allMsgs += "\n";
                }
            }
            yk_compile_result_destroy(res);
            YK_ASSERT_CONTAINS(allMsgs, expectedSubstr);
        }
    };

    // 1. 禁止直接构造 NativeCallback 或访问 std 内部原语
    expectCompileError("import std.ffi.*\nfun main(): Int { val c = NativeCallback<(Int) -> Int>(0L.toNInt()); return 0 }\n", "has no accessible constructor");
    expectCompileError("import std.ffi.*\nfun main(): Int { val f = ::NativeCallback; return 0 }\n", "has no accessible constructor");
    expectCompileError("import std.ffi.NativeCallback as Callback\nfun main() { val f = ::Callback }\n", "has no accessible constructor");
    expectCompileError("import std.ffi.*\nfun main(): Int { val h = rawNativeCallbackAlloc({ x: Int -> x }, false); return 0 }\n", "only accessible inside module 'std'");

    DiagnosticEngine nameDiag("Names.yk");
    checkWithStd("names", "Names.yk", {{"names", "Names.yk", false, true, "class NativeCallback(val id: Int)\nfun main() { val ctor: (Int) -> NativeCallback = ::NativeCallback }\n"}}, nameDiag);
    YK_ASSERT_FALSE(nameDiag.hasErrors());

    // 2. 非函数类型、可空函数类型、带接收者函数类型
    expectCompileError("import std.ffi.*\nfun main(): Int { val c = nativeCallback(123); return 0 }\n", "requires a non-nullable function type");
    expectCompileError("import std.ffi.*\nfun main(): Int { val c: NativeCallback<Int>? = null; return 0 }\n", "requires a non-nullable function type");
    expectCompileError("import std.ffi.*\nfun main(): Int { val c: NativeCallback<AnyRef>? = null; return 0 }\n", "requires a non-nullable function type");
    expectCompileError("import std.ffi.*\nfun main(): Int { val f: ((Int) -> Int)? = null; val c = nativeCallback<((Int) -> Int)?>(f); return 0 }\n", "requires a non-nullable function type");
    expectCompileError("import std.ffi.*\nfun main(): Int { val c: NativeCallback<((Int) -> Int)?>? = null; return 0 }\n", "requires a non-nullable function type");
    expectCompileError("import std.ffi.*\nfun main(): Int { val rf: Int.() -> Int = { this + 1 }; val c = nativeCallback(rf); return 0 }\n", "does not support function types with receiver");
    expectCompileError("import std.ffi.*\nfun main(): Int { val rf: Int.() -> Int = { this + 1 }; val c = tryNativeCallback(rf); return 0 }\n", "does not support function types with receiver");
    expectCompileError("import std.ffi.*\nfun main(): Int { val c: NativeCallback<Int.() -> Int>? = null; return 0 }\n", "does not support function types with receiver");

    // 3. 非 @External 兼容参数或返回类型（String / class / enum / 可空值 / >16B struct / 含引用 struct / InlineArray / 闭包）
    expectCompileError("import std.ffi.*\nfun main(): Int { val c = nativeCallback { s: String -> s.length }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\nfun main(): Int { val c = nativeCallback { x: Int -> \"str\" }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\nclass Box(val v: Int)\nfun main(): Int { val c = nativeCallback { b: Box -> b.v }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\nclass Box(val v: Int)\nfun main(): Int { val c = nativeCallback { x: Int -> Box(x) }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\nenum Color { Red, Blue }\nfun main(): Int { val c = nativeCallback { c: Color -> 0 }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\nenum Color { Red, Blue }\nfun main(): Int { val c = nativeCallback { x: Int -> Color.Red }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\nfun main(): Int { val c = nativeCallback { x: Int? -> 0 }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\nfun main(): Int { val c = nativeCallback { x: Int -> val r: Int? = x; r }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\nstruct Big24(val a: Long, val b: Long, val c: Long)\nfun main(): Int { val c = nativeCallback { b: Big24 -> 0 }; return 0 }\n", "exceeds 16-byte limit");
    expectCompileError("import std.ffi.*\nstruct Big24(val a: Long, val b: Long, val c: Long)\nfun main(): Int { val c = nativeCallback { x: Int -> Big24(1L, 2L, 3L) }; return 0 }\n", "exceeds 16-byte limit");
    expectCompileError("import std.ffi.*\nstruct RefStruct(val s: String)\nfun main(): Int { val c = nativeCallback { r: RefStruct -> 0 }; return 0 }\n", "external-compatible value type");
    expectCompileError("import std.ffi.*\nfun main(): Int { val c = nativeCallback { a: InlineArray<Int, 2> -> 0 }; return 0 }\n", "cannot pass 'InlineArray' by value");
    expectCompileError("import std.ffi.*\nfun main(): Int { val c = nativeCallback { f: (Int) -> Int -> 0 }; return 0 }\n", "external-compatible value type");

    // 4. 超过 24 参数上限
    expectCompileError("import std.ffi.*\nfun main(): Int {\n"
                       "    val c = nativeCallback {\n"
                       "        p1: Int, p2: Int, p3: Int, p4: Int, p5: Int, p6: Int, p7: Int, p8: Int,\n"
                       "        p9: Int, p10: Int, p11: Int, p12: Int, p13: Int, p14: Int, p15: Int, p16: Int,\n"
                       "        p17: Int, p18: Int, p19: Int, p20: Int, p21: Int, p22: Int, p23: Int, p24: Int, p25: Int -> p1 + p25\n"
                       "    }\n"
                       "    return 0\n"
                       "}\n",
                       "exceeds maximum of 24 parameters");

    // 5. 未具象化的泛型类型参数 T（即使泛型函数/类未被实例化也必须在编译期拒绝）与未具象化函数引用 ::nativeCallback
    expectCompileError("import std.ffi.*\npublic fun <T> badGenericCb(fn: T): NativeCallback<T> = nativeCallback(fn)\nfun main(): Int = 0\n", "unconstrained type parameter");
    expectCompileError("import std.ffi.*\npublic fun <T> badGenericParam(fn: (T) -> Int) = tryNativeCallback(fn)\nfun main(): Int = 0\n", "unconstrained type parameter");
    expectCompileError("import std.ffi.*\npublic class BadHolder<T>(public var cb: NativeCallback<(T) -> Unit>? = null)\nfun main(): Int = 0\n", "unconstrained type parameter");
    expectCompileError("import std.ffi.*\nfun main(): Int { val f = ::nativeCallback; return 0 }\n", "explicit external-compatible function type");
    expectCompileError("import std.ffi.*\nfun main(): Int { val f = ::tryNativeCallback; return 0 }\n", "explicit external-compatible function type");

    // 6. nativeCallback 非 inline：裸非局部 return 必须在编译期拒绝
    expectCompileError("import std.ffi.*\nfun outer(): Int { val cb = nativeCallback { x: Int -> return x }; cb.close(); return 0 }\nfun main(): Int = outer()\n", "return");

    // 7. 正向边缘语法（具象化 ::nativeCallback 引用、泛型函数内具象签名、带标签 return@nativeCallback、发散 panic 归一为 Unit）与 external_enabled 权限守卫
    const std::string guardSrc = R"(
namespace cb_guard

import std.ffi.*

var gSavedCb: NativeCallback<(Int) -> Int>? = null

public fun <T> makeInGenericWithConcreteSig(tag: T): Boolean {
    val mk: ((Int) -> Int) -> NativeCallback<(Int) -> Int> = ::nativeCallback
    val cb1 = mk { x: Int ->
        if (x < 0) {
            return@mk 0
        }
        x + 1
    }
    val cb2 = nativeCallback { x: Int ->
        if (x < 0) {
            return@nativeCallback -1
        }
        x * 2
    }
    val cbPanic = nativeCallback { _: Int ->
        panic("never invoked")
    }
    val ok = (tag != null || tag == null) && cb1.address != 0L.toNInt() && cb2.address != 0L.toNInt() && cbPanic.address != 0L.toNInt() && cb1.address != cb2.address
    cbPanic.close()
    cb2.close()
    cb1.close()
    return ok
}

public fun runConcreteGenericEdges(): Boolean {
    return makeInGenericWithConcreteSig("ok") && makeInGenericWithConcreteSig(42)
}

public fun tryAllocWhenDisabled(): Int {
    val cb = nativeCallback { x: Int -> x + 1 }
    cb.close()
    return 1
}

public fun tryResultAllocWhenDisabled(): Int {
    val r = tryNativeCallback { x: Int -> x + 1 }
    return if (r.isOk()) 1 else 0
}

public fun stashOpenCallback(): NInt {
    val cb = nativeCallback { x: Int -> x + 10 }
    gSavedCb = cb
    return cb.address
}

public fun readStashedAddress(): NInt {
    return gSavedCb!!.address
}

public fun closeStashedCallback(): Boolean {
    val cb = gSavedCb
    gSavedCb = null
    cb?.close()
    return cb?.isClosed ?: false
}
)";

    TempDirGuard tmp("m6_3_cb_unit");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";
    writeLfFile(tmp.dir / "cb_guard/yaniko.module.yaml", "name: cb_guard\n");
    writeLfFile(tmp.dir / "cb_guard/src/Main.yk", guardSrc);
    fs::path outDir = tmp.dir / "out";
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "cb_guard").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "cb_guard").wstring() + L"\" --out \"" + outDir.wstring() + L"\"").exitCode, 0);

    for (bool isAot : {false, true}) {
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
        YK_ASSERT_EQ(yk_space_get_external_enabled(sp.get()), 0);
        yk_space_register_std_natives(sp.get());
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), isAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        fs::path modPath = outDir / (isAot ? "cb_guard.ykn" : "cb_guard.ykb");
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), modPath.string().c_str(), nullptr, 0u), YK_OK);

        // 默认 external_enabled == 0 时，nativeCallback 与 tryNativeCallback 均必须立即 panic 拒绝
        int32_t outRc = 0;
        YK_ASSERT_EQ(m6Call0(sp.get(), "cb_guard", "tryAllocWhenDisabled", "Int", &outRc), YK_ERR_PANIC);
        YK_ASSERT_CONTAINS(std::string(yk_space_last_error(sp.get())), "external interop is disabled in this space");

        YK_ASSERT_EQ(m6Call0(sp.get(), "cb_guard", "tryResultAllocWhenDisabled", "Int", &outRc), YK_ERR_PANIC);
        YK_ASSERT_CONTAINS(std::string(yk_space_last_error(sp.get())), "external interop is disabled in this space");

        // 开启 external_enabled 后正常分配；随后关闭 external_enabled 时读取 cb.address 也必须拦截，而 close() 仍安全释放
        yk_space_set_external_enabled(sp.get(), 1);
        uint8_t edgesOk = 0;
        YK_ASSERT_EQ(m6Call0(sp.get(), "cb_guard", "runConcreteGenericEdges", "Boolean", &edgesOk), YK_OK);
        YK_ASSERT_EQ(edgesOk, 1u);
        intptr_t addr = 0;
        YK_ASSERT_EQ(m6Call0(sp.get(), "cb_guard", "stashOpenCallback", "NInt", &addr), YK_OK);
        YK_ASSERT_TRUE(addr != 0);

        yk_space_set_external_enabled(sp.get(), 0);
        intptr_t addrBlocked = 0;
        YK_ASSERT_EQ(m6Call0(sp.get(), "cb_guard", "readStashedAddress", "NInt", &addrBlocked), YK_ERR_PANIC);
        YK_ASSERT_CONTAINS(std::string(yk_space_last_error(sp.get())), "external interop is disabled in this space");

        uint8_t closedOk = 0;
        YK_ASSERT_EQ(m6Call0(sp.get(), "cb_guard", "closeStashedCallback", "Boolean", &closedOk), YK_OK);
        YK_ASSERT_EQ(closedOk, 1u);
    }
}

namespace {

struct M64WireBuf {
    std::vector<uint8_t> b;

    void u8(uint8_t v) {
        b.push_back(v);
    }
    void u16(uint16_t v) {
        b.push_back(static_cast<uint8_t>(v & 0xFFu));
        b.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
    }
    void u32(uint32_t v) {
        for (unsigned s = 0; s < 32u; s += 8u) {
            b.push_back(static_cast<uint8_t>((v >> s) & 0xFFu));
        }
    }
    void i32(int32_t v) {
        u32(static_cast<uint32_t>(v));
    }
    void u64(uint64_t v) {
        for (unsigned s = 0; s < 64u; s += 8u) {
            b.push_back(static_cast<uint8_t>((v >> s) & 0xFFu));
        }
    }
    void str(const std::string& s) {
        u32(static_cast<uint32_t>(s.size()));
        b.insert(b.end(), s.begin(), s.end());
    }
    void rawBytes(const uint8_t* p, size_t n) {
        u32(static_cast<uint32_t>(n));
        b.insert(b.end(), p, p + n);
    }
};

struct M64SyntheticSpec {
    uint32_t magic = 0x2107000Du;
    uint16_t major = YK_YKB_FORMAT_MAJOR;
    uint16_t minor = YK_YKB_FORMAT_MINOR;
    std::string modName = "wire_probe";
    bool rawBadUtf8ModName = false;
    bool rawEmbeddedNulModName = false;
    uint32_t rawModNameLenOverride = 0u;
    uint32_t overflowFileCount = 0u;
    uint32_t overflowTypeCount = 0u;
    uint32_t overflowConstCount = 0u;
    uint32_t overflowGlobalCount = 0u;
    uint32_t overflowFuncCount = 0u;
    uint32_t overflowInsnCount = 0u;
    uint32_t overflowDepCount = 0u;

    uint32_t structAlign = 8u;
    uint32_t classHeapAlign = 8u;
    uint32_t classHeapSize = 24u;
    uint32_t structRefOffset = 0u;
    uint32_t classRefOffset = 16u;
    uint32_t structFieldTypeIdx = 2u;
    uint32_t itableMethodFuncIdx = 0u;
    uint32_t baseVtableToStrFuncIdx = UINT32_MAX;

    uint8_t const0Kind = 0u;
    uint8_t const1Kind = 1u;
    std::string const1Bytes = "ok";

    uint32_t global0TypeIdx = 1u;
    uint32_t global0ExplicitAlign = 4u;

    int32_t initFuncIdx = -1;
    int32_t mainFuncIdx = 0;

    uint32_t fnRetTypeIdx = 1u;
    uint16_t fnParamCount = 0u;
    uint16_t fn1ParamCount = 0u;
    uint16_t fnRegCount = 8u;
    std::string fn0ClosureSig;
    std::string fn1ClosureSig;
    std::vector<uint32_t> fnLocalTypes = {1u, 1u, 2u, 3u, 4u, 5u, 6u, 7u};
    std::vector<uint64_t> fnInsns;

    uint32_t singletonInitFuncIdx = 1u;
    uint32_t callSigRetTypeIdx = 1u;
    uint32_t callSigParamTypeIdx = 1u;
    uint32_t importCallSigIdx = 0u;
    bool emitAmbiguousHostExports = false;
};

std::vector<uint8_t> buildM64SyntheticYkb(const M64SyntheticSpec& sp) {
    M64WireBuf w;
    w.u32(sp.magic);
    w.u16(sp.major);
    w.u16(sp.minor);

    if (sp.rawModNameLenOverride != 0u) {
        w.u32(sp.rawModNameLenOverride);
        w.b.push_back('x');
        return w.b;
    }
    if (sp.rawBadUtf8ModName) {
        const uint8_t bad[3] = {'a', 0xFFu, 'b'};
        w.rawBytes(bad, 3u);
    } else if (sp.rawEmbeddedNulModName) {
        const uint8_t nul[3] = {'a', 0x00u, 'b'};
        w.rawBytes(nul, 3u);
    } else {
        w.str(sp.modName);
    }

    if (sp.overflowFileCount != 0u) {
        w.u32(sp.overflowFileCount);
        return w.b;
    }
    w.u32(1u);
    w.str("Probe.yk");

    if (sp.overflowTypeCount != 0u) {
        w.u32(sp.overflowTypeCount);
        return w.b;
    }
    // 类型表：0=Unit, 1=Int, 2=String, 3=Struct(8B ref), 4=Class(24B, 1 ref, 1 iface), 5=Closure, 6=RawArray<Int>, 7=CallbackHandle, 8=Bool
    w.u32(9u);
    auto emitBasicType = [&](const std::string& nm, uint8_t kind, uint32_t sz, uint32_t al, uint64_t tid = 0ULL) {
        w.u64(tid);
        w.str(nm);
        w.u8(kind);
        w.u32(sz);
        w.u32(al);
        w.u32(0u); // heap_size
        w.u32(0u); // heap_align
        w.u32(0u); // elem_type_idx (0 = none)
        w.u32(0u); // array_len
        w.u32(0u); // field_count
        w.u32(0u); // ro_count
        w.u32(0u); // iface_count
        w.u8(0u); // has_base_vt
        w.u32(0u); // itable_count
        w.u32(0u); // nullable_has_offset
        w.u32(0u); // elem_stride
        w.u32(0u); // sub_count
        w.u32(0u); // ev_count
    };
    emitBasicType("Unit", YK_TYPE_UNIT, 0u, 1u);
    emitBasicType("Int", YK_TYPE_I32, 4u, 4u);
    emitBasicType("String", YK_TYPE_STRING, 8u, 8u, YK_STRING_TYPE_ID);

    // 3: Struct(8B, 1 String field)
    w.u64(0x1111ULL);
    w.str("wire_probe.S");
    w.u8(YK_TYPE_STRUCT);
    w.u32(8u);
    w.u32(sp.structAlign);
    w.u32(0u); // heap_size
    w.u32(0u); // heap_align
    w.u32(0u); // elem_type_idx
    w.u32(0u); // array_len
    w.u32(1u); // field_count
    w.u32(1u); // ro_count
    w.u32(0u); // iface_count
    w.u8(0u); // has_base_vt
    w.u32(0u); // itable_count
    w.u32(0u); // nullable_has_offset
    w.u32(0u); // elem_stride
    w.u32(0u); // sub_count
    w.u32(0u); // ev_count
    w.u32(0u);
    w.u32(sp.structFieldTypeIdx);
    w.u32(sp.structRefOffset);

    // 4: Class(heap_size=24, 1 ref field at 16, 1 itable entry)
    w.u64(0x2222ULL);
    w.str("wire_probe.C");
    w.u8(YK_TYPE_CLASS);
    w.u32(8u);
    w.u32(8u);
    w.u32(sp.classHeapSize);
    w.u32(sp.classHeapAlign);
    w.u32(0u); // elem_type_idx
    w.u32(0u); // array_len
    w.u32(1u); // field_count
    w.u32(1u); // ro_count
    w.u32(1u); // iface_count
    w.u8(sp.baseVtableToStrFuncIdx != UINT32_MAX ? 1u : 0u);
    w.u32(1u); // itable_count
    w.u32(0u); // nullable_has_offset
    w.u32(0u); // elem_stride
    w.u32(0u); // sub_count
    w.u32(0u); // ev_count
    w.u32(16u);
    w.u32(2u);
    w.u32(sp.classRefOffset);
    w.u64(0x9999ULL);
    if (sp.baseVtableToStrFuncIdx != UINT32_MAX) {
        w.u32(sp.baseVtableToStrFuncIdx);
        w.u32(UINT32_MAX);
        w.u32(UINT32_MAX);
    }
    w.u64(0x9999ULL);
    w.u32(1u);
    w.u32(sp.itableMethodFuncIdx);

    emitBasicType("Fn", YK_TYPE_CLOSURE, 8u, 8u, YK_CLOSURE_TYPE_ID);

    // 6: RawArray<Int>
    w.u64(0x3333ULL);
    w.str("RawArray<Int>");
    w.u8(YK_TYPE_RAW_ARRAY);
    w.u32(8u);
    w.u32(8u);
    w.u32(static_cast<uint32_t>(sizeof(YkRawArray)));
    w.u32(8u);
    w.u32(1u); // elem_type_idx = Int
    w.u32(0u); // array_len
    w.u32(0u); // field_count
    w.u32(0u); // ro_count
    w.u32(0u); // iface_count
    w.u8(0u); // has_base_vt
    w.u32(0u); // itable_count
    w.u32(0u); // nullable_has_offset
    w.u32(4u); // elem_stride
    w.u32(0u); // sub_count
    w.u32(0u); // ev_count

    emitBasicType("NativeCallback", YK_TYPE_CALLBACK_HANDLE, 8u, 8u);
    emitBasicType("Boolean", YK_TYPE_BOOL, 1u, 1u);

    if (sp.overflowConstCount != 0u) {
        w.u32(sp.overflowConstCount);
        return w.b;
    }
    w.u32(2u);
    w.u8(sp.const0Kind);
    if (sp.const0Kind == 0u) {
        w.u64(42ULL);
    } else {
        w.str("badk");
    }
    w.u8(sp.const1Kind);
    if (sp.const1Kind == 1u) {
        w.rawBytes(reinterpret_cast<const uint8_t*>(sp.const1Bytes.data()), sp.const1Bytes.size());
    } else {
        w.u64(7ULL);
    }

    // natives = 0, externals = 0
    w.u32(0u);
    w.u32(0u);

    // global_count, func_count, init_func_index, main_func_index
    uint32_t gCount = (sp.overflowGlobalCount != 0u) ? sp.overflowGlobalCount : 1u;
    uint32_t fCount = (sp.overflowFuncCount != 0u) ? sp.overflowFuncCount : 2u;
    w.u32(gCount);
    w.u32(fCount);
    w.i32(sp.initFuncIdx);
    w.i32(sp.mainFuncIdx);
    if (sp.overflowGlobalCount != 0u) {
        return w.b;
    }

    w.u32(sp.global0TypeIdx);
    w.u32(sp.global0ExplicitAlign);
    w.str("g0");
    w.u8(0u);
    w.u8(0u);
    w.str("");
    w.str("Int");

    // singletons = 1
    w.u32(1u);
    w.str("wire_probe.Obj");
    w.u32(sp.singletonInitFuncIdx);

    if (sp.overflowFuncCount != 0u) {
        return w.b;
    }
    // 2 个函数：0 = main(): Int, 1 = initSingleton(): Class
    {
        std::vector<uint64_t> code = sp.fnInsns;
        if (code.empty()) {
            code.push_back(yk_encode_insn_aimm(YK_OP_CONST_POOL, 0u, 0u, 0u));
            code.push_back(yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u));
        }
        uint32_t insnCnt = (sp.overflowInsnCount != 0u) ? sp.overflowInsnCount : static_cast<uint32_t>(code.size());
        w.str("main");
        w.str(sp.fn0ClosureSig);
        w.u32(0u);
        w.u32(sp.fnRetTypeIdx);
        w.u8(0u);
        w.u8(0u);
        w.u32(0u);
        w.u8(0u);
        w.u32(0u);
        w.u16(sp.fnParamCount);
        w.u16(sp.fnRegCount);
        w.u32(insnCnt);
        w.u32(0u); // line_count
        for (uint16_t r = 0; r < sp.fnRegCount; ++r) {
            uint32_t lt = (r < sp.fnLocalTypes.size()) ? sp.fnLocalTypes[r] : 1u;
            w.u32(lt);
        }
        if (sp.overflowInsnCount != 0u) {
            return w.b;
        }
        for (uint64_t ins : code) {
            w.u64(ins);
        }
    }
    {
        uint16_t regCnt1 = (sp.fn1ParamCount > 1u) ? sp.fn1ParamCount : 1u;
        w.str("initSingleton");
        w.str(sp.fn1ClosureSig);
        w.u32(0u);
        w.u32(4u);
        w.u8(0u);
        w.u8(0u);
        w.u32(0u);
        w.u8(0u);
        w.u32(0u);
        w.u16(sp.fn1ParamCount);
        w.u16(regCnt1);
        w.u32(2u);
        w.u32(0u);
        w.u32(4u);
        for (uint16_t r = 1u; r < regCnt1; ++r) {
            w.u32(1u);
        }
        w.u64(yk_encode_insn_aimm(YK_OP_CLASS_ALLOC, 0u, 0u, 4u));
        w.u64(yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u));
    }

    // call_sigs = 1: (Int) -> Int
    w.u32(1u);
    w.u32(sp.callSigRetTypeIdx);
    w.u16(1u);
    w.u32(sp.callSigParamTypeIdx);

    if (sp.overflowDepCount != 0u) {
        w.u32(sp.overflowDepCount);
        return w.b;
    }
    w.u32(0u); // deps
    if (sp.emitAmbiguousHostExports) {
        w.u32(2u); // export_funcs
        w.str("wire_probe::compute$0");
        w.u32(0u);
        w.u64(0x5551ULL);
        w.str("wire_probe::compute$1");
        w.u32(0u);
        w.u64(0x5552ULL);
        w.u32(0u); // import_funcs
    } else {
        w.u32(0u); // export_funcs
        // import_funcs = 1
        w.u32(1u);
        w.str("ext_mod");
        w.str("ext_mod::foo");
        w.u64(0x1234ULL);
        w.u32(sp.importCallSigIdx);
        w.u8(0u);
        w.u32(0u);
    }

    w.u32(0u); // export_type_contracts
    w.u32(0u); // import_type_contracts
    w.u32(0u); // export_body_contracts
    w.u32(0u); // import_body_contracts
    w.u32(0u); // host_types
    w.u32(0u); // value_array_descs
    // callback_sigs = 1: (Int) -> Int
    w.u32(1u);
    w.u8(1u); // param_count = 1
    w.u8(YK_TYPE_I32); // ret_kind
    w.u8(0u); // ret_hfa_kind
    w.u8(0u); // ret_hfa_count
    w.u8(4u); // ret_align
    w.u16(4u); // ret_size
    w.u16(8u); // args_frame_size
    w.u16(8u); // args_frame_align
    w.u8(YK_TYPE_I32); // param[0].kind
    w.u8(0u); // param[0].hfa_kind
    w.u8(0u); // param[0].hfa_count
    w.u8(4u); // param[0].align
    w.u16(4u); // param[0].size
    w.u16(0u); // param[0].frame_offset

    if (sp.emitAmbiguousHostExports) {
        // 两条同参数签名 (Int) 但返回类型分别为 Int 与 String 的导出条目，用于验证返回类型不参与重载消歧且歧义立即拒绝
        w.u32(2u);
        w.str("wire_probe.compute");
        w.str("compute");
        w.u8(1u);
        w.u8(0u);
        w.u8(0u);
        w.u32(1u);
        w.str("Int");
        w.str("Int");
        w.str("wire_probe::compute$0");
        w.u64(0x5551ULL);

        w.str("wire_probe.compute");
        w.str("compute");
        w.u8(1u);
        w.u8(0u);
        w.u8(0u);
        w.u32(1u);
        w.str("Int");
        w.str("String");
        w.str("wire_probe::compute$1");
        w.u64(0x5552ULL);
    } else {
        w.u32(0u); // host_export_funcs
    }
    w.u32(0u); // test_entries

    // 迁移身份元数据段（.ykb 7.0 起另带类型迁移标志 mig_flags，含歧义捕获标志）
    for (uint32_t ti = 0u; ti < 9u; ++ti) {
        w.u8(0u);
        w.u8(0u);
        w.str("");
        w.str("");
        w.u64(0ULL);
        w.str("wire_probe");
        w.u64(0ULL);
        w.u64(0ULL);
        w.u64(0ULL);
        w.str("");
        w.u64(0ULL);
        w.u64(0ULL);
    }
    for (uint32_t gi = 0u; gi < gCount; ++gi) {
        w.u8(0u);
        w.str("g0");
        w.str("");
        w.str("Int");
        w.u64(0ULL);
    }
    w.u32(4u); // singleton[0].class_type_idx = wire_probe.C
    w.str("wire_probe.Obj");
    w.str("");
    for (uint32_t fi = 0u; fi < fCount; ++fi) {
        w.u8(0u);
        w.u8(0u);
        w.str("");
        w.str("");
        w.u64(0ULL);
        w.u64(0ULL);
        w.u32(UINT32_MAX);
        w.u64(0ULL);
        w.u32(UINT32_MAX);
        w.u64(0ULL);
        w.u64(0ULL);
    }

    return w.b;
}

} // namespace

YK_TEST(m6_4_ykb_version_policy_and_structural_verifier_matrix) {
    yk_vm_install();

    // 编译一份覆盖类、接口、结构体、载荷枚举、闭包、顶层变量、单例与分支跳转的完整 .ykb 样本
    const std::string richSrc = R"YK(
namespace rich_ykb

import std.ffi.*

public interface Tag {
    public fun label(): String
}

public struct PairVal(public val a: Int, public val b: String)

public enum Choice {
    Empty,
    Full(v: PairVal, code: Int),
}

public class Item(public var count: Int, public var text: String) : Tag {
    public override fun label(): String = text + "#" + count.toString()
    public fun toString(): String = "Item(" + label() + ")"
}

object Reg {
    var base: Int = 5
}

var gTotal: Int = 10

public fun main(): Int {
    val it: Tag = Item(Reg.base, "ok")
    val fn = { d: Int -> gTotal + d + it.label().length }
    val c: Choice = Choice.Full(PairVal(3, "p"), 4)
    val bonus = when (c) {
        is Choice.Empty -> 0
        is Choice.Full -> c.v.a + c.code
    }
    return fn(bonus)
}
)YK";

    YkCompileOptions opts{};
    opts.module_name = "rich_ykb";
    opts.file_path = "RichYkb.yk";
    opts.source_utf8 = richSrc.data();
    opts.source_len = richSrc.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;
    std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> compRes(yk_compile(&opts), yk_compile_result_destroy);
    YK_ASSERT_TRUE(compRes && yk_compile_succeeded(compRes.get()));
    size_t richSz = 0;
    const uint8_t* richPtr = yk_compile_output_bytes(compRes.get(), &richSz);
    std::vector<uint8_t> richYkb(richPtr, richPtr + richSz);
    YK_ASSERT_TRUE(richYkb.size() > 128u);

    auto expectBadBytecode = [&](const std::vector<uint8_t>& bytes, const char* substr = nullptr) {
        char errBuf[256] = {0};
        YkVmModule* m = ykvm_load_module(bytes.data(), bytes.size(), errBuf, sizeof(errBuf));
        YK_ASSERT_TRUE(m == nullptr);
        YK_ASSERT_TRUE(errBuf[0] != '\0');
        if (substr != nullptr) {
            YK_ASSERT_CONTAINS(std::string(errBuf), substr);
        }
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
        yk_space_register_std_natives(sp.get());
        YK_ASSERT_EQ(yk_space_load_module(sp.get(), bytes.data(), bytes.size(), nullptr, 0u),
                     (bytes.size() >= 4u && bytes[0] == 0x0Du && bytes[1] == 0x00u && bytes[2] == 0x07u && bytes[3] == 0x21u) ? YK_ERR_BAD_BYTECODE : YK_ERR_BAD_MODULE);
    };

    // 1. 版本号规则（B8-11）：错误魔数、历史主版本、未来主版本及更高次版本均在头部拒绝并提示重编
    {
        auto badMagic = richYkb;
        badMagic[0] = 0xAAu;
        expectBadBytecode(badMagic, "magic");

        auto ver017 = richYkb;
        ver017[4] = 0u;
        ver017[5] = 0u;
        ver017[6] = 17u;
        ver017[7] = 0u;
        expectBadBytecode(ver017, "rebuild");

        auto ver13 = richYkb;
        ver13[4] = 1u;
        ver13[5] = 0u;
        ver13[6] = 3u;
        ver13[7] = 0u;
        expectBadBytecode(ver13, "1.3");

        auto ver14 = richYkb;
        ver14[4] = 1u;
        ver14[5] = 0u;
        ver14[6] = 4u;
        ver14[7] = 0u;
        expectBadBytecode(ver14, "1.4");

        auto ver20 = richYkb;
        ver20[4] = 2u;
        ver20[5] = 0u;
        ver20[6] = 0u;
        ver20[7] = 0u;
        expectBadBytecode(ver20, "2.0");

        auto ver21 = richYkb;
        ver21[4] = 2u;
        ver21[5] = 0u;
        ver21[6] = 1u;
        ver21[7] = 0u;
        expectBadBytecode(ver21, "2.1");

        auto ver30 = richYkb;
        ver30[4] = 3u;
        ver30[5] = 0u;
        ver30[6] = 0u;
        ver30[7] = 0u;
        expectBadBytecode(ver30, "3.0");

        auto ver40 = richYkb;
        ver40[4] = 4u;
        ver40[5] = 0u;
        ver40[6] = 0u;
        ver40[7] = 0u;
        expectBadBytecode(ver40, "4.0");

        auto ver50 = richYkb;
        ver50[4] = 5u;
        ver50[5] = 0u;
        ver50[6] = 0u;
        ver50[7] = 0u;
        expectBadBytecode(ver50, "5.0");

        auto ver60 = richYkb;
        ver60[4] = 6u;
        ver60[5] = 0u;
        ver60[6] = 0u;
        ver60[7] = 0u;
        expectBadBytecode(ver60, "6.0");

        auto ver70 = richYkb;
        ver70[4] = 7u;
        ver70[5] = 0u;
        ver70[6] = 0u;
        ver70[7] = 0u;
        expectBadBytecode(ver70, "7.0");

        auto ver80 = richYkb;
        ver80[4] = 8u;
        ver80[5] = 0u;
        ver80[6] = 0u;
        ver80[7] = 0u;
        expectBadBytecode(ver80, "8.0");

        auto ver90 = richYkb;
        ver90[4] = 9u;
        ver90[5] = 0u;
        ver90[6] = 0u;
        ver90[7] = 0u;
        expectBadBytecode(ver90, "9.0");

        auto ver120 = richYkb;
        ver120[4] = 12u;
        ver120[5] = 0u;
        ver120[6] = 0u;
        ver120[7] = 0u;
        expectBadBytecode(ver120, "12.0");

        auto ver1199 = richYkb;
        ver1199[4] = 11u;
        ver1199[5] = 0u;
        ver1199[6] = 99u;
        ver1199[7] = 0u;
        expectBadBytecode(ver1199, "11.99");
    }

    // 2. 任意每 16 字节边界以及头尾逐字节截断：零崩溃、零泄漏、全部返回 YK_ERR_BAD_BYTECODE
    for (size_t cut = 0u; cut < richYkb.size(); cut += 16u) {
        std::vector<uint8_t> tr(richYkb.begin(), richYkb.begin() + static_cast<std::ptrdiff_t>(cut));
        char errBuf[256] = {0};
        YkVmModule* m = ykvm_load_module(tr.data(), tr.size(), errBuf, sizeof(errBuf));
        YK_ASSERT_TRUE(m == nullptr);
        YK_ASSERT_TRUE(errBuf[0] != '\0');
    }
    for (size_t cut = 1u; cut < std::min<size_t>(48u, richYkb.size()); ++cut) {
        std::vector<uint8_t> tr(richYkb.begin(), richYkb.begin() + static_cast<std::ptrdiff_t>(cut));
        char errBuf[256] = {0};
        YkVmModule* m = ykvm_load_module(tr.data(), tr.size(), errBuf, sizeof(errBuf));
        YK_ASSERT_TRUE(m == nullptr);
    }
    for (size_t cut = richYkb.size() - 64u; cut < richYkb.size(); ++cut) {
        std::vector<uint8_t> tr(richYkb.begin(), richYkb.begin() + static_cast<std::ptrdiff_t>(cut));
        char errBuf[256] = {0};
        YkVmModule* m = ykvm_load_module(tr.data(), tr.size(), errBuf, sizeof(errBuf));
        YK_ASSERT_TRUE(m == nullptr);
    }
    // 尾部冗余脏字节也必须拒绝
    {
        auto trailing = richYkb;
        trailing.push_back(0x00u);
        expectBadBytecode(trailing, "trailing bytes");
    }

    // 3. 合成线格式基准自检（确保未篡改的基线样本合法通过，随后逐项单点注入破坏确保精准命中校验分支）
    {
        M64SyntheticSpec base;
        // 同时验证常量池中含内嵌 NUL 的字符串字面量在运行时常量中仍然合法
        base.const1Bytes = std::string("a\0b", 3u);
        auto okBytes = buildM64SyntheticYkb(base);
        char errBuf[256] = {0};
        YkVmModule* okMod = ykvm_load_module(okBytes.data(), okBytes.size(), errBuf, sizeof(errBuf));
        YK_ASSERT_TRUE(okMod != nullptr);
        YK_ASSERT_EQ(okMod->consts[1].str_len, 3u);
        ykvm_free_module(okMod);
    }

    auto expectSpecRejected = [&](const M64SyntheticSpec& sp, const char* substr = nullptr) { expectBadBytecode(buildM64SyntheticYkb(sp), substr); };

    // 3a. 字符串长度越界、非法 UTF-8、元数据字符串含内嵌 NUL、节计数溢出
    {
        M64SyntheticSpec s;
        s.rawModNameLenOverride = 0x7FFFFFFFu;
        expectSpecRejected(s);
    }
    {
        M64SyntheticSpec s;
        s.rawBadUtf8ModName = true;
        expectSpecRejected(s, "module name");
    }
    {
        M64SyntheticSpec s;
        s.rawEmbeddedNulModName = true;
        expectSpecRejected(s, "module name");
    }
    for (int which = 0; which < 7; ++which) {
        M64SyntheticSpec s;
        if (which == 0)
            s.overflowFileCount = 0x40000000u;
        if (which == 1)
            s.overflowTypeCount = 0x40000000u;
        if (which == 2)
            s.overflowConstCount = 0x40000000u;
        if (which == 3)
            s.overflowGlobalCount = 0x40000000u;
        if (which == 4)
            s.overflowFuncCount = 0x40000000u;
        if (which == 5)
            s.overflowInsnCount = 0x40000000u;
        if (which == 6)
            s.overflowDepCount = 0x40000000u;
        expectSpecRejected(s);
    }

    // 3b. 非 2 的整数次幂对齐、越界 ref_offset、越界表索引（type/func/global/singleton/import/call_sig）
    {
        M64SyntheticSpec s;
        s.structAlign = 3u;
        expectSpecRejected(s, "alignment");
    }
    {
        M64SyntheticSpec s;
        s.classHeapAlign = 6u;
        expectSpecRejected(s, "alignment");
    }
    {
        M64SyntheticSpec s;
        s.global0ExplicitAlign = 5u;
        expectSpecRejected(s, "alignment");
    }
    {
        M64SyntheticSpec s;
        s.structRefOffset = 4u; // 4 + 8 > 8
        expectSpecRejected(s, "ref_offset");
    }
    {
        M64SyntheticSpec s;
        s.classRefOffset = 4u; // 位于 YkObjHeader 内部
        expectSpecRejected(s, "ref_offset");
    }
    {
        M64SyntheticSpec s;
        s.structFieldTypeIdx = 99u;
        expectSpecRejected(s, "type_idx");
    }
    {
        M64SyntheticSpec s;
        s.global0TypeIdx = 99u;
        expectSpecRejected(s, "global metadata");
    }
    {
        M64SyntheticSpec s;
        s.initFuncIdx = 99;
        expectSpecRejected(s, "entry function index");
    }
    {
        M64SyntheticSpec s;
        s.mainFuncIdx = 99;
        expectSpecRejected(s, "entry function index");
    }
    {
        M64SyntheticSpec s;
        s.itableMethodFuncIdx = 99u;
        expectSpecRejected(s, "itable func index");
    }
    {
        M64SyntheticSpec s;
        s.baseVtableToStrFuncIdx = 99u;
        expectSpecRejected(s, "base vtable func index");
    }
    {
        M64SyntheticSpec s;
        s.singletonInitFuncIdx = 99u;
        expectSpecRejected(s, "singleton");
    }
    {
        M64SyntheticSpec s;
        s.callSigParamTypeIdx = 99u;
        expectSpecRejected(s, "call signature");
    }
    {
        M64SyntheticSpec s;
        s.importCallSigIdx = 99u;
        expectSpecRejected(s, "import function");
    }

    // 3c. 逐指令校验器矩阵：未知操作码、越界寄存器、连续调用参数窗越界、越界跳转 PC、越界表下标
    auto expectInsnsRejected = [&](std::vector<uint64_t> insns, const char* substr = nullptr, uint16_t regCnt = 8u) {
        M64SyntheticSpec s;
        s.fnRegCount = regCnt;
        s.fnInsns = std::move(insns);
        expectSpecRejected(s, substr);
    };

    // 未知操作码 0xFF 与越界操作码
    expectInsnsRejected({yk_encode_insn_abc(0xFFu, 0u, 0u, 0u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "unknown opcode");
    expectInsnsRejected({yk_encode_insn_abc(static_cast<uint8_t>(YK_OP_CTOR_LEAVE + 1u), 0u, 0u, 0u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "unknown opcode");

    // 对象守卫与构造边界指令（.ykb 3.0）：寄存器须为引用 / 类对象，守卫种类与诊断标签常量须合法
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_OBJ_GUARD, YK_OBJ_GUARD_MEMBER, 0u, YK_OBJ_GUARD_NO_LABEL), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "obj_guard");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_OBJ_GUARD, 3u, 4u, YK_OBJ_GUARD_NO_LABEL), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "obj_guard");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_OBJ_GUARD, YK_OBJ_GUARD_MEMBER, 4u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "obj_guard");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_OBJ_GUARD, YK_OBJ_GUARD_FIELD, 4u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "obj_guard");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_CTOR_ENTER, 0u, 2u, 0u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "ctor_enter");

    // 寄存器 a / b / c >= reg_count
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_CONST_POOL, 0u, 8u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "constant pool");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_ADD, YK_STY_I32, 0u, 8u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "register");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_ADD, YK_STY_I32, 0u, 0u, 8u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "register");

    // 连续实参寄存器窗口越界（CALL / VCALL / CALL_CLOSURE / CALL_IMPORT / RAW_ARRAY_COPY / STR_DECODE_NEXT）
    {
        // 让被调函数 1 拥有 2 个形参，而从 reg 7 发起 CALL（7 + 2 > 8）
        M64SyntheticSpec s;
        s.fn1ParamCount = 2u;
        s.fnRegCount = 8u;
        s.fnInsns = {yk_encode_insn_abc(YK_OP_CALL, 0u, 0u, 7u, 1u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)};
        expectSpecRejected(s, "register window");
    }
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_VCALL, 1u, 0u, 6u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "vcall"); // 6 + 1 + 2 = 9 > 8
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_CALL_CLOSURE, 1u, 0u, 7u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "call_closure"); // 7 + 1 + 1 = 9 > 8
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_CALL_IMPORT, 1u, 0u, 8u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "call_import");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_RAW_ARRAY_COPY, 0u, 4u, 0u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "raw_array_copy"); // 4 + 5 = 9 > 8
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_STR_DECODE_NEXT, 0u, 0u, 2u, 7u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "decode_next"); // 7 + 2 = 9 > 8

    // 越界 JMP / BR_FALSE 目标 PC
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_JMP, 0u, 0u, 2u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "jump target");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_BR_FALSE, 0u, 0u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "branch target");

    // 越界常量池、全局槽、函数、单例、导入、虚分派签名、回调签名、类型与字段下标
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_CONST_POOL, 0u, 0u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "constant pool");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_CONST_POOL, 1u, 2u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "constant pool"); // const 0 是数值而非字符串
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_LOAD_GLOBAL, YK_STY_I32, 0u, 5u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "load_global");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_STORE_GLOBAL, YK_STY_I32, 0u, 5u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "store_global");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_GLOBAL_IS_READY, 0u, 7u, 5u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "global_is_ready");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_CALL, 0u, 0u, 0u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "call target");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_CLOSURE_NEW, 0u, 5u, 0u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "closure_new");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_GET_SINGLETON, 0u, 4u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "get_singleton");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_CALL_IMPORT, 0u, 0u, 0u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "call_import");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_VCALL, 1u, 0u, 0u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "vcall");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_CALLBACK_ALLOC, 0u, 7u, 5u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "callback_alloc");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_CLASS_ALLOC, 0u, 4u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "class_alloc");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_RAW_ARRAY_NEW, 0u, 6u, 0u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "raw_array_new");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_MOV, YK_STY_AGG, 3u, 3u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "aggregate mov");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_FIELD_GET, YK_STY_STR, 2u, 3u, 5u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "field index");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_CLASS_FIELD_GET, YK_STY_STR, 2u, 4u, 5u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "field index");

    // YK_OP_CLOSURE_NEW 目标函数缺少合法 closure_type_sig（空串或非 Fn(...)->R）必须拒绝，合法签名则放行
    {
        M64SyntheticSpec sEmpty;
        sEmpty.fnInsns = {yk_encode_insn_abc(YK_OP_CLOSURE_NEW, 0u, 5u, 0u, 1u), yk_encode_insn_aimm(YK_OP_CONST_POOL, 0u, 0u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)};
        expectSpecRejected(sEmpty, "closure_type_sig");

        M64SyntheticSpec sBadSig = sEmpty;
        sBadSig.fn1ClosureSig = "Int->Int";
        expectSpecRejected(sBadSig, "closure_type_sig");

        M64SyntheticSpec sGoodSig = sEmpty;
        sGoodSig.fn1ClosureSig = "Fn()->wire_probe.C";
        auto goodBytes = buildM64SyntheticYkb(sGoodSig);
        char errBuf[256] = {0};
        YkVmModule* goodMod = ykvm_load_module(goodBytes.data(), goodBytes.size(), errBuf, sizeof(errBuf));
        YK_ASSERT_TRUE(goodMod != nullptr);
        ykvm_free_module(goodMod);
    }
}

YK_TEST(m6_4_proven_shared_generic_transition_and_m5_dispatch_rejection) {
    yk_vm_install();

    TempDirGuard tmp("m6_4_proven");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";

    auto readAllBytes = [](const fs::path& p) {
        std::ifstream ifs(p, std::ios::binary);
        YK_ASSERT_TRUE(static_cast<bool>(ifs));
        return std::vector<uint8_t>((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    };

    // 1. 验证内部桥接 ykrt_space_hot_replace_modules_proven 五元组仅在单次事务放行经证明的共享泛型体变更，绝不作持久开关，也绝不绕过 sig_hash
    {
        const std::string libV1 = R"(
namespace p_lib

public var callHits: Int = 0

public fun <T> chooseShared(first: T, second: T): T {
    callHits += 1
    return first
}

public fun readHits(): Int = callHits
)";
        const std::string libV2 = R"(
namespace p_lib

public var callHits: Int = 0

public fun <T> chooseShared(first: T, second: T): T {
    callHits += 10
    val picked = first
    return picked
}

public fun readHits(): Int = callHits
)";
        const std::string libV2HelperEdit = R"(
namespace p_lib

public var callHits: Int = 0

public fun <T> chooseShared(first: T, second: T): T {
    callHits += 10
    val picked = first
    return picked
}

public fun readHits(): Int = callHits + 1000
)";
        const std::string libV3ChangedAgain = R"(
namespace p_lib

public var callHits: Int = 0

public fun <T> chooseShared(first: T, second: T): T {
    callHits += 100
    return second
}

public fun readHits(): Int = callHits
)";
        const std::string appSrc = R"(
namespace p_app

import p_lib.*

public fun runApp(): String {
    val s = chooseShared<String>("alpha", "beta")
    return s + ":" + readHits().toString()
}
)";

        writeLfFile(tmp.dir / "p_lib/yaniko.module.yaml", "name: p_lib\n");
        writeLfFile(tmp.dir / "p_lib/src/Lib.yk", libV1);
        writeLfFile(tmp.dir / "p_app/yaniko.module.yaml", "name: p_app\ndependencies:\n  p_lib:\n    path: ../p_lib\n");
        writeLfFile(tmp.dir / "p_app/src/App.yk", appSrc);

        fs::path outV1 = tmp.dir / "out_v1";
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "p_app").wstring() + L"\" --out \"" + outV1.wstring() + L"\"").exitCode, 0);
        auto lib1Bytes = readAllBytes(outV1 / "p_lib.ykb");
        auto app1Bytes = readAllBytes(outV1 / "p_app.ykb");

        writeLfFile(tmp.dir / "p_lib/src/Lib.yk", libV2);
        fs::path outV2 = tmp.dir / "out_v2";
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "p_lib").wstring() + L"\" --out \"" + outV2.wstring() + L"\"").exitCode, 0);
        auto lib2Bytes = readAllBytes(outV2 / "p_lib.ykb");

        writeLfFile(tmp.dir / "p_lib/src/Lib.yk", libV2HelperEdit);
        fs::path outV2b = tmp.dir / "out_v2b";
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "p_lib").wstring() + L"\" --out \"" + outV2b.wstring() + L"\"").exitCode, 0);
        auto lib2bBytes = readAllBytes(outV2b / "p_lib.ykb");

        writeLfFile(tmp.dir / "p_lib/src/Lib.yk", libV3ChangedAgain);
        fs::path outV3 = tmp.dir / "out_v3";
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "p_lib").wstring() + L"\" --out \"" + outV3.wstring() + L"\"").exitCode, 0);
        auto lib3Bytes = readAllBytes(outV3 / "p_lib.ykb");

        // 从已解析模块中提取 chooseShared 的精确 body_key 与新旧指纹
        char err[256] = {0};
        YkVmModule* m1 = ykvm_load_module(lib1Bytes.data(), lib1Bytes.size(), err, sizeof(err));
        YkVmModule* m2 = ykvm_load_module(lib2Bytes.data(), lib2Bytes.size(), err, sizeof(err));
        YK_ASSERT_TRUE(m1 != nullptr && m2 != nullptr);
        YK_ASSERT_EQ(m1->export_body_contract_count, 1u);
        YK_ASSERT_EQ(m2->export_body_contract_count, 1u);
        std::string bodyKey = m1->export_body_contracts[0].key;
        uint64_t h1 = m1->export_body_contracts[0].hash;
        uint64_t h2 = m2->export_body_contracts[0].hash;
        YK_ASSERT_TRUE(h1 != h2);
        ykvm_free_module(m1);
        ykvm_free_module(m2);

        for (int gcStress : {0, 1}) {
            std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
            yk_space_set_gc_stress(sp.get(), gcStress);
            yk_space_register_std_natives(sp.get());
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module(sp.get(), lib1Bytes.data(), lib1Bytes.size(), nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module(sp.get(), app1Bytes.data(), app1Bytes.size(), nullptr, 0u), YK_OK);

            YkString* r1 = nullptr;
            YK_ASSERT_EQ(m6Call0(sp.get(), "p_app", "runApp", "String", &r1), YK_OK);
            YK_ASSERT_EQ(std::string(yk_string_data(r1), yk_string_len(r1)), "alpha:1");

            // 公开 API 不传证明五元组时，严格拒绝函数体契约漂移
            YK_ASSERT_EQ(yk_space_hot_replace_module(sp.get(), lib2Bytes.data(), lib2Bytes.size()), YK_ERR_BAD_MODULE);
            YK_ASSERT_CONTAINS(std::string(yk_space_last_error(sp.get())), "body fingerprint mismatch");

            // 错误的 expected_old_hash 或错误的 importer_module 同样拒绝
            YkBytecodePatch patch2{lib2Bytes.data(), lib2Bytes.size()};
            YkProvenBodyTransition badOld{"p_app", "p_lib", bodyKey.c_str(), h1 ^ 1ULL, h2};
            YK_ASSERT_EQ(ykrt_space_hot_replace_modules_proven(sp.get(), &patch2, 1u, &badOld, 1u), YK_ERR_BAD_MODULE);
            YkProvenBodyTransition badImp{"other_app", "p_lib", bodyKey.c_str(), h1, h2};
            YK_ASSERT_EQ(ykrt_space_hot_replace_modules_proven(sp.get(), &patch2, 1u, &badImp, 1u), YK_ERR_BAD_MODULE);

            // 提交精确匹配的五元组后放行单次事务，且 callHits 顶层状态保留（1 + 10 = 11）
            YkProvenBodyTransition goodTr{"p_app", "p_lib", bodyKey.c_str(), h1, h2};
            YK_ASSERT_EQ(ykrt_space_hot_replace_modules_proven(sp.get(), &patch2, 1u, &goodTr, 1u), YK_OK);
            YkString* r2 = nullptr;
            YK_ASSERT_EQ(m6Call0(sp.get(), "p_app", "runApp", "String", &r2), YK_OK);
            YK_ASSERT_EQ(std::string(yk_string_data(r2), yk_string_len(r2)), "alpha:11");

            // 后续仅修改非泛型辅助函数（chooseShared 保持 h2 不变）可通过公开 API 正常热替换
            YK_ASSERT_EQ(yk_space_hot_replace_module(sp.get(), lib2bBytes.data(), lib2bBytes.size()), YK_OK);
            YkString* r2b = nullptr;
            YK_ASSERT_EQ(m6Call0(sp.get(), "p_app", "runApp", "String", &r2b), YK_OK);
            YK_ASSERT_EQ(std::string(yk_string_data(r2b), yk_string_len(r2b)), "alpha:1021");

            // 后续再次改动 chooseShared（h2 -> h3）而无新证明时必须再次拒绝，证明五元组绝非持久白名单开关
            YK_ASSERT_EQ(yk_space_hot_replace_module(sp.get(), lib3Bytes.data(), lib3Bytes.size()), YK_ERR_BAD_MODULE);
            YkString* rStill2b = nullptr;
            YK_ASSERT_EQ(m6Call0(sp.get(), "p_app", "runApp", "String", &rStill2b), YK_OK);
            YK_ASSERT_EQ(std::string(yk_string_data(rStill2b), yk_string_len(rStill2b)), "alpha:1031");
        }
    }

    // 2. 验证 M5 多描述符泛型实例的 equality_key 改变或共享/特化分派描述符拆分改变时被保守拒绝且不破坏 v1 状态
    {
        const std::string eqV1 = R"(
namespace eq_mod

fun eqTagA(x: String): Int = 10
fun eqTagA(x: AnyRef): Int = 20

public class SplitBox<T>(public val v: T) {
    public fun equals(other: SplitBox<T>): Boolean = eqTagA(v) == eqTagA(other.v)
}

var liveA: AnyRef? = null
var liveB: AnyRef? = null

public fun setupBoxes() {
    liveA = SplitBox<String>("hello")
    liveB = SplitBox<String>("world")
}

public fun checkBoxesEqual(): Boolean = (liveA == liveB)
)";
        const std::string eqV2ChangedKey = R"(
namespace eq_mod

fun eqTagB(x: String): Int = 10
fun eqTagB(x: AnyRef): Int = 99

public class SplitBox<T>(public val v: T) {
    public fun equals(other: SplitBox<T>): Boolean = eqTagB(v) == eqTagB(other.v)
}

var liveA: AnyRef? = null
var liveB: AnyRef? = null

public fun setupBoxes() {
    liveA = SplitBox<String>("hello")
    liveB = SplitBox<String>("world")
}

public fun checkBoxesEqual(): Boolean = (liveA == liveB)
)";
        const std::string sharedV1 = R"(
namespace eq_mod

public class MorphBox<T>(public val v: T)

var heldShared: AnyRef? = null
var heldErase: AnyRef? = null

public fun initShared() {
    heldShared = MorphBox<String>("s")
    heldErase = MorphBox<AnyRef>("a")
}

public fun isHeldMorph(): Boolean = (heldShared != null && heldErase != null)
)";
        const std::string splitV2FromShared = R"(
namespace eq_mod

fun morphKind(x: String): String = "str:" + x
fun morphKind(x: AnyRef): String = "any"

public class MorphBox<T>(public val v: T) {
    public fun toString(): String = morphKind(v)
}

var heldShared: AnyRef? = null
var heldErase: AnyRef? = null

public fun initShared() {
    heldShared = MorphBox<String>("s")
    heldErase = MorphBox<AnyRef>("a")
}

public fun isHeldMorph(): Boolean = (heldShared != null && heldErase != null)
)";

        auto compileSingle = [](const std::string& src) {
            YkCompileOptions co{};
            co.module_name = "eq_mod";
            co.file_path = "EqMod.yk";
            co.source_utf8 = src.data();
            co.source_len = src.size();
            co.mode = YK_COMPILE_BYTECODE;
            co.arch = YK_ARCH_X64;
            std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> r(yk_compile(&co), yk_compile_result_destroy);
            YK_ASSERT_TRUE(r && yk_compile_succeeded(r.get()));
            size_t sz = 0;
            const uint8_t* p = yk_compile_output_bytes(r.get(), &sz);
            return std::vector<uint8_t>(p, p + sz);
        };

        auto bEq1 = compileSingle(eqV1);
        auto bEq2 = compileSingle(eqV2ChangedKey);
        {
            std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
            yk_space_register_std_natives(sp.get());
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module(sp.get(), bEq1.data(), bEq1.size(), nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(m6Call0(sp.get(), "eq_mod", "setupBoxes", "Unit", nullptr), YK_OK);
            uint8_t eqOut = 0u;
            YK_ASSERT_EQ(m6Call0(sp.get(), "eq_mod", "checkBoxesEqual", "Boolean", &eqOut), YK_OK);
            YK_ASSERT_EQ(eqOut, 1u);

            // SplitBox$String 的 equality_key 改变必须被拒绝，且既有实例保持正常
            YK_ASSERT_EQ(yk_space_hot_replace_module(sp.get(), bEq2.data(), bEq2.size()), YK_ERR_BAD_MODULE);
            eqOut = 0u;
            YK_ASSERT_EQ(m6Call0(sp.get(), "eq_mod", "checkBoxesEqual", "Boolean", &eqOut), YK_OK);
            YK_ASSERT_EQ(eqOut, 1u);
        }

        auto bSh1 = compileSingle(sharedV1);
        auto bSh2 = compileSingle(splitV2FromShared);
        {
            std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
            yk_space_register_std_natives(sp.get());
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module(sp.get(), bSh1.data(), bSh1.size(), nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(m6Call0(sp.get(), "eq_mod", "initShared", "Unit", nullptr), YK_OK);

            // 既有存活共享实例 MorphBox$AnyRef 在 v2 中新拆出 MorphBox$String 分派描述符时必须被拒绝
            YK_ASSERT_EQ(yk_space_hot_replace_module(sp.get(), bSh2.data(), bSh2.size()), YK_ERR_BAD_MODULE);
            uint8_t stillOk = 0u;
            YK_ASSERT_EQ(m6Call0(sp.get(), "eq_mod", "isHeldMorph", "Boolean", &stillOk), YK_OK);
            YK_ASSERT_EQ(stillOk, 1u);
        }
    }
}

YK_TEST(m6_5_compiler_h_api_stability_diagnostics_and_leak_free) {
    static_assert(YK_COMPILER_ABI_VERSION == 1u, "M6.5 requires YK_COMPILER_ABI_VERSION == 1u");
    static_assert(YK_DEV_ABI_VERSION == 1u, "M6.5 requires YK_DEV_ABI_VERSION == 1u");

    // 1. 非法编译选项不得抛出异常，且应返回带诊断的失败结果
    {
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> bad1(yk_compile(nullptr), yk_compile_result_destroy);
        YK_ASSERT_TRUE(bad1 != nullptr);
        YK_ASSERT_EQ(yk_compile_succeeded(bad1.get()), 0);
        YK_ASSERT_TRUE(yk_compile_diag_count(bad1.get()) >= 1u);
        const YkDiagnostic* d0 = yk_compile_diag_at(bad1.get(), 0u);
        YK_ASSERT_TRUE(d0 != nullptr && d0->is_error == 1 && d0->message != nullptr);
        YK_ASSERT_TRUE(yk_compile_diag_at(bad1.get(), 999u) == nullptr);
        size_t sz = 123u;
        YK_ASSERT_TRUE(yk_compile_output_bytes(bad1.get(), &sz) == nullptr);
        YK_ASSERT_EQ(sz, 0u);
    }

    // 2. 结构化诊断定位（文件、行号、列号、英文错误文本）
    {
        const std::string brokenSrc = "namespace bad_mod\n\npublic fun broken(): Int {\n    return \"not_an_int\"\n}\n";
        YkCompileOptions co{};
        co.module_name = "bad_mod";
        co.file_path = "BrokenFile.yk";
        co.source_utf8 = brokenSrc.data();
        co.source_len = brokenSrc.size();
        co.mode = YK_COMPILE_BYTECODE;
        co.arch = YK_ARCH_X64;
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> res(yk_compile(&co), yk_compile_result_destroy);
        YK_ASSERT_TRUE(res != nullptr);
        YK_ASSERT_EQ(yk_compile_succeeded(res.get()), 0);
        YK_ASSERT_TRUE(yk_compile_diag_count(res.get()) >= 1u);
        const YkDiagnostic* d = yk_compile_diag_at(res.get(), 0u);
        YK_ASSERT_TRUE(d != nullptr);
        YK_ASSERT_EQ(std::string(d->file), "BrokenFile.yk");
        YK_ASSERT_EQ(d->line, 4u);
        YK_ASSERT_EQ(d->is_error, 1);
        YK_ASSERT_TRUE(std::string(d->message).size() > 0u);
    }

    // 3. 多模块内存编译（含 is_api 可见性传递与 C11 / Bytecode 双模式）及多次重复编译稳定性
    const std::string baseSrc = "namespace m_base\npublic struct PairVal(public val a: Int, public val b: Int)\npublic fun sumPair(p: PairVal): Int = p.a + p.b\n";
    const std::string midSrc = "namespace m_mid\nimport m_base.*\npublic fun makeAndSum(x: Int): Int = sumPair(PairVal(x, x * 2))\n";
    const std::string topSrc = "namespace m_top\nimport m_mid.*\npublic fun entryVal(): Int = makeAndSum(14)\n";

    YkSourceFile baseSf{"m_base.yk", baseSrc.data(), baseSrc.size()};
    YkSourceFile midSf{"m_mid.yk", midSrc.data(), midSrc.size()};
    YkSourceFile topSf{"m_top.yk", topSrc.data(), topSrc.size()};

    for (int iter = 0; iter < 64; ++iter) {
        YkCompileModuleOptions baseOpt{"m_base", &baseSf, 1u, nullptr, 0u, YK_COMPILE_BYTECODE, YK_ARCH_X64};
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> baseRes(yk_compile_module(&baseOpt), yk_compile_result_destroy);
        YK_ASSERT_TRUE(baseRes && yk_compile_succeeded(baseRes.get()) == 1);

        YkDepModule midDep{"m_base", 0, &baseSf, 1u};
        YkCompileModuleOptions midOpt{"m_mid", &midSf, 1u, &midDep, 1u, YK_COMPILE_BYTECODE, YK_ARCH_X64};
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> midRes(yk_compile_module(&midOpt), yk_compile_result_destroy);
        YK_ASSERT_TRUE(midRes && yk_compile_succeeded(midRes.get()) == 1);

        YkDepModule topDep{"m_mid", 0, &midSf, 1u};
        const YkCompileResult* linkedDeps[1] = {midRes.get()};
        YkCompileModuleOptions topOpt{"m_top", &topSf, 1u, &topDep, 1u, (iter % 2 == 0) ? YK_COMPILE_BYTECODE : YK_COMPILE_C11, YK_ARCH_X64};
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> topRes(yk_compile_linked(&topOpt, nullptr, 0u, linkedDeps), yk_compile_result_destroy);
        YK_ASSERT_TRUE(topRes && yk_compile_succeeded(topRes.get()) == 1);
        size_t outSz = 0u;
        YK_ASSERT_TRUE(yk_compile_output_bytes(topRes.get(), &outSz) != nullptr && outSz > 0u);
        if (iter % 2 == 1) {
            YK_ASSERT_TRUE(std::string(yk_compile_module_symbol(topRes.get())).find("yk_") == 0u);
        }
    }
}

YK_TEST(m6_5_ykdev_const_val_inline_default_spec_and_shared_generic_judge) {
    yk_vm_install();

    TempDirGuard tmp("m6_5_judge");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";

    const std::string libV1 = R"(
namespace j_lib

public interface Drawable {
    public fun draw(): String
}

public const val UNUSED_CONST: Int = 1
public const val MAX_SIZE: Int = 100
public const val AOT_CONST: Int = 7

public object Limits {
    public const val CAP: Int = 10
}

public class Panel(public val title: String) {
    public companion {
        public const val VER: Int = 1
    }
}

public inline fun unusedInline(x: Int): Int = x + 1
public inline fun appInline(s: String): String = "[v1:" + s + "]"
public inline fun aotInline(x: Int): Int = x * 2

public fun withDefault(a: Int, b: Int = 5): Int = a + b

public fun <T> valSpec(x: T): T = x

public fun helper(x: AnyRef): String = "any"

public fun <T: AnyRef> filterMatch(candidate: AnyRef, fallback: T): String {
    if (candidate is T) {
        return "hit1:" + helper(fallback)
    }
    return "miss1:" + helper(fallback)
}

public fun <A, B> checkPair(x: AnyRef): Boolean = x is A
)";

    const std::string appV1 = R"(
namespace j_app

import j_lib.*

public var appCounter: Int = 0

public fun runApp(): String {
    appCounter += 1
    val total = MAX_SIZE + Limits.CAP + Panel.VER + withDefault(3) + valSpec<Int>(4)
    return appInline(total.toString()) + "#c=" + appCounter.toString()
}
)";

    const std::string aotSrc = R"(
namespace j_aot

import j_lib.*

class MyWidget(public val tag: String) : Drawable {
    public override fun draw(): String = "W:" + tag
}

class OtherBox(public val id: Int)

public fun probeAotMatch(matchSelf: Boolean): String {
    val w = MyWidget("ok")
    val cand: AnyRef = if (matchSelf) w else OtherBox(1)
    val explicitDef = withDefault(10, 20)
    val pairOk = checkPair<MyWidget, OtherBox>(w)
    val fixed = AOT_CONST + aotInline(3) + valSpec<Int>(2) + explicitDef
    return filterMatch<MyWidget>(cand, w) + "|pair=" + pairOk.toString() + "|fix=" + fixed.toString()
}
)";

    // 先在磁盘上用 yani build --aot 编出 j_aot.ykn，同时用 yk_compile_module(YK_COMPILE_C11) 生成注册后立即销毁的 YkCompileResult
    writeLfFile(tmp.dir / "j_lib/yaniko.module.yaml", "name: j_lib\n");
    writeLfFile(tmp.dir / "j_lib/src/Lib.yk", libV1);
    writeLfFile(tmp.dir / "j_aot/yaniko.module.yaml", "name: j_aot\ndependencies:\n  j_lib:\n    path: ../j_lib\n");
    writeLfFile(tmp.dir / "j_aot/src/Aot.yk", aotSrc);
    fs::path aotOutDir = tmp.dir / "aot_out";
    ProcOut buildAot = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + (tmp.dir / "j_aot").wstring() + L"\" --out \"" + aotOutDir.wstring() + L"\"");
    YK_ASSERT_EQ(buildAot.exitCode, 0);
    std::string aotYknPath = (aotOutDir / "j_aot.ykn").generic_string();

    auto makeLibVariant = [&](const std::string& unusedVal, const std::string& maxSize, const std::string& capVal, const std::string& verVal, const std::string& appInlPfx, const std::string& defB, const std::string& aotConst,
                              const std::string& extraOverload, const std::string& matchPfx, const std::string& pairExpr) {
        std::string s = "namespace j_lib\n\n"
                        "public interface Drawable {\n    public fun draw(): String\n}\n\n"
                        "public const val UNUSED_CONST: Int = " +
                        unusedVal + "\n" + "public const val MAX_SIZE: Int = " + maxSize + "\n" + "public const val AOT_CONST: Int = " + aotConst + "\n\n" + "public object Limits {\n    public const val CAP: Int = " + capVal + "\n}\n\n" +
                        "public class Panel(public val title: String) {\n    public companion {\n        public const val VER: Int = " + verVal + "\n    }\n}\n\n" + "public inline fun unusedInline(x: Int): Int = x + 999\n" +
                        "public inline fun appInline(s: String): String = \"[" + appInlPfx + ":\" + s + \"]\"\n" + "public inline fun aotInline(x: Int): Int = x * 2\n\n" + "public fun withDefault(a: Int, b: Int = " + defB +
                        "): Int = a + b\n\n" + "public fun <T> valSpec(x: T): T = x\n\n" + "public fun helper(x: AnyRef): String = \"any\"\n" + extraOverload + "\n" +
                        "public fun <T: AnyRef> filterMatch(candidate: AnyRef, fallback: T): String {\n"
                        "    if (candidate is T) {\n        return \"" +
                        matchPfx + "_hit:\" + helper(fallback)\n    }\n    return \"" + matchPfx + "_miss:\" + helper(fallback)\n}\n\n" + "public fun <A, B> checkPair(x: AnyRef): Boolean = " + pairExpr + "\n";
        return s;
    };

    for (int gcStress : {0, 1}) {
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
        yk_space_set_gc_stress(sp.get(), gcStress);
        YK_ASSERT_EQ(yk_space_register_std_natives(sp.get()), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), YK_STD_YKB_PATH, nullptr, 0u), YK_OK);

        YkDevSessionOptions sopt{};
        sopt.enable_file_watcher = 0;
        std::unique_ptr<YkDevSession, decltype(&yk_dev_session_destroy)> dev(yk_dev_session_create(sp.get(), &sopt), yk_dev_session_destroy);
        YK_ASSERT_TRUE(dev != nullptr);

        YkSourceFile libSf1{"j_lib.yk", libV1.data(), libV1.size()};
        YkDevModuleSpec libSpec{};
        libSpec.module_name = "j_lib";
        libSpec.memory_files = &libSf1;
        libSpec.memory_file_count = 1u;
        YK_ASSERT_EQ(yk_dev_add_bytecode_module(dev.get(), &libSpec), YK_OK);

        YkSourceFile appSf1{"j_app.yk", appV1.data(), appV1.size()};
        YkDevDepSpec appDep{"j_lib", 0};
        YkDevModuleSpec appSpec{};
        appSpec.module_name = "j_app";
        appSpec.memory_files = &appSf1;
        appSpec.memory_file_count = 1u;
        appSpec.deps = &appDep;
        appSpec.dep_count = 1u;
        YK_ASSERT_EQ(yk_dev_add_bytecode_module(dev.get(), &appSpec), YK_OK);

        YK_ASSERT_EQ(yk_dev_load_modules(dev.get()), YK_OK);
        YK_ASSERT_EQ(yk_dev_generation(dev.get()), 1u);

        // 装入 AOT 下游 j_aot.ykn 并注册其编译快照，随后立即销毁 YkCompileResult 验证无悬垂借用
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), aotYknPath.c_str(), nullptr, 0u), YK_OK);
        {
            YkSourceFile aotSf{"j_aot.yk", aotSrc.data(), aotSrc.size()};
            YkDepModule aotDepMod{"j_lib", 0, &libSf1, 1u};
            YkCompileModuleOptions aotCo{"j_aot", &aotSf, 1u, &aotDepMod, 1u, YK_COMPILE_C11, YK_ARCH_X64};
            YkCompileResult* aotRes = yk_compile_module(&aotCo);
            YK_ASSERT_TRUE(aotRes != nullptr && yk_compile_succeeded(aotRes) == 1);
            YkDevDepSpec aotDevDep{"j_lib", 0};
            YkDevAotModuleSpec aotSpec{"j_aot", aotRes, &aotDevDep, 1u};
            YK_ASSERT_EQ(yk_dev_register_aot_module(dev.get(), &aotSpec), YK_OK);
            yk_compile_result_destroy(aotRes);
        }

        auto callApp = [&]() {
            YkString* out = nullptr;
            YK_ASSERT_EQ(m6Call0(sp.get(), "j_app", "runApp", "String", &out), YK_OK);
            return std::string(yk_string_data(out), yk_string_len(out));
        };
        auto callAot = [&](bool matchSelf) {
            uint8_t arg = matchSelf ? 1u : 0u;
            YkString* out = nullptr;
            YK_ASSERT_EQ(m6Call(sp.get(), "j_aot", "probeAotMatch", {"Boolean"}, "String", &arg, &out), YK_OK);
            return std::string(yk_string_data(out), yk_string_len(out));
        };

        // 100 + 10 + 1 + 8 + 4 = 123
        YK_ASSERT_EQ(callApp(), "[v1:123]#c=1");
        // fixed = 7 + 6 + 2 + 30 = 45
        YK_ASSERT_EQ(callAot(true), "hit1:any|pair=true|fix=45");
        YK_ASSERT_EQ(callAot(false), "miss1:any|pair=true|fix=45");

        // 1. 相同内容重复通知为无操作（IDLE）
        YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &libSf1, 1u), YK_OK);
        const YkDevEvent* ev = nullptr;
        YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_IDLE);
        YK_ASSERT_EQ(yk_dev_generation(dev.get()), 1u);

        // 2. 修改未消费的 UNUSED_CONST 与 unusedInline：仅热替换 j_lib，不重编 j_app，也不拒绝 j_aot
        std::string libUnusedEdit = makeLibVariant("999", "100", "10", "1", "v1", "5", "7", "", "v2m", "x is A");
        // 先单独测试仅改 UNUSED_CONST + unusedInline（保持 filterMatch 原样，这样连 transition 都无需触发重编 j_app）
        {
            std::string onlyUnused = libV1;
            size_t pos = onlyUnused.find("UNUSED_CONST: Int = 1");
            YK_ASSERT_TRUE(pos != std::string::npos);
            onlyUnused.replace(pos, std::strlen("UNUSED_CONST: Int = 1"), "UNUSED_CONST: Int = 888");
            YkSourceFile sf{"j_lib.yk", onlyUnused.data(), onlyUnused.size()};
            YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &sf, 1u), YK_OK);
            YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_APPLIED);
            YK_ASSERT_TRUE(ev != nullptr);
            YK_ASSERT_EQ(ev->updated_module_count, 1u);
            YK_ASSERT_EQ(std::string(ev->updated_modules[0]), "j_lib");
            YK_ASSERT_EQ(callApp(), "[v1:123]#c=2");
            YK_ASSERT_EQ(callAot(true), "hit1:any|pair=true|fix=45");
        }

        // 3. 修改共享泛型 filterMatch 函数体（兼容改动 v2m -> v3m 连续两次）：对 j_aot 逻辑实参 MyWidget 重验通过并签发 YkProvenBodyTransition，j_aot 无需重启立即执行新逻辑
        {
            YkSourceFile sf2{"j_lib.yk", libUnusedEdit.data(), libUnusedEdit.size()};
            YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &sf2, 1u), YK_OK);
            YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_APPLIED);
            YK_ASSERT_EQ(ev->updated_module_count, 1u);
            YK_ASSERT_EQ(callAot(true), "v2m_hit:any|pair=true|fix=45");
            YK_ASSERT_EQ(callAot(false), "v2m_miss:any|pair=true|fix=45");

            std::string libSharedV3 = makeLibVariant("999", "100", "10", "1", "v1", "5", "7", "", "v3m", "x is A");
            YkSourceFile sf3{"j_lib.yk", libSharedV3.data(), libSharedV3.size()};
            YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &sf3, 1u), YK_OK);
            YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_APPLIED);
            YK_ASSERT_EQ(callAot(true), "v3m_hit:any|pair=true|fix=45");
        }

        // 4. 修改仅被字节码 j_app 消费的顶层 MAX_SIZE(100->200)、object Limits.CAP(10->20)、companion Panel.VER(1->2)、appInline 与默认参数(5->15)：
        // j_aot 显式传参未消费这些契约，故 ykdev 自动成批重编 [j_lib, j_app]，j_app 立即看到新常量且保留 appCounter 状态
        {
            std::string libBatchApp = makeLibVariant("999", "200", "20", "2", "v2", "15", "7", "", "v3m", "x is A");
            YkSourceFile sf{"j_lib.yk", libBatchApp.data(), libBatchApp.size()};
            YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &sf, 1u), YK_OK);
            YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_APPLIED);
            YK_ASSERT_TRUE(ev != nullptr);
            YK_ASSERT_EQ(ev->updated_module_count, 2u);
            // 200 + 20 + 2 + (3 + 15) + 4 = 244, appCounter preserved (2 -> 3)
            YK_ASSERT_EQ(callApp(), "[v2:244]#c=3");
            YK_ASSERT_EQ(callAot(true), "v3m_hit:any|pair=true|fix=45");
        }

        // 5. 在 j_lib 中新增重载 helper(d: Drawable) 破坏 MyWidget : Drawable 的 B7-8 共享许可：必须拒绝（RESTART_REQUIRED）并保持既有状态无损
        {
            std::string libBreakSharing = makeLibVariant("999", "200", "20", "2", "v2", "15", "7", "public fun helper(d: Drawable): String = d.draw()\n", "v4m", "x is A");
            YkSourceFile sf{"j_lib.yk", libBreakSharing.data(), libBreakSharing.size()};
            YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &sf, 1u), YK_OK);
            YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_RESTART_REQUIRED);
            YK_ASSERT_TRUE(ev != nullptr && std::string(ev->message).find("j_aot") != std::string::npos);
            YK_ASSERT_EQ(callAot(true), "v3m_hit:any|pair=true|fix=45");
        }

        // 6. 修改双类型参数 checkPair<A, B> 将 `x is A` 改为 `x is B`（改变 TypeWitness 槽位绑定 sigHash）：必须拒绝（RESTART_REQUIRED）
        {
            std::string libBreakWitness = makeLibVariant("999", "200", "20", "2", "v2", "15", "7", "", "v3m", "x is B");
            YkSourceFile sf{"j_lib.yk", libBreakWitness.data(), libBreakWitness.size()};
            YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &sf, 1u), YK_OK);
            YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_RESTART_REQUIRED);
            YK_ASSERT_TRUE(ev != nullptr && std::string(ev->message).find("j_aot") != std::string::npos);
            YK_ASSERT_EQ(callAot(true), "v3m_hit:any|pair=true|fix=45");
        }

        // 7. 修改被 AOT 下游内嵌的 AOT_CONST(7 -> 77)：必须拒绝（RESTART_REQUIRED）且指名 const val
        {
            std::string libBreakAotConst = makeLibVariant("999", "200", "20", "2", "v2", "15", "77", "", "v3m", "x is A");
            YkSourceFile sf{"j_lib.yk", libBreakAotConst.data(), libBreakAotConst.size()};
            YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &sf, 1u), YK_OK);
            YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_RESTART_REQUIRED);
            YK_ASSERT_TRUE(ev != nullptr && std::string(ev->message).find("const val") != std::string::npos);
            YK_ASSERT_EQ(callAot(true), "v3m_hit:any|pair=true|fix=45");
        }

        // 8. 拒绝后再次提交合法编辑：对照真实生效快照干净恢复并成功热替换
        {
            std::string libRecover = makeLibVariant("1000", "200", "20", "2", "v2", "15", "7", "", "v5_recovered", "x is A");
            YkSourceFile sf{"j_lib.yk", libRecover.data(), libRecover.size()};
            YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "j_lib", &sf, 1u), YK_OK);
            YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_APPLIED);
            YK_ASSERT_EQ(callAot(true), "v5_recovered_hit:any|pair=true|fix=45");
            YK_ASSERT_EQ(callApp(), "[v2:244]#c=4");
        }
    }
}

YK_TEST(m6_5_yani_run_watch_child_process_integration) {
    TempDirGuard tmp("m6_5_watch_cli");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";

    // 1. --watch 与 --aot 组合必须被明确拒绝
    writeLfFile(tmp.dir / "single.yk", "fun main() { println(\"hi\") }\n");
    ProcOut rejectAot = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" run --watch --aot \"" + (tmp.dir / "single.yk").wstring() + L"\"");
    YK_ASSERT_TRUE(rejectAot.exitCode != 0);
    YK_ASSERT_TRUE(rejectAot.err.find("--watch") != std::string::npos);

    // 2. 真实子进程启动 `yani.exe run --watch --watch-max-events=3 --watch-timeout-ms=20000`
    // 依次写入：(1) 语法错误 -> (2) 结构体布局不兼容改动 -> (3) 合法热替换改动，断言进程不崩溃、状态保留（hits: 1 -> 2）且以退出码 0 干净退出
    const std::string wLibV1 = R"(
namespace w_lib

public struct Config(public val scale: Int)

public var preservedHits: Int = 0

public fun stepAndFormat(): String {
    preservedHits += 1
    val c = Config(10)
    return "v1:hits=" + preservedHits.toString() + ":scale=" + c.scale.toString()
}
)";
    const std::string wLibBrokenSyntax = R"(
namespace w_lib

public fun stepAndFormat(: String {
    return "syntax_err"
)";
    const std::string wLibLayoutReject = R"(
namespace w_lib

public struct Config(public val scale: Int, public val extraField: Int)

public var preservedHits: Int = 0

public fun stepAndFormat(): String {
    preservedHits += 1
    val c = Config(10, 20)
    return "layout_bad"
}
)";
    const std::string wLibV2Valid = R"(
namespace w_lib

public struct Config(public val scale: Int)

public var preservedHits: Int = 0

public fun stepAndFormat(): String {
    preservedHits += 1
    val c = Config(99)
    return "v2:hits=" + preservedHits.toString() + ":scale=" + c.scale.toString()
}
)";
    const std::string wAppSrc = R"(
namespace w_app

import w_lib.*

fun main() {
    println(stepAndFormat())
}
)";

    fs::path libFile = tmp.dir / "w_proj/w_lib/src/Lib.yk";
    fs::path appDir = tmp.dir / "w_proj/w_app";
    writeLfFile(tmp.dir / "w_proj/w_lib/yaniko.module.yaml", "name: w_lib\n");
    writeLfFile(libFile, wLibV1);
    writeLfFile(appDir / "yaniko.module.yaml", "name: w_app\ndependencies:\n  w_lib:\n    path: ../w_lib\n");
    writeLfFile(appDir / "src/App.yk", wAppSrc);

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE outR = nullptr, outW = nullptr, errR = nullptr, errW = nullptr;
    YK_ASSERT_TRUE(CreatePipe(&outR, &outW, &sa, 0) != FALSE);
    YK_ASSERT_TRUE(CreatePipe(&errR, &errW, &sa, 0) != FALSE);
    SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(errR, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = outW;
    si.hStdError = errW;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    std::wstring cmd = L"\"" + yaniExe.wstring() + L"\" run --watch --watch-max-events=3 --watch-timeout-ms=20000 \"" + appDir.wstring() + L"\"";
    PROCESS_INFORMATION pi{};
    BOOL launched = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
    CloseHandle(outW);
    CloseHandle(errW);
    YK_ASSERT_TRUE(launched != FALSE);

    std::mutex ioMtx;
    std::string outCap;
    std::string errCap;
    auto readerFn = [&](HANDLE h, std::string& dst) {
        char buf[1024];
        DWORD n = 0;
        while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n > 0) {
            std::lock_guard<std::mutex> lk(ioMtx);
            dst.append(buf, n);
        }
    };
    std::thread tOut([&] { readerFn(outR, outCap); });
    std::thread tErr([&] { readerFn(errR, errCap); });

    auto waitForStderrSubstr = [&](const std::string& needle, uint32_t maxWaitMs) -> bool {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxWaitMs);
        while (std::chrono::steady_clock::now() < deadline) {
            {
                std::lock_guard<std::mutex> lk(ioMtx);
                if (errCap.find(needle) != std::string::npos) {
                    return true;
                }
            }
            if (WaitForSingleObject(pi.hProcess, 15) == WAIT_OBJECT_0) {
                break;
            }
        }
        std::lock_guard<std::mutex> lk(ioMtx);
        return errCap.find(needle) != std::string::npos;
    };

    YK_ASSERT_TRUE(waitForStderrSubstr("[watch] ready", 10000u));

    // 事件 1：磁盘写入语法错误，输出诊断且保持会话存活
    writeLfFile(libFile, wLibBrokenSyntax);
    YK_ASSERT_TRUE(waitForStderrSubstr("[watch] compile error", 10000u));

    // 事件 2：磁盘写入不兼容布局变更，输出 restart required 且保持会话存活
    writeLfFile(libFile, wLibLayoutReject);
    YK_ASSERT_TRUE(waitForStderrSubstr("[watch] hot-replace rejected (restart required)", 10000u));

    // 事件 3：磁盘写入合法热替换变更，应用并重跑 main，随后达到 max-events=3 自动以 0 退出
    writeLfFile(libFile, wLibV2Valid);

    DWORD waitRes = WaitForSingleObject(pi.hProcess, 15000u);
    if (waitRes != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 99u);
    }
    tOut.join();
    tErr.join();
    CloseHandle(outR);
    CloseHandle(errR);

    DWORD exitCode = 99u;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    YK_ASSERT_EQ(waitRes, WAIT_OBJECT_0);
    YK_ASSERT_EQ(exitCode, 0u);
    YK_ASSERT_TRUE(outCap.find("v1:hits=1:scale=10") != std::string::npos);
    YK_ASSERT_TRUE(outCap.find("v2:hits=2:scale=99") != std::string::npos);
    YK_ASSERT_TRUE(outCap.find("[watch]") == std::string::npos);
    YK_ASSERT_TRUE(errCap.find("[watch] hot-replaced w_lib") != std::string::npos);
}

namespace {

std::vector<uint8_t> readBinVec(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    YK_ASSERT_TRUE(static_cast<bool>(ifs));
    std::streamsize sz = ifs.tellg();
    YK_ASSERT_TRUE(sz >= 0);
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    if (sz > 0) {
        YK_ASSERT_TRUE(static_cast<bool>(ifs.read(reinterpret_cast<char*>(buf.data()), sz)));
    }
    return buf;
}

void writeBinVec(const fs::path& p, const std::vector<uint8_t>& buf) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    YK_ASSERT_TRUE(static_cast<bool>(ofs));
    if (!buf.empty()) {
        ofs.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    }
    YK_ASSERT_TRUE(ofs.good());
}

bool containsAsciiSubseq(const std::vector<uint8_t>& haystack, std::string_view needle) {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    const auto* first = reinterpret_cast<const uint8_t*>(needle.data());
    auto it = std::search(haystack.begin(), haystack.end(), first, first + needle.size());
    return it != haystack.end();
}

void putLeU32At(std::vector<uint8_t>& buf, size_t off, uint32_t v) {
    YK_ASSERT_TRUE(off + 4u <= buf.size());
    for (unsigned i = 0; i < 4u; ++i) {
        buf[off + i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu);
    }
}

void putLeU64At(std::vector<uint8_t>& buf, size_t off, uint64_t v) {
    YK_ASSERT_TRUE(off + 8u <= buf.size());
    for (unsigned i = 0; i < 8u; ++i) {
        buf[off + i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu);
    }
}

uint32_t getLeU32At(const std::vector<uint8_t>& buf, size_t off) {
    YK_ASSERT_TRUE(off + 4u <= buf.size());
    return static_cast<uint32_t>(buf[off]) | (static_cast<uint32_t>(buf[off + 1u]) << 8u) | (static_cast<uint32_t>(buf[off + 2u]) << 16u) | (static_cast<uint32_t>(buf[off + 3u]) << 24u);
}

uint64_t getLeU64At(const std::vector<uint8_t>& buf, size_t off) {
    YK_ASSERT_TRUE(off + 8u <= buf.size());
    uint64_t v = 0;
    for (unsigned i = 0; i < 8u; ++i) {
        v |= static_cast<uint64_t>(buf[off + i]) << (i * 8u);
    }
    return v;
}

void recomputeYklibChecksum(std::vector<uint8_t>& buf) {
    YK_ASSERT_TRUE(buf.size() >= YK_YKLIB_HEADER_SIZE);
    uint64_t csum = ykrt_yklib_fnv1a64(buf.data() + YK_YKLIB_HEADER_SIZE, buf.size() - YK_YKLIB_HEADER_SIZE);
    putLeU64At(buf, 48u, csum);
}

uint16_t readPeMachine(const fs::path& pePath) {
    auto bytes = readBinVec(pePath);
    YK_ASSERT_TRUE(bytes.size() >= 0x100u && bytes[0] == 'M' && bytes[1] == 'Z');
    uint32_t peOff = getLeU32At(bytes, 0x3Cu);
    YK_ASSERT_TRUE(peOff + 6u <= bytes.size());
    YK_ASSERT_TRUE(std::memcmp(bytes.data() + peOff, "PE\0\0", 4u) == 0);
    return static_cast<uint16_t>(bytes[peOff + 4u]) | static_cast<uint16_t>(static_cast<uint16_t>(bytes[peOff + 5u]) << 8u);
}

} // namespace

YK_TEST(m6_6_pack_preserves_global_initialization_order) {
    yk_vm_install();
    YklibPackCompileInput input;
    input.moduleName = "ordered";
    std::vector<std::pair<std::string, std::string>> files;
    for (int i = 10; i >= 0; --i) {
        std::string expr = i == 0 ? "0" : "step" + std::to_string(i - 1) + " + 1";
        files.emplace_back("src\\" + std::to_string(100 + i) + ".yk", "val step" + std::to_string(i) + ": Int = " + expr + "\n");
    }
    files.front().second += "public fun read(): Int = step10\n";
    for (const auto& [path, text] : files) {
        input.files.push_back({path.c_str(), text.data(), text.size()});
    }
    auto pack = compileModuleForYklib(input);
    yk_compile_result_destroy(pack.compileResult);
    YK_ASSERT_TRUE(pack.succeeded);
    yk::Space space;
    YK_ASSERT_EQ(space.load_module_file(YK_STD_YKB_PATH), YK_OK);
    YK_ASSERT_EQ(space.load_module(pack.bytecodeSection), YK_OK);
    int32_t result = 0;
    YK_ASSERT_EQ(m6Call0(space, "ordered", "read", "Int", &result), YK_OK);
    YK_ASSERT_EQ(result, 10);
}

YK_TEST(m6_6_yklib_sourceless_pack_consume_and_cli_matrix) {
    TempDirGuard tmp("m6_6_e2e");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";
    fs::path hostExe = binDir / "yani-host.exe";
    fs::path pluginCtx = binDir / "yk_plugin_context.dll";
    fs::path pluginGuard = binDir / "yk_plugin_guard.dll";
    fs::path distDir = tmp.dir / "dist";
    fs::create_directories(distDir);

    // 1. 先构建并打包测试注解模块 test.yklib（含 x64 + arm64），随后物理删除 test 源码目录
    fs::path testSrcDir = tmp.dir / "src_test_mod";
    writeLfFile(testSrcDir / "yaniko.module.yaml", "name: test\nversion: 1.0.0\ntargets: [x64, arm64]\n");
    writeLfFile(testSrcDir / "src/TestApi.yk",
                R"(namespace test

public annotation class Test

public fun assertEqStr(actual: String, expected: String) {
    if (actual != expected) {
        panic("assertEqStr failed: got '" + actual + "', expected '" + expected + "'")
    }
}
)");
    ProcOut packTestRes = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" pack \"" + testSrcDir.wstring() + L"\" --out \"" + (distDir / "test.yklib").wstring() + L"\"");
    if (packTestRes.exitCode != 0) {
        throw test::TestFailure("pack test.yklib failed: " + packTestRes.err + " / " + packTestRes.out);
    }
    fs::remove_all(testSrcDir);
    YK_ASSERT_FALSE(fs::exists(testSrcDir));

    // 2. 构建涵盖全部 M6.6 语言特性的上游库 richlib（双源码文件、跨子命名空间 import as 别名、M5 插件织入、TypeWitness、泛型特化与共享、inline + @PublishedApi、默认参数、const val、带私有字段 struct、sealed interface）
    fs::path richlibSrcDir = tmp.dir / "src_richlib";
    writeLfFile(richlibSrcDir / "yaniko.module.yaml", "name: richlib\nversion: 1.2.0\ntargets: [x64, arm64]\n");
    writeLfFile(richlibSrcDir / "src/Util.yk",
                R"(namespace richlib.util

// M66_RAW_SOURCE_COMMENT_MUST_NOT_APPEAR_IN_YKLIB_88421
public object MathUtil {
    public fun boost(v: Int): Int = v * 2 + 1
}
)");
    writeLfFile(richlibSrcDir / "src/RichCore.yk",
                R"(namespace richlib

import richlib.util.MathUtil as MU

// M66_RAW_SOURCE_COMMENT_MUST_NOT_APPEAR_IN_YKLIB_88421

public annotation class Trace
public annotation class Shortcut

public const val TOP_MAGIC: Int = 314
public const val DEFAULT_PREFIX: String = "Hi"

public object Limits {
    public const val DEFAULT_REPEATS: Int = 2
}

var traceEntries: Int = 0
var traceExits: Int = 0
var traceProviders: Int = 0

public fun context(): Int {
    traceProviders += 1
    return 1
}

public fun enter(x: Int) {
    traceEntries += x
}

public fun leave(x: Int) {
    traceExits += x
}

public fun resetPluginTrace() {
    traceEntries = 0
    traceExits = 0
    traceProviders = 0
}

public fun pluginTraceSummary(): String {
    return "p=" + traceProviders.toString() + ",e=" + traceEntries.toString() + ",l=" + traceExits.toString()
}

private fun privateImplDetail(x: Int): String {
    return "M66_PRIVATE_BODY_SECRET_88421:" + x.toString()
}

internal fun nonPublishedInternalHelper(x: Int): Int = x + 777

@PublishedApi
internal fun publishedScale(v: Int) = v * 3

public fun ordinarySum(a: Int, b: Int): Int {
    val hiddenLen = privateImplDetail(a).length
    if (hiddenLen < 0) {
        return nonPublishedInternalHelper(b)
    }
    return a * 10 + b
}

public fun inferredBanner(code: Int): String = "inf:" + code.toString()

public struct Vec2(public val x: Int, public val y: Int) {
    public fun manhattan(): Int = x + y
}

public struct SecretBox(public val label: String, private var secretSalt: Int = 9) {
    init {
        if (secretSalt < 0) {
            panic("negative secretSalt")
        }
    }

    public constructor(onlyLabel: String) : this(onlyLabel, 15)

    public mutating fun bump(delta: Int): String {
        secretSalt += delta
        return label + "#" + secretSalt.toString()
    }
}

public interface Summarizable {
    public fun summary(): String
    public fun decorated(): String = "<" + summary() + ">"
}

public class Account(public val owner: String, public var balance: Int) : Summarizable {
    public constructor(ownerOnly: String) : this(ownerOnly, 100)

    public fun deposit(amount: Int): Int {
        balance += amount
        return balance
    }

    public override fun summary(): String = owner + ":" + balance.toString()

    public companion {
        public const val BANK_CODE: Int = 77
    }
}

public enum Outcome {
    Ok(score: Int),
    Fail(reason: String),
}

public sealed interface ExprNode
public class LitNode(public val v: Int) : ExprNode
public class AddNode(public val a: Int, public val b: Int) : ExprNode

public sealed interface PartiallyHidden
public class VisibleLeaf(public val v: Int) : PartiallyHidden
private class HiddenLeaf(val v: Int) : PartiallyHidden

public class Bag<T>(private var item: T) {
    public fun get(): T = item
    public fun replace(next: T): T {
        val old = item
        item = next
        return old
    }
}

public fun <T> filterAs(items: List<AnyRef?>): ArrayList<T> {
    val out = ArrayList<T>()
    for (it in items) {
        if (it is T) {
            out.add(it as T)
        }
    }
    return out
}

public fun overloadTag(x: AnyRef): String = "any"
public fun overloadTag(x: Summarizable): String = "sum:" + x.summary()
public fun <T> describeGeneric(x: T): String = overloadTag(x)

public inline fun computeInlineBonus(base: Int, fn: (Int) -> Int): Int {
    val stepped = publishedScale(base)
    return MU.boost(fn(stepped))
}

public fun greetWithDefaults(name: String, prefix: String = DEFAULT_PREFIX, repeats: Int = Limits.DEFAULT_REPEATS): String {
    return prefix + "-" + name + "x" + repeats.toString()
}

@Trace
@Shortcut
public fun pluginCalc(x: Int, y: Int = x): Int {
    return x * 100 + y
}

@Trace
@Shortcut
public inline fun pluginInlineCalc(x: Int, y: Int): Int {
    return x + y + 1000
}
)");

    fs::path richlibYklib = distDir / "richlib.yklib";
    std::wstring packCmd = L"\"" + yaniExe.wstring() + L"\" \"--plugin=" + pluginGuard.wstring() + L"\" \"--plugin=" + pluginCtx.wstring() + L"\" pack \"" + richlibSrcDir.wstring() + L"\" --out \"" + richlibYklib.wstring() + L"\"";
    ProcOut packRes = runCmdCapture(packCmd);
    if (packRes.exitCode != 0) {
        throw test::TestFailure("yani pack richlib failed: " + packRes.err + " / " + packRes.out);
    }
    YK_ASSERT_TRUE(fs::exists(richlibYklib));

    // 校验 .yklib 二进制头、双架构 .ykn + .ykb 提取，以及零源码注释泄露、Typed-HIR 零私有实现体泄露
    auto yklibBytes = readBinVec(richlibYklib);
    YK_ASSERT_TRUE(ykrt_is_yklib_magic(yklibBytes.data(), yklibBytes.size()) != 0);
    char modNameBuf[64] = {0};
    char errBuf[256] = {0};
    YK_ASSERT_EQ(yk_yklib_validate(yklibBytes.data(), yklibBytes.size(), modNameBuf, sizeof(modNameBuf), errBuf, sizeof(errBuf)), YK_OK);
    YK_ASSERT_EQ(std::string(modNameBuf), "richlib");

    const uint8_t* bcSlice = nullptr;
    size_t bcSliceLen = 0;
    YK_ASSERT_EQ(yk_yklib_extract_bytecode(yklibBytes.data(), yklibBytes.size(), &bcSlice, &bcSliceLen, errBuf, sizeof(errBuf)), YK_OK);
    YK_ASSERT_TRUE(bcSlice != nullptr && bcSliceLen > 0u);

    const uint8_t* x64Slice = nullptr;
    size_t x64SliceLen = 0;
    YK_ASSERT_EQ(yk_yklib_extract_aot(yklibBytes.data(), yklibBytes.size(), YK_RT_ARCH_X64, &x64Slice, &x64SliceLen, errBuf, sizeof(errBuf)), YK_OK);
    YK_ASSERT_TRUE(x64Slice != nullptr && x64SliceLen > 0x100u && x64Slice[0] == 'M' && x64Slice[1] == 'Z');

    const uint8_t* arm64Slice = nullptr;
    size_t arm64SliceLen = 0;
    YK_ASSERT_EQ(yk_yklib_extract_aot(yklibBytes.data(), yklibBytes.size(), YK_RT_ARCH_ARM64, &arm64Slice, &arm64SliceLen, errBuf, sizeof(errBuf)), YK_OK);
    YK_ASSERT_TRUE(arm64Slice != nullptr && arm64SliceLen > 0x100u && arm64Slice[0] == 'M' && arm64Slice[1] == 'Z');

    // 断言原始 .yk 注释文本在整个 .yklib 归档中 0 出现，且非内联私有函数体字面量不在 Typed-HIR 段（Section 2）中出现
    YK_ASSERT_FALSE(containsAsciiSubseq(yklibBytes, "M66_RAW_SOURCE_COMMENT_MUST_NOT_APPEAR_IN_YKLIB_88421"));
    {
        uint32_t secCount = getLeU32At(yklibBytes, 32u);
        bool checkedHirSec = false;
        for (uint32_t i = 0; i < secCount; ++i) {
            size_t entOff = YK_YKLIB_HEADER_SIZE + static_cast<size_t>(i) * YK_YKLIB_SECTION_ENTRY_SIZE;
            uint32_t kind = getLeU32At(yklibBytes, entOff);
            if (kind == YK_YKLIB_SEC_TYPED_HIR) {
                uint64_t off = getLeU64At(yklibBytes, entOff + 8u);
                uint64_t sz = getLeU64At(yklibBytes, entOff + 16u);
                std::vector<uint8_t> hirBytes(yklibBytes.begin() + static_cast<std::ptrdiff_t>(off), yklibBytes.begin() + static_cast<std::ptrdiff_t>(off + sz));
                YK_ASSERT_FALSE(containsAsciiSubseq(hirBytes, "M66_PRIVATE_BODY_SECRET_88421"));
                checkedHirSec = true;
            }
        }
        YK_ASSERT_TRUE(checkedHirSec);
    }

    // 3. 物理彻底删除 richlib 源码目录！后续全部下游编译、运行、跨架构构建、测试与热更新均在零上游源码条件下进行
    fs::remove_all(richlibSrcDir);
    YK_ASSERT_FALSE(fs::exists(richlibSrcDir));

    const std::string appBodyCore = R"(namespace app

import richlib.*
import std.collections.*

fun evalNode(n: ExprNode): Int {
    return when (n) {
        is LitNode -> n.v
        is AddNode -> n.a + n.b
    }
}

fun evalOutcome(o: Outcome): String {
    return when (o) {
        is Outcome.Ok -> "ok:" + o.score.toString()
        is Outcome.Fail -> "fail:" + o.reason
    }
}

public fun computeDigest(): String {
    resetPluginTrace()
    val sum = ordinarySum(4, 7)
    val inf = inferredBanner(9)
    val z = zeroed<Vec2>()
    val v = Vec2(3, 5)
    var sb = SecretBox("vault")
    val sbStr = sb.bump(5)

    val acc = Account("ada")
    val bal = acc.deposit(25)
    val dec = acc.decorated()

    val e1 = evalNode(LitNode(10))
    val e2 = evalNode(AddNode(12, 8))
    val out1 = evalOutcome(Outcome.Ok(88))

    val valBag = Bag<Vec2>(v)
    val oldVec = valBag.replace(Vec2(1, 2))
    val strBag = Bag<String>("alpha")
    val oldStr = strBag.replace("beta")

    val mixed = ArrayList<AnyRef?>()
    mixed.add("s1")
    mixed.add(null)
    mixed.add(acc)
    mixed.add("s2")
    val onlyStrings = filterAs<String>(mixed)
    val nullOrStrings = filterAs<String?>(mixed)
    val onlySummarizable = filterAs<Summarizable>(mixed)

    val ov1 = describeGeneric<String>("plain")
    val ov2 = describeGeneric<Account>(acc)

    val inl = computeInlineBonus(4) { x -> x + 2 }
    val greet1 = greetWithDefaults("Bob")
    val greet2 = greetWithDefaults("Eve", "Yo", 3)
    val constTotal = TOP_MAGIC + Limits.DEFAULT_REPEATS + Account.BANK_CODE

    val p1 = pluginCalc(6)
    val p2 = pluginCalc(2, 5)
    val pi1 = pluginInlineCalc(8, 8)
    val pi2 = pluginInlineCalc(3, 4)
    val traceStr = pluginTraceSummary()

    return sum.toString() + "|" + inf + "|" + (z.x + z.y).toString() + ":" + v.manhattan().toString() + "|" + sbStr + "|" +
        bal.toString() + ":" + dec + "|" + (e1 + e2).toString() + ":" + out1 + "|" +
        oldVec.manhattan().toString() + ":" + valBag.get().manhattan().toString() + ":" + oldStr + ":" + strBag.get() + "|" +
        onlyStrings.size.toString() + ":" + nullOrStrings.size.toString() + ":" + onlySummarizable.size.toString() + "|" +
        ov1 + "/" + ov2 + "|" + inl.toString() + "|" + greet1 + "/" + greet2 + "|" + constTotal.toString() + "|" +
        p1.toString() + "," + p2.toString() + "," + pi1.toString() + "," + pi2.toString() + "|" + traceStr
}

fun main() {
    println(computeDigest())
}
)";

    const std::string expectedDigest = "47|inf:9|0:8|vault#20|125:<ada:125>|30:ok:88|8:3:alpha:beta|2:3:1|any/sum:ada:125|29|Hi-Bobx2/Yo-Evex3|393|42,205,42,1007|p=4,e=4,l=4";

    fs::path appDir = tmp.dir / "app";
    writeLfFile(appDir / "yaniko.module.yaml", "name: app\ndependencies:\n  richlib:\n    path: ../dist/richlib.yklib\n");
    writeLfFile(appDir / "src/Main.yk", appBodyCore);

    // 4. 验证 `yani run`（VM 与 --aot 双模，且不传任何 --plugin！）输出逐字一致
    ProcOut runVm = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" run \"" + appDir.wstring() + L"\"");
    if (runVm.exitCode != 0) {
        throw test::TestFailure("yani run (VM) failed: " + runVm.err + " / " + runVm.out);
    }
    YK_ASSERT_CONTAINS(runVm.out, expectedDigest);

    ProcOut runAot = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" run --aot \"" + appDir.wstring() + L"\"");
    if (runAot.exitCode != 0) {
        throw test::TestFailure("yani run (--aot) failed: " + runAot.err + " / " + runAot.out);
    }
    YK_ASSERT_CONTAINS(runAot.out, expectedDigest);

    // 5. 验证 `yani build`（--bytecode、--aot x64、--aot --target arm64）以及 `yani-host.exe` 直接装载 .yklib / 提取产物运行
    fs::path outBcDir = tmp.dir / "out_bc";
    ProcOut buildBc = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + appDir.wstring() + L"\" --out \"" + outBcDir.wstring() + L"\"");
    YK_ASSERT_EQ(buildBc.exitCode, 0);
    YK_ASSERT_TRUE(fs::exists(outBcDir / "richlib.ykb") && fs::exists(outBcDir / "app.ykb"));

    ProcOut hostBcExtracted = runCmdCapture(L"\"" + hostExe.wstring() + L"\" \"" + fs::path(YK_STD_YKB_PATH).wstring() + L"\" \"" + (outBcDir / "richlib.ykb").wstring() + L"\" \"" + (outBcDir / "app.ykb").wstring() + L"\"");
    YK_ASSERT_EQ(hostBcExtracted.exitCode, 0);
    YK_ASSERT_TRUE(hostBcExtracted.out.find(expectedDigest) != std::string::npos);

    fs::path outAotDir = tmp.dir / "out_aot";
    ProcOut buildAot = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot \"" + appDir.wstring() + L"\" --out \"" + outAotDir.wstring() + L"\"");
    YK_ASSERT_EQ(buildAot.exitCode, 0);
    YK_ASSERT_TRUE(fs::exists(outAotDir / "richlib.ykn") && fs::exists(outAotDir / "app.ykn"));

    // yani-host.exe 直接传入 richlib.yklib + app.ykn（以及混跑：std.ykb + richlib.yklib + app.ykb）
    ProcOut hostDirectYklibAot = runCmdCapture(L"\"" + hostExe.wstring() + L"\" \"" + fs::path(YK_STD_YKN_PATH).wstring() + L"\" \"" + richlibYklib.wstring() + L"\" \"" + (outAotDir / "app.ykn").wstring() + L"\"");
    if (hostDirectYklibAot.exitCode != 0) {
        throw test::TestFailure("yani-host direct .yklib AOT failed: " + hostDirectYklibAot.err);
    }
    YK_ASSERT_TRUE(hostDirectYklibAot.out.find(expectedDigest) != std::string::npos);

    ProcOut hostDirectYklibMixed = runCmdCapture(L"\"" + hostExe.wstring() + L"\" \"" + fs::path(YK_STD_YKN_PATH).wstring() + L"\" \"" + richlibYklib.wstring() + L"\" \"" + (outBcDir / "app.ykb").wstring() + L"\"");
    if (hostDirectYklibMixed.exitCode != 0) {
        throw test::TestFailure("yani-host direct .yklib + app.ykb mixed failed: " + hostDirectYklibMixed.err);
    }
    YK_ASSERT_TRUE(hostDirectYklibMixed.out.find(expectedDigest) != std::string::npos);

    // 跨架构构建：`yani build --aot --target arm64` 从 richlib.yklib 提取 arm64 .ykn 并交叉编译 app.ykn (0xAA64)
    fs::path outArm64Dir = tmp.dir / "out_arm64";
    ProcOut buildArm64 = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot --target arm64 \"" + appDir.wstring() + L"\" --out \"" + outArm64Dir.wstring() + L"\"");
    if (buildArm64.exitCode != 0) {
        throw test::TestFailure("yani build --aot --target arm64 failed: " + buildArm64.err + " / " + buildArm64.out);
    }
    YK_ASSERT_EQ(readPeMachine(outArm64Dir / "richlib.ykn"), 0xAA64u);
    YK_ASSERT_EQ(readPeMachine(outArm64Dir / "app.ykn"), 0xAA64u);

    // 6. 验证 `yani test` 在上游 test.yklib 与 richlib.yklib 源码均物理删除后，双模（VM + AOT）执行全部通过
    fs::path appTestsDir = tmp.dir / "app_tests";
    writeLfFile(appTestsDir / "yaniko.module.yaml", "name: app_tests\ndependencies:\n  test: ../dist/test.yklib\n  richlib:\n    path: ../dist/richlib.yklib\n");
    writeLfFile(appTestsDir / "src/Suite.yk", "namespace app_tests\n\nimport test.*\n" + appBodyCore.substr(appBodyCore.find("import richlib.*"), appBodyCore.find("fun main()") - appBodyCore.find("import richlib.*")) +
                                                  "\n@Test\nfun verifyRichlibDigest() {\n    assertEqStr(computeDigest(), \"" + expectedDigest +
                                                  "\")\n}\n\n@Test\nfun verifyPluginShortcutAndDefaults() {\n    resetPluginTrace()\n    val a = pluginCalc(11)\n    val b = greetWithDefaults(\"Zed\")\n"
                                                  "    assertEqStr(a.toString() + \":\" + b + \":\" + pluginTraceSummary(), \"42:Hi-Zedx2:p=1,e=1,l=1\")\n}\n");
    ProcOut testCmdRes = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" test \"" + appTestsDir.wstring() + L"\"");
    if (testCmdRes.exitCode != 0) {
        throw test::TestFailure("yani test against sourceless .yklib packages failed: " + testCmdRes.err + " / " + testCmdRes.out);
    }
    YK_ASSERT_TRUE(testCmdRes.out.find("VM 2/2 passed") != std::string::npos);
    YK_ASSERT_TRUE(testCmdRes.out.find("AOT 2/2 passed") != std::string::npos);

    // 7. 验证 YkDevSession (`yk_dev_add_yklib_module`) 在常规与 YK_GC_STRESS 下基于无源码 richlib.yklib 热替换下游 app
    yk_vm_install();
    for (int stress : {0, 1}) {
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
        YK_ASSERT_TRUE(sp != nullptr);
        yk_space_set_gc_stress(sp.get(), stress);
        YK_ASSERT_EQ(yk_space_register_std_natives(sp.get()), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), YK_STD_YKB_PATH, nullptr, 0u), YK_OK);

        YkDevSessionOptions devOpts{};
        devOpts.enable_file_watcher = 0;
        std::unique_ptr<YkDevSession, decltype(&yk_dev_session_destroy)> dev(yk_dev_session_create(sp.get(), &devOpts), yk_dev_session_destroy);
        YK_ASSERT_TRUE(dev != nullptr);

        YkDevYklibModuleSpec yspec{};
        yspec.module_name = "richlib";
        yspec.yklib_data = yklibBytes.data();
        yspec.yklib_size = yklibBytes.size();
        yspec.load_into_space = 1;
        YK_ASSERT_EQ(yk_dev_add_yklib_module(dev.get(), &yspec), YK_OK);

        const std::string devAppV1 = R"(namespace dev_app
import richlib.*
public var reloadCounter: Int = 10
public fun probeDev(): String {
    reloadCounter += 1
    val g = greetWithDefaults("Dev")
    val inl = computeInlineBonus(2) { x -> x + 1 }
    val pc = pluginCalc(5)
    return "v1:" + reloadCounter.toString() + ":" + g + ":" + inl.toString() + ":" + pc.toString() + ":" + TOP_MAGIC.toString()
}
)";
        YkSourceFile devSf1{"DevApp.yk", devAppV1.data(), devAppV1.size()};
        YkDevDepSpec devDep{"richlib", 0};
        YkDevModuleSpec appSpec{};
        appSpec.module_name = "dev_app";
        appSpec.memory_files = &devSf1;
        appSpec.memory_file_count = 1u;
        appSpec.deps = &devDep;
        appSpec.dep_count = 1u;
        YK_ASSERT_EQ(yk_dev_add_bytecode_module(dev.get(), &appSpec), YK_OK);
        YK_ASSERT_EQ(yk_dev_load_modules(dev.get()), YK_OK);

        YkString* out1 = nullptr;
        YK_ASSERT_EQ(m6Call0(sp.get(), "dev_app", "probeDev", "String", &out1), YK_OK);
        YK_ASSERT_EQ(std::string(yk_string_data(out1), yk_string_len(out1)), "v1:11:Hi-Devx2:15:42:314");

        const std::string devAppV2 = R"(namespace dev_app
import richlib.*
public var reloadCounter: Int = 10
public fun probeDev(): String {
    reloadCounter += 1
    val b = Bag<Vec2>(Vec2(7, 8))
    val pi = pluginInlineCalc(4, 4)
    return "v2:" + reloadCounter.toString() + ":" + b.get().manhattan().toString() + ":" + pi.toString() + ":" + Account.BANK_CODE.toString()
}
)";
        YkSourceFile devSf2{"DevApp.yk", devAppV2.data(), devAppV2.size()};
        YK_ASSERT_EQ(yk_dev_set_module_sources(dev.get(), "dev_app", &devSf2, 1u), YK_OK);
        const YkDevEvent* ev = nullptr;
        YK_ASSERT_EQ(yk_dev_wait_and_poll(dev.get(), 5000u, &ev), YK_DEV_STATUS_APPLIED);

        YkString* out2 = nullptr;
        YK_ASSERT_EQ(m6Call0(sp.get(), "dev_app", "probeDev", "String", &out2), YK_OK);
        YK_ASSERT_EQ(std::string(yk_string_data(out2), yk_string_len(out2)), "v2:12:15:42:77");
    }

    // 8. 验证 B5-1 传递性私有依赖隔离：privmid.yklib 以 `api: false` 依赖 privbase.yklib，物理删除两者源码后，
    // 下游 privapp 编译期不可访问 privbase 符号，但运行期按拓扑序装载 privbase -> privmid -> privapp 正常运行
    fs::path privBaseSrc = tmp.dir / "src_privbase";
    fs::path privMidSrc = tmp.dir / "src_privmid";
    writeLfFile(privBaseSrc / "yaniko.module.yaml", "name: privbase\n");
    writeLfFile(privBaseSrc / "src/Base.yk", "namespace privbase\npublic struct HiddenToken(public val v: Int)\npublic fun baseSecret(x: Int): Int = HiddenToken(x + 30).v\n");
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" pack \"" + privBaseSrc.wstring() + L"\" --out \"" + (distDir / "privbase.yklib").wstring() + L"\"").exitCode, 0);
    fs::remove_all(privBaseSrc);
    YK_ASSERT_FALSE(fs::exists(privBaseSrc));

    writeLfFile(privMidSrc / "yaniko.module.yaml", "name: privmid\ndependencies:\n  privbase:\n    path: ../dist/privbase.yklib\n    api: false\n");
    writeLfFile(privMidSrc / "src/Mid.yk", "namespace privmid\nimport privbase.*\npublic fun midCompute(x: Int): Int = baseSecret(x) * 2\n");
    YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" pack \"" + privMidSrc.wstring() + L"\" --out \"" + (distDir / "privmid.yklib").wstring() + L"\"").exitCode, 0);
    fs::remove_all(privMidSrc);
    YK_ASSERT_FALSE(fs::exists(privMidSrc));

    fs::path privAppBad = tmp.dir / "privapp_bad";
    writeLfFile(privAppBad / "yaniko.module.yaml", "name: privapp_bad\ndependencies:\n  privmid: ../dist/privmid.yklib\n");
    writeLfFile(privAppBad / "src/Main.yk", "import privbase.*\nfun main() { println(baseSecret(1).toString()) }\n");
    ProcOut leakTry = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + privAppBad.wstring() + L"\"");
    YK_ASSERT_TRUE(leakTry.exitCode != 0);

    fs::path privAppOk = tmp.dir / "privapp_ok";
    writeLfFile(privAppOk / "yaniko.module.yaml", "name: privapp_ok\ndependencies:\n  privmid: ../dist/privmid.yklib\n");
    writeLfFile(privAppOk / "src/Main.yk", "import privmid.*\nfun main() { println(\"priv_ok=\" + midCompute(5).toString()) }\n");
    ProcOut privVmRun = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" run \"" + privAppOk.wstring() + L"\"");
    YK_ASSERT_EQ(privVmRun.exitCode, 0);
    YK_ASSERT_TRUE(privVmRun.out.find("priv_ok=70") != std::string::npos);
    ProcOut privAotRun = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" run --aot \"" + privAppOk.wstring() + L"\"");
    YK_ASSERT_EQ(privAotRun.exitCode, 0);
    YK_ASSERT_TRUE(privAotRun.out.find("priv_ok=70") != std::string::npos);
}

YK_TEST(m6_6_yklib_negative_security_tamper_and_visibility_matrix) {
    TempDirGuard tmp("m6_6_neg");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";
    fs::path distDir = tmp.dir / "dist";
    fs::create_directories(distDir);

    // 构建一个含导出函数、带私有字段 struct、带私有子类型的 sealed interface、inline、const val 的安全测试库 sec_pkg.yklib
    fs::path secSrc = tmp.dir / "src_sec_pkg";
    writeLfFile(secSrc / "yaniko.module.yaml", "name: sec_pkg\nversion: 0.1.0\ntargets: [x64]\n");
    writeLfFile(secSrc / "src/SecPkg.yk",
                R"(namespace sec_pkg

public const val SEC_CONST: Int = 101

private fun secPrivateFn(): Int = 11
internal fun secInternalFn(): Int = 22

public struct PodPair(public val a: Int, public val b: Int)

public struct GuardedBox(public val openVal: Int, private val hiddenSeed: Int = 7) {
    public fun total(): Int = openVal + hiddenSeed
}

public sealed interface GuardedChoice
public class PublicArm(public val v: Int) : GuardedChoice
private class SecretArm(val v: Int) : GuardedChoice

public fun exportedWork(x: Int): Int = x + secPrivateFn() + secInternalFn()
public inline fun exportedInline(x: Int): Int = x * 4 + SEC_CONST
)");

    fs::path secYklib = distDir / "sec_pkg.yklib";
    ProcOut packSec = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" pack \"" + secSrc.wstring() + L"\" --target x64 --out \"" + secYklib.wstring() + L"\"");
    if (packSec.exitCode != 0) {
        throw test::TestFailure("pack sec_pkg failed: " + packSec.err);
    }
    const auto validBytes = readBinVec(secYklib);

    auto expectCompileReject = [&](const std::string& depName, const std::vector<uint8_t>& pkgBytes, const std::string& appSrc, std::string_view expectedSubstr) {
        YkSourceFile sf{"App.yk", appSrc.data(), appSrc.size()};
        YkPrecompiledDep pdep{depName.c_str(), 0, pkgBytes.empty() ? nullptr : pkgBytes.data(), pkgBytes.size()};
        YkCompileModuleExOptions opts{};
        opts.module_name = "neg_app";
        opts.files = &sf;
        opts.file_count = 1u;
        opts.precompiled_deps = &pdep;
        opts.precompiled_dep_count = 1u;
        opts.mode = YK_COMPILE_BYTECODE;
        opts.arch = YK_ARCH_X64;

        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> res(yk_compile_module_with_yklibs(&opts), yk_compile_result_destroy);
        YK_ASSERT_TRUE(res != nullptr);
        YK_ASSERT_EQ(yk_compile_succeeded(res.get()), 0);
        std::string allDiags;
        for (size_t i = 0; i < yk_compile_diag_count(res.get()); ++i) {
            const YkDiagnostic* d = yk_compile_diag_at(res.get(), i);
            if (d != nullptr && d->message != nullptr) {
                allDiags += d->message;
                allDiags += "\n";
            }
        }
        if (!expectedSubstr.empty() && allDiags.find(expectedSubstr) == std::string::npos) {
            throw test::TestFailure("expected diagnostic containing '" + std::string(expectedSubstr) + "', got: " + allDiags);
        }
    };

    const std::string minimalConsumer = "import sec_pkg.*\nfun main(): Int = exportedWork(1) + exportedInline(2)\n";

    // 1. 魔数错误、截断头部、截断载荷、单字节翻转（64 位校验和不匹配）
    {
        auto badMagic = validBytes;
        badMagic[0] = 'X';
        char err[256] = {0};
        YK_ASSERT_EQ(yk_yklib_validate(badMagic.data(), badMagic.size(), nullptr, 0u, err, sizeof(err)), YK_ERR_BAD_MODULE);
        expectCompileReject("sec_pkg", badMagic, minimalConsumer, "magic");

        std::vector<uint8_t> truncHeader(validBytes.begin(), validBytes.begin() + 30);
        YK_ASSERT_EQ(yk_yklib_validate(truncHeader.data(), truncHeader.size(), nullptr, 0u, err, sizeof(err)), YK_ERR_BAD_MODULE);
        expectCompileReject("sec_pkg", truncHeader, minimalConsumer, "truncated");

        std::vector<uint8_t> truncBody(validBytes.begin(), validBytes.end() - 17);
        YK_ASSERT_EQ(yk_yklib_validate(truncBody.data(), truncBody.size(), nullptr, 0u, err, sizeof(err)), YK_ERR_BAD_MODULE);
        expectCompileReject("sec_pkg", truncBody, minimalConsumer, "truncated");

        auto flipped = validBytes;
        flipped.back() ^= 0x01u;
        YK_ASSERT_EQ(yk_yklib_validate(flipped.data(), flipped.size(), nullptr, 0u, err, sizeof(err)), YK_ERR_BAD_MODULE);
        expectCompileReject("sec_pkg", flipped, minimalConsumer, "checksum mismatch");

        fs::path badDiskPkg = distDir / "corrupt_sec.yklib";
        writeBinVec(badDiskPkg, flipped);
        fs::path cliCorruptApp = tmp.dir / "cli_corrupt_app";
        writeLfFile(cliCorruptApp / "yaniko.module.yaml", "name: cli_corrupt_app\ndependencies:\n  sec_pkg: ../dist/corrupt_sec.yklib\n");
        writeLfFile(cliCorruptApp / "src/Main.yk", minimalConsumer);
        ProcOut cliCorruptRes = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + cliCorruptApp.wstring() + L"\"");
        YK_ASSERT_TRUE(cliCorruptRes.exitCode != 0);
        YK_ASSERT_CONTAINS(cliCorruptRes.err, "checksum mismatch");
    }

    // 2. 五大 ABI 版本与格式版本失配拦截（format_version / compiler_abi / runtime_abi / bytecode_major / ykb_minor / plugin_abi）
    {
        struct AbiCase {
            size_t offset;
            uint32_t badVal;
            const char* expectedMsg;
        };
        const AbiCase cases[] = {
            {8u, YK_YKLIB_FORMAT_VERSION + 1u, "format version"},
            {12u, YK_COMPILER_ABI_VERSION + 1u, "compiler ABI version mismatch"},
            {16u, YK_RUNTIME_ABI_VERSION + 1u, "runtime ABI version mismatch"},
            {20u, YK_BYTECODE_MAJOR_VERSION + 1u, "bytecode major version mismatch"},
            {24u, YK_YKLIB_EXPECTED_YKB_MINOR + 5u, "bytecode minor version"},
            {28u, YK_PLUGIN_ABI_VERSION + 1u, "plugin ABI version mismatch"},
        };
        for (const auto& c : cases) {
            auto mut = validBytes;
            putLeU32At(mut, c.offset, c.badVal);
            recomputeYklibChecksum(mut);
            char err[256] = {0};
            YK_ASSERT_EQ(yk_yklib_validate(mut.data(), mut.size(), nullptr, 0u, err, sizeof(err)), YK_ERR_BAD_MODULE);
            YK_ASSERT_CONTAINS(std::string(err), c.expectedMsg);
            expectCompileReject("sec_pkg", mut, minimalConsumer, c.expectedMsg);
        }
    }

    // 3. 声明依赖名与归档内嵌模块名不匹配
    expectCompileReject("wrong_mod_name", validBytes, minimalConsumer, "module name mismatch");

    // 4. 缺失传递性 `api: true` 依赖拦截
    {
        fs::path apiLeafDir = tmp.dir / "api_leaf";
        fs::path apiMidDir = tmp.dir / "api_mid";
        writeLfFile(apiLeafDir / "yaniko.module.yaml", "name: api_leaf\n");
        writeLfFile(apiLeafDir / "src/Leaf.yk", "namespace api_leaf\npublic struct LeafVal(public val v: Int)\n");
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" pack --bytecode-only \"" + apiLeafDir.wstring() + L"\" --out \"" + (distDir / "api_leaf.yklib").wstring() + L"\"").exitCode, 0);
        fs::remove_all(apiLeafDir);

        writeLfFile(apiMidDir / "yaniko.module.yaml", "name: api_mid\ndependencies:\n  api_leaf:\n    path: ../dist/api_leaf.yklib\n    api: true\n");
        writeLfFile(apiMidDir / "src/Mid.yk", "namespace api_mid\nimport api_leaf.*\npublic fun makeLeaf(x: Int): LeafVal = LeafVal(x)\n");
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" pack --bytecode-only \"" + apiMidDir.wstring() + L"\" --out \"" + (distDir / "api_mid.yklib").wstring() + L"\"").exitCode, 0);
        fs::remove_all(apiMidDir);

        auto apiMidBytes = readBinVec(distDir / "api_mid.yklib");
        expectCompileReject("api_mid", apiMidBytes, "import api_mid.*\nfun main(): Int = makeLeaf(3).v\n", "requires transitive 'api: true' dependency 'api_leaf'");
    }

    // 5. 架构缺失拦截：仅打包 x64 后请求 `--aot --target arm64`，以及 `--bytecode-only` 打包后请求 `--aot`
    {
        fs::path bconlyYklib = distDir / "bconly_sec.yklib";
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" pack --bytecode-only \"" + secSrc.wstring() + L"\" --out \"" + bconlyYklib.wstring() + L"\"").exitCode, 0);
        fs::remove_all(secSrc);
        YK_ASSERT_FALSE(fs::exists(secSrc));

        fs::path archConsumer = tmp.dir / "arch_consumer";
        writeLfFile(archConsumer / "yaniko.module.yaml", "name: arch_consumer\ndependencies:\n  sec_pkg: ../dist/sec_pkg.yklib\n");
        writeLfFile(archConsumer / "src/Main.yk", "import sec_pkg.*\nfun main() { println(exportedWork(3).toString()) }\n");

        ProcOut arm64Miss = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot --target arm64 \"" + archConsumer.wstring() + L"\" --out \"" + (tmp.dir / "out_miss_arm64").wstring() + L"\"");
        YK_ASSERT_TRUE(arm64Miss.exitCode != 0);
        YK_ASSERT_CONTAINS(arm64Miss.err, "arm64");

        fs::path bcOnlyConsumer = tmp.dir / "bconly_consumer";
        writeLfFile(bcOnlyConsumer / "yaniko.module.yaml", "name: bconly_consumer\ndependencies:\n  sec_pkg: ../dist/bconly_sec.yklib\n");
        writeLfFile(bcOnlyConsumer / "src/Main.yk", "import sec_pkg.*\nfun main() { println(\"bc_ok=\" + exportedWork(3).toString()) }\n");

        ProcOut bcVmOk = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" run \"" + bcOnlyConsumer.wstring() + L"\"");
        if (bcVmOk.exitCode != 0) {
            throw test::TestFailure("bcVmOk failed (" + std::to_string(bcVmOk.exitCode) + "): " + bcVmOk.err + " / " + bcVmOk.out);
        }
        YK_ASSERT_CONTAINS(bcVmOk.out, "bc_ok=36");

        ProcOut bcAotFail = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" run --aot \"" + bcOnlyConsumer.wstring() + L"\"");
        YK_ASSERT_TRUE(bcAotFail.exitCode != 0);
        YK_ASSERT_CONTAINS(bcAotFail.err, "missing native AOT image");
    }

    // 6. 契约指纹防篡改校验：定位段 1 (Manifest/Contract) 中导出的 sig_hash、type_contract hash 与 body_contract hash，
    // 篡改后即使重新计算外层 64 位 FNV-1a 校验和（甚至同步篡改内嵌 .ykb 中的同值哈希），也必然被段 1 vs 内嵌 .ykb / 段 2 反序列化 Typed-HIR 重算校验确定性拦截！
    {
        YklibManifestContract parsedMc;
        std::string mcErr;
        YK_ASSERT_TRUE(inspectYklibManifest(validBytes.data(), validBytes.size(), parsedMc, mcErr));
        YK_ASSERT_FALSE(parsedMc.exportedFuncs.empty());
        YK_ASSERT_FALSE(parsedMc.exportedTypeContracts.empty());
        YK_ASSERT_FALSE(parsedMc.exportedBodyContracts.empty());

        auto flipAllOccurrencesOfHash = [](std::vector<uint8_t>& archive, uint64_t targetHash) -> size_t {
            uint8_t needle[8];
            for (unsigned i = 0; i < 8u; ++i) {
                needle[i] = static_cast<uint8_t>((targetHash >> (i * 8u)) & 0xFFu);
            }
            size_t hits = 0;
            for (size_t pos = YK_YKLIB_HEADER_SIZE; pos + 8u <= archive.size(); ++pos) {
                if (std::memcmp(archive.data() + pos, needle, 8u) == 0) {
                    archive[pos] ^= 0xFFu;
                    ++hits;
                    pos += 7u;
                }
            }
            recomputeYklibChecksum(archive);
            return hits;
        };

        // (a) 篡改导出函数 sig_hash
        auto tamperedSig = validBytes;
        YK_ASSERT_TRUE(flipAllOccurrencesOfHash(tamperedSig, parsedMc.exportedFuncs.front().sigHash) > 0u);
        expectCompileReject("sec_pkg", tamperedSig, minimalConsumer, "tampered .yklib contract");

        // (b) 篡改导出类型布局 type_contract hash
        auto tamperedType = validBytes;
        YK_ASSERT_TRUE(flipAllOccurrencesOfHash(tamperedType, parsedMc.exportedTypeContracts.front().hash) > 0u);
        expectCompileReject("sec_pkg", tamperedType, minimalConsumer, "tampered .yklib contract");

        // (c) 篡改导出函数体/常量 body_contract hash（同时改掉段 1 与 .ykb 内的该哈希，以专门触发段 1 vs 段 2 Typed-HIR 重算防篡改拦截！）
        auto tamperedBody = validBytes;
        YK_ASSERT_TRUE(flipAllOccurrencesOfHash(tamperedBody, parsedMc.exportedBodyContracts.front().hash) > 0u);
        expectCompileReject("sec_pkg", tamperedBody, minimalConsumer, "tampered .yklib contract");
    }

    // 7. 运行期冷混装拦截：基于 v1.yklib 编译好的下游产物，在运行期偷换为改了 const val / inline / sig_hash 的 v2.yklib 时必须被 YkSpace 拒载
    {
        fs::path v1Src = tmp.dir / "skew_v1";
        fs::path v2Src = tmp.dir / "skew_v2";
        writeLfFile(v1Src / "yaniko.module.yaml", "name: skew_lib\n");
        writeLfFile(v1Src / "src/Lib.yk", "namespace skew_lib\npublic const val RATE: Int = 10\npublic inline fun calc(x: Int): Int = x + RATE\n");
        writeLfFile(v2Src / "yaniko.module.yaml", "name: skew_lib\n");
        writeLfFile(v2Src / "src/Lib.yk", "namespace skew_lib\npublic const val RATE: Int = 99\npublic inline fun calc(x: Int): Int = x + RATE\n");

        fs::path v1Pkg = distDir / "skew_v1.yklib";
        fs::path v2Pkg = distDir / "skew_v2.yklib";
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" pack \"" + v1Src.wstring() + L"\" --out \"" + v1Pkg.wstring() + L"\"").exitCode, 0);
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" pack \"" + v2Src.wstring() + L"\" --out \"" + v2Pkg.wstring() + L"\"").exitCode, 0);
        fs::remove_all(v1Src);
        fs::remove_all(v2Src);

        auto v1Bytes = readBinVec(v1Pkg);
        auto v2Bytes = readBinVec(v2Pkg);
        const std::string skewAppSrc = "namespace skew_app\nimport skew_lib.*\npublic fun runSkew(): Int = calc(5)\n";
        YkSourceFile sf{"SkewApp.yk", skewAppSrc.data(), skewAppSrc.size()};
        YkPrecompiledDep pdep1{"skew_lib", 0, v1Bytes.data(), v1Bytes.size()};
        YkCompileModuleExOptions copts{"skew_app", &sf, 1u, nullptr, 0u, &pdep1, 1u, YK_COMPILE_BYTECODE, YK_ARCH_X64};
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> appRes(yk_compile_module_with_yklibs(&copts), yk_compile_result_destroy);
        YK_ASSERT_TRUE(appRes != nullptr && yk_compile_succeeded(appRes.get()) == 1);
        size_t appBcLen = 0;
        const uint8_t* appBcPtr = yk_compile_output_bytes(appRes.get(), &appBcLen);

        yk_vm_install();
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
        YK_ASSERT_EQ(yk_space_register_std_natives(sp.get()), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_yklib(sp.get(), v2Bytes.data(), v2Bytes.size(), 0, nullptr, 0u), YK_OK);
        // 装载基于 v1 编译的 skew_app.ykb：必须因 importedBodyContracts 指纹失配被拒绝！
        YK_ASSERT_TRUE(yk_space_load_module(sp.get(), appBcPtr, appBcLen, nullptr, 0u) != YK_OK);
    }

    // 8. 可见性与布局健全性编译期拦截：
    // - 禁止访问 sec_pkg 的 private / 非 @PublishedApi internal 符号与 struct 私有字段
    // - zeroed<PodPair>() 合法，但 zeroed<GuardedBox>()（含剥离的私有默认字段）必须编译期拒绝
    // - GuardedChoice（含剥离的 private 子类型 SecretArm）在下游无 else 的 when 表达式必须编译期拒绝
    expectCompileReject("sec_pkg", validBytes, "import sec_pkg.*\nfun main(): Int = secPrivateFn()\n", "");
    expectCompileReject("sec_pkg", validBytes, "import sec_pkg.*\nfun main(): Int = secInternalFn()\n", "");
    expectCompileReject("sec_pkg", validBytes, "import sec_pkg.*\nfun main(): Int = GuardedBox(1).hiddenSeed\n", "");
    expectCompileReject("sec_pkg", validBytes, "import sec_pkg.*\nfun main(): Int = zeroed<GuardedBox>().openVal\n", "zeroed");
    expectCompileReject("sec_pkg", validBytes, "import sec_pkg.*\nfun check(c: GuardedChoice): Int = when (c) { is PublicArm -> c.v }\nfun main(): Int = check(PublicArm(1))\n", "exhaustive");
}

YK_TEST(m6_batch1_r12_legacy_ykb_v1_4_and_ykn_abi16_rejection) {
    yk_vm_install();

    fs::path legacyDir = fs::path(YK_DEFAULT_STD_DIR).parent_path() / "tests/fixtures/legacy_m6_v1";
    fs::path legacyYkbPath = legacyDir / "legacypkg_v1_4.ykb";
#if defined(_M_ARM64) || defined(__aarch64__)
    fs::path legacyYknPath = legacyDir / "legacypkg_abi16_arm64.ykn";
#else
    fs::path legacyYknPath = legacyDir / "legacypkg_abi16_x64.ykn";
#endif
    YK_ASSERT_TRUE(fs::exists(legacyYkbPath));
    YK_ASSERT_TRUE(fs::exists(legacyYknPath));

    auto readBinVec = [](const fs::path& p) {
        std::ifstream ifs(p, std::ios::binary);
        return std::vector<uint8_t>((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    };
    std::vector<uint8_t> legacyYkbBytes = readBinVec(legacyYkbPath);
    std::vector<uint8_t> legacyYknBytes = readBinVec(legacyYknPath);

    // 确认保留的真实 .ykb 1.4 产物头部未被篡改或重新生成
    YK_ASSERT_TRUE(legacyYkbBytes.size() > 32u);
    YK_ASSERT_EQ(legacyYkbBytes[0], 0x0Du);
    YK_ASSERT_EQ(legacyYkbBytes[1], 0x00u);
    YK_ASSERT_EQ(legacyYkbBytes[2], 0x07u);
    YK_ASSERT_EQ(legacyYkbBytes[3], 0x21u);
    YK_ASSERT_EQ(legacyYkbBytes[4], 1u);
    YK_ASSERT_EQ(legacyYkbBytes[5], 0u);
    YK_ASSERT_EQ(legacyYkbBytes[6], 4u);
    YK_ASSERT_EQ(legacyYkbBytes[7], 0u);

    // 1. 直接调用 ykvm_load_module 解码真实 .ykb 1.4 必须在 8 字节头部立即拒绝
    {
        char errBuf[256] = {0};
        YkVmModule* mod = ykvm_load_module(legacyYkbBytes.data(), legacyYkbBytes.size(), errBuf, sizeof(errBuf));
        YK_ASSERT_TRUE(mod == nullptr);
        std::string err(errBuf);
        YK_ASSERT_CONTAINS(err, "1.4");
        YK_ASSERT_CONTAINS(err, "11.0");
        YK_ASSERT_CONTAINS(err, "rebuild");
    }

    const YkHostFuncSig i32VoidSig = {0u, 0u, nullptr, "Int"};

    // 2. YkSpace 冷装载真实 .ykb 1.4（文件装载 + 内存字节装载）均须在初始化前拒绝
    for (bool fromFile : {true, false}) {
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
        YK_ASSERT_EQ(yk_space_register_std_natives(sp.get()), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YkStatus st = fromFile ? yk_space_load_module_file(sp.get(), legacyYkbPath.string().c_str(), nullptr, 0u) : yk_space_load_module(sp.get(), legacyYkbBytes.data(), legacyYkbBytes.size(), nullptr, 0u);
        YK_ASSERT_EQ(st, YK_ERR_BAD_BYTECODE);
        std::string err(yk_space_last_error(sp.get()));
        YK_ASSERT_CONTAINS(err, "1.4");
        YK_ASSERT_CONTAINS(err, "11.0");
        YK_ASSERT_CONTAINS(err, "rebuild");
        int32_t dummy = 0;
        YK_ASSERT_EQ(yk_space_call(sp.get(), "legacypkg", "answer", &i32VoidSig, nullptr, &dummy), YK_ERR_NOT_FOUND);
    }

    // 3. 新版 .ykb 9.0 冷装载正常，企图以真实 .ykb 1.4 热替换时在执行前拒绝且存量状态无损，随后合法 .ykb 9.0 热替换成功
    {
        auto compileV2Bytecode = [](const std::string& src) {
            YkCompileOptions opts{};
            opts.module_name = "legacypkg";
            opts.file_path = "Lib.yk";
            opts.source_utf8 = src.data();
            opts.source_len = src.size();
            opts.mode = YK_COMPILE_BYTECODE;
#if defined(_M_ARM64) || defined(__aarch64__)
            opts.arch = YK_ARCH_ARM64;
#else
            opts.arch = YK_ARCH_X64;
#endif
            std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> res(yk_compile(&opts), yk_compile_result_destroy);
            YK_ASSERT_TRUE(res != nullptr && yk_compile_succeeded(res.get()) == 1);
            size_t sz = 0;
            const uint8_t* ptr = yk_compile_output_bytes(res.get(), &sz);
            YK_ASSERT_TRUE(ptr != nullptr && sz > 8u);
            YK_ASSERT_EQ(ptr[4], 11u);
            YK_ASSERT_EQ(ptr[6], 0u);
            return std::vector<uint8_t>(ptr, ptr + sz);
        };

        auto v2ModA = compileV2Bytecode("namespace legacypkg\n"
                                        "public var sideEffectCount: Int = 99\n"
                                        "public fun bumpSideEffects(): Int { sideEffectCount += 1; return sideEffectCount }\n"
                                        "public fun readSideEffects(): Int = sideEffectCount\n"
                                        "public fun answer(): Int = 42\n");
        auto v2ModB = compileV2Bytecode("namespace legacypkg\n"
                                        "public var sideEffectCount: Int = 99\n"
                                        "public fun bumpSideEffects(): Int { sideEffectCount += 10; return sideEffectCount }\n"
                                        "public fun readSideEffects(): Int = sideEffectCount\n"
                                        "public fun answer(): Int = 84\n");

        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
        YK_ASSERT_EQ(yk_space_register_std_natives(sp.get()), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp.get(), v2ModA.data(), v2ModA.size(), nullptr, 0u), YK_OK);

        int32_t ans = 0;
        int32_t se = 0;
        YK_ASSERT_EQ(yk_space_call(sp.get(), "legacypkg", "answer", &i32VoidSig, nullptr, &ans), YK_OK);
        YK_ASSERT_EQ(ans, 42);
        YK_ASSERT_EQ(yk_space_call(sp.get(), "legacypkg", "bumpSideEffects", &i32VoidSig, nullptr, &se), YK_OK);
        YK_ASSERT_EQ(se, 100);

        YK_ASSERT_EQ(yk_space_hot_replace_module(sp.get(), legacyYkbBytes.data(), legacyYkbBytes.size()), YK_ERR_BAD_BYTECODE);
        std::string err(yk_space_last_error(sp.get()));
        YK_ASSERT_CONTAINS(err, "1.4");
        YK_ASSERT_CONTAINS(err, "11.0");
        YK_ASSERT_CONTAINS(err, "rebuild");

        // 被拒绝的旧版热替换绝不污染已加载的 .ykb 2.0 实例
        YK_ASSERT_EQ(yk_space_call(sp.get(), "legacypkg", "answer", &i32VoidSig, nullptr, &ans), YK_OK);
        YK_ASSERT_EQ(ans, 42);
        YK_ASSERT_EQ(yk_space_call(sp.get(), "legacypkg", "readSideEffects", &i32VoidSig, nullptr, &se), YK_OK);
        YK_ASSERT_EQ(se, 100);

        // 随后热替换为合法 .ykb 2.0 新版成功，顶层变量状态保留
        YK_ASSERT_EQ(yk_space_hot_replace_module(sp.get(), v2ModB.data(), v2ModB.size()), YK_OK);
        YK_ASSERT_EQ(yk_space_call(sp.get(), "legacypkg", "answer", &i32VoidSig, nullptr, &ans), YK_OK);
        YK_ASSERT_EQ(ans, 84);
        YK_ASSERT_EQ(yk_space_call(sp.get(), "legacypkg", "readSideEffects", &i32VoidSig, nullptr, &se), YK_OK);
        YK_ASSERT_EQ(se, 100);
    }

    // 4. YkSpace 冷装载真实 ABI 16 .ykn（文件装载 + 内存字节装载）均须在初始化前拒绝并报告 ABI 16 与当前运行时 ABI 的不匹配
    YK_ASSERT_TRUE(legacyYknBytes.size() > 64u);
    for (bool fromFile : {true, false}) {
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
        YK_ASSERT_EQ(yk_space_register_std_natives(sp.get()), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), YK_STD_YKN_PATH, nullptr, 0u), YK_OK);
        YkStatus st = fromFile ? yk_space_load_module_file(sp.get(), legacyYknPath.string().c_str(), nullptr, 0u) : yk_space_load_module(sp.get(), legacyYknBytes.data(), legacyYknBytes.size(), nullptr, 0u);
        YK_ASSERT_EQ(st, YK_ERR_BAD_MODULE);
        int32_t dummy = 0;
        YK_ASSERT_EQ(yk_space_call(sp.get(), "legacypkg", "answer", &i32VoidSig, nullptr, &dummy), YK_ERR_NOT_FOUND);
    }

    // 4b. 从保留的真实 legacypkg_fmt1.yklib 归档中无篡改提取原装 ABI 16 PE .ykn 段（sec kind=4），在文件装载（LoadLibraryW）与内存自装载两条路径上精确验证 ABI 16 与当前运行时 ABI 的诊断
    {
        fs::path legacyYklibPath = legacyDir / "legacypkg_fmt1.yklib";
        YK_ASSERT_TRUE(fs::exists(legacyYklibPath));
        std::vector<uint8_t> yklibBytes = readBinVec(legacyYklibPath);
        YK_ASSERT_TRUE(yklibBytes.size() > YK_YKLIB_HEADER_SIZE);

        auto readU32LE = [&](size_t off) -> uint32_t {
            return static_cast<uint32_t>(yklibBytes[off]) | (static_cast<uint32_t>(yklibBytes[off + 1u]) << 8u) | (static_cast<uint32_t>(yklibBytes[off + 2u]) << 16u) | (static_cast<uint32_t>(yklibBytes[off + 3u]) << 24u);
        };
        auto readU64LE = [&](size_t off) -> uint64_t {
            uint64_t v = 0ULL;
            for (unsigned b = 0u; b < 8u; ++b) {
                v |= static_cast<uint64_t>(yklibBytes[off + b]) << (b * 8u);
            }
            return v;
        };

        YK_ASSERT_EQ(readU32LE(16u), 16u); // 归档头部记录的真实历史 runtime_abi_version == 16
        uint32_t secCount = readU32LE(32u);
#if defined(_M_ARM64) || defined(__aarch64__)
        const uint32_t wantArch = YK_YKLIB_ARCH_ARM64;
#else
        const uint32_t wantArch = YK_YKLIB_ARCH_X64;
#endif
        std::vector<uint8_t> realAbi16PeYkn;
        for (uint32_t si = 0u; si < secCount; ++si) {
            size_t eoff = YK_YKLIB_HEADER_SIZE + static_cast<size_t>(si) * YK_YKLIB_SECTION_ENTRY_SIZE;
            uint32_t skind = readU32LE(eoff);
            uint32_t sarch = readU32LE(eoff + 4u);
            uint64_t soff = readU64LE(eoff + 8u);
            uint64_t ssz = readU64LE(eoff + 16u);
            if (skind == YK_YKLIB_SEC_AOT_IMAGE && sarch == wantArch) {
                YK_ASSERT_TRUE(soff + ssz <= yklibBytes.size() && ssz > 64u);
                realAbi16PeYkn.assign(yklibBytes.begin() + static_cast<std::ptrdiff_t>(soff), yklibBytes.begin() + static_cast<std::ptrdiff_t>(soff + ssz));
                break;
            }
        }
        YK_ASSERT_TRUE(realAbi16PeYkn.size() > 64u && realAbi16PeYkn[0] == 'M' && realAbi16PeYkn[1] == 'Z');

        TempDirGuard peTmp("r12_real_abi16_pe");
        fs::path extractedPePath = peTmp.dir / "legacypkg_real_abi16.ykn";
        {
            std::ofstream ofs(extractedPePath, std::ios::binary | std::ios::trunc);
            ofs.write(reinterpret_cast<const char*>(realAbi16PeYkn.data()), static_cast<std::streamsize>(realAbi16PeYkn.size()));
        }

        for (bool fromFile : {true, false}) {
            std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
            YK_ASSERT_EQ(yk_space_register_std_natives(sp.get()), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), YK_STD_YKN_PATH, nullptr, 0u), YK_OK);
            YkStatus st = fromFile ? yk_space_load_module_file(sp.get(), extractedPePath.string().c_str(), nullptr, 0u) : yk_space_load_module(sp.get(), realAbi16PeYkn.data(), realAbi16PeYkn.size(), nullptr, 0u);
            YK_ASSERT_EQ(st, YK_ERR_BAD_MODULE);
            std::string err(yk_space_last_error(sp.get()));
            YK_ASSERT_CONTAINS(err, "16");
            YK_ASSERT_CONTAINS(err, std::to_string(YK_RUNTIME_ABI_VERSION));
            YK_ASSERT_CONTAINS(err, "rebuild");
            int32_t dummy = 0;
            YK_ASSERT_EQ(yk_space_call(sp.get(), "legacypkg", "answer", &i32VoidSig, nullptr, &dummy), YK_ERR_NOT_FOUND);
        }
    }

    // 5. R01 重载选择仅依据参数类型列表：当产物中存在两条同参数列表 (Int) 但返回类型不同的导出条目时，返回类型不得参与消歧，必须按歧义拒绝且函数体不执行
    {
        M64SyntheticSpec ambSpec;
        ambSpec.fnParamCount = 1u;
        ambSpec.emitAmbiguousHostExports = true;
        auto ambYkb = buildM64SyntheticYkb(ambSpec);

        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
        YK_ASSERT_EQ(yk_space_register_std_natives(sp.get()), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp.get(), ambYkb.data(), ambYkb.size(), nullptr, 0u), YK_OK);

        const char* pInt = "Int";
        const YkHostFuncSig sigRetInt{0u, 1u, &pInt, "Int"};
        const YkHostFuncSig sigRetStr{0u, 1u, &pInt, "String"};
        int32_t arg = 7;
        int32_t outInt = 999;
        void* outStr = nullptr;
        YkFuncHandle* hAmb = nullptr;
        YK_ASSERT_EQ(yk_space_call(sp.get(), "wire_probe", "compute", &sigRetInt, &arg, &outInt), YK_ERR_INVALID_ARG);
        YK_ASSERT_EQ(outInt, 999);
        YK_ASSERT_CONTAINS(std::string(yk_space_last_error(sp.get())), "ambiguous");
        YK_ASSERT_EQ(yk_space_call(sp.get(), "wire_probe", "compute", &sigRetStr, &arg, &outStr), YK_ERR_INVALID_ARG);
        YK_ASSERT_CONTAINS(std::string(yk_space_last_error(sp.get())), "ambiguous");
        YK_ASSERT_EQ(yk_space_resolve_func(sp.get(), "wire_probe", "compute", &sigRetStr, &hAmb), YK_ERR_INVALID_ARG);
        YK_ASSERT_TRUE(hAmb == nullptr);
    }
}

// 第六批 R12：真实格式 1 旧包，以及外层头为当前版本但包内混装旧 .ykb 1.x、旧 ABI .ykn 或其他模块产物的归档，须在包校验、切片提取、空间直装与无源码编译消费全路径上执行前拒绝
namespace {

struct YklibSection {
    uint32_t kind = 0;
    uint32_t arch = 0;
    std::vector<uint8_t> payload;
};

std::vector<YklibSection> splitYklibSections(const std::vector<uint8_t>& bytes) {
    auto u32 = [&](size_t off) { return static_cast<uint32_t>(bytes[off]) | (static_cast<uint32_t>(bytes[off + 1u]) << 8u) | (static_cast<uint32_t>(bytes[off + 2u]) << 16u) | (static_cast<uint32_t>(bytes[off + 3u]) << 24u); };
    auto u64 = [&](size_t off) {
        uint64_t v = 0ULL;
        for (unsigned b = 0u; b < 8u; ++b) {
            v |= static_cast<uint64_t>(bytes[off + b]) << (b * 8u);
        }
        return v;
    };
    std::vector<YklibSection> out;
    uint32_t count = u32(32u);
    for (uint32_t i = 0; i < count; ++i) {
        size_t e = YK_YKLIB_HEADER_SIZE + static_cast<size_t>(i) * YK_YKLIB_SECTION_ENTRY_SIZE;
        YklibSection s;
        s.kind = u32(e);
        s.arch = u32(e + 4u);
        uint64_t off = u64(e + 8u);
        uint64_t sz = u64(e + 16u);
        s.payload.assign(bytes.begin() + static_cast<std::ptrdiff_t>(off), bytes.begin() + static_cast<std::ptrdiff_t>(off + sz));
        out.push_back(std::move(s));
    }
    return out;
}

// 保留原外层头字段，只替换节内容并重排偏移、总长与校验和（模拟以新版外层头混装旧产物）
std::vector<uint8_t> rebuildYklib(const std::vector<uint8_t>& original, const std::vector<YklibSection>& sections) {
    std::vector<uint8_t> out(original.begin(), original.begin() + YK_YKLIB_HEADER_SIZE);
    auto put32 = [&](size_t off, uint32_t v) {
        for (unsigned b = 0u; b < 4u; ++b) {
            out[off + b] = static_cast<uint8_t>((v >> (b * 8u)) & 0xFFu);
        }
    };
    auto put64 = [&](size_t off, uint64_t v) {
        for (unsigned b = 0u; b < 8u; ++b) {
            out[off + b] = static_cast<uint8_t>((v >> (b * 8u)) & 0xFFu);
        }
    };
    size_t tableEnd = YK_YKLIB_HEADER_SIZE + sections.size() * YK_YKLIB_SECTION_ENTRY_SIZE;
    out.resize(tableEnd, 0u);
    put32(32u, static_cast<uint32_t>(sections.size()));
    for (size_t i = 0; i < sections.size(); ++i) {
        while (out.size() % 8u != 0u) {
            out.push_back(0u);
        }
        size_t e = YK_YKLIB_HEADER_SIZE + i * YK_YKLIB_SECTION_ENTRY_SIZE;
        put32(e, sections[i].kind);
        put32(e + 4u, sections[i].arch);
        put64(e + 8u, out.size());
        put64(e + 16u, sections[i].payload.size());
        out.insert(out.end(), sections[i].payload.begin(), sections[i].payload.end());
    }
    put64(40u, out.size());
    put64(48u, ykrt_yklib_fnv1a64(out.data() + YK_YKLIB_HEADER_SIZE, out.size() - YK_YKLIB_HEADER_SIZE));
    return out;
}

std::vector<uint8_t> replaceSection(const std::vector<uint8_t>& original, uint32_t kind, uint32_t arch, const std::vector<uint8_t>& payload) {
    auto secs = splitYklibSections(original);
    bool replaced = false;
    for (auto& s : secs) {
        if (s.kind == kind && (kind != YK_YKLIB_SEC_AOT_IMAGE || s.arch == arch)) {
            s.payload = payload;
            replaced = true;
        }
    }
    if (!replaced) {
        throw test::TestFailure("section to replace not found");
    }
    return rebuildYklib(original, secs);
}

std::string compileAgainstYklib(const std::vector<uint8_t>& pkg, bool& outOk) {
    const std::string app = "import legacypkg.answer\n\nfun main(): Int = answer()\n";
    YkSourceFile sf{"App.yk", app.data(), app.size()};
    YkPrecompiledDep pdep{"legacypkg", 0, pkg.data(), pkg.size()};
    YkCompileModuleExOptions opts{};
    opts.module_name = "b6_app";
    opts.files = &sf;
    opts.file_count = 1u;
    opts.precompiled_deps = &pdep;
    opts.precompiled_dep_count = 1u;
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;
    std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> res(yk_compile_module_with_yklibs(&opts), yk_compile_result_destroy);
    outOk = res != nullptr && yk_compile_succeeded(res.get()) == 1;
    std::string all;
    for (size_t i = 0; res && i < yk_compile_diag_count(res.get()); ++i) {
        all += yk_compile_diag_at(res.get(), i)->message;
        all += "\n";
    }
    return all;
}

// 全部运行时与编译期入口都必须在执行前拒绝，并给出包含 expected 的英文诊断
void expectYklibRejectedEverywhere(const std::string& label, const std::vector<uint8_t>& pkg, const std::string& expected, bool affectsAot, bool affectsBytecode) {
    char name[128] = {0};
    char err[512] = {0};
    auto check = [&](bool rejected, const std::string& what, const std::string& msg) {
        if (!rejected || msg.find(expected) == std::string::npos) {
            throw test::TestFailure(label + ": " + what + " not rejected with '" + expected + "', got: " + msg);
        }
    };
    YkStatus vst = yk_yklib_validate(pkg.data(), pkg.size(), name, sizeof(name), err, sizeof(err));
    check(vst != YK_OK, "validate", err);
    const uint8_t* slice = nullptr;
    size_t sliceLen = 0;
    if (affectsBytecode) {
        YkStatus est = yk_yklib_extract_bytecode(pkg.data(), pkg.size(), &slice, &sliceLen, err, sizeof(err));
        check(est != YK_OK, "extract bytecode", err);
    }
    if (affectsAot) {
        YkStatus xst = yk_yklib_extract_aot(pkg.data(), pkg.size(), YK_RT_ARCH_X64, &slice, &sliceLen, err, sizeof(err));
        check(xst != YK_OK, "extract x64", err);
        YkStatus ast = yk_yklib_extract_aot(pkg.data(), pkg.size(), YK_RT_ARCH_ARM64, &slice, &sliceLen, err, sizeof(err));
        check(ast != YK_OK, "extract arm64", err);
    }
    for (int preferAot : {0, 1}) {
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
        YK_ASSERT_EQ(yk_space_register_std_natives(sp.get()), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), preferAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YkStatus lst = yk_space_load_yklib(sp.get(), pkg.data(), pkg.size(), preferAot, name, sizeof(name));
        check(lst != YK_OK, preferAot ? "load aot" : "load vm", yk_space_last_error(sp.get()));
        YkStatus mst = yk_space_load_module(sp.get(), pkg.data(), pkg.size(), nullptr, 0u);
        check(mst != YK_OK, "load_module auto-detect", yk_space_last_error(sp.get()));
        const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
        int32_t out = 0;
        YK_ASSERT_EQ(yk_space_call(sp.get(), "legacypkg", "answer", &sig, nullptr, &out), YK_ERR_NOT_FOUND);
    }
    bool ok = true;
    std::string diags = compileAgainstYklib(pkg, ok);
    check(!ok, "sourceless compile consumption", diags);
}

} // namespace

YK_TEST(m6_batch6_r12_yklib_format1_and_mixed_archive_rejection) {
    yk_vm_install();
    fs::path legacyDir = fs::path(YK_DEFAULT_STD_DIR).parent_path() / "tests/fixtures/legacy_m6_v1";
    std::vector<uint8_t> fmt1 = readBinVec(legacyDir / "legacypkg_fmt1.yklib");
    std::vector<uint8_t> legacyYkb = readBinVec(legacyDir / "legacypkg_v1_4.ykb");
    std::vector<uint8_t> legacyX64 = readBinVec(legacyDir / "legacypkg_abi16_x64.ykn");
    std::vector<uint8_t> legacyArm64 = readBinVec(legacyDir / "legacypkg_abi16_arm64.ykn");
    YK_ASSERT_TRUE(fmt1.size() > YK_YKLIB_HEADER_SIZE && legacyYkb.size() > 8u && legacyX64.size() > 64u && legacyArm64.size() > 64u);

    // 1. 真实格式 1 旧包（头部记录运行时 ABI 16）
    expectYklibRejectedEverywhere("legacy format 1 package", fmt1, "archive has 16, expected " + std::to_string(YK_RUNTIME_ABI_VERSION), true, true);
    {
        char err[512] = {0};
        yk_yklib_validate(fmt1.data(), fmt1.size(), nullptr, 0u, err, sizeof(err));
        YK_ASSERT_CONTAINS(std::string(err), "repack");
    }

    // 2. 以当前工具链重新打包同名模块，得到外层头与内容均为当前版本的合法归档
    TempDirGuard tmp("b6_r12_mixed");
    fs::path yaniExe = fs::path(YK_DEFAULT_BIN_DIR) / "yani.exe";
    fs::path srcDir = tmp.dir / "legacypkg";
    writeLfFile(srcDir / "yaniko.module.yaml", "name: legacypkg\nversion: 0.1.0\ntargets: [x64, arm64]\n");
    writeLfFile(srcDir / "src/Lib.yk", "namespace legacypkg\n\npublic var sideEffectCount: Int = 99\npublic fun answer(): Int = 42\npublic inline fun twice(x: Int): Int = x * 2\n");
    fs::path current = tmp.dir / "legacypkg.yklib";
    ProcOut packRes = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" pack \"" + srcDir.wstring() + L"\" --out \"" + current.wstring() + L"\"");
    if (packRes.exitCode != 0) {
        throw test::TestFailure("pack current legacypkg failed: " + packRes.err + " / " + packRes.out);
    }
    std::vector<uint8_t> good = readBinVec(current);
    {
        char name[128] = {0};
        char err[512] = {0};
        YK_ASSERT_EQ(yk_yklib_validate(good.data(), good.size(), name, sizeof(name), err, sizeof(err)), YK_OK);
        bool ok = false;
        std::string diags = compileAgainstYklib(good, ok);
        if (!ok) {
            throw test::TestFailure("current package must compile: " + diags);
        }
        auto rebuilt = rebuildYklib(good, splitYklibSections(good));
        YK_ASSERT_EQ(yk_yklib_validate(rebuilt.data(), rebuilt.size(), name, sizeof(name), err, sizeof(err)), YK_OK);
    }

    // 3. 当前外层头混装真实旧产物与其他模块产物
    expectYklibRejectedEverywhere("current header + legacy .ykb 1.4", replaceSection(good, YK_YKLIB_SEC_BYTECODE, YK_YKLIB_ARCH_ANY, legacyYkb), "embedded .ykb format version 1.4", false, true);
    expectYklibRejectedEverywhere("current header + legacy ABI 16 x64 .ykn", replaceSection(good, YK_YKLIB_SEC_AOT_IMAGE, YK_YKLIB_ARCH_X64, legacyX64), "embedded x64 .ykn in .yklib archive has no valid .ykmeta", true, false);
    expectYklibRejectedEverywhere("current header + legacy ABI 16 arm64 .ykn", replaceSection(good, YK_YKLIB_SEC_AOT_IMAGE, YK_YKLIB_ARCH_ARM64, legacyArm64), "embedded arm64 .ykn in .yklib archive has no valid .ykmeta", true, false);
    std::vector<uint8_t> stdYkn = readBinVec(fs::path(YK_STD_YKN_PATH));
    std::vector<uint8_t> stdYkb = readBinVec(fs::path(YK_STD_YKB_PATH));
    expectYklibRejectedEverywhere("current header + other module .ykn", replaceSection(good, YK_YKLIB_SEC_AOT_IMAGE, YK_YKLIB_ARCH_X64, stdYkn), "belongs to module 'std', not 'legacypkg'", true, false);
    expectYklibRejectedEverywhere("current header + other module .ykb", replaceSection(good, YK_YKLIB_SEC_BYTECODE, YK_YKLIB_ARCH_ANY, stdYkb), "does not belong to module 'legacypkg'", false, true);

    // 4. 打包端同样拒绝混装旧产物，不能产出上述归档
    auto secs = splitYklibSections(good);
    std::vector<uint8_t> manifest;
    std::vector<uint8_t> hir;
    for (auto& s : secs) {
        if (s.kind == YK_YKLIB_SEC_MANIFEST_CONTRACT) {
            manifest = s.payload;
        } else if (s.kind == YK_YKLIB_SEC_TYPED_HIR) {
            hir = s.payload;
        }
    }
    std::vector<uint8_t> assembled;
    std::string asmErr;
    YK_ASSERT_FALSE(yk::assembleYklibArchive(manifest, hir, &legacyYkb, {}, assembled, asmErr));
    YK_ASSERT_CONTAINS(asmErr, "1.4");
    std::vector<yk::YklibAotImageInput> legacyImages{{YK_ARCH_X64, legacyX64}};
    YK_ASSERT_FALSE(yk::assembleYklibArchive(manifest, hir, nullptr, legacyImages, assembled, asmErr));
    YK_ASSERT_CONTAINS(asmErr, ".ykmeta");

    // 5. 当前版 .ykn 自带 .ykmeta，文件与内存装载核对其 ABI 与模块名
    for (const auto& s : secs) {
        if (s.kind == YK_YKLIB_SEC_AOT_IMAGE) {
            YkrtImageMetaView meta;
            YK_ASSERT_EQ(ykrt_read_image_meta(s.payload.data(), s.payload.size(), &meta), YKRT_IMAGE_META_OK);
            YK_ASSERT_EQ(meta.abi_version, YK_RUNTIME_ABI_VERSION);
            YK_ASSERT_EQ(std::string(meta.module_name), std::string("legacypkg"));
        }
    }
}

YK_TEST(m6_r11_symtype_unknown_and_capture_keys) {
    // 1. SymTypeTable 须严格区分 Unknown、InstDependent 与已知形参，并递归识别嵌套未知/实例依赖及保留可空性
    {
        yk::TypeTable types;
        yk::SymTypeTable st;
        constexpr yk::SymDeclId ownerDecl = 1u;
        constexpr yk::SymDeclId funcDecl = 2u;
        const yk::SymDeclScope scope{{ownerDecl, true}, {funcDecl, false}};
        yk::SymTypeId tpO0 = st.internTypeParam(ownerDecl, true, 0u);
        yk::SymTypeId tpF0 = st.internTypeParam(funcDecl, false, 0u);
        yk::SymTypeId unk = st.unknown();
        yk::SymTypeId dep = st.instDependent();
        YK_ASSERT_TRUE(st.isUnknown(unk));
        YK_ASSERT_FALSE(st.isInstDependent(unk));
        YK_ASSERT_TRUE(st.isInstDependent(dep));
        YK_ASSERT_FALSE(st.isUnknown(dep));
        YK_ASSERT_EQ(st.format(unk, true, types, scope), std::string("#unknown"));
        YK_ASSERT_EQ(st.format(dep, true, types, scope), std::string("#inst-dep"));
        YK_ASSERT_EQ(st.format(tpO0, false, types, scope), std::string("#param:0"));
        YK_ASSERT_EQ(st.format(tpF0, false, types, scope), std::string("#fparam:0"));

        // 可空包装不得塌缩 Unknown 或 InstDependent
        yk::SymTypeId nulUnk = st.internNullable(unk);
        yk::SymTypeId nulDep = st.internNullable(dep);
        YK_ASSERT_TRUE(nulUnk != unk);
        YK_ASSERT_TRUE(nulDep != dep);
        YK_ASSERT_EQ(st.format(nulUnk, true, types, scope), std::string("#unknown?"));
        YK_ASSERT_EQ(st.format(nulDep, true, types, scope), std::string("#inst-dep?"));

        // 递归检测覆盖 List / Array / Nullable / Function / VarBox / Sam
        yk::SymTypeId listUnk = st.internGeneric("std.List", {unk});
        yk::SymTypeId arrUnk = st.internBuiltinArray(unk);
        yk::SymTypeId fnArgUnk = st.internFunction(false, {unk}, st.internConcreteLeaf(types.intType()));
        yk::SymTypeId fnRetUnk = st.internFunction(false, {}, unk);
        yk::SymTypeId vbUnk = st.internVarBox(unk);
        yk::SymTypeId samUnk = st.internSam(unk);
        yk::SymTypeId listDep = st.internGeneric("std.List", {dep});
        for (yk::SymTypeId id : {listUnk, arrUnk, nulUnk, fnArgUnk, fnRetUnk, vbUnk, samUnk, st.invalid()}) {
            YK_ASSERT_TRUE(st.containsUnknown(id));
            YK_ASSERT_TRUE(st.containsUnproven(id));
        }
        YK_ASSERT_TRUE(st.containsInstDependent(listDep));
        YK_ASSERT_FALSE(st.containsUnknown(listDep));
        YK_ASSERT_TRUE(st.containsUnproven(listDep));

        // 缺失形参绑定须退化为 Unknown（而非 InstDependent 或静默保留）
        yk::SymTypeId subMissingFunc = st.substitute(st.internGeneric("std.List", {tpF0}), yk::SymTypeSubst(funcDecl, {}));
        YK_ASSERT_TRUE(st.containsUnknown(subMissingFunc));
        YK_ASSERT_FALSE(st.containsInstDependent(subMissingFunc));
        // 所有者实参非空但越界时同样须退化为 Unknown
        yk::SymTypeId subMissingOwner = st.substitute(st.internTypeParam(ownerDecl, true, 1u), yk::SymTypeSubst(ownerDecl, {tpO0}));
        YK_ASSERT_TRUE(st.isUnknown(subMissingOwner));
        // 所有者声明未登记时属于仍有效的外层环境，保留 O:0 供内层函数调用组合；登记但没有实参则是缺失映射
        YK_ASSERT_EQ(st.substitute(tpO0, yk::SymTypeSubst(funcDecl, {st.internConcreteLeaf(types.intType())})), tpO0);
        YK_ASSERT_TRUE(st.isUnknown(st.substitute(tpO0, yk::SymTypeSubst(ownerDecl, {}))));
    }

    // 2. 实际 .ykb 产物中 ident(a) 与 when(flag) 推断捕获均须保留 #tp:F0 / #tp:F1 来源键，不得再产出 #inst-dep:#inst-dep
    auto dumpCaptureKeys = [](const std::string& src) {
        YkCompileOptions opts{};
        opts.module_name = "zz";
        opts.file_path = "zz.yk";
        opts.source_utf8 = src.data();
        opts.source_len = src.size();
        opts.mode = YK_COMPILE_BYTECODE;
        opts.arch = YK_ARCH_X64;
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> res(yk_compile(&opts), yk_compile_result_destroy);
        YK_ASSERT_TRUE(res != nullptr && yk_compile_succeeded(res.get()) == 1);
        size_t sz = 0;
        const uint8_t* ptr = yk_compile_output_bytes(res.get(), &sz);
        char errBuf[256] = {0};
        YkVmModule* mod = ykvm_load_module(ptr, sz, errBuf, sizeof(errBuf));
        YK_ASSERT_TRUE(mod != nullptr);
        std::string keys;
        for (uint32_t fi = 0u; fi < mod->func_count; ++fi) {
            if (mod->funcs[fi].mig_closure_kind == (uint8_t)YK_YKB_FN_LAMBDA && mod->funcs[fi].mig_primary_key != nullptr) {
                keys += mod->funcs[fi].mig_primary_key;
                keys += "\n";
            }
        }
        ykvm_free_module(mod);
        return keys;
    };
    const std::string capIdV1 = "namespace zz\nclass Item(val id: Int)\nclass Cell<T>(var v: T)\nfun <Z> ident(z: Z): Z = z\n"
                                "fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int { val x = ident(a); val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = y; 0 } }\n"
                                "val cell = Cell<Item>(Item(1))\nval held = make<String, Item>(\"x\", Item(1), cell)\npublic fun probe(): Int = 0\n";
    const std::string capIdV2 = "namespace zz\nclass Item(val id: Int)\nclass Cell<T>(var v: T)\nfun <Z> ident(z: Z): Z = z\n"
                                "fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int { val x = ident(b); val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = x; 0 } }\n"
                                "val cell = Cell<Item>(Item(1))\nval held = make<String, Item>(\"x\", Item(1), cell)\npublic fun probe(): Int = 0\n";
    std::string k1 = dumpCaptureKeys(capIdV1);
    std::string k2 = dumpCaptureKeys(capIdV2);
    YK_ASSERT_CONTAINS(k1, "local:x#0@blk#1:val:#tp:F0:#tp:F0");
    YK_ASSERT_CONTAINS(k2, "local:x#0@blk#1:val:#tp:F1:#tp:F1");
    YK_ASSERT_TRUE(k1.find("#inst-dep") == std::string::npos && k2.find("#inst-dep") == std::string::npos);

    const std::string whenV1 = "namespace zz\nclass Item(val id: Int)\nclass Cell<T>(var v: T)\n"
                               "fun <A: AnyRef, B: AnyRef> make(flag: Boolean, a: A, b: B, c: Cell<B>): () -> Int { val x = when (flag) { true -> a; else -> a }; val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = y; 0 } }\n"
                               "val cell = Cell<Item>(Item(1))\nval held = make<String, Item>(true, \"x\", Item(1), cell)\npublic fun probe(): Int = 0\n";
    const std::string whenV2 = "namespace zz\nclass Item(val id: Int)\nclass Cell<T>(var v: T)\n"
                               "fun <A: AnyRef, B: AnyRef> make(flag: Boolean, a: A, b: B, c: Cell<B>): () -> Int { val x = when (flag) { true -> b; else -> b }; val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = x; 0 } }\n"
                               "val cell = Cell<Item>(Item(1))\nval held = make<String, Item>(true, \"x\", Item(1), cell)\npublic fun probe(): Int = 0\n";
    std::string wk1 = dumpCaptureKeys(whenV1);
    std::string wk2 = dumpCaptureKeys(whenV2);
    YK_ASSERT_CONTAINS(wk1, "local:x#0@blk#1:val:#tp:F0:#tp:F0");
    YK_ASSERT_CONTAINS(wk2, "local:x#0@blk#1:val:#tp:F1:#tp:F1");
    YK_ASSERT_TRUE(wk1.find("#inst-dep") == std::string::npos && wk2.find("#inst-dep") == std::string::npos);

    // 3. vm_compat 绝不允许 #inst-dep == #inst-dep、#unknown == #unknown、#invalid == #invalid、嵌套未知或空键互相证明兼容
    auto compileMod = [](const std::string& src) {
        YkCompileOptions opts{};
        opts.module_name = "zz";
        opts.file_path = "zz.yk";
        opts.source_utf8 = src.data();
        opts.source_len = src.size();
        opts.mode = YK_COMPILE_BYTECODE;
        opts.arch = YK_ARCH_X64;
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> res(yk_compile(&opts), yk_compile_result_destroy);
        YK_ASSERT_TRUE(res != nullptr && yk_compile_succeeded(res.get()) == 1);
        size_t sz = 0;
        const uint8_t* ptr = yk_compile_output_bytes(res.get(), &sz);
        char errBuf[256] = {0};
        YkVmModule* m = ykvm_load_module(ptr, sz, errBuf, sizeof(errBuf));
        YK_ASSERT_TRUE(m != nullptr);
        return m;
    };
    const std::string cleanFn = "namespace zz\npublic fun f(x: Int): Int = x\n";
    for (const char* marker : {"#inst-dep", "#unknown", "#invalid", "std.List<#unknown>", ""}) {
        YkVmModule* om = compileMod(cleanFn);
        YkVmModule* nm = compileMod(cleanFn);
        char* oldKey = om->funcs[0].mig_primary_key;
        char* newKey = nm->funcs[0].mig_primary_key;
        std::string patched = std::string("zz.f|") + marker;
        om->funcs[0].mig_primary_key = (marker[0] == '\0') ? const_cast<char*>("") : const_cast<char*>(patched.c_str());
        nm->funcs[0].mig_primary_key = (marker[0] == '\0') ? const_cast<char*>("") : const_cast<char*>(patched.c_str());
        om->funcs[0].mig_closure_kind = (uint8_t)YK_YKB_FN_LAMBDA;
        nm->funcs[0].mig_closure_kind = (uint8_t)YK_YKB_FN_LAMBDA;
        YkVmCompatPlan plan{};
        char reason[256] = {0};
        YkVmCompatStatus st = ykvm_compat_build_plan(om, nm, nullptr, nullptr, &plan, reason, sizeof(reason));
        YK_ASSERT_EQ(st, YK_VM_COMPAT_INCOMPATIBLE);
        if (marker[0] != '\0') {
            YK_ASSERT_CONTAINS(std::string(reason), "unproven");
        } else {
            YK_ASSERT_CONTAINS(std::string(reason), "missing");
        }
        ykvm_compat_free_plan(&plan);
        om->funcs[0].mig_primary_key = oldKey;
        nm->funcs[0].mig_primary_key = newKey;
        ykvm_free_module(om);
        ykvm_free_module(nm);
    }
    // 同样校验顶层变量未知键/空键不得匹配
    {
        const std::string cleanGlob = "namespace zz\npublic val g: Int = 1\n";
        for (const char* marker : {"#inst-dep", "#unknown", "#invalid", "std.List<#unknown>", ""}) {
            YkVmModule* om = compileMod(cleanGlob);
            YkVmModule* nm = compileMod(cleanGlob);
            YK_ASSERT_TRUE(om->global_count == 1u && nm->global_count == 1u);
            char* oldT = om->global_descs[0].mig_type_key;
            char* newT = nm->global_descs[0].mig_type_key;
            om->global_descs[0].mig_type_key = const_cast<char*>(marker);
            nm->global_descs[0].mig_type_key = const_cast<char*>(marker);
            YkVmCompatPlan plan{};
            char reason[256] = {0};
            YkVmCompatStatus st = ykvm_compat_build_plan(om, nm, nullptr, nullptr, &plan, reason, sizeof(reason));
            YK_ASSERT_EQ(st, YK_VM_COMPAT_INCOMPATIBLE);
            YK_ASSERT_CONTAINS(std::string(reason), "unproven");
            ykvm_compat_free_plan(&plan);
            om->global_descs[0].mig_type_key = oldT;
            nm->global_descs[0].mig_type_key = newT;
            ykvm_free_module(om);
            ykvm_free_module(nm);
        }
    }
}

YK_TEST(m6_r12_declaration_scoped_substitution) {
    yk::TypeTable types;
    yk::SymTypeTable st;
    // 两个类与两个函数各自声明 0 号形参，编号相同但身份不同
    constexpr yk::SymDeclId classA = 1u;
    constexpr yk::SymDeclId classB = 2u;
    constexpr yk::SymDeclId funcA = 3u;
    constexpr yk::SymDeclId funcB = 4u;
    const yk::SymTypeId a0 = st.internTypeParam(classA, true, 0u);
    const yk::SymTypeId a1 = st.internTypeParam(classA, true, 1u);
    const yk::SymTypeId b0 = st.internTypeParam(classB, true, 0u);
    const yk::SymTypeId f0 = st.internTypeParam(funcA, false, 0u);
    const yk::SymTypeId g0 = st.internTypeParam(funcB, false, 0u);
    const yk::SymTypeId str = st.internConcreteLeaf(types.stringType());
    const yk::SymTypeId num = st.internConcreteLeaf(types.intType());
    YK_ASSERT_TRUE(a0 != b0 && f0 != g0 && a0 != f0);

    // 1. 完整、混合与多级替换：实参自身的形参不得被再次替换
    YK_ASSERT_EQ(st.substitute(a0, yk::SymTypeSubst(classA, {str, num})), str);
    YK_ASSERT_EQ(st.substitute(f0, yk::SymTypeSubst(funcA, {num})), num);
    yk::SymTypeSubst mixed(classA, {str, b0});
    mixed.bind(funcA, {st.internNullable(g0)});
    YK_ASSERT_EQ(st.substitute(st.internGeneric("zz.Pair", {a1, f0}), mixed), st.internGeneric("zz.Pair", {b0, st.internNullable(g0)}));
    YK_ASSERT_EQ(st.substitute(st.internGeneric("zz.Pair", {a0, a1}), yk::SymTypeSubst(classA, {a1, a0})), st.internGeneric("zz.Pair", {a1, a0}));
    const yk::SymTypeId viaB = st.substitute(a0, yk::SymTypeSubst(classA, {st.internGeneric("std.List", {b0})}));
    YK_ASSERT_EQ(st.substitute(viaB, yk::SymTypeSubst(classB, {f0})), st.internGeneric("std.List", {f0}));

    // 2. 部分替换只保留未登记声明的形参；登记而缺少实参一律为未知，不得保留被调声明的形参
    YK_ASSERT_EQ(st.substitute(st.internGeneric("zz.Pair", {a0, f0}), yk::SymTypeSubst(funcA, {num})), st.internGeneric("zz.Pair", {a0, num}));
    YK_ASSERT_EQ(st.substitute(a0, yk::SymTypeSubst()), a0);
    YK_ASSERT_EQ(st.substitute(str, yk::SymTypeSubst(classA, {})), str);
    YK_ASSERT_TRUE(st.isUnknown(st.substitute(a0, yk::SymTypeSubst(classA, {}))));
    YK_ASSERT_TRUE(st.isUnknown(st.substitute(a1, yk::SymTypeSubst(classA, {str}))));
    YK_ASSERT_TRUE(st.isUnknown(st.substitute(a0, yk::SymTypeSubst(classA, {st.invalid()}))));

    // 3. 各类包装都须递归替换，缺失证据不得被外层掩盖
    const auto wrap = [&](yk::SymTypeId e) {
        return std::vector<yk::SymTypeId>{st.internNullable(e),
                                          st.internGeneric("zz.Hold", {e}),
                                          st.internBuiltinArray(e),
                                          st.internInlineArray(e, 4u),
                                          st.internRawArray(e),
                                          st.internVarBox(e),
                                          st.internFunction(false, {e}, num),
                                          st.internFunction(true, {num}, e),
                                          st.internSam(st.internGeneric("zz.Fn", {e})),
                                          st.internGeneric("zz.Hold", {st.internNullable(st.internGeneric("std.List", {e}))})};
    };
    const std::vector<yk::SymTypeId> open = wrap(a0);
    const std::vector<yk::SymTypeId> closed = wrap(f0);
    const std::vector<yk::SymTypeId> dependent = wrap(st.instDependent());
    for (size_t i = 0; i < open.size(); ++i) {
        YK_ASSERT_EQ(st.substitute(open[i], yk::SymTypeSubst(classA, {f0})), closed[i]);
        const yk::SymTypeId missing = st.substitute(open[i], yk::SymTypeSubst(classA, {}));
        YK_ASSERT_TRUE(st.containsUnknown(missing));
        YK_ASSERT_FALSE(st.dependsOnTypeParam(missing));
        YK_ASSERT_EQ(st.substitute(open[i], yk::SymTypeSubst(classA, {st.instDependent()})), dependent[i]);
        YK_ASSERT_TRUE(st.containsUnproven(dependent[i]));
        YK_ASSERT_FALSE(st.containsUnknown(dependent[i]));
    }

    // 4. 同编号形参只在其所属声明的环境内有效，离开后格式化为未知而不是借用本地编号
    const yk::SymDeclScope callerScope{{classB, true}, {funcB, false}};
    YK_ASSERT_TRUE(st.isClosedOver(st.internGeneric("zz.Pair", {b0, g0}), callerScope));
    YK_ASSERT_FALSE(st.isClosedOver(st.internGeneric("zz.Hold", {a0}), callerScope));
    YK_ASSERT_FALSE(st.isClosedOver(f0, callerScope));
    YK_ASSERT_EQ(st.format(b0, true, types, callerScope), std::string("#tp:O0"));
    YK_ASSERT_EQ(st.format(g0, true, types, callerScope), std::string("#tp:F0"));
    YK_ASSERT_EQ(st.format(a0, true, types, callerScope), std::string("#unknown"));
    YK_ASSERT_EQ(st.format(st.internGeneric("zz.Hold", {f0}), true, types, callerScope), std::string("zz.Hold<#unknown>"));
    // 同类声明嵌套时按层级区分，外层声明的键保持不变
    const yk::SymDeclScope nestedScope{{classB, true}, {funcB, false}, {funcA, false}};
    YK_ASSERT_EQ(st.format(g0, true, types, nestedScope), std::string("#tp:F0"));
    YK_ASSERT_TRUE(st.format(f0, true, types, nestedScope) != st.format(g0, true, types, nestedScope));

    // 5. 可绑定可空类型的形参去空后是另一类型；上界已排除可空实参时去空即自身，替换后按实参重新判定
    const yk::SymTypeId bounded = st.internTypeParam(funcB, false, 1u, true);
    YK_ASSERT_EQ(st.nonNull(bounded), bounded);
    YK_ASSERT_EQ(st.nonNull(st.internNullable(str)), str);
    const yk::SymTypeId g0NonNull = st.nonNull(g0);
    YK_ASSERT_TRUE(g0NonNull != g0 && st.nonNull(st.internNullable(g0)) == g0NonNull && st.nonNull(g0NonNull) == g0NonNull);
    YK_ASSERT_EQ(st.internNullable(g0NonNull), st.internNullable(g0));
    YK_ASSERT_EQ(st.format(g0NonNull, true, types, callerScope), std::string("#tp:F0!"));
    YK_ASSERT_EQ(st.substitute(g0NonNull, yk::SymTypeSubst(funcB, {st.internNullable(str)})), str);
    YK_ASSERT_EQ(st.substitute(g0NonNull, yk::SymTypeSubst(funcB, {b0})), st.nonNull(b0));
    YK_ASSERT_TRUE(st.isUnknown(st.substitute(g0NonNull, yk::SymTypeSubst(funcB, {}))));

    // 6. 用 == 与 null 比较不收窄 AnyRef、接口与函数类型，形参绑定为它们时保持原样，因此与去空是两种类型
    const yk::SymTypeId any = st.internConcreteLeaf(types.anyRefType());
    st.setNullCheckRule([&](const yk::SymTypeNode& node) { return node.concreteType == types.anyRefType(); });
    const yk::SymTypeId g0Checked = st.nullChecked(g0);
    const yk::SymTypeId boundedChecked = st.nullChecked(st.internNullable(bounded));
    YK_ASSERT_TRUE(g0Checked != g0 && g0Checked != g0NonNull && st.nullChecked(g0Checked) == g0Checked && st.nonNull(g0Checked) == g0NonNull);
    YK_ASSERT_TRUE(boundedChecked != bounded && st.nonNull(boundedChecked) == bounded && st.nullChecked(bounded) == bounded);
    YK_ASSERT_EQ(st.internNullable(g0Checked), st.internNullable(g0));
    YK_ASSERT_EQ(st.nullChecked(st.internNullable(str)), str);
    YK_ASSERT_EQ(st.nullChecked(st.internNullable(any)), st.internNullable(any));
    YK_ASSERT_EQ(st.format(g0Checked, true, types, callerScope), std::string("#tp:F0~"));
    YK_ASSERT_EQ(st.format(boundedChecked, true, types, callerScope), std::string("#tp:F1?~"));
    YK_ASSERT_EQ(st.substitute(g0Checked, yk::SymTypeSubst(funcB, {st.internNullable(str), str})), str);
    YK_ASSERT_EQ(st.substitute(g0Checked, yk::SymTypeSubst(funcB, {st.internNullable(any), str})), st.internNullable(any));
    YK_ASSERT_EQ(st.substitute(boundedChecked, yk::SymTypeSubst(funcB, {str, b0})), st.nullChecked(st.internNullable(b0)));
    // 去空 < 比较后 < 自身 < 可空；自身与比较后的可空形态孰宽取决于实例
    const std::vector<yk::SymTypeId> widths = {g0NonNull, g0Checked, g0, st.internNullable(g0)};
    for (size_t i = 0; i < widths.size(); ++i) {
        for (size_t j = i; j < widths.size(); ++j) {
            YK_ASSERT_TRUE(st.isSameCore(widths[i], widths[j]));
            YK_ASSERT_EQ(st.narrower(widths[i], widths[j]), widths[i]);
            YK_ASSERT_EQ(st.wider(widths[j], widths[i]), widths[j]);
        }
    }
    YK_ASSERT_TRUE(st.isUnknown(st.wider(g0, st.nullChecked(st.internNullable(g0)))));
    YK_ASSERT_FALSE(st.isSameCore(g0, b0));
}

YK_TEST(m6_r12_receiver_origin_in_artifacts) {
    // 以真实前端产出的 .ykb 核对捕获键，并用 VM 与 ykdev 共用的静态判据检查更新资格
    using ModulePtr = std::unique_ptr<YkVmModule, decltype(&ykvm_free_module)>;
    auto compile = [](const std::string& src) {
        YkCompileOptions opts{};
        opts.module_name = "zz";
        opts.file_path = "zz.yk";
        opts.source_utf8 = src.data();
        opts.source_len = src.size();
        opts.mode = YK_COMPILE_BYTECODE;
        opts.arch = YK_ARCH_X64;
        return std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)>(yk_compile(&opts), yk_compile_result_destroy);
    };
    auto load = [&](const std::string& src) {
        auto res = compile(src);
        if (res == nullptr || yk_compile_succeeded(res.get()) != 1) {
            throw yk::test::TestFailure("compile failed: " + std::string(res != nullptr && yk_compile_diag_count(res.get()) > 0u ? yk_compile_diag_at(res.get(), 0u)->message : "") + "\n" + src);
        }
        size_t sz = 0;
        const uint8_t* ptr = yk_compile_output_bytes(res.get(), &sz);
        char errBuf[256] = {0};
        ModulePtr mod(ykvm_load_module(ptr, sz, errBuf, sizeof(errBuf)), ykvm_free_module);
        YK_ASSERT_EQ(std::string(errBuf), std::string());
        YK_ASSERT_TRUE(mod != nullptr);
        return mod;
    };
    // 闭包捕获局部变量 x 的“语义类型:存储类型”
    auto originOfX = [](const YkVmModule& mod) {
        std::string found;
        for (uint32_t fi = 0u; fi < mod.func_count; ++fi) {
            const char* raw = mod.funcs[fi].mig_primary_key;
            const std::string key = mod.funcs[fi].mig_closure_kind == static_cast<uint8_t>(YK_YKB_FN_LAMBDA) && raw != nullptr ? raw : "";
            const size_t name = key.find("local:x#");
            // inline 函数自身的独立实例不是调用方的契约
            if (name == std::string::npos || key.find("make") == std::string::npos) {
                continue;
            }
            const size_t begin = key.find(":val:", name) + 5u;
            size_t end = begin;
            for (int depth = 0; end < key.size() && (depth > 0 || (key[end] != ',' && key[end] != ')')); ++end) {
                depth += key[end] == '<' ? 1 : key[end] == '>' ? -1 : 0;
            }
            found = key.substr(begin, end - begin);
        }
        return found;
    };
    auto check = [](const ModulePtr& before, const ModulePtr& after) {
        YkVmCompatPlan plan{};
        char reason[256] = {0};
        const YkVmCompatStatus st = ykvm_compat_build_plan(before.get(), after.get(), nullptr, nullptr, &plan, reason, sizeof(reason));
        ykvm_compat_free_plan(&plan);
        return st == YK_VM_COMPAT_OK ? std::string("compatible") : std::string(reason);
    };

    const std::string decls = "namespace zz\n"
                              "class Item(val id: Int)\n"
                              "class Hold<V>(val value: V) {\n"
                              "    fun <Z> get(z: Z): V = value\n"
                              "    fun <Z> all(z: Z): List<V> = listOf(value)\n"
                              "}\n"
                              "class Cell<T>(var v: T)\n"
                              "class Ref<R>(val r: R) { operator fun getValue(): R = r }\n"
                              "data class Duo<Z>(val one: Z, val two: Int)\n"
                              "interface Src<E> {\n"
                              "    fun one(): E\n"
                              "    val own: E get() = one()\n"
                              "}\n"
                              "class Sub<J, K>(val j: J, val k: K) : Src<K> { override fun one(): K = k }\n"
                              "fun interface Task<K> { fun call(k: K): () -> Int }\n"
                              "typealias Same = Item\n"
                              "data struct Sp<P>(val p: P, val n: Int)\n"
                              "fun <Z: AnyRef> Z?.orElse(q: Z): Z = this ?: q\n"
                              "inline fun <Z> snap(z: Z): () -> Int {\nval x = z\nreturn { val u = x\n0 }\n}\n"
                              "inline fun <Z> snap2(z: Z): () -> Int = snap(z)\n"
                              "class Shot<T>(val t: T) { inline fun snap(): () -> Int {\nval x = t\nreturn { val u = x\n0 }\n} }\n"
                              "fun <Q, R> with2(q: Q, f: Q.() -> R): R = q.f()\n"
                              "fun <Q, R> run2(q: Q, f: (Q) -> R): R = f(q)\n"
                              "fun <K> useTask(k: K, f: Task<K>): () -> Int = f.call(k)\n"
                              "class Keep {\n"
                              "    fun text(): String = Hold(\"k\").get(1)\n"
                              "    fun item(): Item = Hold(Item(2)).get(1)\n"
                              "}\n";
    const std::string topMake = "fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int {\n";
    const std::string topHeld = "}\nval held = make<String, Item>(\"x\", Item(1), Cell<Item>(Item(1)))\npublic fun probe(): Int = held()\n";
    const std::string ownerMake = "class Own<P: AnyRef, Q: AnyRef>(val b: P, val a: Q) {\n    val Int.ofA: Q get() = a\n    val Int.ofB: P get() = b\n    fun make(c: Cell<P>): () -> Int {\n";
    const std::string ownerHeld = "}\n}\nval held = Own<Item, String>(Item(1), \"x\").make(Cell<Item>(Item(1)))\npublic fun probe(): Int = held()\n";
    struct Shape {
        const char* body;
        const char* wrapped = "";
        bool ownerCaller = false;
    };
    // $S / $T 为来源实参及其类型形参，$P 为来源的大写名，$L 为捕获 x 的闭包；
    // $K 让两侧的函数类型需求一致，避免 make 的特化方式随来源变化而提前触发函数签名拒绝
    const std::vector<Shape> shapes = {
        {"val h = Hold($S)\nval x = h.get(1)\nreturn $L"},
        {"when (val h = Hold($S)) { else -> {\nval x = h.get(1)\nreturn $L} }\n"},
        {"when (val h = Hold($S)) { else -> {\nval x = h.all(1)\nreturn $L} }\n", "std.List"},
        {"for (h in listOf(Hold($S))) {\nval x = h.get(1)\nreturn $L}\nreturn { 7 }\n"},
        {"val pa = arrayOf(Hold(a))\nval pb = arrayOf(Hold(b))\nfor (h in p$S) {\nval x = h.get(1)\nreturn $L}\nreturn { 7 }\n"},
        {"val (h, _) = Duo(Hold($S), 7)\nval x = h.get(1)\nreturn $L"},
        {"for ((h, _) in listOf(Duo(Hold($S), 7))) {\nval x = h.get(1)\nreturn $L}\nreturn { 7 }\n"},
        {"fun local(h: Hold<$T>): () -> Int {\nval x = h.get(1)\nreturn $L}\nreturn local(Hold($S))\n"},
        {"$Kreturn run2(Hold($S)) { h ->\nval x = h.get(1)\nval g = $L\ng\n}\n"},
        {"$Kreturn run2(Duo(Hold($S), 7)) { (h, n) ->\nval x = h.get(1)\nval g = $L\ng\n}\n"},
        {"$Kreturn with2(Hold($S)) {\nval x = get(1)\nval g = $L\ng\n}\n"},
        {"$Kreturn with2(Hold($S)) {\nval x = this.get(1)\nval g = $L\ng\n}\n"},
        {"$Kreturn useTask(Hold($S)) { h ->\nval x = h.get(1)\nval g = $L\ng\n}\n"},
        {"val s: Src<$T> = Sub(b, $S)\nwhen (val h = Hold(s.own)) { else -> {\nval x = h.get(1)\nreturn $L} }\n"},
        {"val ka = object : Src<A> { override fun one(): A = a }\nval kb = object : Src<B> { override fun one(): B = b }\nval x = Hold(k$S.one()).get(1)\nreturn $L"},
        {"val r: AnyRef = $S\nval ka = r is A\nval kb = r is B\nval x = if (r is $T) r else panic(\"n\")\nreturn $L"},
        {"val r: AnyRef = $S\nval ka = r is A\nval kb = r is B\nwhen (val e = r) { is $T -> {\nval x = e\nreturn $L}\nelse -> return { 7 } }\n"},
        {"val x = $S.orElse($S)\nreturn $L"},
        {"return snap2($S)\n"},
        {"return Shot($S).snap()\n"},
        {"when (val h = Hold($S)) { else -> {\nval x = h.get(1)\nreturn $L} }\n", "", true},
        {"return snap2($S)\n", "", true},
        {"val x = Hold(1.of$P).get(1)\nreturn $L", "", true},
        {"when (val h = Hold(1.of$P)) { else -> {\nval x = h.get(1)\nreturn $L} }\n", "", true},
    };
    auto fill = [](std::string text, const std::string& from, const std::string& to) {
        for (size_t pos = 0; (pos = text.find(from, pos)) != std::string::npos; pos += to.size()) {
            text.replace(pos, from.size(), to);
        }
        return text;
    };
    for (const Shape& shape : shapes) {
        auto build = [&](bool fromA, int ret) {
            std::string body = fill(shape.body, "$L", "{\nval u: AnyRef = x\nval w: AnyRef = b\nc.v = b\n" + std::to_string(ret) + " }\n");
            body = fill(fill(body, "$S", fromA ? "a" : "b"), "$P", fromA ? "A" : "B");
            body = fill(body, "$T", fromA ? "A" : "B");
            body = fill(body, "$K", "val sa: (Hold<A>) -> Int = { h -> 1 }\nval sb: (Hold<B>) -> Int = { h -> 1 }\n");
            return load(decls + (shape.ownerCaller ? ownerMake : topMake) + body + (shape.ownerCaller ? ownerHeld : topHeld));
        };
        auto expected = [&](bool fromA) {
            const std::string param = shape.ownerCaller ? (fromA ? "#tp:O1" : "#tp:O0") : (fromA ? "#tp:F0" : "#tp:F1");
            const std::string type = shape.wrapped[0] == '\0' ? param : std::string(shape.wrapped) + "<" + param + ">";
            return type + ":" + type;
        };
        const ModulePtr oldMod = build(true, 0);
        const ModulePtr otherOrigin = build(false, 0);
        const ModulePtr bodyEdit = build(true, 5);
        YK_ASSERT_EQ(originOfX(*oldMod) + shape.body, expected(true) + shape.body);
        YK_ASSERT_EQ(originOfX(*otherOrigin) + shape.body, expected(false) + shape.body);
        // 捕获键已逐一核对，此处只确认判据据此拒绝；SAM 等形态的外层契约也随来源变化，具体理由不固定
        YK_ASSERT_TRUE(check(oldMod, otherOrigin) != "compatible");
        YK_ASSERT_EQ(check(oldMod, bodyEdit) + shape.body, "compatible" + std::string(shape.body));
    }

    // 单侧键：来源不能证明时为未知，能证明时不得借用同名或同编号的形参
    struct KeyCase {
        const char* source;
        const char* key;
    };
    const std::string cap = "\nreturn { val u = x\n0 }\n}\n";
    const std::vector<KeyCase> keyCases = {
        // 收窄是否生效随实例变化
        {"fun <A: AnyRef> make(a: A): () -> Int {\nval x = if (a is Item) a else panic(\"n\")$Cval h = make(Item(1))\n", "#unknown"},
        // 别名目标不得被使用处的同名形参捕获
        {"fun <Item: AnyRef> make(a: Item, s: Same): () -> Int {\nval x: Same = s$Cval h = make(\"x\", Item(1))\n", "zz.Item"},
        // 结构体实参中的引用部分被擦除，由其成员得到的具体类型不能充当来源
        {"fun <A> make(a: A): () -> Int {\nval x = run2(a.p) { it }$Cval h = make(Sp(Item(1), 2))\n", "#unknown"},
        {"fun <A> make(a: A): () -> Int {\nval x = a$Cval h = make<Item?>(null)\n", "#tp:F0"},
        {"fun <A> make(a: A): () -> Int {\nval x = if (a != null) a else panic(\"n\")$Cval h = make<Item?>(Item(1))\n", "#tp:F0~"},
        {"fun <A> make(a: A): () -> Int {\nval x = if (a !== null) a else panic(\"n\")$Cval h = make<Item?>(Item(1))\n", "#tp:F0!"},
        {"fun <A> make(a: A): () -> Int {\nval x = a!!$Cval h = make<Item?>(Item(1))\n", "#tp:F0!"},
        {"fun <A: AnyRef> make(a: A?): () -> Int {\nval x = a!!$Cval h = make<Item>(Item(1))\n", "#tp:F0"},
        // 对非空值检查可空目标不改变类型；目标可能可空时结论随实例变化
        {"fun <A: AnyRef> make(a: A, r: AnyRef): () -> Int {\nval x = if (r is A?) r else panic(\"n\")$Cval h = make(Item(1), Item(2))\n", "AnyRef"},
        {"fun <A> make(a: A, r: AnyRef): () -> Int {\nval x = if (r is A) r else panic(\"n\")$Cval h = make(Item(1), Item(2))\n", "#unknown"},
        // 实参来源未证时，调用结果不得改用推断出的具体类型
        {"fun <A: AnyRef> make(a: A): () -> Int {\nval x = run2(if (a is Item) a else panic(\"n\")) { it }$Cval h = make(Item(1))\n", "#unknown"},
        // 赋值收窄与 Lambda 返回值保留可以证明的来源
        {"fun <A: AnyRef> make(a: A): () -> Int {\nvar t: A? = null\nt = a\nval x = t$Cval h = make(Item(1))\n", "#tp:F0"},
        {"fun <A: AnyRef> make(a: A): () -> Int {\nval x = run { arrayListOf(a).apply { add(a) } }$Cval h = make(Item(1))\n", "std.ArrayList<#tp:F0>"},
        {"fun make(o: Shot<Item>?): () -> Int = o?.snap() ?: { 1 }\nval h = make(Shot(Item(1)))\n", "zz.Item"},
        // 非泛型调用方展开 inline 泛型函数后没有任何形参环境
        {"fun make(a: Item?): () -> Int = snap2(a)\nval h = make(Item(1))\n", "zz.Item?"},
    };
    for (const KeyCase& kc : keyCases) {
        const std::string key = kc.key;
        YK_ASSERT_EQ(originOfX(*load(decls + fill(kc.source, "$C", cap))) + kc.source, key + ":" + key + kc.source);
    }

    // 登记来源不得改变本实例的类型：t 的声明类型与右值都可空，赋值后仍为 AnyRef?
    YK_ASSERT_EQ(yk_compile_succeeded(compile(decls + "fun <T> keep(b: T, r: AnyRef): Int {\nvar t: AnyRef? = null\nt = b\nvar x = t\nx = r\nreturn 1\n}\nval k = keep<Item?>(Item(1), \"s\")\n").get()), 1);
    // 推断字段的类型同样由接收者实参决定，不得借用被调类的同编号形参
    const std::string field = "class Two<T: AnyRef, U: AnyRef>(t: T, u: U) { val f = when (val h = Hold(u)) { else -> h.get(1) } }\nval two = Two<String, Item>(\"x\", Item(1))\n";
    YK_ASSERT_EQ(yk_compile_succeeded(compile(decls + field + "fun read(): Item = two.f\n").get()), 1);
    YK_ASSERT_EQ(yk_compile_succeeded(compile(decls + field + "fun read(): String = two.f\n").get()), 0);
    // 继承的默认方法以声明接口的形参书写，实现类的同名形参不得代入
    const std::string dflt = "interface Sink<T> { fun put(t: T): Int = 1 }\nclass Pair2<T, K>(val t: T, val k: K) : Sink<K>\nval p = Pair2<String, Item>(\"x\", Item(1))\n";
    YK_ASSERT_EQ(yk_compile_succeeded(compile(decls + dflt + "public fun probe(): Int = p.put(Item(3))\n").get()), 1);
    YK_ASSERT_EQ(yk_compile_succeeded(compile(decls + dflt + "public fun probe(): Int = p.put(\"x\")\n").get()), 0);
}

YK_TEST(m6_r13_unproven_body_flag_and_compat_plan) {
    using ModulePtr = std::unique_ptr<YkVmModule, decltype(&ykvm_free_module)>;
    auto load = [](const std::string& src) -> ModulePtr {
        YkCompileOptions opts{};
        opts.module_name = "demo";
        opts.file_path = "Demo.yk";
        opts.source_utf8 = src.data();
        opts.source_len = src.size();
        opts.mode = YK_COMPILE_BYTECODE;
#if defined(_M_ARM64) || defined(__aarch64__)
        opts.arch = YK_ARCH_ARM64;
#else
        opts.arch = YK_ARCH_X64;
#endif
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> res(yk_compile(&opts), yk_compile_result_destroy);
        YK_ASSERT_TRUE(res != nullptr && yk_compile_succeeded(res.get()) == 1);
        size_t sz = 0;
        const uint8_t* ptr = yk_compile_output_bytes(res.get(), &sz);
        YK_ASSERT_TRUE(ptr != nullptr && sz > 8u && ptr[4] == 11u && ptr[6] == 0u);
        char err[256] = {};
        YkVmModule* mod = ykvm_load_module(ptr, sz, err, sizeof(err));
        YK_ASSERT_TRUE(mod != nullptr);
        return ModulePtr(mod, ykvm_free_module);
    };
    auto checkPlan = [](const ModulePtr& oldMod, const ModulePtr& newMod) -> std::string {
        YkVmCompatPlan plan{};
        char err[512] = {};
        const YkVmCompatStatus st = ykvm_compat_build_plan(oldMod.get(), newMod.get(), nullptr, nullptr, &plan, err, sizeof(err));
        ykvm_compat_free_plan(&plan);
        return st == YK_VM_COMPAT_OK ? "compatible" : std::string(err);
    };
    auto hasUnprovenFlag = [](const YkVmModule& mod, const char* substr) -> bool {
        for (uint32_t i = 0u; i < mod.func_count; ++i) {
            const YkVmFunction& fn = mod.funcs[i];
            if (fn.name != nullptr && std::strstr(fn.name, substr) != nullptr) {
                if ((fn.mig_flags & YK_YKB_FFLAG_UNPROVEN_BODY) != 0u) {
                    return true;
                }
            }
        }
        return false;
    };

    const std::string closV1 = "namespace demo\nclass Item(val id: Int)\nclass Cell<T>(var v: T)\n"
                               "fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Unit = { val u: AnyRef = a; val w: AnyRef = b; c.v = b }\n"
                               "val cell = Cell<Item>(Item(1))\nval held = make<String, Item>(\"x\", Item(1), cell)\npublic fun tag(): Int = 1\n";
    const std::string closV3 = "namespace demo\nclass Item(val id: Int)\nclass Cell<T>(var v: T)\n"
                               "fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Unit = { val u: AnyRef = a; val w: AnyRef = b; c.v = a }\n"
                               "val cell = Cell<Item>(Item(1))\nval held = make<Item, Item>(Item(7), Item(1), cell)\npublic fun tag(): Int = 1\n";
    const std::string closV3Unrelated = "namespace demo\nclass Item(val id: Int)\nclass Cell<T>(var v: T)\n"
                                        "fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Unit = { val u: AnyRef = a; val w: AnyRef = b; c.v = a }\n"
                                        "val cell = Cell<Item>(Item(1))\nval held = make<Item, Item>(Item(7), Item(1), cell)\npublic fun tag(): Int = 2\n";
    const std::string closV3Fixed = "namespace demo\nclass Item(val id: Int)\nclass Cell<T>(var v: T)\n"
                                    "fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Unit = { val u: AnyRef = a; val w: AnyRef = b; c.v = b }\n"
                                    "val cell = Cell<Item>(Item(1))\nval held = make<Item, Item>(Item(7), Item(1), cell)\npublic fun tag(): Int = 3\n";
    const ModulePtr c1 = load(closV1);
    const ModulePtr c3 = load(closV3);
    const ModulePtr c3u = load(closV3Unrelated);
    const ModulePtr c3f = load(closV3Fixed);
    YK_ASSERT_TRUE(!hasUnprovenFlag(*c1, "__lambda_"));
    YK_ASSERT_TRUE(hasUnprovenFlag(*c3, "__lambda_"));
    YK_ASSERT_CONTAINS(checkPlan(c1, c3), "unproven shared generic body update");
    YK_ASSERT_EQ(checkPlan(c3, c3u), "compatible");
    YK_ASSERT_EQ(checkPlan(c3, c3f), "compatible");

    const std::string ifaceV1 = "namespace demo\ninterface Job { fun run() }\nclass Item(val id: Int)\nclass Cell<T>(var v: T)\n"
                                "class Worker<A: AnyRef, B: AnyRef>(val a: A, val b: B, val c: Cell<B>) : Job { override fun run() { val u: AnyRef = a; val w: AnyRef = b; c.v = b } }\n"
                                "val cell = Cell<Item>(Item(1))\nval held: Job = Worker<String, Item>(\"x\", Item(1), cell)\npublic fun tag(): Int = 1\n";
    const std::string ifaceV3 = "namespace demo\ninterface Job { fun run() }\nclass Item(val id: Int)\nclass Cell<T>(var v: T)\n"
                                "class Worker<A: AnyRef, B: AnyRef>(val a: A, val b: B, val c: Cell<B>) : Job { override fun run() { val u: AnyRef = a; val w: AnyRef = b; c.v = a } }\n"
                                "val cell = Cell<Item>(Item(1))\nval held: Job = Worker<Item, Item>(Item(7), Item(1), cell)\npublic fun tag(): Int = 1\n";
    const std::string ifaceV3Unrelated = "namespace demo\ninterface Job { fun run() }\nclass Item(val id: Int)\nclass Cell<T>(var v: T)\n"
                                         "class Worker<A: AnyRef, B: AnyRef>(val a: A, val b: B, val c: Cell<B>) : Job { override fun run() { val u: AnyRef = a; val w: AnyRef = b; c.v = a } }\n"
                                         "val cell = Cell<Item>(Item(1))\nval held: Job = Worker<Item, Item>(Item(7), Item(1), cell)\npublic fun tag(): Int = 2\n";
    const ModulePtr i1 = load(ifaceV1);
    const ModulePtr i3 = load(ifaceV3);
    const ModulePtr i3u = load(ifaceV3Unrelated);
    YK_ASSERT_TRUE(!hasUnprovenFlag(*i1, ".run"));
    YK_ASSERT_TRUE(hasUnprovenFlag(*i3, ".run"));
    YK_ASSERT_CONTAINS(checkPlan(i1, i3), "unproven shared generic body update");
    YK_ASSERT_EQ(checkPlan(i3, i3u), "compatible");

    // 不依赖首个实例、声明次序与形参名字。最后一条边可回到入口，要求仍须沿整个环反传
    auto forwarded = [&](int depth, bool cycle, bool safe, bool reverse) {
        std::string helpers;
        for (int i = 0; i < depth; ++i) {
            std::string body = i + 1 == depth ? "t.v=x" : "hop" + std::to_string(i + 1) + "(t,x,n)";
            if (cycle && i + 1 == depth)
                body += "; if(n>0) { hop0(t,x,n-1) }";
            const auto decl = "fun <Y:AnyRef,X:AnyRef> hop" + std::to_string(i) + "(t:Cell<Y>,x:X,n:Int):Unit { " + body + " }\n";
            helpers = reverse ? decl + helpers : helpers + decl;
        }
        std::string src = ifaceV3;
        src.replace(src.find("c.v = a"), 7, safe ? "hop0(c,b,1)" : "hop0(c,a,1)");
        return load(src + helpers);
    };
    for (bool reverse : {false, true}) {
        auto good = forwarded(3, true, true, reverse);
        auto bad = forwarded(3, true, false, reverse);
        YK_ASSERT_TRUE(hasUnprovenFlag(*good, "hop0"));
        YK_ASSERT_TRUE(!hasUnprovenFlag(*good, ".run"));
        YK_ASSERT_TRUE(hasUnprovenFlag(*bad, ".run"));
        YK_ASSERT_CONTAINS(checkPlan(good, bad), "unproven");
    }
    auto deep = forwarded(32, false, false, false);
    YK_ASSERT_TRUE(hasUnprovenFlag(*deep, ".run"));
}
