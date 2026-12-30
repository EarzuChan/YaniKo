#include "synthetic_bytecode.hpp"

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

YK_TEST(pack_preserves_global_initialization_order) {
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
    YK_ASSERT_EQ(callExport0(space, "ordered", "read", "Int", &result), YK_OK);
    YK_ASSERT_EQ(result, 10);
}

YK_TEST(yklib_sourceless_pack_consume_and_cli_matrix) {
    TempDirGuard tmp("e2e");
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

    // 2. 构建涵盖全部语言特性的上游库 richlib（双源码文件、跨子命名空间 import as 别名、插件织入、TypeWitness、泛型特化与共享、inline + @PublishedApi、默认参数、const val、带私有字段 struct、sealed interface）
    fs::path richlibSrcDir = tmp.dir / "src_richlib";
    writeLfFile(richlibSrcDir / "yaniko.module.yaml", "name: richlib\nversion: 1.2.0\ntargets: [x64, arm64]\n");
    writeLfFile(richlibSrcDir / "src/Util.yk",
                R"(namespace richlib.util

// PACKAGE_RAW_SOURCE_COMMENT_MUST_NOT_APPEAR_IN_YKLIB_88421
public object MathUtil {
    public fun boost(v: Int): Int = v * 2 + 1
}
)");
    writeLfFile(richlibSrcDir / "src/RichCore.yk",
                R"(namespace richlib

import richlib.util.MathUtil as MU

// PACKAGE_RAW_SOURCE_COMMENT_MUST_NOT_APPEAR_IN_YKLIB_88421

public annotation class Trace
public annotation class Shortcut

public const val TOP_MAGIC: Int = 314
public const val DEFAULT_PREFIX: String = "Hi"

public object Limits {
    public const val DEFAULT_REPEATS: Int = 2
}

internal var traceEntries: Int = 0
internal var traceExits: Int = 0
internal var traceProviders: Int = 0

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
    return "PACKAGE_PRIVATE_BODY_SECRET_88421:" + x.toString()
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
private class HiddenLeaf(internal val v: Int) : PartiallyHidden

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
    YK_ASSERT_FALSE(containsAsciiSubseq(yklibBytes, "PACKAGE_RAW_SOURCE_COMMENT_MUST_NOT_APPEAR_IN_YKLIB_88421"));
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
                YK_ASSERT_FALSE(containsAsciiSubseq(hirBytes, "PACKAGE_PRIVATE_BODY_SECRET_88421"));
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

internal fun evalNode(n: ExprNode): Int {
    return when (n) {
        is LitNode -> n.v
        is AddNode -> n.a + n.b
    }
}

internal fun evalOutcome(o: Outcome): String {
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

internal fun main() {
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
    writeLfFile(appTestsDir / "src/Suite.yk", "namespace app_tests\n\nimport test.*\n" + appBodyCore.substr(appBodyCore.find("import richlib.*"), appBodyCore.find("internal fun main()") - appBodyCore.find("import richlib.*")) +
                                                  "\n@Test\ninternal fun verifyRichlibDigest() {\n    assertEqStr(computeDigest(), \"" + expectedDigest +
                                                  "\")\n}\n\n@Test\ninternal fun verifyPluginShortcutAndDefaults() {\n    resetPluginTrace()\n    val a = pluginCalc(11)\n    val b = greetWithDefaults(\"Zed\")\n"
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
        YK_ASSERT_EQ(callExport0(sp.get(), "dev_app", "probeDev", "String", &out1), YK_OK);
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
        YK_ASSERT_EQ(callExport0(sp.get(), "dev_app", "probeDev", "String", &out2), YK_OK);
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
    writeLfFile(privAppBad / "src/Main.yk", "import privbase.*\ninternal fun main() { println(baseSecret(1).toString()) }\n");
    ProcOut leakTry = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + privAppBad.wstring() + L"\"");
    YK_ASSERT_TRUE(leakTry.exitCode != 0);

    fs::path privAppOk = tmp.dir / "privapp_ok";
    writeLfFile(privAppOk / "yaniko.module.yaml", "name: privapp_ok\ndependencies:\n  privmid: ../dist/privmid.yklib\n");
    writeLfFile(privAppOk / "src/Main.yk", "import privmid.*\ninternal fun main() { println(\"priv_ok=\" + midCompute(5).toString()) }\n");
    ProcOut privVmRun = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" run \"" + privAppOk.wstring() + L"\"");
    YK_ASSERT_EQ(privVmRun.exitCode, 0);
    YK_ASSERT_TRUE(privVmRun.out.find("priv_ok=70") != std::string::npos);
    ProcOut privAotRun = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" run --aot \"" + privAppOk.wstring() + L"\"");
    YK_ASSERT_EQ(privAotRun.exitCode, 0);
    YK_ASSERT_TRUE(privAotRun.out.find("priv_ok=70") != std::string::npos);
}

YK_TEST(yklib_negative_security_tamper_and_visibility_matrix) {
    TempDirGuard tmp("neg");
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
private class SecretArm(internal val v: Int) : GuardedChoice

sealed interface Choice<T>
class Known<T>(val value: T) : Choice<T>
private class Hidden<T>(private val value: T) : Choice<T>
class Counter {
    var count: Int = 0
        internal set
}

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

    const std::string minimalConsumer = "import sec_pkg.*\ninternal fun main(): Int = exportedWork(1) + exportedInline(2)\n";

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
        expectCompileReject("api_mid", apiMidBytes, "import api_mid.*\ninternal fun main(): Int = makeLeaf(3).v\n", "requires transitive 'api: true' dependency 'api_leaf'");
    }

    // 5. 架构缺失拦截：仅打包 x64 后请求 `--aot --target arm64`，以及 `--bytecode-only` 打包后请求 `--aot`
    {
        fs::path bconlyYklib = distDir / "bconly_sec.yklib";
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" pack --bytecode-only \"" + secSrc.wstring() + L"\" --out \"" + bconlyYklib.wstring() + L"\"").exitCode, 0);
        fs::remove_all(secSrc);
        YK_ASSERT_FALSE(fs::exists(secSrc));

        fs::path archConsumer = tmp.dir / "arch_consumer";
        writeLfFile(archConsumer / "yaniko.module.yaml", "name: arch_consumer\ndependencies:\n  sec_pkg: ../dist/sec_pkg.yklib\n");
        writeLfFile(archConsumer / "src/Main.yk", "import sec_pkg.*\ninternal fun main() { println(exportedWork(3).toString()) }\n");

        ProcOut arm64Miss = runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --aot --target arm64 \"" + archConsumer.wstring() + L"\" --out \"" + (tmp.dir / "out_miss_arm64").wstring() + L"\"");
        YK_ASSERT_TRUE(arm64Miss.exitCode != 0);
        YK_ASSERT_CONTAINS(arm64Miss.err, "arm64");

        fs::path bcOnlyConsumer = tmp.dir / "bconly_consumer";
        writeLfFile(bcOnlyConsumer / "yaniko.module.yaml", "name: bconly_consumer\ndependencies:\n  sec_pkg: ../dist/bconly_sec.yklib\n");
        writeLfFile(bcOnlyConsumer / "src/Main.yk", "import sec_pkg.*\ninternal fun main() { println(\"bc_ok=\" + exportedWork(3).toString()) }\n");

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
    expectCompileReject("sec_pkg", validBytes, "import sec_pkg.*\ninternal fun main(): Int = secPrivateFn()\n", "");
    expectCompileReject("sec_pkg", validBytes, "import sec_pkg.*\ninternal fun main(): Int = secInternalFn()\n", "");
    expectCompileReject("sec_pkg", validBytes, "import sec_pkg.*\ninternal fun main(): Int = GuardedBox(1).hiddenSeed\n", "");
    expectCompileReject("sec_pkg", validBytes, "import sec_pkg.*\ninternal fun main(): Int = zeroed<GuardedBox>().openVal\n", "zeroed");
    expectCompileReject("sec_pkg", validBytes, "import sec_pkg.*\ninternal fun check(c: Choice<Int>): Int = when (c) { is Known<Int> -> c.value }\n", "non-exhaustive");
    expectCompileReject("sec_pkg", validBytes, "import sec_pkg.*\nfun main() { Counter().count = 3 }\n", "setter is internal");
    expectCompileReject("sec_pkg", validBytes, "import sec_pkg.*\ninternal fun check(c: GuardedChoice): Int = when (c) { is PublicArm -> c.v }\ninternal fun main(): Int = check(PublicArm(1))\n", "exhaustive");
}

YK_TEST(legacy_ykb_v1_4_and_ykn_abi16_rejection) {
    yk_vm_install();

    fs::path legacyDir = fs::path(YK_DEFAULT_STD_DIR).parent_path() / "tests/fixtures/ykb1_abi16_package";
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
        YK_ASSERT_CONTAINS(err, std::to_string(YK_YKB_FORMAT_MAJOR) + ".0");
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
        YK_ASSERT_CONTAINS(err, std::to_string(YK_YKB_FORMAT_MAJOR) + ".0");
        YK_ASSERT_CONTAINS(err, "rebuild");
        int32_t dummy = 0;
        YK_ASSERT_EQ(yk_space_call(sp.get(), "legacypkg", "answer", &i32VoidSig, nullptr, &dummy), YK_ERR_NOT_FOUND);
    }

    // 3. 先冷装当前版本，以真实 .ykb 1.4 热替换时应拒绝且存量状态无损，随后合法热替换成功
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
            YK_ASSERT_EQ(ptr[4], YK_YKB_FORMAT_MAJOR);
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
        YK_ASSERT_CONTAINS(err, std::to_string(YK_YKB_FORMAT_MAJOR) + ".0");
        YK_ASSERT_CONTAINS(err, "rebuild");

        // 被拒绝的旧版热替换绝不污染已加载的当前实例
        YK_ASSERT_EQ(yk_space_call(sp.get(), "legacypkg", "answer", &i32VoidSig, nullptr, &ans), YK_OK);
        YK_ASSERT_EQ(ans, 42);
        YK_ASSERT_EQ(yk_space_call(sp.get(), "legacypkg", "readSideEffects", &i32VoidSig, nullptr, &se), YK_OK);
        YK_ASSERT_EQ(se, 100);

        // 随后热替换为合法新版成功，顶层变量状态保留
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
        SwapSyntheticSpec ambSpec;
        ambSpec.mainFuncIdx = -1;
        ambSpec.fnParamCount = 1u;
        ambSpec.emitAmbiguousHostExports = true;
        auto ambYkb = buildSwapSyntheticYkb(ambSpec);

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

std::string compileAgainstYklib(const std::vector<uint8_t>& pkg, bool& outOk, const char* depName = "legacypkg", const std::string& app = "import legacypkg.answer\n\ninternal fun main(): Int = answer()\n") {
    YkSourceFile sf{"App.yk", app.data(), app.size()};
    YkPrecompiledDep pdep{depName, 0, pkg.data(), pkg.size()};
    YkCompileModuleExOptions opts{};
    opts.module_name = "archive_app";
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
void expectYklibRejectedEverywhere(const std::string& label, const std::vector<uint8_t>& pkg, const std::string& expected, bool affectsAot, bool affectsBytecode, bool requireRepack = false) {
    char name[128] = {0};
    char err[512] = {0};
    auto check = [&](bool rejected, const std::string& what, const std::string& msg) {
        if (!rejected || msg.find(expected) == std::string::npos || (requireRepack && msg.find("repack") == std::string::npos)) {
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

YK_TEST(yklib_format1_and_mixed_archive_rejection) {
    yk_vm_install();
    fs::path legacyDir = fs::path(YK_DEFAULT_STD_DIR).parent_path() / "tests/fixtures/ykb1_abi16_package";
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
    TempDirGuard tmp("mixed_archive");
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
    const fs::path erased = legacyDir.parent_path() / "ykb12_abi29_context";
    expectYklibRejectedEverywhere("erased .ykb 12.0", replaceSection(good, YK_YKLIB_SEC_BYTECODE, YK_YKLIB_ARCH_ANY, readBinVec(erased / "empty.ykb")), "embedded .ykb format version 12.0", false, true);
    expectYklibRejectedEverywhere("erased ABI 29", replaceSection(good, YK_YKLIB_SEC_AOT_IMAGE, YK_YKLIB_ARCH_X64, readBinVec(erased / "empty.ykn")), "runtime ABI version 29", true, false);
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

    // 旧普通版本、独立原型及 v1 容器下的旧节均保留真实字节，分别验证打包、运行时与编译器
    const auto prior = legacyDir.parent_path() / "ykb13_abi30_suspend";
    const auto previousArchive = readBinVec(prior / "plain.yklib");
    expectYklibRejectedEverywhere("ABI 30 package", previousArchive, "archive has 30, expected " + std::to_string(YK_RUNTIME_ABI_VERSION), true, true, true);
    for (const auto& part : splitYklibSections(previousArchive)) {
        if (part.kind != YK_YKLIB_SEC_MANIFEST_CONTRACT && part.kind != YK_YKLIB_SEC_TYPED_HIR)
            continue;
        const bool isManifest = part.kind == YK_YKLIB_SEC_MANIFEST_CONTRACT;
        const auto* expected = isManifest ? "manifest contract section version 1" : "Typed-HIR section version 1";
        expectYklibRejectedEverywhere(expected, replaceSection(good, part.kind, part.arch, part.payload), expected, true, true, true);
        YK_ASSERT_FALSE(yk::assembleYklibArchive(isManifest ? part.payload : manifest, isManifest ? hir : part.payload, nullptr, {}, assembled, asmErr));
        YK_ASSERT_CONTAINS(asmErr, expected);
        YK_ASSERT_CONTAINS(asmErr, "repack");
    }
    auto rejectArtifacts = [&](const fs::path& dir, const std::string& base, const std::string& version, uint32_t abi) {
        const auto bc = readBinVec(dir / (base + ".ykb"));
        const auto image = readBinVec(dir / (base + ".ykn"));
        expectYklibRejectedEverywhere(base, replaceSection(good, YK_YKLIB_SEC_BYTECODE, YK_YKLIB_ARCH_ANY, bc), "embedded .ykb format version " + version, true, true, true);
        expectYklibRejectedEverywhere(base, replaceSection(good, YK_YKLIB_SEC_AOT_IMAGE, YK_YKLIB_ARCH_X64, image), "runtime ABI version " + std::to_string(abi), true, true, true);
        YK_ASSERT_FALSE(yk::assembleYklibArchive(manifest, hir, &bc, {}, assembled, asmErr));
        YK_ASSERT_CONTAINS(asmErr, version);
        YK_ASSERT_CONTAINS(asmErr, "repack");
        std::vector<yk::YklibAotImageInput> inputs{{YK_ARCH_X64, image}};
        YK_ASSERT_FALSE(yk::assembleYklibArchive(manifest, hir, nullptr, inputs, assembled, asmErr));
        YK_ASSERT_CONTAINS(asmErr, std::to_string(abi));
        YK_ASSERT_CONTAINS(asmErr, "repack");
    };
    rejectArtifacts(prior, "plain", "13.0", 30u);
    rejectArtifacts(prior, "paused", std::to_string(0x4D37u) + ".5", 0x4D370005u);
    const auto previous = legacyDir.parent_path() / "ykb14_abi31_entry";
    expectYklibRejectedEverywhere("ABI 31 package", readBinVec(previous / "previous.yklib"), "archive has 31, expected " + std::to_string(YK_RUNTIME_ABI_VERSION), true, true, true);
    rejectArtifacts(previous, "previous", "14.0", 31u);
    const auto visibility = legacyDir.parent_path() / "ykb15_abi32_visibility";
    expectYklibRejectedEverywhere("ABI 32 package", readBinVec(visibility / "annotated.yklib"), "archive has 32, expected " + std::to_string(YK_RUNTIME_ABI_VERSION), true, true, true);
    rejectArtifacts(visibility, "annotated", "15.0", 32u);
    for (const auto& part : splitYklibSections(readBinVec(visibility / "annotated.yklib"))) {
        if (part.kind == YK_YKLIB_SEC_TYPED_HIR)
            expectYklibRejectedEverywhere("Typed-HIR v2", replaceSection(good, part.kind, part.arch, part.payload), "Typed-HIR section version 2", true, true, true);
    }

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

YK_TEST(yklib_suspend_extension_default_slots) {
    TempDirGuard tmp("archive_suspend_default_slots");
    const auto lib = tmp.dir / "extlib";
    const auto consumer = tmp.dir / "consumer";
    const auto exe = fs::path(YK_DEFAULT_BIN_DIR) / "yani.exe";
    writeLfFile(lib / "yaniko.module.yaml", "name: extlib\nversion: 1.0.0\n");
    writeLfFile(lib / "src/Lib.yk", R"(namespace extlib

public suspend fun <T> T.choose(fallback: T = this): T = fallback
public suspend fun <T> applyDefault(action: suspend (T) -> Int, x: T, callback: suspend (T) -> Int = action): Int = callback(x)

public class Holder<T>(internal val t: T) {
    public suspend fun Int.plusD(x: Int = 42): Int = x
    public suspend fun member(n: Int = 3): Int = n
    public suspend fun run(): Int = 1.plusD() + member()
}
)");
    auto packed = runCmdCapture(L"\"" + exe.wstring() + L"\" pack --bytecode-only \"" + lib.wstring() + L"\" --out \"" + (tmp.dir / "extlib.yklib").wstring() + L"\"");
    if (packed.exitCode != 0)
        throw test::TestFailure(packed.err + packed.out);
    fs::remove_all(lib);

    // 同时消费无接收器、单接收器和双接收器的默认值，包内指纹和调用点逻辑槽必须逐项一致
    writeLfFile(consumer / "yaniko.module.yaml", "name: consumer\nversion: 1.0.0\ndependencies:\n    extlib: ../extlib.yklib\n");
    writeLfFile(consumer / "src/Main.yk", R"(import extlib.*

private suspend fun read(x: Int): Int = x
public suspend fun entry(): Int {
    val h = Holder<Int>(1)
    return applyDefault<Int>(::read, h.run()) + 3.choose<Int>() + h.member()
}
)");
    auto built = runCmdCapture(L"\"" + exe.wstring() + L"\" build \"" + consumer.wstring() + L"\" --bytecode --out \"" + (tmp.dir / "out").wstring() + L"\"");
    if (built.exitCode != 0)
        throw test::TestFailure(built.err + built.out);
}

YK_TEST(yklib_suspend_inferred_property_signatures) {
    TempDirGuard tmp("archive_inferred_suspend");
    const auto lib = tmp.dir / "lib";
    const auto consumer = tmp.dir / "consumer";
    const auto exe = fs::path(YK_DEFAULT_BIN_DIR) / "yani.exe";
    writeLfFile(lib / "yaniko.module.yaml", "name: marker\nversion: 1.0.0\n");
    writeLfFile(lib / "src/Lib.yk", R"(namespace marker

private suspend fun ask(): Int = 3
private fun getCallback(): suspend () -> Int = ::ask
public val callback = ::ask
public val factory = ::getCallback
)");
    auto packed = runCmdCapture(L"\"" + exe.wstring() + L"\" pack --bytecode-only \"" + lib.wstring() + L"\" --out \"" + (tmp.dir / "marker.yklib").wstring() + L"\"");
    if (packed.exitCode != 0)
        throw test::TestFailure(packed.err + packed.out);
    fs::remove_all(lib);

    // 两个私有声明均被裁剪，消费方只能通过推导属性的逻辑签名恢复直接和嵌套的挂起函数类型
    writeLfFile(consumer / "yaniko.module.yaml", "name: consumer\nversion: 1.0.0\ndependencies:\n    marker: ../marker.yklib\n");
    writeLfFile(consumer / "src/Main.yk", "import marker.*\npublic fun use() {\n    val direct = callback\n    val create = factory\n    val nested = create()\n    val nestedDirect = factory()\n}\n");
    auto build = [&] { return runCmdCapture(L"\"" + exe.wstring() + L"\" build \"" + consumer.wstring() + L"\" --bytecode --out \"" + (tmp.dir / "out").wstring() + L"\""); };
    auto ok = build();
    if (ok.exitCode != 0)
        throw test::TestFailure(ok.err + ok.out);
    writeLfFile(consumer / "src/Main.yk", "import marker.*\npublic fun broken(): Int {\n    val create = factory\n    return create()()\n}\n");
    auto bad = build();
    YK_ASSERT_TRUE(bad.exitCode != 0);
    YK_ASSERT_CONTAINS(bad.err + bad.out, "suspend");
}

YK_TEST(yklib_suspend_contract_and_sourceless_execution) {
    yk_vm_install();
    TempDirGuard tmp("archive_suspend");
    const auto lib = tmp.dir / "lib";
    const auto consumer = tmp.dir / "consumer";
    const auto exe = fs::path(YK_DEFAULT_BIN_DIR) / "yani.exe";
    writeLfFile(lib / "yaniko.module.yaml", "name: susplib\nversion: 1.0.0\ntargets: [x64, arm64]\n");
    std::string libSource = R"(namespace susplib

@Native("archive.pause")
@PublishedApi
internal suspend fun pauseOnce()

@Native("archive.pause")
private suspend fun aliasOnce()

public suspend fun ask(): Int {
    aliasOnce()
    return 40
}

public suspend fun combine(action: suspend () -> Int): Int = action() + 1
public inline suspend fun forward(value: Int): Int {
    val p: suspend () -> Unit = ::pauseOnce
    p()
    return value + 1
}

public suspend fun <T> identity(value: T): T = value

public interface Score {
    public suspend operator fun invoke(n: Int = ask(), vararg labels: String): Int = n + labels.size
}

public class Relay<T : AnyRef>(public val tag: T) {
    public inline suspend operator fun invoke(read: suspend () -> Int): Int = read()
    public inline suspend fun <U : AnyRef> through(x: U): U = x
}
)";
    writeLfFile(lib / "src/Lib.yk", libSource);
    auto pack = [&](const fs::path& dir, const std::wstring& name, bool bytecodeOnly = false) {
        const auto out = tmp.dir / (name + L".yklib");
        const auto args = bytecodeOnly ? L" --bytecode-only" : L"";
        auto result = runCmdCapture(L"\"" + exe.wstring() + L"\" pack \"" + dir.wstring() + L"\"" + args + L" --out \"" + out.wstring() + L"\"");
        if (result.exitCode != 0)
            throw test::TestFailure("pack suspend archive failed: " + result.err + result.out);
        return readBinVec(out);
    };
    const auto provider = pack(lib, L"susplib");

    // 仅移除泛型所有者上内联方法的挂起能力。即使消费方未调用该方法，混装的模板也必须拒绝
    const auto through = libSource.find("suspend fun <U : AnyRef> through");
    YK_ASSERT_TRUE(through != std::string::npos);
    libSource.erase(through, sizeof("suspend ") - 1u);
    writeLfFile(lib / "src/Lib.yk", libSource);
    const auto ordinary = splitYklibSections(pack(lib, L"ordinary", true));
    const auto typed = std::ranges::find(ordinary, YK_YKLIB_SEC_TYPED_HIR, &YklibSection::kind);
    YK_ASSERT_TRUE(typed != ordinary.end());
    const auto mixed = replaceSection(provider, typed->kind, typed->arch, typed->payload);
    const std::string unused = "internal fun main(): Int = 42\n";
    bool ok = false;
    const auto validDiag = compileAgainstYklib(provider, ok, "susplib", unused);
    if (!ok)
        throw test::TestFailure("valid unused suspend template rejected: " + validDiag);
    const auto mismatch = compileAgainstYklib(mixed, ok, "susplib", unused);
    YK_ASSERT_FALSE(ok);
    YK_ASSERT_CONTAINS(mismatch, "body contract fingerprint mismatch");
    fs::remove_all(lib);
    yk::YklibLoadedPackage loaded;
    std::string err;
    if (!yk::validateAndLoadYklib(provider.data(), provider.size(), "susplib", loaded, err))
        throw test::TestFailure(err);
    YK_ASSERT_EQ(getLeU32At(provider, 8u), 1u);
    YK_ASSERT_TRUE(loaded.hasBytecode && loaded.aotImages.size() == 2u);
    YK_ASSERT_TRUE(loaded.manifest.nativeRequirements.size() == 1u && loaded.manifest.nativeRequirements[0].isSuspend);
    YK_ASSERT_TRUE(std::ranges::any_of(loaded.files, [](const auto& f) { return f.ast.usesSuspend; }));

    // 只翻转清单中原生能力并重算封装校验和，仍须识别与嵌入代码的冲突
    auto sections = splitYklibSections(provider);
    const auto manifestSection = std::ranges::find(sections, YK_YKLIB_SEC_MANIFEST_CONTRACT, &YklibSection::kind);
    YK_ASSERT_TRUE(manifestSection != sections.end());
    auto& manifest = manifestSection->payload;
    const std::string nativeName = "archive.pause";
    auto it = std::search(manifest.begin(), manifest.end(), nativeName.begin(), nativeName.end());
    YK_ASSERT_TRUE(it != manifest.end() && static_cast<size_t>(manifest.end() - it) > nativeName.size() + 1u);
    auto& suspendBit = it[nativeName.size() + 1u];
    YK_ASSERT_EQ(suspendBit, 1u);
    suspendBit = 0u;
    auto altered = rebuildYklib(provider, sections);
    yk::YklibLoadedPackage rejected;
    YK_ASSERT_FALSE(yk::validateAndLoadYklib(altered.data(), altered.size(), "susplib", rejected, err));
    YK_ASSERT_CONTAINS(err, "native requirement mismatch");

    writeLfFile(consumer / "yaniko.module.yaml", "name: consumer\nversion: 1.0.0\ntargets: [x64, arm64]\ndependencies:\n    susplib: ../susplib.yklib\n");
    writeLfFile(consumer / "src/Main.yk", R"(import susplib.*
private class Direct : Score
private class Wrapped(next: Score) : Score by next

public suspend fun packed(): Int {
    val direct = Direct()
    val delegated = Wrapped(direct)
    val a = direct()
    val b = delegated()
    return if (a == b) delegated(a, "one", "two") else -1
}

public suspend fun read(): Int {
    val relay = Relay("x")
    if (relay.through("abc") != "abc") return -1
    return relay { identity(forward(combine { ask() })) }
}
)");
    const auto app = pack(consumer, L"consumer");
    yk::YklibManifestContract appManifest;
    YK_ASSERT_TRUE(yk::inspectYklibManifest(app.data(), app.size(), appManifest, err));
    YK_ASSERT_TRUE(appManifest.nativeRequirements.empty());
    // 消费方无挂起关键字，函数引用的能力全部来自无源码依赖
    writeLfFile(consumer / "src/Main.yk", "import susplib.*\nprivate fun factory() = ::ask\npublic fun consume() { val f = factory() }\n");
    auto implicit = runCmdCapture(L"\"" + exe.wstring() + L"\" build \"" + consumer.wstring() + L"\" --bytecode --out \"" + (tmp.dir / "factory").wstring() + L"\"");
    if (implicit.exitCode != 0)
        throw test::TestFailure("compile imported suspend function reference failed: " + implicit.err + implicit.out);
    writeLfFile(consumer / "src/Main.yk", "import susplib.ask\npublic fun broken(): Int = ask()\n");
    auto bad = runCmdCapture(L"\"" + exe.wstring() + L"\" build \"" + consumer.wstring() + L"\" --bytecode --out \"" + (tmp.dir / "bad").wstring() + L"\"");
    YK_ASSERT_TRUE(bad.exitCode != 0);
    YK_ASSERT_CONTAINS(bad.err + bad.out, "suspend");

    // 双包无源码、双后端混合：挂起穿过泛型、内联、跨模块调用和闭包，再由宿主恢复
    for (int libAot : {0, 1}) {
        for (int appAot : {0, 1}) {
            std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> space(yk_space_create(), yk_space_destroy);
            auto* sp = space.get();
            YK_ASSERT_EQ(yk_space_register_std_natives(sp), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module_file(sp, appAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            const YkHostFuncSig pauseSig{0u, 0u, nullptr, "Unit"};
            auto yield = [](YkSpace*, void*, YkSuspendCall* call, void*, void*) { return yk_suspend_yield(call); };
            YK_ASSERT_EQ(yk_space_bind_suspend(sp, "archive.pause", yield, nullptr, nullptr, &pauseSig), YK_OK);
            YK_ASSERT_EQ(yk_space_load_yklib(sp, provider.data(), provider.size(), libAot, nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_yklib(sp, app.data(), app.size(), appAot, nullptr, 0u), YK_OK);
            const YkHostFuncSig intSig{0u, 0u, nullptr, "Int"};
            // read 先后经私有别名和跨模块内联的 @PublishedApi 调用，packed 两次在调用点求值接口默认实参
            for (const auto* entry : {"read", "packed"}) {
                YkTask* task = nullptr;
                YK_ASSERT_EQ(yk_space_start_task(sp, "consumer", entry, &intSig, nullptr, 0u, &task), YK_OK);
                for (int i = 0; i < 2; ++i) {
                    YkTaskState state{};
                    YK_ASSERT_EQ(yk_task_state(sp, task, &state), YK_OK);
                    YK_ASSERT_EQ(state, YK_TASK_READY);
                    YK_ASSERT_EQ(yk_gc_collect(sp), YK_OK);
                    YK_ASSERT_EQ(yk_task_step(sp, task), YK_OK);
                }
                int32_t value = 0;
                YK_ASSERT_EQ(yk_task_result(sp, task, &value, sizeof(value)), YK_OK);
                YK_ASSERT_EQ(value, 42);
                YK_ASSERT_EQ(yk_task_release(sp, task), YK_OK);
            }
        }
    }
}
