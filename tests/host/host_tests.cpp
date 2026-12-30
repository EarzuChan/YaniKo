#include "host_groups.h"
#include "../coroutine/workflow.h"
#include "c11_host_suite.h"
#include "yaniko/aot.h"
#include "yaniko/bind.hpp"
#include "yaniko/compiler.h"
#include "yaniko/dev.h"
#include "yaniko/runtime.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

enum class LoadMode {
    AotFile,
    AotBytes,
    VmBytes
};

struct HostPoint {
    int32_t x;
    int32_t y;
};

enum class HostColor : int32_t {
    Red = 0,
    Green = 1,
    Blue = 2
};

using HostNode = yk::Class<"host_mod.HostNode", yk::Constructor<int32_t, std::string_view>, yk::Property<"id", int32_t, false>, yk::Property<"name", std::string_view, false>>;

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
struct alignas(64) HostAlignedVec64 {
    int32_t x;
    int32_t y;
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

} // namespace

namespace {

int32_t cppAdd(int32_t a, int32_t b) {
    return a + b;
}

int32_t cppMul(int32_t a, int32_t b) {
    return a * b;
}

HostPoint cppFlipPoint(HostPoint p, int32_t scale) {
    return HostPoint{p.y * scale, p.x * scale};
}

std::string cppGreet(YkSpace* /*space*/, std::string_view name, int32_t count) {
    return "hi " + std::string(name) + " #" + std::to_string(count);
}

void cppCallYkPanic(YkSpace* space) {
    yk_panic(space, "panic inside native callback");
}

YkStatus hostCall0(YkSpace* sp, const char* mod, const char* fn, const char* retSig, void* ret) {
    const YkHostFuncSig sig{0u, 0u, nullptr, retSig};
    return yk_space_call(sp, mod, fn, &sig, nullptr, ret);
}

YkStatus hostCall(YkSpace* sp, const char* mod, const char* fn, std::initializer_list<const char*> params, const char* retSig, void* args, void* ret) {
    const YkHostFuncSig sig{0u, static_cast<uint32_t>(params.size()), params.size() > 0u ? params.begin() : nullptr, retSig};
    return yk_space_call(sp, mod, fn, &sig, args, ret);
}

YkStatus hostUnbind(YkSpace* sp, const char* mod, const char* fn, std::initializer_list<const char*> params, const char* retSig) {
    const YkHostFuncSig sig{0u, static_cast<uint32_t>(params.size()), params.size() > 0u ? params.begin() : nullptr, retSig};
    return yk_space_unbind_call(sp, mod, fn, &sig);
}

YkStatus hostCloCall0(YkSpace* sp, YkClosure* clo, const char* retSig, void* ret) {
    const YkHostFuncSig sig{0u, 0u, nullptr, retSig};
    return yk_closure_call(sp, clo, &sig, nullptr, ret);
}

YkStatus hostCloCall(YkSpace* sp, YkClosure* clo, std::initializer_list<const char*> params, const char* retSig, void* args, void* ret) {
    const YkHostFuncSig sig{0u, static_cast<uint32_t>(params.size()), params.size() > 0u ? params.begin() : nullptr, retSig};
    return yk_closure_call(sp, clo, &sig, args, ret);
}

int32_t cppReenterAndPanic(YkSpace* space) {
    int32_t dummy = 0;
    YkStatus st = hostCall0(space, "host_mod", "triggerPanic", "Int", &dummy);
    if (st == YK_ERR_PANIC) {
        return -777;
    }
    return 0;
}

YkString* cppOptStrEcho(YkSpace* space, const YkString* s, HostColor color) {
    if (s == nullptr) {
        return nullptr;
    }
    std::string out = std::string(yk_string_data(s), yk_string_len(s)) + ":" + std::to_string(static_cast<int32_t>(color));
    return yk_string_new(space, out.data(), static_cast<uint32_t>(out.size()));
}

yk::NullableRef<HostNode> cppInspectNode(yk::NullableRef<HostNode> node, bool returnNil) {
    if (returnNil || !node) {
        return nullptr;
    }
    return node;
}

bool cppCheckAlign64(void* obj) {
    return obj != nullptr && (reinterpret_cast<uintptr_t>(obj) % 64u) == 0u;
}

bool cppCheckObjAlign(void* obj, int32_t align) {
    return obj != nullptr && align > 0 && (reinterpret_cast<uintptr_t>(obj) % static_cast<uintptr_t>(align)) == 0u;
}

bool cppCheckClosureEnvAlign(yk::Fn<int32_t()> clo, int32_t align) {
    YkClosure* raw = clo;
    return raw != nullptr && raw->env != nullptr && align > 0 && (reinterpret_cast<uintptr_t>(raw->env) % static_cast<uintptr_t>(align)) == 0u;
}

void rawCheckAlign64Arg(YkSpace* /*space*/, void* args, void* ret) {
    int32_t vals[2] = {0, 0};
    bool ok = args != nullptr && (reinterpret_cast<uintptr_t>(args) % 64u) == 0u;
    if (ok) {
        std::memcpy(vals, args, sizeof(vals));
        ok = (vals[0] == 11 && vals[1] == 22);
    }
    if (ret != nullptr) {
        uint8_t b = ok ? 1u : 0u;
        std::memcpy(ret, &b, sizeof(b));
    }
}

int32_t cppThrowException() {
    throw std::runtime_error("host cpp exception");
}

int32_t cppCallClosure(YkSpace* space, yk::Fn<int32_t(int32_t)> cb, int32_t x) {
    int32_t res = 0;
    YkStatus st = hostCloCall(space, cb, {"Int"}, "Int", &x, &res);
    if (st != YK_OK) {
        std::cerr << "cppCallClosure failed: " << static_cast<int>(st) << "\n";
        std::exit(1);
    }
    return res;
}

int32_t cppCallClosureCatch(YkSpace* space, yk::Fn<int32_t(int32_t)> cb, int32_t x) {
    int32_t res = 0;
    YkStatus st = hostCloCall(space, cb, {"Int"}, "Int", &x, &res);
    if (st == YK_ERR_PANIC) {
        return -7777;
    }
    return res;
}

struct CapturedPanic {
    std::string message;
    std::vector<std::string> frames;
};

void testPanicHook(YkSpace* /*space*/, const char* message, const YkStackFrameInfo* frames, uint32_t frameCount, void* userData) {
    auto* cap = static_cast<CapturedPanic*>(userData);
    cap->message = (message != nullptr) ? message : "";
    cap->frames.clear();
    for (uint32_t i = 0; i < frameCount; ++i) {
        std::string entry = std::string(frames[i].func_name ? frames[i].func_name : "") + ":" + std::to_string(frames[i].line);
        cap->frames.push_back(std::move(entry));
    }
}

void registerHostModTypes(YkSpace* rawSpace) {
    yk::SpaceRef space(rawSpace);
    auto pointDesc = yk::structure<HostPoint>("host_mod.Point").field("x", &HostPoint::x).field("y", &HostPoint::y);
    auto colorDesc = yk::enumeration<HostColor>("host_mod.HostColor").variant("Red", HostColor::Red).variant("Green", HostColor::Green).variant("Blue", HostColor::Blue);
    auto alignVecDesc = yk::structure<HostAlignedVec64>("host_mod.AlignedVec64").field("x", &HostAlignedVec64::x).field("y", &HostAlignedVec64::y);
    (void)space.bind_type(pointDesc);
    (void)space.bind_type(colorDesc);
    (void)space.bind_type<HostNode>();
    (void)space.bind_type(alignVecDesc);
}

void registerAllTestNatives(YkSpace* space, bool useMulForAdd = false) {
    yk_space_register_std_natives(space);
    (void)yk_space_load_module_file(space, YK_STD_YKN_PATH, nullptr, 0u);
    registerHostModTypes(space);
    if (useMulForAdd) {
        (void)yk::bind_native<&cppMul>(space, "host.add_i32");
    } else {
        (void)yk::bind_native<&cppAdd>(space, "host.add_i32");
    }
    (void)yk::bind_native<&cppFlipPoint>(space, "host.flip_point");
    (void)yk::bind_native<&cppGreet>(space, "host.greet");
    (void)yk::bind_native<&cppCallYkPanic>(space, "host.call_yk_panic");
    (void)yk::bind_native<&cppReenterAndPanic>(space, "host.reenter_and_panic");
    (void)yk::bind_native<&cppOptStrEcho>(space, "host.opt_str_echo");
    (void)yk::bind_native<&cppInspectNode>(space, "host.node_opt");
    (void)yk::bind_native<&cppCallClosure>(space, "host.call_closure");
    (void)yk::bind_native<&cppCallClosureCatch>(space, "host.call_closure_catch");
    (void)yk::bind_native<&cppCheckAlign64>(space, "host.check_align64");
    (void)yk::bind_raw_native(space, "host.check_align64_arg", &rawCheckAlign64Arg, {"host_mod.AlignedVec64"}, "Boolean");
    (void)yk::bind_native<&cppThrowException>(space, "host.throw_cpp_ex");
}

std::vector<uint8_t> readFileBytes(const char* path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        std::cerr << "failed to read file: " << path << "\n";
        std::exit(1);
    }
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

std::vector<uint8_t> compileHostModBytecode() {
    std::ifstream ifs(YK_HOST_MOD_PATH, std::ios::binary);
    if (!ifs) {
        std::cerr << "failed to read " << YK_HOST_MOD_PATH << "\n";
        std::exit(1);
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    std::string src = ss.str();

    YkCompileOptions opts{};
    opts.module_name = "host_mod";
    opts.file_path = "host_mod.yk";
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;

    YkCompileResult* res = yk_compile(&opts);
    if (res == nullptr || !yk_compile_succeeded(res)) {
        std::cerr << "failed to compile host_mod.yk to bytecode\n";
        std::exit(1);
    }
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    std::vector<uint8_t> out(ptr, ptr + sz);
    yk_compile_result_destroy(res);
    return out;
}

YkStatus loadHostMod(YkSpace* sp, LoadMode mode, const std::vector<uint8_t>& yknBytes, const std::vector<uint8_t>& bcBytes, char* outName = nullptr, size_t outCap = 0) {
    if (mode == LoadMode::AotFile) {
        return yk_space_load_module_file(sp, YK_HOST_MOD_YKN_PATH, outName, outCap);
    }
    if (mode == LoadMode::AotBytes) {
        return yk_space_load_module(sp, yknBytes.data(), yknBytes.size(), outName, outCap);
    }
    return yk_space_load_module(sp, bcBytes.data(), bcBytes.size(), outName, outCap);
}

#define CHECK(cond)                                                                                                                                                                                                                            \
    do {                                                                                                                                                                                                                                       \
        if (!(cond)) {                                                                                                                                                                                                                         \
            std::cerr << "CHECK FAILED at line " << __LINE__ << ": " << #cond << "\n";                                                                                                                                                         \
            std::exit(1);                                                                                                                                                                                                                      \
        }                                                                                                                                                                                                                                      \
    } while (false)

struct SubprocResult {
    int exitCode = -1;
    std::string stderrText;
};

SubprocResult runSelfMode(const std::string& exePath, const std::string& flag) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE errRead = nullptr;
    HANDLE errWrite = nullptr;
    CHECK(CreatePipe(&errRead, &errWrite, &sa, 0) != 0);
    SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmd;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, exePath.c_str(), -1, nullptr, 0);
    std::wstring wexe(static_cast<size_t>(wlen - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, exePath.c_str(), -1, wexe.data(), wlen);

    int flen = MultiByteToWideChar(CP_UTF8, 0, flag.c_str(), -1, nullptr, 0);
    std::wstring wflag(static_cast<size_t>(flen - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, flag.c_str(), -1, wflag.data(), flen);

    cmd = L"\"" + wexe + L"\" " + wflag;

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = errWrite;

    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(wexe.c_str(), cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
    CloseHandle(errWrite);
    CHECK(ok != 0);

    std::string errOut;
    char buf[1024];
    DWORD nread = 0;
    while (ReadFile(errRead, buf, sizeof(buf), &nread, nullptr) && nread > 0) {
        errOut.append(buf, nread);
    }
    CloseHandle(errRead);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return SubprocResult{static_cast<int>(code), std::move(errOut)};
}

void runSpaceTests(LoadMode mode, const std::vector<uint8_t>& ykn, const std::vector<uint8_t>& bc) {
    bool isVm = (mode == LoadMode::VmBytes);
    YkSpace* s1 = yk_space_create();
    YkSpace* s2 = yk_space_create();
    CHECK(s1 != nullptr && s2 != nullptr);

    registerAllTestNatives(s1, false);
    registerAllTestNatives(s2, true);

    char m1[64] = {0};
    char m2[64] = {0};
    CHECK(loadHostMod(s1, mode, ykn, bc, m1, sizeof(m1)) == YK_OK);
    CHECK(loadHostMod(s2, mode, ykn, bc, m2, sizeof(m2)) == YK_OK);
    CHECK(std::string(m1) == "host_mod" && std::string(m2) == "host_mod");

    // 1. 多空间顶层变量与原生表互不干扰
    int32_t d1 = 5;
    int32_t d2 = 10;
    int32_t d3 = 1;
    int32_t r1 = 0, r2 = 0, r3 = 0;
    CHECK(hostCall(s1, "host_mod", "stepCounter", {"Int"}, "Int", &d1, &r1) == YK_OK);
    CHECK(hostCall(s2, "host_mod", "stepCounter", {"Int"}, "Int", &d2, &r2) == YK_OK);
    CHECK(hostCall(s1, "host_mod", "stepCounter", {"Int"}, "Int", &d3, &r3) == YK_OK);
    CHECK(r1 == 15 && r2 == 20 && r3 == 16);

    struct {
        int32_t a;
        int32_t b;
    } addArgs = {3, 4};
    int32_t nat1 = 0, nat2 = 0;
    CHECK(hostCall(s1, "host_mod", "computeNative", {"Int", "Int"}, "Int", &addArgs, &nat1) == YK_OK);
    CHECK(hostCall(s2, "host_mod", "computeNative", {"Int", "Int"}, "Int", &addArgs, &nat2) == YK_OK);
    CHECK(nat1 == 8 && nat2 == 13);

    // 2. yk_bind struct 与 String 往返
    struct {
        int32_t x;
        int32_t y;
        int32_t scale;
    } ptArgs = {2, 5, 3};
    HostPoint ptRet{};
    CHECK(hostCall(s1, "host_mod", "transformPoint", {"Int", "Int", "Int"}, "host_mod.Point", &ptArgs, &ptRet) == YK_OK);
    CHECK(ptRet.x == 15 && ptRet.y == 6);

    YkString* nameStr = yk_string_from_cstr(s1, "YaniKo");
    yk_root_add(s1, nameStr);
    struct {
        YkString* name;
        int32_t count;
    } greetArgs = {nameStr, 7};
    YkString* greetRet = nullptr;
    CHECK(hostCall(s1, "host_mod", "roundtripText", {"String", "Int"}, "String", &greetArgs, &greetRet) == YK_OK);
    yk_root_remove(s1, nameStr);
    CHECK(greetRet != nullptr);
    CHECK(std::string(yk_string_data(greetRet)) == "hi YaniKo #7");

    // 3. panic 拦截、panic_hook 调用栈与空间续用
    CapturedPanic cap;
    yk_space_set_panic_hook(s1, testPanicHook, &cap);
    int32_t panicRet = 0;
    CHECK(hostCall0(s1, "host_mod", "triggerPanic", "Int", &panicRet) == YK_ERR_PANIC);
    CHECK(cap.message.find("division by zero") != std::string::npos);
    CHECK(cap.frames.size() >= 2);
    CHECK(cap.frames[0].find("boomHelper") != std::string::npos);
    CHECK(cap.frames[1].find("triggerPanic") != std::string::npos);

    int32_t postPanicArg = 2;
    int32_t postPanicRet = 0;
    CHECK(hostCall(s1, "host_mod", "stepCounter", {"Int"}, "Int", &postPanicArg, &postPanicRet) == YK_OK);
    CHECK(postPanicRet == 18);

    // 4. @Native 内部重入 yk_space_call 并拦截 panic
    int32_t reenterRet = 0;
    CHECK(hostCall0(s1, "host_mod", "triggerReenterPanic", "Int", &reenterRet) == YK_OK);
    CHECK(reenterRet == -777);

    // 5. panic("...") 内建原语在双模下正常回卷且不破坏 native_depth
    cap.message.clear();
    cap.frames.clear();
    int32_t userPanicRet = 0;
    CHECK(hostCall0(s1, "host_mod", "triggerUserPanic", "Int", &userPanicRet) == YK_ERR_PANIC);
    CHECK(cap.message == "user panic primitive");
    CHECK(!cap.frames.empty());
    CHECK(cap.frames[0].find("triggerUserPanic") != std::string::npos);

    // 6. 深度递归在双模下前置检测为 stack overflow panic（不触发 OS 0xC00000FD），且空间可续用
    cap.message.clear();
    cap.frames.clear();
    int32_t deepArg = 200000;
    int32_t deepRet = 0;
    CHECK(hostCall(s1, "host_mod", "deepDown", {"Int"}, "Int", &deepArg, &deepRet) == YK_ERR_PANIC);
    CHECK(cap.message.find("stack overflow") != std::string::npos);
    CHECK(!cap.frames.empty());
    CHECK(cap.frames[0].find("deepDown") != std::string::npos);

    int32_t postOverflowArg = 3;
    int32_t postOverflowRet = 0;
    CHECK(hostCall(s1, "host_mod", "stepCounter", {"Int"}, "Int", &postOverflowArg, &postOverflowRet) == YK_OK);
    CHECK(postOverflowRet == 21);

    if (isVm) {
        yk_space_set_vm_max_frames(s1, 64u);
        int32_t smallN = 30;
        int32_t smallRes = 0;
        CHECK(hostCall(s1, "host_mod", "deepDown", {"Int"}, "Int", &smallN, &smallRes) == YK_OK);
        CHECK(smallRes == 30);

        int32_t overN = 200;
        int32_t overRes = 0;
        CHECK(hostCall(s1, "host_mod", "deepDown", {"Int"}, "Int", &overN, &overRes) == YK_ERR_PANIC);

        yk_space_set_vm_max_frames(s1, 0u);
        CHECK(hostCall(s1, "host_mod", "deepDown", {"Int"}, "Int", &overN, &overRes) == YK_OK);
        CHECK(overRes == 200);
    }

    // 7. 缺失原生函数时加载失败且报缺名
    YkSpace* badSp = yk_space_create();
    yk_space_register_std_natives(badSp);
    CHECK(yk_space_load_module_file(badSp, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
    registerHostModTypes(badSp);
    CHECK(yk::bind_native<&cppAdd>(badSp, "host.add_i32") == YK_OK);
    CHECK(yk::bind_native<&cppFlipPoint>(badSp, "host.flip_point") == YK_OK);
    // 故意漏注册 host.greet
    CHECK(yk::bind_native<&cppCallYkPanic>(badSp, "host.call_yk_panic") == YK_OK);
    CHECK(yk::bind_native<&cppReenterAndPanic>(badSp, "host.reenter_and_panic") == YK_OK);
    CHECK(yk::bind_native<&cppOptStrEcho>(badSp, "host.opt_str_echo") == YK_OK);
    CHECK(yk::bind_native<&cppInspectNode>(badSp, "host.node_opt") == YK_OK);

    CHECK(loadHostMod(badSp, mode, ykn, bc) == YK_ERR_NOT_FOUND);
    CHECK(std::string(yk_space_last_error(badSp)).find("host.greet") != std::string::npos);

    yk_space_destroy(badSp);
    yk_space_destroy(s2);
    yk_space_destroy(s1);
}

static YkSpace* g_badFinalizerSpace = nullptr;
static int g_badFinalizerRejected = 0;

// Finalizer 内的分配、显式根与 GC 等重入统一被门禁拒绝（S05），不改为静默成功
void badAllocFinalizer(void* /*nativePtr*/) {
    if (g_badFinalizerSpace != nullptr) {
        bool rejected = yk_string_from_cstr(g_badFinalizerSpace, "forbidden") == nullptr;
        rejected = rejected && yk_gc_collect(g_badFinalizerSpace) == YK_ERR_DENIED;
        rejected = rejected && yk_space_set_external_enabled(g_badFinalizerSpace, 1) == YK_ERR_DENIED;
        g_badFinalizerRejected = rejected ? 1 : -1;
    }
}

void noopFinalizer(void* nativePtr) {
    auto* cnt = static_cast<int*>(nativePtr);
    if (cnt != nullptr) {
        ++(*cnt);
    }
}

void runGcHostTests(LoadMode mode, const std::vector<uint8_t>& ykn, const std::vector<uint8_t>& bc) {
    bool isVm = (mode == LoadMode::VmBytes);
    YkSpace* sp = yk_space_create();
    CHECK(sp != nullptr);
    registerAllTestNatives(sp);
    CHECK(loadHostMod(sp, mode, ykn, bc) == YK_OK);

    yk_gc_collect(sp);
    YkGcStats baseline{};
    yk_gc_stats(sp, &baseline);

    // 循环构造大量不可达字符串 + struct mutating fun 中途分配，验证压力回收后内存回落基线且结果完整
    int32_t iters = 200;
    YkString* outStr = nullptr;
    CHECK(hostCall(sp, "host_mod", "churnStringsWithMutating", {"Int"}, "String", &iters, &outStr) == YK_OK);
    CHECK(outStr != nullptr);
    yk_root_add(sp, outStr);
    CHECK(std::string(yk_string_data(outStr)) == "seed!");

    int finalizerCalls = 0;
    for (int i = 0; i < 64; ++i) {
        (void)yk_native_handle_new(sp, 1ULL, &finalizerCalls, noopFinalizer);
    }
    yk_root_remove(sp, outStr);

    yk_gc_collect(sp);
    YkGcStats afterGc{};
    yk_gc_stats(sp, &afterGc);
    CHECK(finalizerCalls == 64);
    CHECK(afterGc.live_objects == baseline.live_objects);
    CHECK(afterGc.live_bytes == baseline.live_bytes);
    CHECK(afterGc.heap_blocks_bytes == baseline.heap_blocks_bytes);

    // 大栈帧（40 KB 局部 InlineArray）在 AOT 下触发前置 stack overflow 保护而不直接崩溃
    if (!isVm) {
        int32_t deepArg = 2000;
        int64_t deepRet = 0;
        CHECK(hostCall(sp, "host_mod", "largeFrameDown", {"Int"}, "Long", &deepArg, &deepRet) == YK_ERR_PANIC);
        CHECK(std::string(yk_space_last_error(sp)).find("stack overflow") != std::string::npos);

        int32_t okArg = 5;
        int64_t okRet = 0;
        CHECK(hostCall(sp, "host_mod", "largeFrameDown", {"Int"}, "Long", &okArg, &okRet) == YK_OK);
        CHECK(okRet == 8);
    }

    yk_space_destroy(sp);
}

void runOopHostTests(LoadMode mode, const std::vector<uint8_t>& ykn, const std::vector<uint8_t>& bc) {
    auto loadInto = [&](YkSpace* sp) {
        registerAllTestNatives(sp);
        CHECK(loadHostMod(sp, mode, ykn, bc) == YK_OK);
    };

    // 1. 两个空间各自 object 单例完全隔离
    YkSpace* spA = yk_space_create();
    YkSpace* spB = yk_space_create();
    loadInto(spA);
    loadInto(spB);

    int32_t cA1 = 0, cA2 = 0, cB1 = 0;
    CHECK(hostCall0(spA, "host_mod", "bumpSpaceCounter", "Int", &cA1) == YK_OK);
    CHECK(hostCall0(spA, "host_mod", "bumpSpaceCounter", "Int", &cA2) == YK_OK);
    CHECK(hostCall0(spB, "host_mod", "bumpSpaceCounter", "Int", &cB1) == YK_OK);
    CHECK(cA1 == 1 && cA2 == 2 && cB1 == 1);

    // 2. object 初始化 panic 后该空间内永久失败，再次访问仍 panic("initialization of object 'FailOnce' failed")
    int32_t fv = 0;
    CHECK(hostCall0(spA, "host_mod", "accessFailOnce", "Int", &fv) == YK_ERR_PANIC);
    CHECK(hostCall0(spA, "host_mod", "accessFailOnce", "Int", &fv) == YK_ERR_PANIC);
    CHECK(std::string(yk_space_last_error(spA)).find("initialization of object 'FailOnce' failed") != std::string::npos);

    YkString* hMsg = nullptr;
    CHECK(hostCall0(spA, "host_mod", "accessHealthyObj", "String", &hMsg) == YK_OK);
    CHECK(hMsg != nullptr && std::string(yk_string_data(hMsg)) == "healthy");

    // 3. 循环引用 class 图在 GC 与压力模式下 100% 回收，堆指标回落基线
    yk_gc_collect(spB);
    YkGcStats base{};
    yk_gc_stats(spB, &base);

    int32_t iters = 500;
    int32_t lenOut = 0;
    CHECK(hostCall(spB, "host_mod", "churnCycleNodes", {"Int"}, "Int", &iters, &lenOut) == YK_OK);
    CHECK(lenOut > 0);

    yk_gc_collect(spB);
    YkGcStats after{};
    yk_gc_stats(spB, &after);
    CHECK(after.live_objects == base.live_objects);
    CHECK(after.live_bytes == base.live_bytes);

    yk_space_destroy(spA);
    yk_space_destroy(spB);
}

void runNullableHostTests(LoadMode mode, const std::vector<uint8_t>& ykn, const std::vector<uint8_t>& bc) {
    YkSpace* sp = yk_space_create();
    registerAllTestNatives(sp);
    CHECK(loadHostMod(sp, mode, ykn, bc) == YK_OK);

    int32_t m0 = 0;
    YkString* r0 = nullptr;
    CHECK(hostCall(sp, "host_mod", "testPhase3HostBridge", {"Int"}, "String", &m0, &r0) == YK_OK);
    CHECK(r0 != nullptr && std::string(yk_string_data(r0), yk_string_len(r0)) == "yk:1|Green|7:n7");

    int32_t m1 = 1;
    YkString* r1 = nullptr;
    CHECK(hostCall(sp, "host_mod", "testPhase3HostBridge", {"Int"}, "String", &m1, &r1) == YK_OK);
    CHECK(r1 != nullptr && std::string(yk_string_data(r1), yk_string_len(r1)) == "null|Blue|nil");

    yk_space_destroy(sp);
}

std::vector<uint8_t> compilePeerVmBytecode() {
    std::ifstream hifs(YK_HOST_MOD_PATH, std::ios::binary);
    CHECK(static_cast<bool>(hifs));
    std::ostringstream hss;
    hss << hifs.rdbuf();
    std::string hostSrc = hss.str();

    const std::string peerSrc = R"yk(
import host_mod.PeerWorker
import host_mod.SamCompute

public fun makeVmLeaf(bias: Int): (Int) -> Int {
    var acc = bias
    return { d ->
        if (d < 0) panic("boom-vm-leaf")
        val s = "leaf_${d}"
        acc += d + s.length
        acc
    }
}

public fun makeVmClosure(seed: Int, inner: (Int) -> Int): (Int) -> Int {
    var vmAcc = seed
    return { delta ->
        val s = "v_${delta}"
        val innerRes = inner(delta)
        vmAcc += innerRes + s.length
        vmAcc
    }
}

public fun driveVmClosureChurn(cb: (Int) -> Int, iters: Int): Int {
    var total = 0
    var i = 0
    while (i < iters) {
        val tmp = "vm_${i}"
        total += cb((i % 3) + 1) + (tmp.length % 2)
        i += 1
    }
    return total
}

internal class VmPeerImpl(internal val scale: Int, internal override val label: String) : PeerWorker {
    internal override fun work(cb: (Int) -> Int, x: Int): Int = cb(x * scale) + label.length
    internal fun toString(): String = "VmPeer($label,$scale)"
    internal fun hashCode(): Int = scale * 97 + label.hashCode()
    internal fun equals(other: VmPeerImpl): Boolean = scale == other.scale && label == other.label
}

public fun deepVmRec(n: Int): Int {
    val a = n
    val b = n + 1
    val c = n + 2
    val d = n + 3
    if (n <= 0) return a + b - c - d + 1
    return deepVmRec(n - 1) + ((a + b + c + d) % 3)
}

public fun makeDeepVmCb(): (Int) -> Int = { depth -> deepVmRec(depth) }
public fun makeVmWorker(scale: Int, label: String): PeerWorker = VmPeerImpl(scale, label)
public fun vmCallViaInterface(w: PeerWorker, cb: (Int) -> Int, x: Int): Int = w.work(cb, x) + w.label.length
public fun makeVmSam(k: Int): SamCompute = SamCompute { it * k + 7 }
public fun vmCallViaSam(s: SamCompute, x: Int): Int = s.calc(x)
public fun vmInspectAnyPair(a: AnyRef, b: AnyRef): String = "${a.toString()}|${a.hashCode()}|${a == b}"
)yk";
    YkSourceFile peerFile{"vm_peer.yk", peerSrc.data(), peerSrc.size()};
    YkSourceFile hostFile{"host_mod.yk", hostSrc.data(), hostSrc.size()};
    YkDepModule hostDep{"host_mod", 1, &hostFile, 1u};
    YkCompileModuleOptions opts{};
    opts.module_name = "vm_peer";
    opts.files = &peerFile;
    opts.file_count = 1u;
    opts.deps = &hostDep;
    opts.dep_count = 1u;
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;
    YkCompileResult* res = yk_compile_module(&opts);
    CHECK(res != nullptr);
    CHECK(yk_compile_succeeded(res) == 1);
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    std::vector<uint8_t> out(ptr, ptr + sz);
    yk_compile_result_destroy(res);
    return out;
}

void runMixedAotVmTest(LoadMode aotMode, const std::vector<uint8_t>& hostYkn, const std::vector<uint8_t>& peerBc) {
    YkSpace* sp = yk_space_create();
    registerAllTestNatives(sp);
    CHECK(loadHostMod(sp, aotMode, hostYkn, {}) == YK_OK);
    char peerMn[64] = {0};
    CHECK(yk_space_load_module(sp, peerBc.data(), peerBc.size(), peerMn, sizeof(peerMn)) == YK_OK);
    CHECK(std::string(peerMn) == "vm_peer");

    YkGcStats baseStats{};
    yk_gc_collect(sp);
    yk_gc_stats(sp, &baseStats);

    int32_t leafBias = 10;
    YkClosure* vmLeaf = nullptr;
    CHECK(hostCall(sp, "vm_peer", "makeVmLeaf", {"Int"}, "Fn(Int)->Int", &leafBias, &vmLeaf) == YK_OK);
    CHECK(vmLeaf != nullptr);
    yk_root_add(sp, vmLeaf);

    struct WrapArgs {
        int32_t seed;
        YkClosure* inner;
    };
    WrapArgs aotArgs{100, vmLeaf};
    YkClosure* aotMid = nullptr;
    CHECK(hostCall(sp, "host_mod", "makeAotClosure", {"Int", "Fn(Int)->Int"}, "Fn(Int)->Int", &aotArgs, &aotMid) == YK_OK);
    CHECK(aotMid != nullptr);
    yk_root_add(sp, aotMid);

    WrapArgs vmArgs{1000, aotMid};
    YkClosure* vmOuter = nullptr;
    CHECK(hostCall(sp, "vm_peer", "makeVmClosure", {"Int", "Fn(Int)->Int"}, "Fn(Int)->Int", &vmArgs, &vmOuter) == YK_OK);
    CHECK(vmOuter != nullptr);
    yk_root_add(sp, vmOuter);

    struct ChurnArgs {
        YkClosure* cb;
        int32_t iters;
    };
    ChurnArgs aotChurn{vmOuter, 120};
    int32_t aotSum = 0;
    CHECK(hostCall(sp, "host_mod", "driveClosureChurn", {"Fn(Int)->Int", "Int"}, "Int", &aotChurn, &aotSum) == YK_OK);
    CHECK(aotSum > 1000);

    ChurnArgs vmChurn{aotMid, 120};
    int32_t vmSum = 0;
    CHECK(hostCall(sp, "vm_peer", "driveVmClosureChurn", {"Fn(Int)->Int", "Int"}, "Int", &vmChurn, &vmSum) == YK_OK);
    CHECK(vmSum > 1000);

    // 跨 .ykn / .ykb 闭包 panic 展开（VM vmOuter -> AOT aotMid -> VM vmLeaf(-1) -> panic）
    CapturedPanic cap{};
    yk_space_set_panic_hook(sp, testPanicHook, &cap);
    int32_t neg = -1;
    int32_t panicRet = 0;
    CHECK(hostCloCall(sp, vmOuter, {"Int"}, "Int", &neg, &panicRet) == YK_ERR_PANIC);
    CHECK(cap.message == "boom-vm-leaf");
    bool sawVmLeaf = false;
    bool sawAotMid = false;
    bool sawVmOuter = false;
    for (const auto& f : cap.frames) {
        if (f.find("makeVmLeaf") != std::string::npos) {
            sawVmLeaf = true;
        }
        if (f.find("makeAotClosure") != std::string::npos) {
            sawAotMid = true;
        }
        if (f.find("makeVmClosure") != std::string::npos) {
            sawVmOuter = true;
        }
    }
    CHECK(sawVmLeaf && sawAotMid && sawVmOuter);
    yk_space_set_panic_hook(sp, nullptr, nullptr);

    int32_t pos = 2;
    int32_t postRet = 0;
    CHECK(hostCloCall(sp, vmOuter, {"Int"}, "Int", &pos, &postRet) == YK_OK);
    CHECK(postRet > 0);

    yk_root_remove(sp, vmOuter);
    yk_root_remove(sp, aotMid);
    yk_root_remove(sp, vmLeaf);
    yk_gc_collect(sp);
    YkGcStats endStats{};
    yk_gc_stats(sp, &endStats);
    CHECK(endStats.live_objects == baseStats.live_objects);

    // .ykn <-> .ykb 双向 interface / SAM / AnyRef 多态与 reg_stack realloc 重入压力测试
    {
        struct WorkerArgs {
            int32_t k;
            YkString* label;
        };
        YkString* vmLbl = yk_string_new(sp, "vmL", 3u);
        yk_root_add(sp, vmLbl);
        WorkerArgs wVmArgs{5, vmLbl};
        void* vmWorker1 = nullptr;
        CHECK(hostCall(sp, "vm_peer", "makeVmWorker", {"Int", "String"}, "host_mod.PeerWorker", &wVmArgs, &vmWorker1) == YK_OK);
        yk_root_add(sp, vmWorker1);

        void* vmWorker2 = nullptr;
        CHECK(hostCall(sp, "vm_peer", "makeVmWorker", {"Int", "String"}, "host_mod.PeerWorker", &wVmArgs, &vmWorker2) == YK_OK);
        yk_root_add(sp, vmWorker2);

        YkString* aotLbl = yk_string_new(sp, "aotL", 4u);
        yk_root_add(sp, aotLbl);
        WorkerArgs wAotArgs{4, aotLbl};
        void* aotWorker1 = nullptr;
        CHECK(hostCall(sp, "host_mod", "makeAotWorker", {"Int", "String"}, "host_mod.PeerWorker", &wAotArgs, &aotWorker1) == YK_OK);
        yk_root_add(sp, aotWorker1);

        void* aotWorker2 = nullptr;
        CHECK(hostCall(sp, "host_mod", "makeAotWorker", {"Int", "String"}, "host_mod.PeerWorker", &wAotArgs, &aotWorker2) == YK_OK);
        yk_root_add(sp, aotWorker2);

        YkClosure* deepCb = nullptr;
        CHECK(hostCall0(sp, "vm_peer", "makeDeepVmCb", "Fn(Int)->Int", &deepCb) == YK_OK);
        yk_root_add(sp, deepCb);

        struct VCallArgs {
            void* obj;
            YkClosure* cb;
            int32_t x;
        };
        int32_t deepDepth = 160;
        int32_t expectedDeep160 = 0;
        CHECK(hostCall(sp, "vm_peer", "deepVmRec", {"Int"}, "Int", &deepDepth, &expectedDeep160) == YK_OK);
        VCallArgs aot2vm{vmWorker1, deepCb, 32};
        int32_t aot2vmRes = 0;
        CHECK(hostCall(sp, "host_mod", "callViaInterface", {"host_mod.PeerWorker", "Fn(Int)->Int", "Int"}, "Int", &aot2vm, &aot2vmRes) == YK_OK);
        CHECK(aot2vmRes == expectedDeep160 + 3 + 3);

        int32_t samK = 6;
        void* vmSam = nullptr;
        CHECK(hostCall(sp, "vm_peer", "makeVmSam", {"Int"}, "host_mod.SamCompute", &samK, &vmSam) == YK_OK);
        yk_root_add(sp, vmSam);
        struct SamCallArgs {
            void* sam;
            int32_t x;
        };
        SamCallArgs aotSamArgs{vmSam, 8};
        int32_t aotSamRes = 0;
        CHECK(hostCall(sp, "host_mod", "callViaSam", {"host_mod.SamCompute", "Int"}, "Int", &aotSamArgs, &aotSamRes) == YK_OK);
        CHECK(aotSamRes == 55);

        struct PairArgs {
            void* a;
            void* b;
        };
        PairArgs inspectVmFromAot{vmWorker1, vmWorker2};
        YkString* vmAnyStr = nullptr;
        CHECK(hostCall(sp, "host_mod", "inspectAnyPair", {"AnyRef", "AnyRef"}, "String", &inspectVmFromAot, &vmAnyStr) == YK_OK);
        CHECK(vmAnyStr != nullptr && std::string(yk_string_data(vmAnyStr), yk_string_len(vmAnyStr)).rfind("VmPeer(vmL,5)|", 0) == 0);
        CHECK(std::string(yk_string_data(vmAnyStr), yk_string_len(vmAnyStr)).rfind("|true") != std::string::npos);

        VCallArgs vm2aot{aotWorker1, deepCb, 156};
        int32_t vm2aotRes = 0;
        CHECK(hostCall(sp, "vm_peer", "vmCallViaInterface", {"host_mod.PeerWorker", "Fn(Int)->Int", "Int"}, "Int", &vm2aot, &vm2aotRes) == YK_OK);
        CHECK(vm2aotRes == expectedDeep160 + 4 + 4);

        int32_t aotSamK = 5;
        void* aotSam = nullptr;
        CHECK(hostCall(sp, "host_mod", "makeAotSam", {"Int"}, "host_mod.SamCompute", &aotSamK, &aotSam) == YK_OK);
        yk_root_add(sp, aotSam);
        SamCallArgs vmSamArgs{aotSam, 9};
        int32_t vmSamRes = 0;
        CHECK(hostCall(sp, "vm_peer", "vmCallViaSam", {"host_mod.SamCompute", "Int"}, "Int", &vmSamArgs, &vmSamRes) == YK_OK);
        CHECK(vmSamRes == 48);

        struct ReenterAnyArgs {
            YkClosure* cb;
            YkString* tag;
        };
        YkString* rTag = yk_string_new(sp, "rt", 2u);
        yk_root_add(sp, rTag);
        ReenterAnyArgs raArgs{deepCb, rTag};
        void* reA = nullptr;
        void* reB = nullptr;
        CHECK(hostCall(sp, "host_mod", "makeAotReenterAny", {"Fn(Int)->Int", "String"}, "AnyRef", &raArgs, &reA) == YK_OK);
        yk_root_add(sp, reA);
        CHECK(hostCall(sp, "host_mod", "makeAotReenterAny", {"Fn(Int)->Int", "String"}, "AnyRef", &raArgs, &reB) == YK_OK);
        yk_root_add(sp, reB);
        PairArgs inspectReFromVm{reA, reB};
        YkString* reOut = nullptr;
        CHECK(hostCall(sp, "vm_peer", "vmInspectAnyPair", {"AnyRef", "AnyRef"}, "String", &inspectReFromVm, &reOut) == YK_OK);
        CHECK(reOut != nullptr);
        std::string reOutStr(yk_string_data(reOut), yk_string_len(reOut));
        CHECK(reOutStr.rfind("Reenter(rt,", 0) == 0);
        CHECK(reOutStr.rfind("|true") != std::string::npos);

        YkClosure* aotBomb = nullptr;
        int32_t seedZero = 0;
        struct MakeAotClosArgs {
            int32_t seed;
            YkClosure* inner;
        };
        YkClosure* vmLeafNeg = nullptr;
        int32_t biasZero = 0;
        CHECK(hostCall(sp, "vm_peer", "makeVmLeaf", {"Int"}, "Fn(Int)->Int", &biasZero, &vmLeafNeg) == YK_OK);
        yk_root_add(sp, vmLeafNeg);
        MakeAotClosArgs mcArgs{seedZero, vmLeafNeg};
        CHECK(hostCall(sp, "host_mod", "makeAotClosure", {"Int", "Fn(Int)->Int"}, "Fn(Int)->Int", &mcArgs, &aotBomb) == YK_OK);
        yk_root_add(sp, aotBomb);
        VCallArgs panicCall{aotWorker1, aotBomb, -5};
        int32_t pDummy = 0;
        CHECK(hostCall(sp, "vm_peer", "vmCallViaInterface", {"host_mod.PeerWorker", "Fn(Int)->Int", "Int"}, "Int", &panicCall, &pDummy) == YK_ERR_PANIC);

        yk_root_remove(sp, vmLeafNeg);
        yk_root_remove(sp, aotBomb);
        yk_root_remove(sp, reB);
        yk_root_remove(sp, reA);
        yk_root_remove(sp, rTag);
        yk_root_remove(sp, aotSam);
        yk_root_remove(sp, vmSam);
        yk_root_remove(sp, deepCb);
        yk_root_remove(sp, aotWorker2);
        yk_root_remove(sp, aotWorker1);
        yk_root_remove(sp, aotLbl);
        yk_root_remove(sp, vmWorker2);
        yk_root_remove(sp, vmWorker1);
        yk_root_remove(sp, vmLbl);
    }

    yk_space_destroy(sp);
}

void runClosureHostTests(const std::vector<uint8_t>& hostYkn, const std::vector<uint8_t>& initPanicYkn, const std::vector<uint8_t>& hostBc, const std::vector<uint8_t>& peerBc) {
    const LoadMode allModes[3] = {LoadMode::AotFile, LoadMode::AotBytes, LoadMode::VmBytes};

    // 1. 验证三路径下 @Native 回调内 yk_closure_call 及不跨 C++ 帧的 panic 捕获
    for (LoadMode mode : allModes) {
        YkSpace* sp = yk_space_create();
        registerAllTestNatives(sp);
        CHECK(loadHostMod(sp, mode, hostYkn, hostBc) == YK_OK);
        int32_t res = 0;
        CHECK(hostCall0(sp, "host_mod", "testPhase4NativeClosureBridge", "Int", &res) == YK_OK);
        CHECK(res == 101535);
        yk_space_destroy(sp);
    }

    // 2. 同 Space 下 .ykn（分别走文件装载与字节自装载）与 .ykb 双向闭包/接口/SAM/AnyRef 高频混跑
    runMixedAotVmTest(LoadMode::AotFile, hostYkn, peerBc);
    runMixedAotVmTest(LoadMode::AotBytes, hostYkn, peerBc);

    // 3. 闭包相互捕获成环、@Align(64) 与 args==NULL 保护
    for (LoadMode mode : allModes) {
        YkSpace* sp = yk_space_create();
        registerAllTestNatives(sp);
        CHECK(loadHostMod(sp, mode, hostYkn, hostBc) == YK_OK);
        yk_gc_collect(sp);
        YkGcStats cycBase{};
        yk_gc_stats(sp, &cycBase);

        int32_t seed = 3;
        YkClosure* cycEntry = nullptr;
        CHECK(hostCall(sp, "host_mod", "makeMutuallyCapturingCycle", {"Int"}, "Fn()->Int", &seed, &cycEntry) == YK_OK);
        yk_root_add(sp, cycEntry);
        int32_t cycVal = 0;
        CHECK(hostCloCall0(sp, cycEntry, "Int", &cycVal) == YK_OK);
        CHECK(cycVal == 14);
        yk_root_remove(sp, cycEntry);

        int32_t churnIters = 80;
        int32_t churnSum = 0;
        CHECK(hostCall(sp, "host_mod", "churnMutuallyCapturingCycle", {"Int"}, "Int", &churnIters, &churnSum) == YK_OK);
        CHECK(churnSum > 0);

        yk_gc_collect(sp);
        YkGcStats cycAfter{};
        yk_gc_stats(sp, &cycAfter);
        CHECK(cycAfter.live_objects == cycBase.live_objects);
        CHECK(cycAfter.live_bytes == cycBase.live_bytes);

        bool alignOk = false;
        CHECK(hostCall0(sp, "host_mod", "verifyAlign64Objects", "Boolean", &alignOk) == YK_OK);
        CHECK(alignOk);

        int32_t dummyOut = 0;
        CHECK(hostCall(sp, "host_mod", "computeNative", {"Int", "Int"}, "Int", nullptr, &dummyOut) == YK_ERR_INVALID_ARG);
        struct MakeAotClosArgs2 {
            int32_t seed;
            YkClosure* inner;
        };
        YkClosure* tmpLeaf = nullptr;
        MakeAotClosArgs2 mcNull{0, nullptr};
        CHECK(hostCall(sp, "host_mod", "makeAotClosure", {"Int", "Fn(Int)->Int"}, "Fn(Int)->Int", &mcNull, &tmpLeaf) == YK_ERR_INVALID_ARG);
        auto idInner = yk::SpaceRef(sp).closure<int32_t(int32_t)>([](int32_t v) { return v; });
        MakeAotClosArgs2 mc{0, idInner.get()};
        CHECK(hostCall(sp, "host_mod", "makeAotClosure", {"Int", "Fn(Int)->Int"}, "Fn(Int)->Int", &mc, &tmpLeaf) == YK_OK);
        CHECK(hostCloCall(sp, tmpLeaf, {"Int"}, "Int", nullptr, &dummyOut) == YK_ERR_INVALID_ARG);
        idInner.reset();

        yk_space_destroy(sp);
    }

    // 4. .ykn 模块 <init> panic 回滚验证（文件装载与字节装载双路径）
    for (int memIdx = 0; memIdx < 2; ++memIdx) {
        YkSpace* sp = yk_space_create();
        registerAllTestNatives(sp);
        YkStatus st = (memIdx == 0) ? yk_space_load_module_file(sp, YK_HOST_INIT_PANIC_YKN_PATH, nullptr, 0u) : yk_space_load_module(sp, initPanicYkn.data(), initPanicYkn.size(), nullptr, 0u);
        CHECK(st == YK_ERR_PANIC);
        int32_t out = 0;
        CHECK(hostCall0(sp, "host_init_panic", "probe", "Int", &out) != YK_OK);
        yk_gc_collect(sp);
        CHECK(loadHostMod(sp, (memIdx == 0) ? LoadMode::AotFile : LoadMode::AotBytes, hostYkn, hostBc) == YK_OK);
        yk_space_destroy(sp);
    }
}

static const std::vector<uint8_t>* g_safepointPayload = nullptr;

int32_t cppLoadInsideActiveFrame(YkSpace* space, int32_t a, int32_t b) {
    (void)a;
    (void)b;
    YkStatus st = yk_space_load_module(space, g_safepointPayload->data(), g_safepointPayload->size(), nullptr, 0u);
    return (st == YK_ERR_INVALID_ARG) ? 999 : -static_cast<int32_t>(st);
}

void runImageLoaderAndSecurityTests(const std::vector<uint8_t>& hostYkn, const std::vector<uint8_t>& hostBc, const std::vector<uint8_t>& peerBc) {
    YkSpace* sp = yk_space_create();
    CHECK(sp != nullptr);
    registerAllTestNatives(sp);

    // 1. 空间外部能力默认关闭、开关切换与搜索目录接口校验
    CHECK(yk_space_get_external_enabled(sp) == 0);
    yk_space_set_external_enabled(sp, 1);
    CHECK(yk_space_get_external_enabled(sp) == 1);
    yk_space_set_external_enabled(sp, 0);
    CHECK(yk_space_get_external_enabled(sp) == 0);
    CHECK(yk_space_add_external_search_dir(sp, nullptr) == YK_ERR_INVALID_ARG);
    CHECK(yk_space_add_external_search_dir(sp, "") == YK_ERR_INVALID_ARG);
    CHECK(yk_space_add_external_search_dir(sp, ".") == YK_OK);
    CHECK(yk_space_add_external_search_dir(sp, ".") == YK_OK);

    // 2. 非法格式 / 损坏 PE / 普通系统 DLL 均返回 YK_ERR_BAD_MODULE
    const uint8_t garbage[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    CHECK(yk_space_load_module(sp, garbage, sizeof(garbage), nullptr, 0u) == YK_ERR_BAD_MODULE);

    const uint8_t shortMz[8] = {'M', 'Z', 0, 0, 0, 0, 0, 0};
    CHECK(yk_space_load_module(sp, shortMz, sizeof(shortMz), nullptr, 0u) == YK_ERR_BAD_MODULE);

    // 普通系统 DLL（kernel32.dll）在文件与字节两条路径均被安全拒绝
    wchar_t sysDir[MAX_PATH] = {0};
    UINT sysLen = GetSystemDirectoryW(sysDir, MAX_PATH);
    CHECK(sysLen > 0u && sysLen < MAX_PATH);
    std::wstring k32W = std::wstring(sysDir, sysLen) + L"\\kernel32.dll";
    int k32Utf8Len = WideCharToMultiByte(CP_UTF8, 0, k32W.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string k32Utf8(static_cast<size_t>(k32Utf8Len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, k32W.c_str(), -1, k32Utf8.data(), k32Utf8Len, nullptr, nullptr);
    CHECK(yk_space_load_module_file(sp, k32Utf8.c_str(), nullptr, 0u) == YK_ERR_BAD_MODULE);

    auto k32Bytes = readFileBytes(k32Utf8.c_str());
    CHECK(yk_space_load_module(sp, k32Bytes.data(), k32Bytes.size(), nullptr, 0u) == YK_ERR_BAD_MODULE);

    // 不存在的文件返回 YK_ERR_NOT_FOUND
    CHECK(yk_space_load_module_file(sp, "nonexistent_module_12345.ykn", nullptr, 0u) == YK_ERR_NOT_FOUND);

    // 3. 篡改 PE 机器类型（模拟在 x64 上误装 ARM64 映像）返回 YK_ERR_BAD_MODULE
    {
        std::vector<uint8_t> badArch = hostYkn;
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(badArch.data());
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(badArch.data() + dos->e_lfanew);
        nt->FileHeader.Machine = IMAGE_FILE_MACHINE_ARM64;
        CHECK(yk_space_load_module(sp, badArch.data(), badArch.size(), nullptr, 0u) == YK_ERR_BAD_MODULE);
    }

    // 4. 篡改 YkModuleDesc::magic 与 abi_version 返回 YK_ERR_BAD_MODULE
    {
        uint32_t needle[2] = {YK_MODULE_MAGIC, YK_RUNTIME_ABI_VERSION};
        size_t foundOff = std::string::npos;
        for (size_t i = 0; i + sizeof(needle) <= hostYkn.size(); i += 4u) {
            if (std::memcmp(hostYkn.data() + i, needle, sizeof(needle)) == 0) {
                foundOff = i;
                break;
            }
        }
        CHECK(foundOff != std::string::npos);

        std::vector<uint8_t> badMagic = hostYkn;
        badMagic[foundOff] ^= 0xFFu;
        CHECK(yk_space_load_module(sp, badMagic.data(), badMagic.size(), nullptr, 0u) == YK_ERR_BAD_MODULE);

        std::vector<uint8_t> badAbi = hostYkn;
        badAbi[foundOff + 4u] ^= 0x01u;
        CHECK(yk_space_load_module(sp, badAbi.data(), badAbi.size(), nullptr, 0u) == YK_ERR_BAD_MODULE);
    }

    // 5. 同空间模块名重复拒绝（同形态与跨形态 .ykn <-> .ykb）
    CHECK(yk_space_load_module_file(sp, YK_HOST_MOD_YKN_PATH, nullptr, 0u) == YK_OK);
    CHECK(yk_space_load_module_file(sp, YK_HOST_MOD_YKN_PATH, nullptr, 0u) == YK_ERR_INVALID_ARG);
    CHECK(yk_space_load_module(sp, hostYkn.data(), hostYkn.size(), nullptr, 0u) == YK_ERR_INVALID_ARG);
    CHECK(yk_space_load_module(sp, hostBc.data(), hostBc.size(), nullptr, 0u) == YK_ERR_INVALID_ARG);

    YkSpace* spVmFirst = yk_space_create();
    registerAllTestNatives(spVmFirst);
    CHECK(yk_space_load_module(spVmFirst, hostBc.data(), hostBc.size(), nullptr, 0u) == YK_OK);
    CHECK(yk_space_load_module_file(spVmFirst, YK_HOST_MOD_YKN_PATH, nullptr, 0u) == YK_ERR_INVALID_ARG);
    CHECK(yk_space_load_module(spVmFirst, hostYkn.data(), hostYkn.size(), nullptr, 0u) == YK_ERR_INVALID_ARG);
    yk_space_destroy(spVmFirst);

    // 6. 非安全点（存在活跃 YaniKo 栈帧时在 @Native 回调内装载模块）必须拒绝并返回 YK_ERR_INVALID_ARG
    YkSpace* spSafe = yk_space_create();
    registerAllTestNatives(spSafe);
    CHECK(yk::bind_native<&cppLoadInsideActiveFrame>(spSafe, "host.add_i32") == YK_OK);
    g_safepointPayload = &peerBc;
    CHECK(yk_space_load_module(spSafe, hostYkn.data(), hostYkn.size(), nullptr, 0u) == YK_OK);
    struct {
        int32_t a;
        int32_t b;
    } spArgs = {1, 2};
    int32_t spRes = 0;
    CHECK(hostCall(spSafe, "host_mod", "computeNative", {"Int", "Int"}, "Int", &spArgs, &spRes) == YK_OK);
    CHECK(spRes == 1000); // 999 + 1
    yk_space_destroy(spSafe);

    yk_space_destroy(sp);
}

std::vector<uint8_t> compileInlineSourceToBytecode(const std::string& modName, const std::string& src) {
    std::string filePath = modName + ".yk";
    YkCompileOptions opts{};
    opts.module_name = modName.c_str();
    opts.file_path = filePath.c_str();
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;
    YkCompileResult* res = yk_compile(&opts);
    CHECK(res != nullptr);
    if (!yk_compile_succeeded(res)) {
        for (size_t i = 0; i < yk_compile_diag_count(res); ++i) {
            const YkDiagnostic* d = yk_compile_diag_at(res, i);
            std::cerr << "compile diag: " << d->message << "\n";
        }
        CHECK(false);
    }
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    std::vector<uint8_t> out(ptr, ptr + sz);
    yk_compile_result_destroy(res);
    return out;
}

std::filesystem::path buildInlineSourceToYkn(const std::filesystem::path& tmpDir, const std::string& modName, const std::string& src) {
    std::error_code ec;
    std::filesystem::create_directories(tmpDir, ec);
    std::filesystem::path ykPath = tmpDir / (modName + ".yk");
    {
        std::ofstream ofs(ykPath, std::ios::binary);
        ofs.write(src.data(), static_cast<std::streamsize>(src.size()));
    }
    std::string cmd = "\"" + std::string(YK_YANI_EXE_PATH) + "\" build \"" + ykPath.string() + "\" --aot --out \"" + tmpDir.string() + "\"";
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::string mutableCmd = cmd;
    BOOL ok = CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    CHECK(ok != 0);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CHECK(exitCode == 0);
    return tmpDir / (modName + ".ykn");
}

void runExternalPermissionAndAlignHostTests() {
    std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / ("yk_host_external_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    // 1. 宿主 @External 默认权限拦截与按空间搜索目录隔离（同名 DLL 不同目录）
    const std::string isoSrc = R"(
@External("yk_ext_iso.dll", name = "yk_iso_tag")
internal fun isoTag(): Int

public fun getTag(): Int = isoTag()
)";
    auto isoBc = compileInlineSourceToBytecode("ext_iso_mod", isoSrc);
    std::filesystem::path isoYknPath = buildInlineSourceToYkn(tmpDir, "ext_iso_mod", isoSrc);
    auto isoYknBytes = readFileBytes(isoYknPath.string().c_str());

    // 默认空间禁用 @External：.ykb / 文件 .ykn / 字节 .ykn 全部返回 YK_ERR_DENIED
    {
        YkSpace* sp = yk_space_create();
        CHECK(yk_space_register_std_natives(sp) == YK_OK);
        CHECK(yk_space_load_module_file(sp, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
        CHECK(yk_space_get_external_enabled(sp) == 0);
        CHECK(yk_space_load_module(sp, isoBc.data(), isoBc.size(), nullptr, 0u) == YK_ERR_DENIED);
        CHECK(yk_space_load_module_file(sp, isoYknPath.string().c_str(), nullptr, 0u) == YK_ERR_DENIED);
        CHECK(yk_space_load_module(sp, isoYknBytes.data(), isoYknBytes.size(), nullptr, 0u) == YK_ERR_DENIED);
        yk_space_destroy(sp);
    }

    // 开启 @External 但未配置搜索目录：加载私有目录 DLL 返回 YK_ERR_NOT_FOUND
    {
        YkSpace* sp = yk_space_create();
        CHECK(yk_space_register_std_natives(sp) == YK_OK);
        CHECK(yk_space_load_module_file(sp, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
        yk_space_set_external_enabled(sp, 1);
        CHECK(yk_space_load_module(sp, isoBc.data(), isoBc.size(), nullptr, 0u) == YK_ERR_NOT_FOUND);
        CHECK(std::string(yk_space_last_error(sp)).find("yk_ext_iso.dll") != std::string::npos);
        CHECK(yk_space_load_module_file(sp, isoYknPath.string().c_str(), nullptr, 0u) == YK_ERR_NOT_FOUND);
        CHECK(std::string(yk_space_last_error(sp)).find("yk_ext_iso.dll") != std::string::npos);
        CHECK(yk_space_load_module(sp, isoYknBytes.data(), isoYknBytes.size(), nullptr, 0u) == YK_ERR_NOT_FOUND);
        CHECK(std::string(yk_space_last_error(sp)).find("yk_ext_iso.dll") != std::string::npos);
        yk_space_destroy(sp);
    }

    // 两个空间各自登记私有搜索目录（ext_iso_a vs ext_iso_b），在 3 种装载模式下同时加载同名 DLL 并互不污染
    const LoadMode allModes[3] = {LoadMode::VmBytes, LoadMode::AotFile, LoadMode::AotBytes};
    for (LoadMode mode : allModes) {
        YkSpace* spA = yk_space_create();
        YkSpace* spB = yk_space_create();
        CHECK(yk_space_register_std_natives(spA) == YK_OK);
        CHECK(yk_space_register_std_natives(spB) == YK_OK);
        CHECK(yk_space_load_module_file(spA, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
        CHECK(yk_space_load_module_file(spB, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
        yk_space_set_external_enabled(spA, 1);
        yk_space_set_external_enabled(spB, 1);
        CHECK(yk_space_add_external_search_dir(spA, YK_EXT_ISO_A_DIR) == YK_OK);
        CHECK(yk_space_add_external_search_dir(spB, YK_EXT_ISO_B_DIR) == YK_OK);

        auto loadInto = [&](YkSpace* s) {
            if (mode == LoadMode::VmBytes) {
                CHECK(yk_space_load_module(s, isoBc.data(), isoBc.size(), nullptr, 0u) == YK_OK);
            } else if (mode == LoadMode::AotFile) {
                CHECK(yk_space_load_module_file(s, isoYknPath.string().c_str(), nullptr, 0u) == YK_OK);
            } else {
                CHECK(yk_space_load_module(s, isoYknBytes.data(), isoYknBytes.size(), nullptr, 0u) == YK_OK);
            }
        };
        loadInto(spA);
        loadInto(spB);

        int32_t tagA = 0;
        int32_t tagB = 0;
        CHECK(hostCall0(spA, "ext_iso_mod", "getTag", "Int", &tagA) == YK_OK);
        CHECK(hostCall0(spB, "ext_iso_mod", "getTag", "Int", &tagB) == YK_OK);
        CHECK(tagA == 101);
        CHECK(tagB == 202);
        // @External 导入声明不作为模块导出函数暴露给宿主 yk_space_call（双模一致返回 YK_ERR_NOT_FOUND）
        CHECK(hostCall0(spA, "ext_iso_mod", "isoTag", "Int", &tagA) == YK_ERR_NOT_FOUND);

        yk_space_destroy(spA);
        yk_space_destroy(spB);
    }

    // 2. 高对齐 class 对象基址与闭包捕获盒运行期真实地址验证（32..4096，含 YK_GC_STRESS=1）
    const std::string alignSrc = R"(
@Align(64)
internal struct S64(internal var a: Int)

@Align(4096)
internal struct S4096(internal var tag: Int)

internal class Holder64(internal var pad: Byte, @Align(64) internal var x: Int)
internal class Holder4096(internal var pad: Byte, internal var big: S4096)

@Native("host.check_obj_align")
internal fun checkObjAlign(obj: AnyRef, align: Int): Boolean

@Native("host.check_clo_env_align")
internal fun checkCloEnvAlign(cb: () -> Int, align: Int): Boolean

public fun verifyHeapAndClosureAlign(): Int {
    var i = 0
    while (i < 12) {
        val h64 = Holder64(1, i)
        if (!checkObjAlign(h64, 64)) {
            return -1
        }
        val h4096 = Holder4096(2, S4096(i + 10))
        if (!checkObjAlign(h4096, 4096)) {
            return -2
        }
        val capVal = S4096(i + 200)
        val cbVal: () -> Int = { capVal.tag + 1 }
        if (!checkCloEnvAlign(cbVal, 4096)) {
            return -3
        }
        if (cbVal() != i + 201) {
            return -4
        }
        var capVar = S4096(i + 100)
        val cbVar: () -> Int = {
            capVar.tag = capVar.tag + 1
            capVar.tag
        }
        if (cbVar() != i + 101 || cbVar() != i + 102) {
            return -5
        }
        i++
    }
    return 1
}
)";
    auto alignBc = compileInlineSourceToBytecode("align_host_mod", alignSrc);
    std::filesystem::path alignYknPath = buildInlineSourceToYkn(tmpDir, "align_host_mod", alignSrc);
    auto alignYknBytes = readFileBytes(alignYknPath.string().c_str());

    for (LoadMode mode : allModes) {
        YkSpace* sp = yk_space_create();
        CHECK(yk_space_register_std_natives(sp) == YK_OK);
        CHECK(yk_space_load_module_file(sp, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
        CHECK(yk::bind_native<&cppCheckObjAlign>(sp, "host.check_obj_align") == YK_OK);
        CHECK(yk::bind_native<&cppCheckClosureEnvAlign>(sp, "host.check_clo_env_align") == YK_OK);
        if (mode == LoadMode::VmBytes) {
            CHECK(yk_space_load_module(sp, alignBc.data(), alignBc.size(), nullptr, 0u) == YK_OK);
        } else if (mode == LoadMode::AotFile) {
            CHECK(yk_space_load_module_file(sp, alignYknPath.string().c_str(), nullptr, 0u) == YK_OK);
        } else {
            CHECK(yk_space_load_module(sp, alignYknBytes.data(), alignYknBytes.size(), nullptr, 0u) == YK_OK);
        }
        int32_t okRes = 0;
        CHECK(hostCall0(sp, "align_host_mod", "verifyHeapAndClosureAlign", "Int", &okRes) == YK_OK);
        CHECK(okRes == 1);
        yk_space_destroy(sp);
    }

    // 3. VM 调用含 (S4096, Byte) 尾部填充参数组合的 AOT 闭包（验证参数帧尾部对齐填充尺寸与 AOT sizeof 一致）
    {
        const std::string aotCloSrc = R"(
@Align(4096)
public struct S4096(public var tag: Int)

public fun makeTailPaddedClosure(base: Int): (S4096, Byte) -> Int {
    return { s, b -> base + s.tag + b.toInt() }
}
)";
        const std::string vmCallerSrc = R"(
import aot_tail_pad_mod.S4096

public fun invokeTailPaddedFromVm(cb: (S4096, Byte) -> Int): Int {
    return cb(S4096(400), 22)
}
)";
        std::filesystem::path aotCloYkn = buildInlineSourceToYkn(tmpDir, "aot_tail_pad_mod", aotCloSrc);
        YkSourceFile vmSf{"vm_tail_pad_caller.yk", vmCallerSrc.data(), vmCallerSrc.size()};
        YkSourceFile aotDepSf{"aot_tail_pad_mod.yk", aotCloSrc.data(), aotCloSrc.size()};
        YkDepModule aotDep{"aot_tail_pad_mod", 1, &aotDepSf, 1u};
        YkCompileModuleOptions vmCo{"vm_tail_pad_caller", &vmSf, 1u, &aotDep, 1u, YK_COMPILE_BYTECODE, YK_ARCH_X64};
        YkCompileResult* vmCr = yk_compile_module(&vmCo);
        CHECK(vmCr != nullptr && yk_compile_succeeded(vmCr) == 1);
        size_t vmBcLen = 0;
        const uint8_t* vmBcPtr = yk_compile_output_bytes(vmCr, &vmBcLen);
        std::vector<uint8_t> vmCallerBc(vmBcPtr, vmBcPtr + vmBcLen);
        yk_compile_result_destroy(vmCr);

        YkSpace* sp = yk_space_create();
        CHECK(yk_space_register_std_natives(sp) == YK_OK);
        CHECK(yk_space_load_module_file(sp, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
        CHECK(yk_space_load_module_file(sp, aotCloYkn.string().c_str(), nullptr, 0u) == YK_OK);
        CHECK(yk_space_load_module(sp, vmCallerBc.data(), vmCallerBc.size(), nullptr, 0u) == YK_OK);

        int32_t baseArg = 1000;
        YkClosure* clo = nullptr;
        CHECK(hostCall(sp, "aot_tail_pad_mod", "makeTailPaddedClosure", {"Int"}, "Fn(aot_tail_pad_mod.S4096,Byte)->Int", &baseArg, &clo) == YK_OK);
        CHECK(clo != nullptr);
        yk_root_add(sp, clo);

        int32_t vmRes = 0;
        CHECK(hostCall(sp, "vm_tail_pad_caller", "invokeTailPaddedFromVm", {"Fn(aot_tail_pad_mod.S4096,Byte)->Int"}, "Int", &clo, &vmRes) == YK_OK);
        CHECK(vmRes == 1422);

        yk_root_remove(sp, clo);
        yk_space_destroy(sp);
    }

    std::filesystem::remove_all(tmpDir, ec);
}

static HANDLE g_concReadyEvent = nullptr;
static HANDLE g_concDoneEvent = nullptr;

int32_t cppHoldSpaceForConcurrencyTest(YkSpace* /*space*/, int32_t a, int32_t b) {
    SetEvent(g_concReadyEvent);
    WaitForSingleObject(g_concDoneEvent, 5000);
    return a + b;
}

void runFfiHostTests() {
    std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / ("yk_host_ffi_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    const std::string disabledSrc = R"(
import std.ffi.*

public fun testDisabledMemScope(): Int = memScope { 1 }
public fun testDisabledReadWStr(): Int = if (readWideString(0) == null) 1 else 0
public fun testDisabledReadCStr(): Int = if (readCString(0) == null) 1 else 0
public fun testDisabledReadBytes(): Int = readBytes(0, 0).size
public fun testDisabledWriteBytes(): Int {
    writeBytes(0, Array<UByte>(0))
    return 1
}
)";

    const std::string ffiSrc = R"(
import std.ffi.*

@Align(64)
internal struct HostFfiSub(internal val id: Long, internal val flags: Int, internal val _pad: Int = 0)

internal struct HostFfiPkt(
    internal var wideMulti: NInt,
    internal var utf8Label: NInt,
    internal var scores: NInt,
    internal var scoreCount: Int,
    internal var strideHint: Int,
    internal var alignedSub: NInt,
    internal var outBytes: NInt,
    internal var outCap: Int,
    internal var reserved: Int = 0
)

@External("yk_ext_test.dll", name = "yk_ext_process_ffi_packet")
internal fun extProcessPkt(@MutablePointer pkt: HostFfiPkt): Int

public fun testClosedEscape(): Int {
    var escaped: MemScope? = null
    memScope {
        escaped = this
    }
    return if (escaped!!.cString("x") != 0) 1 else 0
}

public fun testPanicInScope(): Int {
    return memScope {
        val pw = wideString("temp-wide-payload-0123456789")
        val pc = cString("temp-cstr-payload-0123456789")
        val pv = pinValue(HostFfiSub(99L, 3))
        if (pw != 0 && pc != 0 && pv != 0) {
            panic("host-ffi-boom")
        }
        0
    }
}

public fun testSuccessInterop(): Int {
    val scores = arrayOf(5, 10, 15)
    val outBuf = Array<UByte>(4)
    val rc = memScope {
        var pkt = HostFfiPkt(
            wideString("One\u0000"),
            cString("OK"),
            pin(scores.asSlice(0, 3)),
            3,
            2,
            pinValue(HostFfiSub(100L, 4)),
            pin(outBuf.asMutableSlice(0, 4)),
            4
        )
        val r = extProcessPkt(pkt)
        val back = readWideString(pkt.wideMulti) ?: ""
        val backC = readCString(pkt.utf8Label) ?: ""
        val copied = readBytes(pkt.outBytes, 4)
        if (back != "One" || backC != "OK" || copied[3].toInt() != 163) {
            return -999
        }
        r
    }
    return if (outBuf[0].toInt() == 160 && outBuf[3].toInt() == 163) rc else -888
}
)";

    auto disabledBc = compileInlineSourceToBytecode("host_ffi_disabled_mod", disabledSrc);
    std::filesystem::path disabledYknPath = buildInlineSourceToYkn(tmpDir, "host_ffi_disabled_mod", disabledSrc);
    auto disabledYknBytes = readFileBytes(disabledYknPath.string().c_str());

    auto bc = compileInlineSourceToBytecode("host_ffi_mod", ffiSrc);
    std::filesystem::path yknPath = buildInlineSourceToYkn(tmpDir, "host_ffi_mod", ffiSrc);
    auto yknBytes = readFileBytes(yknPath.string().c_str());

    const LoadMode allModes[3] = {LoadMode::VmBytes, LoadMode::AotFile, LoadMode::AotBytes};
    for (LoadMode mode : allModes) {
        // 1. external_enabled == 0：无 @External 的模块可正常装载，但调用所有 std.ffi 原语均立即 panic
        {
            YkSpace* sp = yk_space_create();
            CHECK(sp != nullptr);
            CHECK(yk_space_register_std_natives(sp) == YK_OK);
            CHECK(yk_space_load_module_file(sp, mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
            if (mode == LoadMode::VmBytes) {
                CHECK(yk_space_load_module(sp, disabledBc.data(), disabledBc.size(), nullptr, 0u) == YK_OK);
            } else if (mode == LoadMode::AotFile) {
                CHECK(yk_space_load_module_file(sp, disabledYknPath.string().c_str(), nullptr, 0u) == YK_OK);
            } else {
                CHECK(yk_space_load_module(sp, disabledYknBytes.data(), disabledYknBytes.size(), nullptr, 0u) == YK_OK);
            }
            for (const char* fn : {"testDisabledMemScope", "testDisabledReadWStr", "testDisabledReadCStr", "testDisabledReadBytes", "testDisabledWriteBytes"}) {
                int32_t out = 0;
                CHECK(hostCall0(sp, "host_ffi_disabled_mod", fn, "Int", &out) == YK_ERR_PANIC);
                CHECK(std::string(yk_space_last_error(sp)).find("external interop is disabled in this space") != std::string::npos);
            }
            yk_space_destroy(sp);
        }

        // 2. 开启 external 与测试 DLL 目录：完整互操作 + 已关闭拦截 + panic 回卷零泄漏
        {
            YkSpace* sp = yk_space_create();
            CHECK(sp != nullptr);
            CHECK(yk_space_register_std_natives(sp) == YK_OK);
            yk_space_set_external_enabled(sp, 1);
            CHECK(yk_space_add_external_search_dir(sp, YK_EXT_TEST_DIR) == YK_OK);
            CHECK(yk_space_load_module_file(sp, mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
            if (mode == LoadMode::VmBytes) {
                CHECK(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u) == YK_OK);
            } else if (mode == LoadMode::AotFile) {
                CHECK(yk_space_load_module_file(sp, yknPath.string().c_str(), nullptr, 0u) == YK_OK);
            } else {
                CHECK(yk_space_load_module(sp, yknBytes.data(), yknBytes.size(), nullptr, 0u) == YK_OK);
            }

            int32_t okRc = 0;
            CHECK(hostCall0(sp, "host_ffi_mod", "testSuccessInterop", "Int", &okRc) == YK_OK);
            // 1*1000 + 3*10 + (79+75) + 30 + 100 + 4 + 2 = 1320
            CHECK(okRc == 1320);

            int32_t closedOut = 0;
            CHECK(hostCall0(sp, "host_ffi_mod", "testClosedEscape", "Int", &closedOut) == YK_ERR_PANIC);
            CHECK(std::string(yk_space_last_error(sp)).find("MemScope has already been closed") != std::string::npos);

            yk_gc_collect(sp);
            YkGcStats before{};
            yk_gc_stats(sp, &before);

            for (int i = 0; i < 16; ++i) {
                int32_t out = 0;
                CHECK(hostCall0(sp, "host_ffi_mod", "testPanicInScope", "Int", &out) == YK_ERR_PANIC);
                CHECK(std::string(yk_space_last_error(sp)).find("host-ffi-boom") != std::string::npos);
            }

            okRc = 0;
            CHECK(hostCall0(sp, "host_ffi_mod", "testSuccessInterop", "Int", &okRc) == YK_OK);
            CHECK(okRc == 1320);

            yk_gc_collect(sp);
            YkGcStats after{};
            yk_gc_stats(sp, &after);
            CHECK(after.live_objects == before.live_objects);
            CHECK(after.live_bytes == before.live_bytes);
            yk_space_destroy(sp);
        }
    }
    std::filesystem::remove_all(tmpDir, ec);
}

static int32_t g_contractBootCount = 0;

struct ContractVec2 {
    [[maybe_unused]] static constexpr const char* yk_type_name = "contract_mod.Vec2";
    int32_t x;
    int32_t y;
};

struct ContractOuterBox {
    [[maybe_unused]] static constexpr const char* yk_type_name = "contract_mod.OuterBox";
    ContractVec2 origin;
    yk::ValueNullable<int32_t> tag;
};

struct ContractShape {
    [[maybe_unused]] static constexpr const char* yk_type_name = "contract_mod.Shape";
    int32_t tag;
    int32_t pad;
    union {
        struct {
            int32_t w;
            int64_t h;
        } rect;
    } payload;
};

int32_t contractNotifyBoot() {
    ++g_contractBootCount;
    return 100;
}

ContractVec2 contractTransform(ContractOuterBox box, ContractShape s, std::optional<std::string_view> note) {
    int32_t extra = (box.tag.has != 0u ? box.tag.value : 0) + (note.has_value() ? static_cast<int32_t>(note->size()) : -1);
    int32_t shapeVal = (s.tag == 1) ? (s.payload.rect.w + static_cast<int32_t>(s.payload.rect.h)) : 0;
    return ContractVec2{box.origin.x + extra, box.origin.y + shapeVal};
}

void bindValidContractContracts(YkSpace* sp) {
    CHECK(yk::StructBinder<ContractVec2>(sp, "contract_mod.Vec2").field("x", &ContractVec2::x, offsetof(ContractVec2, x)).field("y", &ContractVec2::y, offsetof(ContractVec2, y)).bind() == YK_OK);
    CHECK(yk::StructBinder<ContractOuterBox>(sp, "contract_mod.OuterBox").field("origin", &ContractOuterBox::origin, offsetof(ContractOuterBox, origin)).field("tag", &ContractOuterBox::tag, offsetof(ContractOuterBox, tag)).bind() == YK_OK);

    // Shape 变体：0 = Dot（无载荷），1 = Rect(w: Int, h: Long)（按声明序 w 在偏移 8，h 在偏移 16，总大小 24，对齐 8）
    YkHostFieldSpec rectFields[2] = {
        {"w", "Int", static_cast<uint32_t>(offsetof(ContractShape, payload.rect.w)), sizeof(int32_t), alignof(int32_t)},
        {"h", "Long", static_cast<uint32_t>(offsetof(ContractShape, payload.rect.h)), sizeof(int64_t), alignof(int64_t)},
    };
    YkHostEnumVariantSpec shapeVars[2] = {
        {"Dot", 0u, 0u, nullptr},
        {"Rect", 1u, 2u, rectFields},
    };
    YkHostTypeSpec shapeSpec{};
    shapeSpec.qualified_name = "contract_mod.Shape";
    shapeSpec.kind = YK_HOST_TYPE_ENUM;
    shapeSpec.flags = YK_HOST_BIND_RAW_LAYOUT;
    shapeSpec.size = sizeof(ContractShape);
    shapeSpec.align = alignof(ContractShape);
    shapeSpec.variant_count = 2u;
    shapeSpec.variants = shapeVars;
    CHECK(yk_space_bind_type(sp, &shapeSpec) == YK_OK);

    CHECK((yk::ClassBinder(sp, "contract_mod.Widget").ctor<int32_t, std::string_view>().prop_ro<int32_t>("id").prop_rw<std::string_view>("title").prop_ro<int32_t>("locked").method<int32_t, int32_t>("scale").bind() == YK_OK));

    CHECK(yk::bind_native<&contractNotifyBoot>(sp, "bindings.boot") == YK_OK);
    CHECK(yk::bind_native<&contractTransform>(sp, "bindings.transform") == YK_OK);
}

void runHostContractValidationTests() {
    std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / ("yk_host_contract_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    const std::string src = R"(
public struct Vec2(public var x: Int, public var y: Int)
public struct OuterBox(public var origin: Vec2, public var tag: Int?)

public struct InitGuardVec(public val x: Int) {
    init {
        if (x < -999999) {
            panic("unreachable")
        }
    }
}

public struct DefaultVec(public val x: Int = 1)
public struct SecretFieldVec(public val x: Int, private val hidden: Int)
public struct PrivCtorVec {
    public var x: Int
    private constructor(v: Int) {
        x = v
    }
}
public struct GcRefVec(public val label: String)
internal struct InternalVec(public val x: Int)

public enum Shape {
    Dot,
    Rect(w: Int, h: Long)
}

public class Widget(public val id: Int, public var title: String) {
    public var locked: Int = 0
        private set
    private val secret: Int = 7
    private constructor(onlyId: Int) : this(onlyId, "priv") {}
    public fun scale(factor: Int): Int = id * factor
}

@Native("bindings.boot")
private fun notifyBoot(): Int

@Native("bindings.transform")
internal fun nativeTransform(box: OuterBox, s: Shape, note: String?): Vec2

internal val bootSentinel: Int = notifyBoot()

public fun runPositiveCheck(): Int {
    val v1 = nativeTransform(OuterBox(Vec2(10, 20), 5), Shape.Rect(3, 4L), "abcd")
    val v2 = nativeTransform(OuterBox(Vec2(1, 2), null), Shape.Dot, null)
    return v1.x * 1000 + v1.y * 10 + v2.x + v2.y + bootSentinel
}
)";

    auto bc = compileInlineSourceToBytecode("contract_mod", src);
    std::filesystem::path yknPath = buildInlineSourceToYkn(tmpDir, "contract_mod", src);
    auto yknBytes = readFileBytes(yknPath.string().c_str());

    const LoadMode allModes[3] = {LoadMode::VmBytes, LoadMode::AotFile, LoadMode::AotBytes};
    auto loadForMode = [&](YkSpace* s, LoadMode mode) -> YkStatus {
        if (mode == LoadMode::VmBytes) {
            return yk_space_load_module(s, bc.data(), bc.size(), nullptr, 0u);
        }
        if (mode == LoadMode::AotFile) {
            return yk_space_load_module_file(s, yknPath.string().c_str(), nullptr, 0u);
        }
        return yk_space_load_module(s, yknBytes.data(), yknBytes.size(), nullptr, 0u);
    };

    for (LoadMode mode : allModes) {
        // 1. 正向全量匹配（含嵌套可空值结构体、载荷 enum、class 契约、private @Native 函数）
        {
            g_contractBootCount = 0;
            YkSpace* sp = yk_space_create();
            CHECK(yk_space_register_std_natives(sp) == YK_OK);
            CHECK(yk_space_load_module_file(sp, mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
            bindValidContractContracts(sp);
            CHECK(loadForMode(sp, mode) == YK_OK);
            CHECK(g_contractBootCount == 1);
            int32_t res = 0;
            CHECK(hostCall0(sp, "contract_mod", "runPositiveCheck", "Int", &res) == YK_OK);
            // v1 = Vec2(10 + 5 + 4 = 19, 20 + 7 = 27), v2 = Vec2(1 + 0 - 1 = 0, 2 + 0 = 2), bootSentinel = 100 => 19000 + 270 + 0 + 2 + 100 = 19372
            CHECK(res == 19372);
            yk_space_destroy(sp);
        }

        auto expectRejectedBeforeInit = [&](auto&& mutateBindings, YkStatus expectedSt, const char* expectedMsgSubstr) {
            g_contractBootCount = 0;
            YkSpace* sp = yk_space_create();
            CHECK(yk_space_register_std_natives(sp) == YK_OK);
            CHECK(yk_space_load_module_file(sp, mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
            mutateBindings(sp);
            YkStatus st = loadForMode(sp, mode);
            if (st != expectedSt) {
                std::cerr << "expected status " << static_cast<int>(expectedSt) << " for '" << expectedMsgSubstr << "', got " << static_cast<int>(st) << " (" << yk_space_last_error(sp) << ")\n";
            }
            CHECK(st == expectedSt);
            // 核心铁律：Stage 1 契约失配必须在 init_fn 运行前拒绝，且空间内不残留半装载模块
            CHECK(g_contractBootCount == 0);
            std::string err = yk_space_last_error(sp);
            if (err.find(expectedMsgSubstr) == std::string::npos) {
                std::cerr << "expected error substring '" << expectedMsgSubstr << "', got '" << err << "'\n";
            }
            CHECK(err.find(expectedMsgSubstr) != std::string::npos);
            int32_t dummy = 0;
            CHECK(hostCall0(sp, "contract_mod", "runPositiveCheck", "Int", &dummy) == YK_ERR_NOT_FOUND);
            yk_space_destroy(sp);
        };

        // 2. @Native 缺失、参数个数、参数类型、可空性（String vs String?）、返回类型失配
        expectRejectedBeforeInit([](YkSpace* sp) { CHECK(yk::bind_native<&contractNotifyBoot>(sp, "bindings.boot") == YK_OK); }, YK_ERR_NOT_FOUND, "bindings.transform");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                CHECK(yk::bind_raw_native(sp, "bindings.transform", yk_bind<&contractTransform>(), {"contract_mod.OuterBox", "contract_mod.Shape"}, "contract_mod.Vec2") == YK_OK);
            },
            YK_ERR_BAD_MODULE, "parameter count mismatch");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                CHECK(yk::bind_raw_native(sp, "bindings.transform", yk_bind<&contractTransform>(), {"contract_mod.OuterBox", "Int", "String?"}, "contract_mod.Vec2") == YK_OK);
            },
            YK_ERR_BAD_MODULE, "parameter #1 type mismatch");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                // 非空 "String" 与可空 "String?" 失配
                CHECK(yk::bind_raw_native(sp, "bindings.transform", yk_bind<&contractTransform>(), {"contract_mod.OuterBox", "contract_mod.Shape", "String"}, "contract_mod.Vec2") == YK_OK);
            },
            YK_ERR_BAD_MODULE, "parameter #2 type mismatch");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                CHECK(yk::bind_raw_native(sp, "bindings.transform", yk_bind<&contractTransform>(), {"contract_mod.OuterBox", "contract_mod.Shape", "String?"}, "contract_mod.Vec2?") == YK_OK);
            },
            YK_ERR_BAD_MODULE, "return type mismatch");

        // 3. @Native 按值传递/返回 public struct 但宿主忘记调用 yk_space_bind_type（以及嵌套结构体漏绑）
        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                // 只注册了 @Native 名字字符串，未注册 Vec2 / OuterBox / Shape 布局契约
                CHECK(yk::bind_native<&contractNotifyBoot>(sp, "bindings.boot") == YK_OK);
                CHECK(yk::bind_native<&contractTransform>(sp, "bindings.transform") == YK_OK);
            },
            YK_ERR_BAD_MODULE, "YkHostTypeSpec");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                // 注册了 OuterBox 但漏注册嵌套字段类型 Vec2
                CHECK(yk::StructBinder<ContractOuterBox>(sp, "contract_mod.OuterBox")
                          .field("origin", &ContractOuterBox::origin, offsetof(ContractOuterBox, origin))
                          .field("tag", &ContractOuterBox::tag, offsetof(ContractOuterBox, tag))
                          .bind() == YK_OK);
                CHECK(yk::bind_native<&contractNotifyBoot>(sp, "bindings.boot") == YK_OK);
                CHECK(yk::bind_native<&contractTransform>(sp, "bindings.transform") == YK_OK);
            },
            YK_ERR_BAD_MODULE, "contract_mod.Vec2");

        // 4. 宿主 struct 绑定失配：错误类型名、internal 类型、种类失配、sizeof/alignof、字段名、字段顺序、字段偏移、字段类型（Int vs Int?）、嵌套结构体失配
        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                YkHostFieldSpec f = {"x", "Int", 0u, 4u, 4u};
                YkHostTypeSpec bad = {"contract_mod.NoSuchStruct", YK_HOST_TYPE_STRUCT, 0u, 4u, 4u, 1u, &f, 0u, nullptr, 0u, nullptr, 0u, nullptr, 0u, nullptr};
                CHECK(yk_space_bind_type(sp, &bad) == YK_OK);
            },
            YK_ERR_BAD_MODULE, "not found as a public");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                YkHostFieldSpec f = {"x", "Int", 0u, 4u, 4u};
                YkHostTypeSpec bad = {"contract_mod.InternalVec", YK_HOST_TYPE_STRUCT, 0u, 4u, 4u, 1u, &f, 0u, nullptr, 0u, nullptr, 0u, nullptr, 0u, nullptr};
                CHECK(yk_space_bind_type(sp, &bad) == YK_OK);
            },
            YK_ERR_BAD_MODULE, "not found as a public");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                YkHostFieldSpec f = {"id", "Int", 0u, 4u, 4u};
                YkHostTypeSpec bad = {"contract_mod.Widget", YK_HOST_TYPE_STRUCT, 0u, 4u, 4u, 1u, &f, 0u, nullptr, 0u, nullptr, 0u, nullptr, 0u, nullptr};
                CHECK(yk_space_bind_type(sp, &bad) == YK_OK);
            },
            YK_ERR_BAD_MODULE, "kind mismatch");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                YkHostFieldSpec fs[2] = {{"x", "Int", 0u, 4u, 4u}, {"y", "Int", 4u, 4u, 4u}};
                YkHostTypeSpec badSize = {"contract_mod.Vec2", YK_HOST_TYPE_STRUCT, 0u, 16u, 4u, 2u, fs, 0u, nullptr, 0u, nullptr, 0u, nullptr, 0u, nullptr};
                CHECK(yk_space_bind_type(sp, &badSize) == YK_OK);
            },
            YK_ERR_BAD_MODULE, "layout mismatch");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                YkHostFieldSpec fs[2] = {{"x", "Int", 0u, 4u, 4u}, {"y", "Int", 4u, 4u, 4u}};
                YkHostTypeSpec badAlign = {"contract_mod.Vec2", YK_HOST_TYPE_STRUCT, 0u, 8u, 16u, 2u, fs, 0u, nullptr, 0u, nullptr, 0u, nullptr, 0u, nullptr};
                CHECK(yk_space_bind_type(sp, &badAlign) == YK_OK);
            },
            YK_ERR_BAD_MODULE, "layout mismatch");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                YkHostFieldSpec fs[2] = {{"x", "Int", 0u, 4u, 4u}, {"z", "Int", 4u, 4u, 4u}};
                YkHostTypeSpec badName = {"contract_mod.Vec2", YK_HOST_TYPE_STRUCT, 0u, 8u, 4u, 2u, fs, 0u, nullptr, 0u, nullptr, 0u, nullptr, 0u, nullptr};
                CHECK(yk_space_bind_type(sp, &badName) == YK_OK);
            },
            YK_ERR_BAD_MODULE, "name mismatch");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                // 字段顺序颠倒（y 在前、x 在后）
                YkHostFieldSpec fs[2] = {{"y", "Int", 0u, 4u, 4u}, {"x", "Int", 4u, 4u, 4u}};
                YkHostTypeSpec badOrder = {"contract_mod.Vec2", YK_HOST_TYPE_STRUCT, 0u, 8u, 4u, 2u, fs, 0u, nullptr, 0u, nullptr, 0u, nullptr, 0u, nullptr};
                CHECK(yk_space_bind_type(sp, &badOrder) == YK_OK);
            },
            YK_ERR_BAD_MODULE, "name mismatch");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                YkHostFieldSpec fs[2] = {{"x", "Int", 0u, 4u, 4u}, {"y", "Int", 2u, 4u, 4u}};
                YkHostTypeSpec badOff = {"contract_mod.Vec2", YK_HOST_TYPE_STRUCT, 0u, 8u, 4u, 2u, fs, 0u, nullptr, 0u, nullptr, 0u, nullptr, 0u, nullptr};
                CHECK(yk_space_bind_type(sp, &badOff) == YK_OK);
            },
            YK_ERR_BAD_MODULE, "field 'y' layout mismatch");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                // OuterBox.tag 为 Int?，宿主误绑为非空 Int
                YkHostFieldSpec fs[2] = {{"origin", "contract_mod.Vec2", 0u, 8u, 4u}, {"tag", "Int", 8u, 8u, 4u}};
                YkHostTypeSpec badFieldTy = {"contract_mod.OuterBox", YK_HOST_TYPE_STRUCT, 0u, 16u, 4u, 2u, fs, 0u, nullptr, 0u, nullptr, 0u, nullptr, 0u, nullptr};
                CHECK(yk_space_bind_type(sp, &badFieldTy) == YK_OK);
            },
            YK_ERR_BAD_MODULE, "field 'tag' type mismatch");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                // OuterBox 外层匹配，但嵌套 Vec2 内部类型篡改为 Float
                YkHostFieldSpec fs[2] = {{"x", "Float", 0u, 4u, 4u}, {"y", "Int", 4u, 4u, 4u}};
                YkHostTypeSpec badInner = {"contract_mod.Vec2", YK_HOST_TYPE_STRUCT, 0u, 8u, 4u, 2u, fs, 0u, nullptr, 0u, nullptr, 0u, nullptr, 0u, nullptr};
                CHECK(yk_space_bind_type(sp, &badInner) == YK_OK);
            },
            YK_ERR_BAD_MODULE, "field 'x' type mismatch");

        // 5. 宿主企图将非 POD struct（含 init 块、字段默认值、private 字段、private 构造器、GC 引用）直接绑定为原始值结构体
        auto bindDummy1FieldStruct = [](YkSpace* sp, const char* qname) {
            YkHostFieldSpec f = {"x", "Int", 0u, 4u, 4u};
            YkHostTypeSpec s = {qname, YK_HOST_TYPE_STRUCT, 0u, 4u, 4u, 1u, &f, 0u, nullptr, 0u, nullptr, 0u, nullptr, 0u, nullptr};
            CHECK(yk_space_bind_type(sp, &s) == YK_OK);
        };
        expectRejectedBeforeInit(
            [&](YkSpace* sp) {
                bindValidContractContracts(sp);
                bindDummy1FieldStruct(sp, "contract_mod.InitGuardVec");
            },
            YK_ERR_BAD_MODULE, "init block");

        expectRejectedBeforeInit(
            [&](YkSpace* sp) {
                bindValidContractContracts(sp);
                bindDummy1FieldStruct(sp, "contract_mod.DefaultVec");
            },
            YK_ERR_BAD_MODULE, "default");

        expectRejectedBeforeInit(
            [&](YkSpace* sp) {
                bindValidContractContracts(sp);
                bindDummy1FieldStruct(sp, "contract_mod.SecretFieldVec");
            },
            YK_ERR_BAD_MODULE, "non-public fields");

        expectRejectedBeforeInit(
            [&](YkSpace* sp) {
                bindValidContractContracts(sp);
                bindDummy1FieldStruct(sp, "contract_mod.PrivCtorVec");
            },
            YK_ERR_BAD_MODULE, "constructor");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                YkHostFieldSpec f = {"label", "String", 0u, 8u, 8u};
                YkHostTypeSpec s = {"contract_mod.GcRefVec", YK_HOST_TYPE_STRUCT, 0u, 8u, 8u, 1u, &f, 0u, nullptr, 0u, nullptr, 0u, nullptr, 0u, nullptr};
                CHECK(yk_space_bind_type(sp, &s) == YK_OK);
            },
            YK_ERR_BAD_MODULE, "GC reference");

        // 6. 宿主 enum 绑定失配（变体数量、变体名、ordinal、载荷字段偏移与类型）
        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                YkHostEnumVariantSpec v = {"Dot", 0u, 0u, nullptr};
                YkHostTypeSpec bad = {"contract_mod.Shape", YK_HOST_TYPE_ENUM, 0u, sizeof(ContractShape), alignof(ContractShape), 0u, nullptr, 1u, &v, 0u, nullptr, 0u, nullptr, 0u, nullptr};
                CHECK(yk_space_bind_type(sp, &bad) == YK_OK);
            },
            YK_ERR_BAD_MODULE, "variant count mismatch");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                YkHostFieldSpec rf[2] = {{"w", "Int", 8u, 4u, 4u}, {"h", "Long", 16u, 8u, 8u}};
                YkHostEnumVariantSpec vs[2] = {{"Point", 0u, 0u, nullptr}, {"Rect", 1u, 2u, rf}};
                YkHostTypeSpec bad = {"contract_mod.Shape", YK_HOST_TYPE_ENUM, 0u, sizeof(ContractShape), alignof(ContractShape), 0u, nullptr, 2u, vs, 0u, nullptr, 0u, nullptr, 0u, nullptr};
                CHECK(yk_space_bind_type(sp, &bad) == YK_OK);
            },
            YK_ERR_BAD_MODULE, "variant #0 name mismatch");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                YkHostFieldSpec rf[2] = {{"w", "Int", 8u, 4u, 4u}, {"h", "Long", 16u, 8u, 8u}};
                YkHostEnumVariantSpec vs[2] = {{"Dot", 0u, 0u, nullptr}, {"Rect", 5u, 2u, rf}};
                YkHostTypeSpec bad = {"contract_mod.Shape", YK_HOST_TYPE_ENUM, 0u, sizeof(ContractShape), alignof(ContractShape), 0u, nullptr, 2u, vs, 0u, nullptr, 0u, nullptr, 0u, nullptr};
                CHECK(yk_space_bind_type(sp, &bad) == YK_OK);
            },
            YK_ERR_BAD_MODULE, "ordinal mismatch");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                YkHostFieldSpec rf[2] = {{"w", "Int", 12u, 4u, 4u}, {"h", "Long", 16u, 8u, 8u}};
                YkHostEnumVariantSpec vs[2] = {{"Dot", 0u, 0u, nullptr}, {"Rect", 1u, 2u, rf}};
                YkHostTypeSpec bad = {"contract_mod.Shape", YK_HOST_TYPE_ENUM, 0u, sizeof(ContractShape), alignof(ContractShape), 0u, nullptr, 2u, vs, 0u, nullptr, 0u, nullptr, 0u, nullptr};
                CHECK(yk_space_bind_type(sp, &bad) == YK_OK);
            },
            YK_ERR_BAD_MODULE, "payload field 'w' layout mismatch");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                YkHostFieldSpec rf[2] = {{"w", "Int", 8u, 4u, 4u}, {"h", "Double", 16u, 8u, 8u}};
                YkHostEnumVariantSpec vs[2] = {{"Dot", 0u, 0u, nullptr}, {"Rect", 1u, 2u, rf}};
                YkHostTypeSpec bad = {"contract_mod.Shape", YK_HOST_TYPE_ENUM, 0u, sizeof(ContractShape), alignof(ContractShape), 0u, nullptr, 2u, vs, 0u, nullptr, 0u, nullptr, 0u, nullptr};
                CHECK(yk_space_bind_type(sp, &bad) == YK_OK);
            },
            YK_ERR_BAD_MODULE, "payload field 'h' type mismatch");

        // 7. 宿主 class 绑定失配（private 构造器、错误构造器参数类型、private 属性、只读 val 或 private set 绑为可写 var、错误方法签名）
        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                // Widget 的 1 参数构造器是 private，不得允许宿主绑定
                CHECK(yk::ClassBinder(sp, "contract_mod.Widget").ctor<int32_t>().bind() == YK_OK);
            },
            YK_ERR_BAD_MODULE, "does not match any public constructor");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                CHECK((yk::ClassBinder(sp, "contract_mod.Widget").ctor<int32_t, int32_t>().bind() == YK_OK));
            },
            YK_ERR_BAD_MODULE, "does not match any public constructor");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                CHECK(yk::ClassBinder(sp, "contract_mod.Widget").prop_ro<int32_t>("secret").bind() == YK_OK);
            },
            YK_ERR_BAD_MODULE, "not found as a public property");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                // id 为 public val，绑定为可写 prop_rw 必须拒载
                CHECK(yk::ClassBinder(sp, "contract_mod.Widget").prop_rw<int32_t>("id").bind() == YK_OK);
            },
            YK_ERR_BAD_MODULE, "read-only");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                // locked 为 public var + private set，绑定为可写 prop_rw 同样必须拒载
                CHECK(yk::ClassBinder(sp, "contract_mod.Widget").prop_rw<int32_t>("locked").bind() == YK_OK);
            },
            YK_ERR_BAD_MODULE, "read-only");

        expectRejectedBeforeInit(
            [](YkSpace* sp) {
                bindValidContractContracts(sp);
                CHECK((yk::ClassBinder(sp, "contract_mod.Widget").method<int32_t, std::string_view>("scale").bind() == YK_OK));
            },
            YK_ERR_BAD_MODULE, "does not match any public method");
    }

    std::filesystem::remove_all(tmpDir, ec);
}

struct StagePodSeed {
    [[maybe_unused]] static constexpr const char* yk_type_name = "stage_mod.PodSeed";
    int32_t a;
    int32_t b;
};

struct StageRichAccountTag {
    [[maybe_unused]] static constexpr const char* yk_type_name = "stage_mod.RichAccount";
};

struct StageDescribableTag {
    [[maybe_unused]] static constexpr const char* yk_type_name = "stage_mod.Describable";
};

struct StageUnrelatedTag {
    [[maybe_unused]] static constexpr const char* yk_type_name = "stage_mod.UnrelatedThing";
};

struct StageSeedBoxTag {
    [[maybe_unused]] static constexpr const char* yk_type_name = "mod_reg.SeedBox";
};

void runCommandExpectZero(const std::string& cmd) {
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::string mutableCmd = cmd;
    BOOL ok = CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    CHECK(ok != 0);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CHECK(exitCode == 0);
}

void writeUtf8File(const std::filesystem::path& path, const std::string& content) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream ofs(path, std::ios::binary);
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    CHECK(ofs.good());
}

void runHostConstructNativeValAndRollbackTests() {
    std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / ("yk_host_stage_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    // 1. 合法实例构造、公开属性读写、公开方法调用（含 mutating struct 回写）与同模块 @Native val 延迟构造计划
    const std::string stageSrc = R"(
public struct PodSeed(public var a: Int, public var b: Int)

public interface Describable {
    internal fun describe(): String
}

public class SimpleDesc(private val pfx: String) : Describable {
    public override fun describe(): String = pfx
}

public class MultiplierDelegate(private var cur: Int) {
    public operator fun getValue(): Int = cur * 10
    public operator fun setValue(v: Int) {
        cur = v
    }
}

public class RichAccount(public val owner: String, public var balance: Int, descTarget: Describable) : Describable by descTarget {
    public var txCount: Int = 1
    public var bonus: Int by MultiplierDelegate(3)
    public var lockedNote: String = "init-lock"
        private set
    public lateinit var memo: String

    public var cents: Int
        get() = balance * 100
        set(v) {
            if (v < 0) {
                panic("negative cents not allowed")
            }
            balance = v / 100
            txCount += 1
        }

    init {
        if (balance < 0) {
            panic("negative initial balance")
        }
        balance += 5
        txCount += 1
    }

    public constructor(owner: String, initBal: Int) : this(owner, initBal, SimpleDesc("pair:" + owner)) {
        txCount += 10
    }

    public constructor(ownerOnly: String) : this(ownerOnly, 200) {
        lockedNote = "sec:" + ownerOnly
    }

    public fun deposit(amount: Int): Int {
        if (amount < 0) {
            panic("negative deposit")
        }
        balance += amount
        txCount += 1
        return balance
    }

    public fun deposit(amount: Int, tag: String): String {
        balance += amount
        lockedNote = tag
        return owner + ":" + balance.toString() + ":" + lockedNote
    }
}

public class UnrelatedThing(public val id: Int)

public struct SafeRange(public var lo: Int, public var hi: Int, private var edits: Int = 0) {
    init {
        if (lo > hi) {
            panic("SafeRange lo > hi")
        }
    }

    public constructor(single: Int) : this(single, single + 10, 1)

    public val span: Int
        get() = hi - lo

    public val editCount: Int
        get() = edits

    public mutating fun expand(delta: Int): Int {
        if (delta < 0) {
            panic("negative expand delta")
        }
        lo -= delta
        hi += delta
        edits += 1
        return hi - lo
    }
}

@Native("stage.seed")
public val SEED: PodSeed

@Native("stage.boot_acc")
public val BOOT_ACC: RichAccount

@Native("stage.opt_acc")
public val OPT_ACC: RichAccount?

internal val bootDigest: String = BOOT_ACC.owner + ":" + (BOOT_ACC.balance + SEED.a + SEED.b).toString() + ":" + BOOT_ACC.describe()

public fun getBootAcc(): RichAccount = BOOT_ACC
public fun getOptAcc(): RichAccount? = OPT_ACC
public fun getBootDigest(): String = bootDigest
public fun isSameAsBoot(candidate: RichAccount): Boolean = (candidate === BOOT_ACC)
public fun isSameAsOpt(candidate: RichAccount?): Boolean = (candidate === OPT_ACC)
public fun describeViaInterface(d: Describable): String = d.describe()
)";

    auto stageBc = compileInlineSourceToBytecode("stage_mod", stageSrc);
    std::filesystem::path stageYknPath = buildInlineSourceToYkn(tmpDir / "stage_single", "stage_mod", stageSrc);
    auto stageYknBytes = readFileBytes(stageYknPath.string().c_str());

    const LoadMode allModes[3] = {LoadMode::VmBytes, LoadMode::AotFile, LoadMode::AotBytes};
    auto loadStageForMode = [&](YkSpace* s, LoadMode mode) -> YkStatus {
        if (mode == LoadMode::VmBytes) {
            return yk_space_load_module(s, stageBc.data(), stageBc.size(), nullptr, 0u);
        }
        if (mode == LoadMode::AotFile) {
            return yk_space_load_module_file(s, stageYknPath.string().c_str(), nullptr, 0u);
        }
        return yk_space_load_module(s, stageYknBytes.data(), stageYknBytes.size(), nullptr, 0u);
    };

    for (LoadMode mode : allModes) {
        // 多空间隔离与同模块延迟构造计划验证
        YkSpace* sp = yk_space_create();
        YkSpace* spOther = yk_space_create();
        CHECK(yk_space_register_std_natives(sp) == YK_OK);
        CHECK(yk_space_register_std_natives(spOther) == YK_OK);
        CHECK(yk_space_load_module_file(sp, mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
        CHECK(yk_space_load_module_file(spOther, mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);

        auto bindPodSeed = [](YkSpace* target) {
            CHECK(yk::StructBinder<StagePodSeed>(target, "stage_mod.PodSeed").field("a", &StagePodSeed::a, offsetof(StagePodSeed, a)).field("b", &StagePodSeed::b, offsetof(StagePodSeed, b)).bind() == YK_OK);
        };
        bindPodSeed(sp);
        bindPodSeed(spOther);

        CHECK(yk::provide_val(sp, "stage.seed", StagePodSeed{10, 25}) == YK_OK);
        CHECK(yk::provide_construct_args(sp, "stage.boot_acc", "stage_mod.RichAccount", "BootMain", 400) == YK_OK);
        CHECK(yk_space_provide_ref(sp, "stage.opt_acc", "stage_mod.RichAccount?", nullptr) == YK_OK);

        CHECK(yk::provide_val(spOther, "stage.seed", StagePodSeed{1, 2}) == YK_OK);
        CHECK(yk::provide_construct_args(spOther, "stage.boot_acc", "stage_mod.RichAccount", "BootAlt") == YK_OK);
        CHECK(yk_space_provide_ref(spOther, "stage.opt_acc", "stage_mod.RichAccount?", nullptr) == YK_OK);

        CHECK(loadStageForMode(sp, mode) == YK_OK);
        CHECK(loadStageForMode(spOther, mode) == YK_OK);

        // 核对 Stage ② 同模块延迟构造 + Stage ③ 普通顶层 val 读取及多空间隔离
        YkString* digest1 = nullptr;
        YkString* digest2 = nullptr;
        CHECK(hostCall0(sp, "stage_mod", "getBootDigest", "String", &digest1) == YK_OK);
        CHECK(hostCall0(spOther, "stage_mod", "getBootDigest", "String", &digest2) == YK_OK);
        // BootMain: initBal=400, init block +5 => 405, + 10 + 25 = 440, describe = "pair:BootMain"
        CHECK(std::string(yk_string_data(digest1), yk_string_len(digest1)) == "BootMain:440:pair:BootMain");
        // BootAlt: secondary ctor(ownerOnly) -> initBal=200 + 5 = 205, + 1 + 2 = 208, describe = "pair:BootAlt"
        CHECK(std::string(yk_string_data(digest2), yk_string_len(digest2)) == "BootAlt:208:pair:BootAlt");

        void* bootObj = nullptr;
        CHECK(hostCall0(sp, "stage_mod", "getBootAcc", "stage_mod.RichAccount", &bootObj) == YK_OK);
        CHECK(bootObj != nullptr);
        yk_root_add(sp, bootObj);
        uint8_t sameBoot = 0u;
        CHECK(hostCall(sp, "stage_mod", "isSameAsBoot", {"stage_mod.RichAccount"}, "Boolean", &bootObj, &sameBoot) == YK_OK);
        CHECK(sameBoot == 1u);

        void* optNull = reinterpret_cast<void*>(0x1);
        CHECK(hostCall0(sp, "stage_mod", "getOptAcc", "stage_mod.RichAccount?", &optNull) == YK_OK);
        CHECK(optNull == nullptr);

        // 跨空间引用注入必须被立即拒绝
        CHECK(yk_space_provide_ref(spOther, "stage.foreign_probe", "stage_mod.RichAccount", bootObj) == YK_ERR_INVALID_ARG);
        YkHostArg foreignArg = yk_host_arg_ref("stage_mod.RichAccount", bootObj);
        CHECK(yk_space_provide_construct(spOther, "stage.foreign_ctor", "stage_mod.RichAccount", 1u, &foreignArg) == YK_ERR_INVALID_ARG);

        // 宿主合法构造 public class（覆盖主构造、两个次构造、字段默认值、init 块、类 by 委托、属性 by 委托与接口虚分派）
        yk::Ref<StageRichAccountTag> acc1{};
        CHECK(yk::construct(sp, "stage_mod.RichAccount", acc1, "Alice") == YK_OK);
        CHECK(acc1.ptr != nullptr);
        yk_root_add(sp, acc1.ptr);

        std::string ownerVal;
        int32_t balVal = 0;
        int32_t txVal = 0;
        int32_t bonusVal = 0;
        std::string lockedVal;
        CHECK(yk::get_prop(sp, "stage_mod.RichAccount", acc1.ptr, "owner", ownerVal) == YK_OK);
        CHECK(yk::get_prop(sp, "stage_mod.RichAccount", acc1.ptr, "balance", balVal) == YK_OK);
        CHECK(yk::get_prop(sp, "stage_mod.RichAccount", acc1.ptr, "txCount", txVal) == YK_OK);
        CHECK(yk::get_prop(sp, "stage_mod.RichAccount", acc1.ptr, "bonus", bonusVal) == YK_OK);
        CHECK(yk::get_prop(sp, "stage_mod.RichAccount", acc1.ptr, "lockedNote", lockedVal) == YK_OK);
        CHECK(ownerVal == "Alice");
        CHECK(balVal == 205); // 200 + init(+5)
        CHECK(txVal == 12); // 默认 1 + init(+1) + 双参次构造(+10)
        CHECK(bonusVal == 30);
        CHECK(lockedVal == "sec:Alice");

        // 主构造器（传入宿主构造的 SimpleDesc 作为接口参数）与接口分派校验
        void* customDesc = nullptr;
        CHECK(yk::construct_into(sp, "stage_mod.SimpleDesc", &customDesc, "custom-desc") == YK_OK);
        yk_root_add(sp, customDesc);
        yk::Ref<StageRichAccountTag> accPrimary{};
        CHECK(yk::construct(sp, "stage_mod.RichAccount", accPrimary, "Bob", 50, yk::Ref<StageDescribableTag>{customDesc}) == YK_OK);
        yk_root_add(sp, accPrimary.ptr);

        std::string descOut;
        CHECK(yk::call_method<std::string>(sp, "stage_mod.RichAccount", accPrimary.ptr, "describe", &descOut) == YK_OK);
        CHECK(descOut == "custom-desc");
        YkString* viaIfaceStr = nullptr;
        CHECK(hostCall(sp, "stage_mod", "describeViaInterface", {"stage_mod.Describable"}, "String", &accPrimary.ptr, &viaIfaceStr) == YK_OK);
        CHECK(std::string(yk_string_data(viaIfaceStr), yk_string_len(viaIfaceStr)) == "custom-desc");

        // 构造器内 init panic 必须安全返回 YK_ERR_PANIC 且不污染空间
        yk::Ref<StageRichAccountTag> badAcc{};
        CHECK(yk::construct(sp, "stage_mod.RichAccount", badAcc, "Bad", -10) == YK_ERR_PANIC);
        CHECK(std::string(yk_space_last_error(sp)).find("negative initial balance") != std::string::npos);

        // 存储属性、by 委托属性、自定义计算属性与 lateinit var 读写
        CHECK(yk::set_prop(sp, "stage_mod.RichAccount", acc1.ptr, "bonus", 7) == YK_OK);
        CHECK(yk::get_prop(sp, "stage_mod.RichAccount", acc1.ptr, "bonus", bonusVal) == YK_OK);
        CHECK(bonusVal == 70);

        int32_t centsVal = 0;
        CHECK(yk::get_prop(sp, "stage_mod.RichAccount", acc1.ptr, "cents", centsVal) == YK_OK);
        CHECK(centsVal == 20500);
        CHECK(yk::set_prop(sp, "stage_mod.RichAccount", acc1.ptr, "cents", 35000) == YK_OK);
        CHECK(yk::get_prop(sp, "stage_mod.RichAccount", acc1.ptr, "balance", balVal) == YK_OK);
        CHECK(balVal == 350);
        CHECK(yk::set_prop(sp, "stage_mod.RichAccount", acc1.ptr, "cents", -100) == YK_ERR_PANIC);
        CHECK(std::string(yk_space_last_error(sp)).find("negative cents") != std::string::npos);

        // lateinit var 未初始化前读取返回 YK_ERR_PANIC，写入后正常读取
        std::string memoVal;
        CHECK(yk::get_prop(sp, "stage_mod.RichAccount", acc1.ptr, "memo", memoVal) == YK_ERR_PANIC);
        CHECK(std::string(yk_space_last_error(sp)).find("lateinit property 'memo'") != std::string::npos);
        CHECK(yk::set_prop(sp, "stage_mod.RichAccount", acc1.ptr, "memo", "vip-memo") == YK_OK);
        CHECK(yk::get_prop(sp, "stage_mod.RichAccount", acc1.ptr, "memo", memoVal) == YK_OK);
        CHECK(memoVal == "vip-memo");

        // val 与 private set 只读保护必须返回 YK_ERR_DENIED
        CHECK(yk::set_prop(sp, "stage_mod.RichAccount", acc1.ptr, "owner", "Hacker") == YK_ERR_DENIED);
        CHECK(std::string(yk_space_last_error(sp)).find("read-only") != std::string::npos);
        CHECK(yk::set_prop(sp, "stage_mod.RichAccount", acc1.ptr, "lockedNote", "Bypass") == YK_ERR_DENIED);
        CHECK(std::string(yk_space_last_error(sp)).find("read-only") != std::string::npos);

        // 错误对象类型（yk_is_instance 失败）、空指针、跨空间对象指针必须全部返回 YK_ERR_INVALID_ARG
        yk::Ref<StageUnrelatedTag> unrelated{};
        CHECK(yk::construct(sp, "stage_mod.UnrelatedThing", unrelated, 99) == YK_OK);
        yk_root_add(sp, unrelated.ptr);
        CHECK(yk::get_prop(sp, "stage_mod.RichAccount", unrelated.ptr, "balance", balVal) == YK_ERR_INVALID_ARG);
        CHECK(yk::set_prop(sp, "stage_mod.RichAccount", unrelated.ptr, "balance", 10) == YK_ERR_INVALID_ARG);
        int32_t dummyRet = 0;
        CHECK(yk::call_method<int32_t>(sp, "stage_mod.RichAccount", unrelated.ptr, "deposit", &dummyRet, 5) == YK_ERR_INVALID_ARG);
        CHECK(yk::get_prop(sp, "stage_mod.RichAccount", nullptr, "balance", balVal) == YK_ERR_INVALID_ARG);

        void* otherBootObj = nullptr;
        CHECK(hostCall0(spOther, "stage_mod", "getBootAcc", "stage_mod.RichAccount", &otherBootObj) == YK_OK);
        yk_root_add(spOther, otherBootObj);
        CHECK(yk::get_prop(sp, "stage_mod.RichAccount", otherBootObj, "balance", balVal) == YK_ERR_INVALID_ARG);
        yk_root_remove(spOther, otherBootObj);

        // 重载公开方法调用与方法内 panic 回卷
        int32_t newBal = 0;
        CHECK(yk::call_method<int32_t>(sp, "stage_mod.RichAccount", acc1.ptr, "deposit", &newBal, 40) == YK_OK);
        CHECK(newBal == 390);
        std::string taggedDeposit;
        CHECK(yk::call_method<std::string>(sp, "stage_mod.RichAccount", acc1.ptr, "deposit", &taggedDeposit, 10, "bonus-credit") == YK_OK);
        CHECK(taggedDeposit == "Alice:400:bonus-credit");
        CHECK(yk::get_prop(sp, "stage_mod.RichAccount", acc1.ptr, "lockedNote", lockedVal) == YK_OK);
        CHECK(lockedVal == "bonus-credit");
        CHECK(yk::call_method<int32_t>(sp, "stage_mod.RichAccount", acc1.ptr, "deposit", &newBal, -5) == YK_ERR_PANIC);
        CHECK(std::string(yk_space_last_error(sp)).find("negative deposit") != std::string::npos);

        // 非 POD public struct 宿主合法构造（主/次构造）、存储与计算属性读写、mutating fun 原地回写
        alignas(16) uint8_t rangeBuf[64] = {0};
        CHECK(yk::construct_into(sp, "stage_mod.SafeRange", rangeBuf, 10) == YK_OK); // 次构造器 SafeRange(10) -> lo=10, hi=20, edits=1
        int32_t loVal = 0;
        int32_t hiVal = 0;
        int32_t spanVal = 0;
        int32_t editsVal = 0;
        CHECK(yk::get_prop(sp, "stage_mod.SafeRange", rangeBuf, "lo", loVal) == YK_OK);
        CHECK(yk::get_prop(sp, "stage_mod.SafeRange", rangeBuf, "hi", hiVal) == YK_OK);
        CHECK(yk::get_prop(sp, "stage_mod.SafeRange", rangeBuf, "span", spanVal) == YK_OK);
        CHECK(yk::get_prop(sp, "stage_mod.SafeRange", rangeBuf, "editCount", editsVal) == YK_OK);
        CHECK(loVal == 10 && hiVal == 20 && spanVal == 10 && editsVal == 1);

        // struct 存储属性 set_prop 必须原地修改 rangeBuf，同时保留私有字段 edits 不被破坏
        CHECK(yk::set_prop(sp, "stage_mod.SafeRange", rangeBuf, "hi", 35) == YK_OK);
        CHECK(yk::get_prop(sp, "stage_mod.SafeRange", rangeBuf, "span", spanVal) == YK_OK);
        CHECK(yk::get_prop(sp, "stage_mod.SafeRange", rangeBuf, "editCount", editsVal) == YK_OK);
        CHECK(spanVal == 25 && editsVal == 1);
        CHECK(yk::set_prop(sp, "stage_mod.SafeRange", rangeBuf, "span", 99) == YK_ERR_DENIED);

        // struct mutating fun 必须将更新后的 lo / hi / edits 回写进宿主 rangeBuf
        int32_t expandedSpan = 0;
        CHECK(yk::call_method<int32_t>(sp, "stage_mod.SafeRange", rangeBuf, "expand", &expandedSpan, 5) == YK_OK);
        CHECK(expandedSpan == 35); // lo=5, hi=40
        CHECK(yk::get_prop(sp, "stage_mod.SafeRange", rangeBuf, "lo", loVal) == YK_OK);
        CHECK(yk::get_prop(sp, "stage_mod.SafeRange", rangeBuf, "hi", hiVal) == YK_OK);
        CHECK(yk::get_prop(sp, "stage_mod.SafeRange", rangeBuf, "editCount", editsVal) == YK_OK);
        CHECK(loVal == 5 && hiVal == 40 && editsVal == 2);

        // struct 构造器 init panic 保护
        alignas(16) uint8_t badRangeBuf[64] = {0};
        CHECK(yk::construct_into(sp, "stage_mod.SafeRange", badRangeBuf, 50, 10, 0) == YK_ERR_PANIC);
        CHECK(std::string(yk_space_last_error(sp)).find("lo > hi") != std::string::npos);

        // 测试 yk_space_provide_ref 直接注入既有对象引用并保持 === 指针同一性（在新空间中加载同模块验证）
        {
            YkSpace* spRef = yk_space_create();
            CHECK(yk_space_register_std_natives(spRef) == YK_OK);
            CHECK(yk_space_load_module_file(spRef, mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
            bindPodSeed(spRef);
            CHECK(yk::provide_val(spRef, "stage.seed", StagePodSeed{3, 4}) == YK_OK);
            CHECK(yk::provide_construct_args(spRef, "stage.boot_acc", "stage_mod.RichAccount", "RefHost", 100) == YK_OK);
            CHECK(yk::provide_construct_args(spRef, "stage.opt_acc", "stage_mod.RichAccount", "OptInjected", 80) == YK_OK);
            // 装载前主动执行多轮 GC，验证 provider 表内根扫描与内存稳定
            yk_gc_collect(spRef);
            yk_gc_collect(spRef);
            CHECK(loadStageForMode(spRef, mode) == YK_OK);
            void* optGot = nullptr;
            CHECK(hostCall0(spRef, "stage_mod", "getOptAcc", "stage_mod.RichAccount?", &optGot) == YK_OK);
            CHECK(optGot != nullptr);
            yk_root_add(spRef, optGot);
            std::string optOwner;
            CHECK(yk::get_prop(spRef, "stage_mod.RichAccount", optGot, "owner", optOwner) == YK_OK);
            CHECK(optOwner == "OptInjected");
            yk_root_remove(spRef, optGot);
            yk_space_destroy(spRef);
        }

        yk_root_remove(sp, unrelated.ptr);
        yk_root_remove(sp, accPrimary.ptr);
        yk_root_remove(sp, customDesc);
        yk_root_remove(sp, acc1.ptr);
        yk_root_remove(sp, bootObj);
        yk_space_destroy(spOther);
        yk_space_destroy(sp);
    }

    // 2. 逃逸对象/闭包与退役模块回滚酷刑测试（覆盖 Stage ② 与 Stage ③ 回滚、VM/AOT 文件/AOT 字节/跨模混跑、多轮强制 GC 零 UAF、重装恢复及 FreeLibrary 验证）
    const std::string modRegSrc = R"(
namespace mod_reg

public interface EscapedProbe {
    internal fun pureCalc(x: Int): Int
    internal fun pureWithLiteral(tag: String): String
    internal fun touchFailedGlobal(): Int
    internal fun touchFailedNativeVal(): Int
    internal fun touchFailedSingleton(): Int
}

public class SeedBox(public val base: Int)

internal var firstEscapedProbe: EscapedProbe? = null
internal var latestEscapedProbe: EscapedProbe? = null
internal var firstBadClosure: ((Int) -> Int)? = null
internal var firstPureClosure: ((Int) -> Int)? = null

public fun registerEscaped(p: EscapedProbe, badClos: (Int) -> Int, pureClos: (Int) -> Int) {
    if (firstEscapedProbe == null) {
        firstEscapedProbe = p
        firstBadClosure = badClos
        firstPureClosure = pureClos
    }
    latestEscapedProbe = p
}

public fun makeSeedBox(b: Int): SeedBox = SeedBox(b)
public fun isSameSeed(a: SeedBox, b: SeedBox): Boolean = (a === b)
public fun callFirstPureCalc(x: Int): Int = firstEscapedProbe!!.pureCalc(x)
public fun callFirstPureLiteral(s: String): String = firstEscapedProbe!!.pureWithLiteral(s)
public fun callFirstPureClosure(x: Int): Int = firstPureClosure!!(x)
public fun callFirstTouchGlobal(): Int = firstEscapedProbe!!.touchFailedGlobal()
public fun callFirstTouchNativeVal(): Int = firstEscapedProbe!!.touchFailedNativeVal()
public fun callFirstTouchSingleton(): Int = firstEscapedProbe!!.touchFailedSingleton()
public fun callFirstBadClosure(x: Int): Int = firstBadClosure!!(x)
public fun callLatestTouchGlobal(): Int = latestEscapedProbe!!.touchFailedGlobal()
public fun callLatestTouchNativeVal(): Int = latestEscapedProbe!!.touchFailedNativeVal()
public fun callLatestTouchSingleton(): Int = latestEscapedProbe!!.touchFailedSingleton()
)";

    const std::string modFailSrc = R"(
namespace mod_fail

import mod_reg.*

internal object LocalSingleton {
    internal val factor: Int = 77
}

public class TempGarbage(public val payload: String)

public class Stage2Escaper(public val seed: SeedBox, public val boomInStage2: Boolean) {
    init {
        if (boomInStage2) {
            val impl = FailImpl(15, seed)
            val pureClos: (Int) -> Int = { x -> x + 21 }
            val badClos: (Int) -> Int = { x -> x + NATIVE_FACTOR }
            registerEscaped(impl, badClos, pureClos)
            panic("stage2 deferred ctor boom")
        }
    }
}

public class FailImpl(private val localBias: Int, private val injectedSeed: SeedBox) : EscapedProbe {
    public override fun pureCalc(x: Int): Int = x * 10 + localBias + injectedSeed.base
    public override fun pureWithLiteral(tag: String): String = "escaped:" + tag
    public override fun touchFailedGlobal(): Int = modCounter + 1
    public override fun touchFailedNativeVal(): Int = NATIVE_FACTOR
    public override fun touchFailedSingleton(): Int = LocalSingleton.factor
}

@Native("rb.factor")
internal val NATIVE_FACTOR: Int

@Native("rb.seed_box")
internal val SEED_BOX: SeedBox

@Native("rb.stage2_esc")
internal val STAGE2_ESC: Stage2Escaper

@Native("rb.should_panic")
internal val SHOULD_PANIC: Boolean

internal var modCounter: Int = 500
internal val deadGarbage1: TempGarbage = TempGarbage("unescaped-garbage-1")
internal val deadGarbage2: Array<String> = Array<String>(16) { i -> "dead-" + i.toString() }

internal val escapeStep: Int = doEscapeAndMaybePanic()

internal fun doEscapeAndMaybePanic(): Int {
    val impl = FailImpl(9, SEED_BOX)
    val capturedVal = 33
    val pureClos: (Int) -> Int = { x -> x + capturedVal }
    val badClos: (Int) -> Int = { x -> x + modCounter + NATIVE_FACTOR + LocalSingleton.factor }
    val warmSingleton = LocalSingleton.factor
    registerEscaped(impl, badClos, pureClos)
    if (SHOULD_PANIC) {
        panic("stage3 rollback boom: " + warmSingleton.toString())
    }
    return warmSingleton
}

public fun getInjectedSeed(): SeedBox = SEED_BOX
public fun healthyEntry(x: Int): Int = x + modCounter + NATIVE_FACTOR + LocalSingleton.factor
)";

    std::filesystem::path rbDir = tmpDir / "rollback_proj";
    writeUtf8File(rbDir / "mod_reg/yaniko.module.yaml", "name: mod_reg\n");
    writeUtf8File(rbDir / "mod_reg/src/ModReg.yk", modRegSrc);
    writeUtf8File(rbDir / "mod_fail/yaniko.module.yaml", "name: mod_fail\ndependencies:\n  mod_reg:\n    path: ../mod_reg\n    api: true\n");
    writeUtf8File(rbDir / "mod_fail/src/ModFail.yk", modFailSrc);

    std::filesystem::path rbOutYkb = rbDir / "out_ykb";
    std::filesystem::path rbOutYkn = rbDir / "out_ykn";
    runCommandExpectZero("\"" + std::string(YK_YANI_EXE_PATH) + "\" build --bytecode \"" + (rbDir / "mod_fail").string() + "\" --out \"" + rbOutYkb.string() + "\"");
    runCommandExpectZero("\"" + std::string(YK_YANI_EXE_PATH) + "\" build --aot \"" + (rbDir / "mod_fail").string() + "\" --out \"" + rbOutYkn.string() + "\"");

    auto regYkb = readFileBytes((rbOutYkb / "mod_reg.ykb").string().c_str());
    auto failYkb = readFileBytes((rbOutYkb / "mod_fail.ykb").string().c_str());
    auto regYkn = readFileBytes((rbOutYkn / "mod_reg.ykn").string().c_str());
    auto failYkn = readFileBytes((rbOutYkn / "mod_fail.ykn").string().c_str());

    struct RollbackCombo {
        LoadMode regMode;
        LoadMode failMode;
        bool panicInStage2;
    };
    const RollbackCombo combos[] = {
        {LoadMode::VmBytes, LoadMode::VmBytes, false},  {LoadMode::AotFile, LoadMode::AotFile, false}, {LoadMode::AotBytes, LoadMode::AotBytes, false}, {LoadMode::AotBytes, LoadMode::VmBytes, false},
        {LoadMode::VmBytes, LoadMode::AotBytes, false}, {LoadMode::VmBytes, LoadMode::VmBytes, true},  {LoadMode::AotBytes, LoadMode::AotBytes, true},
    };

    int comboIdx = 0;
    for (const auto& cb : combos) {
        ++comboIdx;
        YkSpace* sp = yk_space_create();
        CHECK(yk_space_register_std_natives(sp) == YK_OK);
        bool needAotStd = (cb.regMode != LoadMode::VmBytes || cb.failMode != LoadMode::VmBytes);
        CHECK(yk_space_load_module_file(sp, needAotStd ? YK_STD_YKN_PATH : YK_STD_YKB_PATH, nullptr, 0u) == YK_OK);

        if (cb.regMode == LoadMode::VmBytes) {
            CHECK(yk_space_load_module(sp, regYkb.data(), regYkb.size(), nullptr, 0u) == YK_OK);
        } else if (cb.regMode == LoadMode::AotFile) {
            CHECK(yk_space_load_module_file(sp, (rbOutYkn / "mod_reg.ykn").string().c_str(), nullptr, 0u) == YK_OK);
        } else {
            CHECK(yk_space_load_module(sp, regYkn.data(), regYkn.size(), nullptr, 0u) == YK_OK);
        }

        // 在 mod_reg 中预先创建 SeedBox 对象，不加外部强根，直接存入 space 的 @Native val provider 表后立刻跑多轮 GC，验证 provider 根追踪
        int32_t seedInit = 4;
        void* seedObj = nullptr;
        CHECK(hostCall(sp, "mod_reg", "makeSeedBox", {"Int"}, "mod_reg.SeedBox", &seedInit, &seedObj) == YK_OK);
        CHECK(seedObj != nullptr);
        CHECK(yk_space_provide_ref(sp, "rb.seed_box", "mod_reg.SeedBox", seedObj) == YK_OK);
        CHECK(yk::provide_val(sp, "rb.factor", 55) == YK_OK);
        CHECK(yk::provide_construct_args(sp, "rb.stage2_esc", "mod_fail.Stage2Escaper", yk::Ref<StageSeedBoxTag>{seedObj}, cb.panicInStage2) == YK_OK);
        CHECK(yk::provide_val(sp, "rb.should_panic", !cb.panicInStage2) == YK_OK);
        yk_gc_collect(sp);
        yk_gc_collect(sp);

        std::filesystem::path attempt1File = tmpDir / ("mod_fail_attempt1_" + std::to_string(comboIdx) + ".ykn");
        std::filesystem::path attempt2File = tmpDir / ("mod_fail_attempt2_" + std::to_string(comboIdx) + ".ykn");
        if (cb.failMode == LoadMode::AotFile) {
            std::filesystem::copy_file(rbOutYkn / "mod_fail.ykn", attempt1File, std::filesystem::copy_options::overwrite_existing);
            std::filesystem::copy_file(rbOutYkn / "mod_fail.ykn", attempt2File, std::filesystem::copy_options::overwrite_existing);
        }

        auto loadFailAttempt = [&](int attempt) -> YkStatus {
            if (cb.failMode == LoadMode::VmBytes) {
                return yk_space_load_module(sp, failYkb.data(), failYkb.size(), nullptr, 0u);
            }
            if (cb.failMode == LoadMode::AotFile) {
                const auto& p = (attempt == 1) ? attempt1File : attempt2File;
                return yk_space_load_module_file(sp, p.string().c_str(), nullptr, 0u);
            }
            return yk_space_load_module(sp, failYkn.data(), failYkn.size(), nullptr, 0u);
        };

        // 第一次加载 mod_fail：逃逸对象与闭包进 mod_reg 后在 Stage ② 或 Stage ③ 触发 panic
        CHECK(loadFailAttempt(1) == YK_ERR_PANIC);
        std::string loadErr = yk_space_last_error(sp);
        CHECK(loadErr.find(cb.panicInStage2 ? "stage2 deferred ctor boom" : "stage3 rollback boom: 77") != std::string::npos);

        // 逻辑回滚验证：活跃模块表中不得找到 mod_fail 的导出函数或构造契约
        int32_t dummy = 0;
        int32_t ten = 10;
        CHECK(hostCall(sp, "mod_fail", "healthyEntry", {"Int"}, "Int", &ten, &dummy) == YK_ERR_NOT_FOUND);
        void* dummyObj = nullptr;
        void* dummyStrArg = nullptr;
        const char* strSig[1] = {"String"};
        CHECK(yk_space_construct(sp, "mod_fail.TempGarbage", 1u, strSig, &dummyStrArg, &dummyObj) == YK_ERR_NOT_FOUND);

        // 若为文件装载 AOT，此时退役映像仍被空间钉住以保护逃逸对象的 YkTypeDesc 与代码段（在 Windows 下该 DLL 尚不可被 DeleteFileW 删除）
        if (cb.failMode == LoadMode::AotFile) {
            CHECK(DeleteFileW(attempt1File.wstring().c_str()) == FALSE);
        }

        // 连续强制 5 轮 GC：逃逸的 FailImpl 与两个闭包在被扫描时绝不可发生 YkTypeDesc / 代码段 UAF
        for (int round = 0; round < 5; ++round) {
            yk_gc_collect(sp);
        }

        // D9：失败来源的对象与闭包仍可安全保活与扫描，但即使成员或闭包体不访问模块状态也永久失去执行资格
        int32_t pureRes = 0;
        int32_t six = 6;
        CHECK(hostCall(sp, "mod_reg", "callFirstPureCalc", {"Int"}, "Int", &six, &pureRes) == YK_ERR_PANIC);
        CHECK(std::string(yk_space_last_error(sp)).find("failed module 'mod_fail'") != std::string::npos);

        YkString* tagIn = yk_string_new(sp, "alive", 5u);
        yk_root_add(sp, tagIn);
        YkString* litOut = nullptr;
        CHECK(hostCall(sp, "mod_reg", "callFirstPureLiteral", {"String"}, "String", &tagIn, &litOut) == YK_ERR_PANIC);
        CHECK(std::string(yk_space_last_error(sp)).find("failed module 'mod_fail'") != std::string::npos);
        yk_root_remove(sp, tagIn);

        int32_t pureClosRes = 0;
        CHECK(hostCall(sp, "mod_reg", "callFirstPureClosure", {"Int"}, "Int", &ten, &pureClosRes) == YK_ERR_PANIC);
        CHECK(std::string(yk_space_last_error(sp)).find("failed module 'mod_fail'") != std::string::npos);

        // 任何经逃逸对象或逃逸闭包访问退役失败模块 mod_fail 顶层变量、@Native val 或单例的操作均须确定性触发 panic
        for (const char* badFn : {"callFirstTouchGlobal", "callFirstTouchNativeVal", "callFirstTouchSingleton"}) {
            CHECK(hostCall0(sp, "mod_reg", badFn, "Int", &dummy) == YK_ERR_PANIC);
            CHECK(std::string(yk_space_last_error(sp)).find("failed module 'mod_fail'") != std::string::npos);
        }
        CHECK(hostCall(sp, "mod_reg", "callFirstBadClosure", {"Int"}, "Int", &ten, &dummy) == YK_ERR_PANIC);
        CHECK(std::string(yk_space_last_error(sp)).find("failed module 'mod_fail'") != std::string::npos);

        // 修复注入条件后在同一空间重新装载 mod_fail：新实例必须成功装载并正常工作，且旧逃逸对象依旧绑定退役失败态
        CHECK(yk::provide_val(sp, "rb.factor", 88) == YK_OK);
        CHECK(yk::provide_construct_args(sp, "rb.stage2_esc", "mod_fail.Stage2Escaper", yk::Ref<StageSeedBoxTag>{seedObj}, false) == YK_OK);
        CHECK(yk::provide_val(sp, "rb.should_panic", false) == YK_OK);
        CHECK(loadFailAttempt(2) == YK_OK);

        yk_gc_collect(sp);
        yk_gc_collect(sp);

        // 验证直接注入的引用对象保持 === 指针同一性
        void* gotSeed = nullptr;
        CHECK(hostCall0(sp, "mod_fail", "getInjectedSeed", "mod_reg.SeedBox", &gotSeed) == YK_OK);
        CHECK(gotSeed == seedObj);

        int32_t healthyOut = 0;
        CHECK(hostCall(sp, "mod_fail", "healthyEntry", {"Int"}, "Int", &ten, &healthyOut) == YK_OK);
        CHECK(healthyOut == 10 + 500 + 88 + 77);

        int32_t latestGlobal = 0;
        int32_t latestNative = 0;
        int32_t latestSingle = 0;
        CHECK(hostCall0(sp, "mod_reg", "callLatestTouchGlobal", "Int", &latestGlobal) == YK_OK);
        CHECK(hostCall0(sp, "mod_reg", "callLatestTouchNativeVal", "Int", &latestNative) == YK_OK);
        CHECK(hostCall0(sp, "mod_reg", "callLatestTouchSingleton", "Int", &latestSingle) == YK_OK);
        CHECK(latestGlobal == 501 && latestNative == 88 && latestSingle == 77);

        // 旧退役加载产生的逃逸对象/闭包依然保持永久失败拦截，不被新加载实例“洗白”
        CHECK(hostCall0(sp, "mod_reg", "callFirstTouchGlobal", "Int", &dummy) == YK_ERR_PANIC);
        CHECK(hostCall(sp, "mod_reg", "callFirstBadClosure", {"Int"}, "Int", &ten, &dummy) == YK_ERR_PANIC);
        CHECK(hostCall(sp, "mod_reg", "callFirstPureCalc", {"Int"}, "Int", &six, &pureRes) == YK_ERR_PANIC);
        CHECK(hostCall(sp, "mod_reg", "callFirstPureClosure", {"Int"}, "Int", &ten, &pureClosRes) == YK_ERR_PANIC);

        yk_space_destroy(sp);

        // 空间销毁后，退役与活跃的 AOT .ykn 映像均须已通过 FreeLibrary 彻底释放（临时 DLL 文件可立即删除）
        if (cb.failMode == LoadMode::AotFile) {
            CHECK(DeleteFileW(attempt1File.wstring().c_str()) != FALSE);
            CHECK(DeleteFileW(attempt2File.wstring().c_str()) != FALSE);
        }
    }

    std::filesystem::remove_all(tmpDir, ec);
}

struct ResourcePodVec2 {
    static constexpr const char* yk_type_name = "resource_mod.PodVec2";
    float x = 0.0f;
    float y = 0.0f;
};

struct ResourceTexNative {
    int32_t width = 0;
    int32_t height = 0;
    int* releaseCounter = nullptr;
};

struct ResourceFontNative {
    int32_t ptSize = 0;
};

struct ResourceTrackNative {
    int32_t marker = 0;
    int* destroyCounter = nullptr;
};

static int* g_resourceTexReleasesPtr = nullptr;
static int* g_resourceTrackDestroysPtr = nullptr;

YkNativeHandle* resourceNativeOpenTex(YkSpace* sp, int32_t w, int32_t h) {
    auto* tex = new ResourceTexNative{w, h, g_resourceTexReleasesPtr};
    YkFinalizerFn fin = +[](void* ptr) noexcept {
        auto* t = static_cast<ResourceTexNative*>(ptr);
        if (t != nullptr) {
            if (t->releaseCounter != nullptr) {
                ++(*t->releaseCounter);
            }
            delete t;
        }
    };
    return yk::make_native_handle(sp, tex, fin);
}

int32_t resourceNativeTexArea(YkSpace* sp, YkNativeHandle* h) {
    auto* tex = yk::get_native_handle<ResourceTexNative>(sp, h);
    return (tex != nullptr) ? (tex->width * tex->height) : -1;
}

bool resourceNativeCloseTex(YkSpace* sp, YkNativeHandle* h) {
    auto* tex = yk::take_native_handle<ResourceTexNative>(sp, h);
    if (tex == nullptr) {
        return false;
    }
    if (tex->releaseCounter != nullptr) {
        ++(*tex->releaseCounter);
    }
    delete tex;
    return true;
}

YkNativeHandle* resourceNativeAllocTracker(YkSpace* sp, int32_t marker) {
    auto* tr = new ResourceTrackNative{marker, g_resourceTrackDestroysPtr};
    YkFinalizerFn fin = +[](void* ptr) noexcept {
        auto* p = static_cast<ResourceTrackNative*>(ptr);
        if (p != nullptr) {
            if (p->destroyCounter != nullptr) {
                ++(*p->destroyCounter);
            }
            delete p;
        }
    };
    return yk::make_native_handle(sp, tr, fin);
}

int32_t resourceNativeReadTracker(YkSpace* sp, YkNativeHandle* h) {
    auto* tr = yk::get_native_handle<ResourceTrackNative>(sp, h);
    return (tr != nullptr) ? tr->marker : -1;
}

void runNativeHandleArrayRootCopyClosureTests() {
    std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / ("yk_resource_host_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir);

    const std::string resourceSrc = R"(
namespace resource_mod

@Native("resource.tex_open")
internal fun nativeTexOpen(w: Int, h: Int): NativeHandle

@Native("resource.tex_area")
internal fun nativeTexArea(h: NativeHandle): Int

@Native("resource.tex_close")
internal fun nativeTexClose(h: NativeHandle): Boolean

@Native("resource.track_alloc")
internal fun nativeTrackAlloc(marker: Int): NativeHandle

@Native("resource.track_read")
internal fun nativeTrackRead(h: NativeHandle): Int

public class Texture : AutoCloseable {
    private val _h: NativeHandle

    internal constructor(h: NativeHandle) {
        _h = h
    }

    public fun area(): Int = nativeTexArea(_h)
    public fun handle(): NativeHandle = _h
    public override fun close() {
        nativeTexClose(_h)
    }
}

public class TrackedObj(public val label: String, private val _tracker: NativeHandle) {
    public fun marker(): Int = nativeTrackRead(_tracker)
}

public struct PodVec2(public var x: Float, public var y: Float)

public struct RefComposite(public val title: String, public val item: TrackedObj, public val score: Int)

public enum CompositeEvent {
    Idle,
    Payload(label: String, item: TrackedObj),
    Numeric(code: Int)
}

public struct CopyNested(public val tag: String, public val bytes: Array<UByte>, public val count: Int)

public enum CopyPacket {
    Empty,
    Data(header: String, nested: CopyNested, weights: Array<Float>)
}

public class HostWindow(public val id: Int, private val _tracker: NativeHandle, public var onEvent: ((Int) -> Int)? = null) {
    public fun marker(): Int = nativeTrackRead(_tracker)
}

internal var globalPinnedTexture: Texture? = null
internal var storedHostCallbacks: ArrayList<(Int) -> Int> = ArrayList<(Int) -> Int>()

public fun openTexture(w: Int, h: Int): Texture = Texture(nativeTexOpen(w, h))

public fun useAndCloseTexture(w: Int, h: Int): Int {
    val t = openTexture(w, h)
    val res = t.use { inner ->
        inner.area() + 1
    }
    // 关闭后再次借用读取必须得到 -1，且再次显式 close() 为幂等空操作
    val afterClose = t.area()
    t.close()
    return res * 10 + (if (afterClose == -1) 7 else 0)
}

public fun dropUnclosedTexture(w: Int, h: Int): Int {
    val t = openTexture(w, h)
    return t.area()
}

public fun installGlobalTexture(w: Int, h: Int): Int {
    val t = openTexture(w, h)
    globalPinnedTexture = t
    return t.area()
}

public fun checkNativeHandleAnyRefOps(h1: NativeHandle, h2: NativeHandle): Boolean {
    val a1: AnyRef = h1
    val a2: AnyRef = h2
    val opt: NativeHandle? = h1
    val optNull: NativeHandle? = null
    if (!(a1 is NativeHandle) || (optNull is NativeHandle)) {
        return false
    }
    val castBack = a1 as NativeHandle
    if (castBack !== h1 || castBack != h1 || h1 == h2 || h1 === h2 || a1 == a2 || !(a1 == h1) || opt != h1 || optNull == h1) {
        return false
    }
    val s1 = h1.toString()
    if (s1.length <= 13 || s1.encodeToUtf8().decodeToUtf8(0, 13) != "NativeHandle@" || s1 != a1.toString() || h1.hashCode() != a1.hashCode()) {
        return false
    }
    val list = ArrayList<NativeHandle>()
    list.add(h1)
    list.add(h2)
    return list.size == 2 && list[0] === h1 && list[1] == h2
}

public fun inspectByteArray(arr: Array<UByte>): Int {
    val asList: List<UByte> = arr
    var total = asList.size * 1000
    for (b in arr) {
        total += b.toInt()
    }
    if (arr.size >= 2) {
        arr[1] = (arr[1].toInt() + 7).toUByte()
    }
    return total
}

public fun inspectFloatArray(arr: Array<Float>): Float {
    val asList: List<Float> = arr
    var acc = 0.0f
    for (v in asList) {
        acc += v
    }
    if (arr.size > 0) {
        arr[0] = arr[0] + 10.5f
    }
    return acc
}

public fun inspectPodVecArray(arr: Array<PodVec2>): Float {
    val asList: List<PodVec2> = arr
    var acc = 0.0f
    for (p in arr) {
        acc += p.x + p.y
    }
    if (asList.size > 1) {
        arr[1] = PodVec2(arr[1].x * 2.0f, arr[1].y * 3.0f)
    }
    return acc
}

public fun makeStringArray(): Array<String> = arrayOf("alpha", "beta")

public fun makeRefComposite(title: String, marker: Int, score: Int): RefComposite {
    return RefComposite(title, TrackedObj(title + "_obj", nativeTrackAlloc(marker)), score)
}

public fun readRefComposite(rc: RefComposite): String {
    return rc.title + ":" + rc.item.label + ":" + rc.item.marker().toString() + ":" + rc.score.toString()
}

public fun makeCompositeEvent(label: String, marker: Int): CompositeEvent {
    return CompositeEvent.Payload(label, TrackedObj(label + "_ev", nativeTrackAlloc(marker)))
}

public fun readCompositeEvent(ev: CompositeEvent): String {
    return when (ev) {
        is CompositeEvent.Idle -> "idle"
        is CompositeEvent.Payload -> ev.label + ":" + ev.item.label + ":" + ev.item.marker().toString()
        is CompositeEvent.Numeric -> "num:" + ev.code.toString()
    }
}

public fun makeCopyPacket(hdr: String, b0: Int, b1: Int, w0: Float, w1: Float): CopyPacket {
    val bytes = Array<UByte>(2) { i -> if (i == 0) b0.toUByte() else b1.toUByte() }
    val weights = Array<Float>(2) { i -> if (i == 0) w0 else w1 }
    return CopyPacket.Data(hdr, CopyNested(hdr + "_nested", bytes, 77), weights)
}

public fun verifyCopyPacket(pkt: CopyPacket): String {
    return when (pkt) {
        is CopyPacket.Empty -> "empty"
        is CopyPacket.Data -> {
            val bsum = pkt.nested.bytes[0].toInt() + pkt.nested.bytes[1].toInt()
            val wsum = ((pkt.weights[0] + pkt.weights[1]) * 10.0f).toInt()
            pkt.header + "|" + pkt.nested.tag + "|" + pkt.nested.count.toString() + "|" + bsum.toString() + "|" + wsum.toString()
        }
    }
}

public fun registerHostCallback(cb: (Int) -> Int): Int {
    storedHostCallbacks.add(cb)
    return storedHostCallbacks.size
}

public fun clearHostCallbacks() {
    storedHostCallbacks = ArrayList<(Int) -> Int>()
}

public fun runAllHostCallbacks(x: Int): Int {
    var sum = 0
    for (cb in storedHostCallbacks) {
        sum += cb(x)
    }
    return sum
}

public fun createHostWindow(id: Int, marker: Int): HostWindow {
    return HostWindow(id, nativeTrackAlloc(marker), null)
}

public fun dispatchWindowEvent(w: HostWindow, ev: Int): Int {
    val cb = w.onEvent
    return cb?.invoke(ev) ?: -1
}

public fun addSimple(a: Int, b: Int): Int = a + b
)";

    auto resourceBc = compileInlineSourceToBytecode("resource_mod", resourceSrc);
    std::filesystem::path resourceYknPath = buildInlineSourceToYkn(tmpDir / "resource_single", "resource_mod", resourceSrc);
    auto resourceYknBytes = readFileBytes(resourceYknPath.string().c_str());

    auto setupResourceSpace = [&](LoadMode mode, int* texRelCounter, int* trackDestroyCounter) -> YkSpace* {
        g_resourceTexReleasesPtr = texRelCounter;
        g_resourceTrackDestroysPtr = trackDestroyCounter;
        YkSpace* sp = yk_space_create();
        CHECK(sp != nullptr);
        CHECK(yk_space_get_external_enabled(sp) == 0);
        CHECK(yk_space_register_std_natives(sp) == YK_OK);
        CHECK(yk::StructBinder<ResourcePodVec2>(sp, "resource_mod.PodVec2").field("x", &ResourcePodVec2::x, offsetof(ResourcePodVec2, x)).field("y", &ResourcePodVec2::y, offsetof(ResourcePodVec2, y)).bind() == YK_OK);
        CHECK(yk::bind_native<&resourceNativeOpenTex>(sp, "resource.tex_open") == YK_OK);
        CHECK(yk::bind_native<&resourceNativeTexArea>(sp, "resource.tex_area") == YK_OK);
        CHECK(yk::bind_native<&resourceNativeCloseTex>(sp, "resource.tex_close") == YK_OK);
        CHECK(yk::bind_native<&resourceNativeAllocTracker>(sp, "resource.track_alloc") == YK_OK);
        CHECK(yk::bind_native<&resourceNativeReadTracker>(sp, "resource.track_read") == YK_OK);
        CHECK(yk_space_load_module_file(sp, mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
        if (mode == LoadMode::VmBytes) {
            CHECK(yk_space_load_module(sp, resourceBc.data(), resourceBc.size(), nullptr, 0u) == YK_OK);
        } else if (mode == LoadMode::AotFile) {
            CHECK(yk_space_load_module_file(sp, resourceYknPath.string().c_str(), nullptr, 0u) == YK_OK);
        } else {
            CHECK(yk_space_load_module(sp, resourceYknBytes.data(), resourceYknBytes.size(), nullptr, 0u) == YK_OK);
        }
        return sp;
    };

    const LoadMode allModes[3] = {LoadMode::VmBytes, LoadMode::AotFile, LoadMode::AotBytes};
    for (LoadMode mode : allModes) {
        int texReleases = 0;
        int trackDestroys = 0;
        YkSpace* sp = setupResourceSpace(mode, &texReleases, &trackDestroys);

        // 1. NativeHandle + AutoCloseable 唯一释放权（external_enabled == 0）
        struct {
            int32_t w;
            int32_t h;
        } wh1 = {4, 5};
        int32_t useOut = 0;
        CHECK(hostCall(sp, "resource_mod", "useAndCloseTexture", {"Int", "Int"}, "Int", &wh1, &useOut) == YK_OK);
        CHECK(useOut == ((20 + 1) * 10 + 7));
        CHECK(texReleases == 1);
        yk_gc_collect(sp);
        CHECK(texReleases == 1);

        // 未显式 close 的 Texture 被丢弃后由 yk_gc_collect Finalizer 释放一次
        struct {
            int32_t w;
            int32_t h;
        } wh2 = {3, 6};
        int32_t dropArea = 0;
        CHECK(hostCall(sp, "resource_mod", "dropUnclosedTexture", {"Int", "Int"}, "Int", &wh2, &dropArea) == YK_OK);
        CHECK(dropArea == 18);
        yk_gc_collect(sp);
        CHECK(texReleases == 2);

        // 保存在顶层全局变量中的未关闭 Texture 在 GC 期间存活，随 yk_space_destroy 兜底 Finalizer 释放一次
        struct {
            int32_t w;
            int32_t h;
        } wh3 = {7, 8};
        int32_t globalArea = 0;
        CHECK(hostCall(sp, "resource_mod", "installGlobalTexture", {"Int", "Int"}, "Int", &wh3, &globalArea) == YK_OK);
        CHECK(globalArea == 56);
        yk_gc_collect(sp);
        CHECK(texReleases == 2);

        // 错误 type_tag 拦截（防止 Font 与 Texture 混用）及 AnyRef 完整多态语义
        ResourceFontNative font1{14};
        ResourceFontNative font2{18};
        YkNativeHandle* fh1 = yk::make_native_handle(sp, &font1, nullptr);
        yk::Rooted<YkNativeHandle*> rootedFh1(sp, fh1);
        YkNativeHandle* fh2 = yk::make_native_handle(sp, &font2, nullptr);
        yk::Rooted<YkNativeHandle*> rootedFh2(sp, fh2);
        CHECK(yk_native_handle_new(sp, 0ULL, &font1, nullptr) == nullptr);
        {
            ResourceTexNative* wrongTag = nullptr;
            CHECK(yk::get_native_handle<ResourceTexNative>(sp, fh1, wrongTag) == YK_ERR_INVALID_ARG && wrongTag == nullptr);
            CHECK(yk::take_native_handle<ResourceTexNative>(sp, fh1, wrongTag) == YK_ERR_INVALID_ARG && wrongTag == nullptr);
        }
        CHECK(yk::get_native_handle<ResourceFontNative>(sp, fh1) == &font1);
        struct {
            YkNativeHandle* h1;
            YkNativeHandle* h2;
        } nhPair = {fh1, fh2};
        uint8_t nhOk = 0u;
        CHECK(hostCall(sp, "resource_mod", "checkNativeHandleAnyRefOps", {"NativeHandle", "NativeHandle"}, "Boolean", &nhPair, &nhOk) == YK_OK);
        CHECK(nhOk == 1u);
        CHECK(yk::take_native_handle<ResourceFontNative>(sp, fh1) == &font1);
        CHECK(yk::get_native_handle<ResourceFontNative>(sp, fh1) == nullptr);
        CHECK(yk::take_native_handle<ResourceFontNative>(sp, fh1) == nullptr);
        rootedFh1.reset();
        rootedFh2.reset();

        // 2. 纯值 Array<UByte>、Array<Float>、Array<PodVec2> 创建、List<T> 上行转型、零拷贝读写及引用数组拒绝
        const uint8_t initBytes[5] = {1u, 2u, 3u, 4u, 5u};
        YkArray* byteArr = yk_byte_array_new(sp, initBytes, 5);
        CHECK(byteArr != nullptr && yk_array_len(byteArr) == 5);
        CHECK(yk_byte_array_new(sp, nullptr, -1) == nullptr);
        yk::Rooted<YkArray*> rootedBytes(sp, byteArr);
        int32_t byteRes = 0;
        CHECK(hostCall(sp, "resource_mod", "inspectByteArray", {"Array<UByte>"}, "Int", &byteArr, &byteRes) == YK_OK);
        CHECK(byteRes == 5015);
        auto roBytes = yk::array_span_ro<uint8_t>(sp, byteArr);
        CHECK(roBytes.size() == 5u && roBytes[1] == 9u);
        auto mutBytes = yk::array_span_mut<uint8_t>(sp, byteArr);
        CHECK(mutBytes.size() == 5u);
        mutBytes[4] = 100u;
        CHECK(hostCall(sp, "resource_mod", "inspectByteArray", {"Array<UByte>"}, "Int", &byteArr, &byteRes) == YK_OK);
        CHECK(byteRes == (5000 + 1 + 9 + 3 + 4 + 100));
        CHECK(yk_array_data_ro(sp, byteArr, "Float", nullptr) == nullptr);
        rootedBytes.reset();

        const float initFloats[3] = {1.5f, 2.5f, 3.0f};
        yk::ArrayRef<float> floatArr{};
        CHECK(yk::make_value_array<float>(sp, initFloats, floatArr) == YK_OK);
        yk::Rooted<yk::ArrayRef<float>> rootedFloats(sp, floatArr);
        float floatSum = 0.0f;
        CHECK(hostCall(sp, "resource_mod", "inspectFloatArray", {"Array<Float>"}, "Float", &floatArr.ptr, &floatSum) == YK_OK);
        CHECK(floatSum == 7.0f);
        auto roFloats = yk::array_span_ro<float>(sp, floatArr.ptr);
        CHECK(roFloats.size() == 3u && roFloats[0] == 12.0f);
        rootedFloats.reset();

        const ResourcePodVec2 initVecs[2] = {{1.0f, 2.0f}, {3.0f, 4.0f}};
        yk::ArrayRef<ResourcePodVec2> vecArr{};
        CHECK(yk::make_value_array<ResourcePodVec2>(sp, initVecs, vecArr) == YK_OK);
        yk::Rooted<yk::ArrayRef<ResourcePodVec2>> rootedVecs(sp, vecArr);
        float vecSum = 0.0f;
        CHECK(hostCall(sp, "resource_mod", "inspectPodVecArray", {"Array<resource_mod.PodVec2>"}, "Float", &vecArr.ptr, &vecSum) == YK_OK);
        CHECK(vecSum == 10.0f);
        auto mutVecs = yk::array_span_mut<ResourcePodVec2>(sp, vecArr.ptr);
        CHECK(mutVecs.size() == 2u && mutVecs[1].x == 6.0f && mutVecs[1].y == 12.0f);
        mutVecs[0].x = 50.0f;
        CHECK(hostCall(sp, "resource_mod", "inspectPodVecArray", {"Array<resource_mod.PodVec2>"}, "Float", &vecArr.ptr, &vecSum) == YK_OK);
        CHECK(vecSum == (50.0f + 2.0f + 6.0f + 12.0f));
        rootedVecs.reset();

        // 对 String / AnyRef / NativeHandle / class / 含 GC 引用 struct 请求裸值数组或可写裸指针必须被拒绝
        YkArray* badArr = nullptr;
        CHECK(yk_array_new_values(sp, "String", 2, nullptr, &badArr) == YK_ERR_DENIED);
        CHECK(yk_array_new_values(sp, "AnyRef", 2, nullptr, &badArr) == YK_ERR_DENIED);
        CHECK(yk_array_new_values(sp, "NativeHandle", 2, nullptr, &badArr) == YK_ERR_DENIED);
        CHECK(yk_array_new_values(sp, "resource_mod.TrackedObj", 2, nullptr, &badArr) == YK_ERR_DENIED);
        CHECK(yk_array_new_values(sp, "resource_mod.RefComposite", 2, nullptr, &badArr) == YK_ERR_DENIED);
        YkArray* strArrFromYk = nullptr;
        CHECK(hostCall0(sp, "resource_mod", "makeStringArray", "Array<String>", &strArrFromYk) == YK_OK);
        CHECK(strArrFromYk != nullptr && yk_array_len(strArrFromYk) == 2);
        yk::Rooted<YkArray*> rootedStrArr(sp, strArrFromYk);
        CHECK(yk_array_data_ro(sp, strArrFromYk, "String", nullptr) == nullptr);
        CHECK(yk_array_data_mut(sp, strArrFromYk, "String", nullptr) == nullptr);
        CHECK(yk_array_data_mut(sp, strArrFromYk, "UByte", nullptr) == nullptr);
        rootedStrArr.reset();

        // 3. YkValueRoot 保活含嵌套 String + class 的 public struct 与 public enum（开启 GC stress 多轮回收后存活，销毁后彻底释放）
        alignas(16) uint8_t rcBuf[256] = {};
        alignas(16) uint8_t evBuf[256] = {};

        int beforeTrack = trackDestroys;
        {
            YkString* sTitle = yk_string_from_cstr(sp, "RootStruct");
            yk::Rooted<YkString*> rTitle(sp, sTitle);
            struct {
                YkString* title;
                int32_t marker;
                int32_t score;
            } makeRcArgs = {sTitle, 111, 42};
            CHECK(hostCall(sp, "resource_mod", "makeRefComposite", {"String", "Int", "Int"}, "resource_mod.RefComposite", &makeRcArgs, rcBuf) == YK_OK);
            rTitle.reset();
        }
        YkValueRoot* rcRoot = nullptr;
        CHECK(yk_value_root_create(sp, "resource_mod.RefComposite", rcBuf, &rcRoot) == YK_OK);
        std::memset(rcBuf, 0, sizeof(rcBuf));

        {
            YkString* sEv = yk_string_from_cstr(sp, "RootEnum");
            yk::Rooted<YkString*> rEv(sp, sEv);
            struct {
                YkString* label;
                int32_t marker;
            } makeEvArgs = {sEv, 222};
            CHECK(hostCall(sp, "resource_mod", "makeCompositeEvent", {"String", "Int"}, "resource_mod.CompositeEvent", &makeEvArgs, evBuf) == YK_OK);
            rEv.reset();
        }
        YkValueRoot* evRoot = nullptr;
        CHECK(yk_value_root_create(sp, "resource_mod.CompositeEvent", evBuf, &evRoot) == YK_OK);
        std::memset(evBuf, 0, sizeof(evBuf));

        yk_space_set_gc_stress(sp, 1);
        for (int round = 0; round < 5; ++round) {
            (void)yk_string_from_cstr(sp, "churn_garbage_during_stress");
            yk_gc_collect(sp);
        }
        // YkValueRoot 保护下的两个 TrackedObj 均须存活
        CHECK(trackDestroys == beforeTrack);

        YkString* rcReadOut = nullptr;
        CHECK(hostCall(sp, "resource_mod", "readRefComposite", {"resource_mod.RefComposite"}, "String", const_cast<void*>(yk_value_root_get(rcRoot)), &rcReadOut) == YK_OK);
        CHECK(std::string(yk_string_data(rcReadOut), yk_string_len(rcReadOut)) == "RootStruct:RootStruct_obj:111:42");

        YkString* evReadOut = nullptr;
        CHECK(hostCall(sp, "resource_mod", "readCompositeEvent", {"resource_mod.CompositeEvent"}, "String", const_cast<void*>(yk_value_root_get(evRoot)), &evReadOut) == YK_OK);
        CHECK(std::string(yk_string_data(evReadOut), yk_string_len(evReadOut)) == "RootEnum:RootEnum_ev:222");

        // 使用 yk_value_root_set 覆写新复合值后，旧复合值内部对象在下轮 GC 中立即释放，新对象继续保活
        {
            alignas(16) uint8_t rcBuf2[256] = {};
            YkString* sTitle2 = yk_string_from_cstr(sp, "UpdatedStruct");
            yk::Rooted<YkString*> rTitle2(sp, sTitle2);
            struct {
                YkString* title;
                int32_t marker;
                int32_t score;
            } makeRcArgs2 = {sTitle2, 333, 99};
            CHECK(hostCall(sp, "resource_mod", "makeRefComposite", {"String", "Int", "Int"}, "resource_mod.RefComposite", &makeRcArgs2, rcBuf2) == YK_OK);
            rTitle2.reset();
            CHECK(yk_value_root_set(rcRoot, rcBuf2) == YK_OK);
        }
        yk_gc_collect(sp);
        CHECK(trackDestroys == beforeTrack + 1);
        CHECK(hostCall(sp, "resource_mod", "readRefComposite", {"resource_mod.RefComposite"}, "String", const_cast<void*>(yk_value_root_get(rcRoot)), &rcReadOut) == YK_OK);
        CHECK(std::string(yk_string_data(rcReadOut), yk_string_len(rcReadOut)) == "UpdatedStruct:UpdatedStruct_obj:333:99");

        yk_value_root_destroy(rcRoot);
        yk_value_root_destroy(evRoot);
        yk_gc_collect(sp);
        CHECK(trackDestroys == beforeTrack + 3);
        yk_space_set_gc_stress(sp, 0);

        // 4. yk_space_copy_value 跨空间深拷贝（开启 GC stress，销毁 spaceA 后 spaceB 副本 100% 独立有效）及引用类型确定性拒绝
        {
            int texRelA = 0;
            int trackA = 0;
            int texRelB = 0;
            int trackB = 0;
            YkSpace* spA = setupResourceSpace(mode, &texRelA, &trackA);
            YkSpace* spB = setupResourceSpace(mode, &texRelB, &trackB);
            yk_space_set_gc_stress(spB, 1);

            alignas(16) uint8_t pktA[256] = {};
            alignas(16) uint8_t pktB[256] = {};

            YkString* hdrA = yk_string_from_cstr(spA, "CrossPacket");
            yk::Rooted<YkString*> rHdrA(spA, hdrA);
            struct {
                YkString* hdr;
                int32_t b0;
                int32_t b1;
                float w0;
                float w1;
            } pktArgs = {hdrA, 12, 34, 1.5f, 2.25f};
            CHECK(hostCall(spA, "resource_mod", "makeCopyPacket", {"String", "Int", "Int", "Float", "Float"}, "resource_mod.CopyPacket", &pktArgs, pktA) == YK_OK);
            YkValueRoot* pktRootA = nullptr;
            CHECK(yk_value_root_create(spA, "resource_mod.CopyPacket", pktA, &pktRootA) == YK_OK);
            rHdrA.reset();

            CHECK(yk_space_copy_value(spA, spB, "resource_mod.CopyPacket", yk_value_root_get(pktRootA), pktB) == YK_OK);
            YkValueRoot* pktRootB = nullptr;
            CHECK(yk_value_root_create(spB, "resource_mod.CopyPacket", pktB, &pktRootB) == YK_OK);

            // 验证 class / YkClosure / NativeHandle / AnyRef / 含 class 字段的 struct 与 enum 被确定性拒绝
            void* nullPtr = nullptr;
            void* outPtr = nullptr;
            CHECK(yk_space_copy_value(spA, spB, "resource_mod.Texture?", &nullPtr, &outPtr) == YK_ERR_DENIED);
            CHECK(yk_space_copy_value(spA, spB, "(Fn(Int)->Int)?", &nullPtr, &outPtr) == YK_ERR_DENIED);
            CHECK(yk_space_copy_value(spA, spB, "NativeHandle?", &nullPtr, &outPtr) == YK_ERR_DENIED);
            CHECK(yk_space_copy_value(spA, spB, "AnyRef?", &nullPtr, &outPtr) == YK_ERR_DENIED);
            CHECK(yk_space_copy_value(spA, spB, "resource_mod.RefComposite", pktA, pktB) == YK_ERR_DENIED);
            CHECK(yk_space_copy_value(spA, spB, "resource_mod.CompositeEvent", pktA, pktB) == YK_ERR_DENIED);

            // 彻底销毁 spA 后，在 spB 开启 GC stress 连续回收并验证深拷贝副本完全独立有效
            yk_value_root_destroy(pktRootA);
            yk_space_destroy(spA);

            for (int r = 0; r < 4; ++r) {
                (void)yk_string_from_cstr(spB, "stress_after_src_destroyed");
                yk_gc_collect(spB);
            }
            YkString* verifyOut = nullptr;
            CHECK(hostCall(spB, "resource_mod", "verifyCopyPacket", {"resource_mod.CopyPacket"}, "String", const_cast<void*>(yk_value_root_get(pktRootB)), &verifyOut) == YK_OK);
            CHECK(std::string(yk_string_data(verifyOut), yk_string_len(verifyOut)) == "CrossPacket|CrossPacket_nested|77|46|37");

            yk_value_root_destroy(pktRootB);
            yk_space_destroy(spB);
            g_resourceTexReleasesPtr = &texReleases;
            g_resourceTrackDestroysPtr = &trackDestroys;
        }

        // 5. yk_space_pin_current_thread：空闲时阻止工作线程进入与解绑，主线程解绑后恢复跨线程迁移
        {
            CHECK(yk_space_get_pinned_thread_id(sp) == 0u);
            CHECK(yk_space_pin_current_thread(sp) == YK_OK);
            uint32_t mainTid = static_cast<uint32_t>(GetCurrentThreadId());
            CHECK(yk_space_get_pinned_thread_id(sp) == mainTid);

            YkStatus workerCallSt = YK_OK;
            YkStatus workerUnpinSt = YK_OK;
            std::string workerErr;
            const std::string errBeforeWorker = yk_space_last_error(sp);
            std::thread blockedWorker([&]() {
                struct {
                    int32_t a;
                    int32_t b;
                } args = {10, 20};
                int32_t sum = 0;
                workerCallSt = hostCall(sp, "resource_mod", "addSimple", {"Int", "Int"}, "Int", &args, &sum);
                workerErr = yk_space_last_error(sp);
                workerUnpinSt = yk_space_unpin_thread(sp);
            });
            blockedWorker.join();
            CHECK(workerCallSt == YK_ERR_DENIED);
            CHECK(workerUnpinSt == YK_ERR_DENIED);
            // R08：工作线程只收到固定的拒绝信息，不借用或改写所属线程的错误缓冲
            CHECK(workerErr == "YaniKo host operation denied");
            CHECK(std::string(yk_space_last_error(sp)) == errBeforeWorker);

            CHECK(yk_space_unpin_thread(sp) == YK_OK);
            CHECK(yk_space_get_pinned_thread_id(sp) == 0u);

            YkStatus migratedSt = YK_ERR_DENIED;
            int32_t migratedSum = 0;
            std::thread migratedWorker([&]() {
                struct {
                    int32_t a;
                    int32_t b;
                } args = {19, 23};
                migratedSt = hostCall(sp, "resource_mod", "addSimple", {"Int", "Int"}, "Int", &args, &migratedSum);
            });
            migratedWorker.join();
            CHECK(migratedSt == YK_OK && migratedSum == 42);
        }

        // 6. yk_closure_from_host / make_host_closure：有状态集合存储调用、双向引用环回收与 C++ Rooted 捕获析构零 in_finalizer 冲突
        {
            int stateDestroyed = 0;
            struct StatefulCapture {
                int32_t calls = 0;
                int* destroyed = nullptr;
                explicit StatefulCapture(int* d) : destroyed(d) {}
                StatefulCapture(StatefulCapture&& o) noexcept : calls(o.calls), destroyed(o.destroyed) {
                    o.destroyed = nullptr;
                }
                StatefulCapture(const StatefulCapture&) = delete;
                ~StatefulCapture() {
                    if (destroyed != nullptr) {
                        ++(*destroyed);
                    }
                }
            };

            yk::Fn<int32_t(int32_t)> statefulClo{};
            CHECK(yk::make_host_closure<int32_t(int32_t)>(
                      sp,
                      [cap = StatefulCapture(&stateDestroyed)](int32_t x) mutable -> int32_t {
                          cap.calls += 1;
                          return x * 10 + cap.calls;
                      },
                      statefulClo) == YK_OK);
            yk::Rooted<yk::Fn<int32_t(int32_t)>> rootedClo(sp, statefulClo);
            int32_t regCount = 0;
            CHECK(hostCall(sp, "resource_mod", "registerHostCallback", {"Fn(Int)->Int"}, "Int", &statefulClo.closure, &regCount) == YK_OK);
            CHECK(regCount == 1);

            int32_t arg5 = 5;
            int32_t cbSum1 = 0;
            int32_t cbSum2 = 0;
            CHECK(hostCall(sp, "resource_mod", "runAllHostCallbacks", {"Int"}, "Int", &arg5, &cbSum1) == YK_OK);
            CHECK(hostCall(sp, "resource_mod", "runAllHostCallbacks", {"Int"}, "Int", &arg5, &cbSum2) == YK_OK);
            CHECK(cbSum1 == 51 && cbSum2 == 52);

            int32_t directIn = 7;
            int32_t directOut = 0;
            CHECK(hostCloCall(sp, statefulClo.closure, {"Int"}, "Int", &directIn, &directOut) == YK_OK);
            CHECK(directOut == 73);

            rootedClo.reset();
            CHECK(hostCall0(sp, "resource_mod", "clearHostCallbacks", "Unit", nullptr) == YK_OK);
            yk_gc_collect(sp);
            CHECK(stateDestroyed == 1);

            // 双向引用环：HostWindow.onEvent -> hostClosure 且 hostClosure.captured_refs[0] -> HostWindow（零显式根）
            int beforeWinTrack = trackDestroys;
            int cycleCleanups = 0;
            struct CycleCleanupGuard {
                int* counter = nullptr;
                explicit CycleCleanupGuard(int* c) : counter(c) {}
                CycleCleanupGuard(CycleCleanupGuard&& o) noexcept : counter(o.counter) {
                    o.counter = nullptr;
                }
                CycleCleanupGuard(const CycleCleanupGuard&) = delete;
                ~CycleCleanupGuard() {
                    if (counter != nullptr) {
                        ++(*counter);
                    }
                }
            };

            struct {
                int32_t id;
                int32_t marker;
            } winArgs = {900, 777};
            void* winObj = nullptr;
            CHECK(hostCall(sp, "resource_mod", "createHostWindow", {"Int", "Int"}, "resource_mod.HostWindow", &winArgs, &winObj) == YK_OK);
            CHECK(winObj != nullptr);
            yk::Rooted<void*> tempWinRoot(sp, winObj);

            yk::Fn<int32_t(int32_t)> cycleClo{};
            CHECK(yk::make_host_closure<int32_t(int32_t)>(
                      sp,
                      [guard = CycleCleanupGuard(&cycleCleanups)](YkSpace* innerSp, const void* const* caps, uint32_t capCount, int32_t ev) -> int32_t {
                          (void)guard;
                          int32_t winId = 0;
                          if (capCount == 1u && caps != nullptr && caps[0] != nullptr) {
                              (void)yk::get_prop(innerSp, "resource_mod.HostWindow", caps[0], "id", winId);
                          }
                          return winId + ev;
                      },
                      {winObj}, cycleClo) == YK_OK);
            CHECK(yk::set_prop(sp, "resource_mod.HostWindow", winObj, "onEvent", yk::NullableFn<int32_t(int32_t)>{cycleClo.closure}) == YK_OK);
            cycleClo.closure = nullptr;

            // 外部根仍持有 winObj 时，多轮 GC 不可误回收任一方
            yk_gc_collect(sp);
            yk_gc_collect(sp);
            CHECK(cycleCleanups == 0 && trackDestroys == beforeWinTrack);

            struct {
                void* w;
                int32_t ev;
            } dispArgs = {winObj, 23};
            int32_t dispRes = 0;
            CHECK(hostCall(sp, "resource_mod", "dispatchWindowEvent", {"resource_mod.HostWindow", "Int"}, "Int", &dispArgs, &dispRes) == YK_OK);
            CHECK(dispRes == 923);

            // 释放唯一外部强根后，HostWindow <-> hostClosure 环必须被标记-清除 GC 整环回收
            tempWinRoot.reset();
            winObj = nullptr;
            yk_gc_collect(sp);
            CHECK(cycleCleanups == 1);
            CHECK(trackDestroys == beforeWinTrack + 1);

            // C++ 闭包捕获内移入显式根 yk::Rooted（析构调用 yk_root_remove）：GC 清扫后延迟清理队列在 in_finalizer == 0 下安全执行，绝不触发 panic
            int rootedCapCleanups = 0;
            YkString* auxStr = yk_string_from_cstr(sp, "MovedExplicitRootInLambda");
            yk::Rooted<YkString*> movedRoot(sp, auxStr);
            yk::Fn<int32_t(int32_t)> rootedLambdaClo{};
            CHECK(yk::make_host_closure<int32_t(int32_t)>(
                      sp,
                      [held = std::move(movedRoot), guard = CycleCleanupGuard(&rootedCapCleanups)](int32_t x) -> int32_t {
                          (void)guard;
                          return x + static_cast<int32_t>(yk_string_len(held.get()));
                      },
                      rootedLambdaClo) == YK_OK);
            int32_t lenArg = 5;
            int32_t lenOut = 0;
            CHECK(hostCloCall(sp, rootedLambdaClo.closure, {"Int"}, "Int", &lenArg, &lenOut) == YK_OK);
            CHECK(lenOut == 5 + 25);
            rootedLambdaClo.closure = nullptr;
            yk_gc_collect(sp);
            CHECK(rootedCapCleanups == 1);
            yk_gc_collect(sp);
        }

        // 销毁空间时，globalPinnedTexture 中的 NativeHandle 必须由兜底 Finalizer 释放恰好一次（总计 3 次）
        yk_space_destroy(sp);
        CHECK(texReleases == 3);
    }

    std::filesystem::remove_all(tmpDir, ec);
}

// : 零侵入既有宿主 C++ 类型（不含 yk_type_name，不写 YK_DECLARE_HOST_TYPE 宏）
struct SdkEngineVec2 {
    float x = 0.0f;
    float y = 0.0f;
};

struct SdkEngineMargin {
    int32_t horiz = 0;
    int32_t vert = 0;
};

enum class SdkEngineTheme : int32_t {
    Light = 0,
    Dark = 1
};

struct SdkEngineShape {
    int32_t tag = 0;
    union {
        struct {
            int32_t w;
            int64_t h;
        } box;
    } payload{};
};

using SdkMarginContract = yk::Struct<"sdk_ui.Margin", SdkEngineMargin, yk::Member<"horiz", &SdkEngineMargin::horiz>, yk::Member<"vert", &SdkEngineMargin::vert>>;

using SdkThemeContract = yk::Enum<"sdk_ui.Theme", SdkEngineTheme, yk::EnumValue<"Light", SdkEngineTheme::Light>, yk::EnumValue<"Dark", SdkEngineTheme::Dark>>;

using SdkWindowInfo = yk::Class<"sdk_ui.WindowInfo", yk::Constructor<std::string, SdkEngineVec2>, yk::Property<"title", std::string, false>, yk::Property<"size", SdkEngineVec2, true>,
                                yk::Property<"onResize", yk::NullableFn<float(SdkEngineVec2)>, true>, yk::Method<"area", float()>, yk::Method<"scale", SdkEngineVec2(float)>>;

struct SdkSnapshotBuf {
    YkString* label = nullptr;
    void* win = nullptr;
    SdkEngineVec2 extent{};
};

} // namespace

YK_DECLARE_HOST_STRUCT(SdkSnapshotBuf, "sdk_ui.WinSnapshot");

namespace {

struct SdkD3DTexture {
    int32_t mipLevels = 0;
    int* destroyCount = nullptr;
    ~SdkD3DTexture() {
        if (destroyCount != nullptr) {
            ++(*destroyCount);
        }
    }
};

struct SdkD3DShader {
    int32_t stage = 0;
};

static int g_sdkInitCount = 0;
static int* g_sdkTexDestroyPtr = nullptr;

int32_t sdkOnInit() {
    ++g_sdkInitCount;
    return g_sdkInitCount;
}

SdkEngineVec2 sdkSnapEngineVec(SdkEngineVec2 v) {
    return SdkEngineVec2{static_cast<float>(static_cast<int32_t>(v.x)), static_cast<float>(static_cast<int32_t>(v.y))};
}

SdkEngineVec2 sdkFlipEngineVec(SdkEngineVec2 v) {
    return SdkEngineVec2{v.y, v.x};
}

// 借用 yk::Ref<SdkWindowInfo> 且不声明 YkSpace* 形参，直接调用强类型 get_prop / set_prop / call
std::string sdkInspectAndBumpWin(yk::Ref<SdkWindowInfo> win, SdkEngineMargin pad, SdkEngineTheme theme) {
    std::string title = win.get_prop<std::string>("title");
    SdkEngineVec2 sz = win.get_prop<"size">();
    float beforeArea = win.call<"area">();
    SdkEngineVec2 next{sz.x + static_cast<float>(pad.horiz), sz.y + static_cast<float>(pad.vert)};
    CHECK(win.set_prop<"size">(next) == YK_OK);
    float afterArea = win.call<float>("area");
    return title + ":" + std::to_string(static_cast<int>(beforeArea)) + ":" + std::to_string(static_cast<int>(afterArea)) + ":" + std::to_string(static_cast<int>(theme));
}

YkNativeHandle* sdkOpenTex(YkSpace* sp, int32_t mips) {
    return yk::make_owned_native_handle(sp, new SdkD3DTexture{mips, g_sdkTexDestroyPtr});
}

int32_t sdkReadTexMips(YkSpace* sp, YkNativeHandle* h) {
    auto* t = yk::get_native_handle<SdkD3DTexture>(sp, h);
    return (t != nullptr) ? t->mipLevels : -1;
}

bool sdkCloseTex(YkSpace* sp, YkNativeHandle* h) {
    auto* t = yk::take_native_handle<SdkD3DTexture>(sp, h);
    if (t == nullptr) {
        return false;
    }
    delete t;
    return true;
}

void runCpp20SdkAndDualHostTests() {
    std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / ("yk_sdk_dual_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    // 第一部分：编译纯 C11 双宿主测试模块并调用纯 C11 编译单元 c11_host_suite.c（覆盖 VM / AOT 文件 / AOT 字节 / 双模混跑）
    {
        auto readFixture = [](const char* name) {
            auto bytes = readFileBytes((std::filesystem::path(YK_HOST_MOD_PATH).parent_path() / name).string().c_str());
            CHECK(!bytes.empty());
            return std::string(bytes.begin(), bytes.end());
        };
        std::filesystem::path c11Proj = tmpDir / "c11_proj";
        writeUtf8File(c11Proj / "c11_dual_mod/yaniko.module.yaml", "name: c11_dual_mod\n");
        writeUtf8File(c11Proj / "c11_dual_mod/src/C11DualMod.yk", readFixture("c11_dual_mod.yk"));
        writeUtf8File(c11Proj / "c11_peer_mod/yaniko.module.yaml", "name: c11_peer_mod\ndependencies:\n  c11_dual_mod:\n    path: ../c11_dual_mod\n    api: true\n");
        writeUtf8File(c11Proj / "c11_peer_mod/src/C11PeerMod.yk", readFixture("c11_peer_mod.yk"));

        std::filesystem::path c11OutYkb = c11Proj / "out_ykb";
        std::filesystem::path c11OutYkn = c11Proj / "out_ykn";
        runCommandExpectZero("\"" + std::string(YK_YANI_EXE_PATH) + "\" build --bytecode \"" + (c11Proj / "c11_peer_mod").string() + "\" --out \"" + c11OutYkb.string() + "\"");
        runCommandExpectZero("\"" + std::string(YK_YANI_EXE_PATH) + "\" build --aot \"" + (c11Proj / "c11_peer_mod").string() + "\" --out \"" + c11OutYkn.string() + "\"");

        auto modYkb = readFileBytes((c11OutYkb / "c11_dual_mod.ykb").string().c_str());
        auto peerYkb = readFileBytes((c11OutYkb / "c11_peer_mod.ykb").string().c_str());
        std::string modYknPath = (c11OutYkn / "c11_dual_mod.ykn").string();
        auto modYkn = readFileBytes(modYknPath.c_str());
        auto peerYkn = readFileBytes((c11OutYkn / "c11_peer_mod.ykn").string().c_str());

        CHECK(run_c11_dual_mode_host_suite(YK_STD_YKB_PATH, YK_STD_YKN_PATH, modYkb.data(), modYkb.size(), modYknPath.c_str(), modYkn.data(), modYkn.size(), peerYkb.data(), peerYkb.size(), peerYkn.data(), peerYkn.size()) != 0);
    }

    // 第二部分：C++20 bind.hpp 强类型 DSL 端到端验收（覆盖 VM / AOT 文件 / AOT 字节 / 双模混跑）
    const std::string uiSrc = R"(
namespace sdk_ui

public struct Vec2(public var x: Float, public var y: Float)

public struct Margin(public var horiz: Int, public var vert: Int)

public enum Theme {
    Light,
    Dark
}

public enum Shape {
    Dot,
    Box(w: Int, h: Long)
}

public class WindowInfo(public val title: String, public var size: Vec2) {
    public var onResize: ((Vec2) -> Float)? = null

    public fun area(): Float = size.x * size.y

    public fun scale(factor: Float): Vec2 {
        size = Vec2(size.x * factor, size.y * factor)
        return size
    }
}

public struct WinSnapshot(public val label: String, public val win: WindowInfo, public val extent: Vec2)

@Native("sdk.on_init")
internal fun nativeOnInit(): Int

@Native("sdk.snap_vec")
internal fun nativeSnapVec(v: Vec2): Vec2

@Native("sdk.flip_vec")
internal fun nativeFlipVec(v: Vec2): Vec2

@Native("sdk.inspect_win")
internal fun nativeInspectWin(w: WindowInfo, pad: Margin, theme: Theme): String

@Native("sdk.shape_metric")
internal fun nativeShapeMetric(s: Shape): Long

@Native("sdk.tex_open")
internal fun nativeTexOpen(mips: Int): NativeHandle

@Native("sdk.tex_mips")
internal fun nativeTexMips(h: NativeHandle): Int

@Native("sdk.tex_close")
internal fun nativeTexClose(h: NativeHandle): Boolean

@Native("sdk.default_vec")
public val DEFAULT_VEC: Vec2

@Native("sdk.main_window")
public val MAIN_WINDOW: WindowInfo

@Native("sdk.popup_window")
public val POPUP_WINDOW: WindowInfo?

internal val bootSeq: Int = nativeOnInit()
internal val bootBanner: String = MAIN_WINDOW.title + ":" + ((MAIN_WINDOW.area() + DEFAULT_VEC.x + DEFAULT_VEC.y).toInt()).toString() + ":" + (if (POPUP_WINDOW == null) "nopop" else "pop")

public class GpuTex : AutoCloseable {
    private val _h: NativeHandle
    internal constructor(h: NativeHandle) {
        _h = h
    }
    public fun mips(): Int = nativeTexMips(_h)
    public override fun close() {
        nativeTexClose(_h)
    }
}

public fun getBootBanner(): String = bootBanner
public fun getMainWindow(): WindowInfo = MAIN_WINDOW

public fun exerciseHostTypesAndNatives(w: WindowInfo): String {
    val snapped = nativeSnapVec(Vec2(12.9f, 7.8f))
    val flipped = nativeFlipVec(snapped)
    val info = nativeInspectWin(w, Margin(5, 10), Theme.Dark)
    val m = nativeShapeMetric(Shape.Box(flipped.x.toInt(), flipped.y.toLong())) + nativeShapeMetric(Shape.Dot)
    return info + "|" + m.toString()
}

public fun useGpuTexOnce(mips: Int): Int {
    val tex = GpuTex(nativeTexOpen(mips))
    val v = tex.use { it.mips() * 100 }
    val after = tex.mips()
    tex.close()
    return v + (if (after == -1) 9 else 0)
}

public fun sumAndShiftVecs(arr: Array<Vec2>): Float {
    val xs: List<Vec2> = arr
    var sum = 0.0f
    for (v in xs) {
        sum += v.x + v.y
    }
    if (arr.size > 1) {
        arr[1] = Vec2(arr[1].x + 10.0f, arr[1].y + 20.0f)
    }
    return sum
}

public fun makeSnapshot(label: String, w: WindowInfo): WinSnapshot {
    return WinSnapshot(label, w, w.size)
}

public fun describeSnapshot(s: WinSnapshot): String {
    return s.label + ":" + s.win.title + ":" + ((s.win.area() + s.extent.x).toInt()).toString()
}

public fun notifyWindowResize(w: WindowInfo, dx: Float, dy: Float): Float {
    val next = Vec2(w.size.x + dx, w.size.y + dy)
    w.size = next
    val cb = w.onResize
    return cb?.invoke(next) ?: -1.0f
}
)";

    const std::string uiPeerSrc = R"(
namespace sdk_peer

import sdk_ui.*

public fun peerCombineWindows(extra: WindowInfo): Int {
    return (MAIN_WINDOW.area() + extra.area() + DEFAULT_VEC.y).toInt()
}
)";

    std::filesystem::path cppProj = tmpDir / "cpp_proj";
    writeUtf8File(cppProj / "sdk_ui/yaniko.module.yaml", "name: sdk_ui\n");
    writeUtf8File(cppProj / "sdk_ui/src/Ui.yk", uiSrc);
    writeUtf8File(cppProj / "sdk_peer/yaniko.module.yaml", "name: sdk_peer\ndependencies:\n  sdk_ui:\n    path: ../sdk_ui\n    api: true\n");
    writeUtf8File(cppProj / "sdk_peer/src/Peer.yk", uiPeerSrc);

    std::filesystem::path cppOutYkb = cppProj / "out_ykb";
    std::filesystem::path cppOutYkn = cppProj / "out_ykn";
    runCommandExpectZero("\"" + std::string(YK_YANI_EXE_PATH) + "\" build --bytecode \"" + (cppProj / "sdk_peer").string() + "\" --out \"" + cppOutYkb.string() + "\"");
    runCommandExpectZero("\"" + std::string(YK_YANI_EXE_PATH) + "\" build --aot \"" + (cppProj / "sdk_peer").string() + "\" --out \"" + cppOutYkn.string() + "\"");

    auto uiYkb = readFileBytes((cppOutYkb / "sdk_ui.ykb").string().c_str());
    auto peerYkb = readFileBytes((cppOutYkb / "sdk_peer.ykb").string().c_str());
    std::string uiYknPath = (cppOutYkn / "sdk_ui.ykn").string();
    auto uiYkn = readFileBytes(uiYknPath.c_str());
    auto peerYkn = readFileBytes((cppOutYkn / "sdk_peer.ykn").string().c_str());

    auto vec2Desc = yk::structure<SdkEngineVec2>("sdk_ui.Vec2").field("x", &SdkEngineVec2::x).field("y", &SdkEngineVec2::y);
    auto shapeDesc = yk::enumeration<SdkEngineShape>("sdk_ui.Shape")
                         .variant("Dot", 0u)
                         .payload_variant("Box", 1u, {yk::EnumPayloadField::make<int32_t>("w", offsetof(SdkEngineShape, payload.box.w)), yk::EnumPayloadField::make<int64_t>("h", offsetof(SdkEngineShape, payload.box.h))});

    auto configureUiSpace = [&](yk::SpaceRef sp) {
        CHECK(sp.bind_type(vec2Desc) == YK_OK);
        CHECK(sp.bind_type<SdkMarginContract>() == YK_OK);
        CHECK(sp.bind_type<SdkThemeContract>() == YK_OK);
        CHECK(sp.bind_type(shapeDesc) == YK_OK);
        CHECK(sp.bind_type<SdkWindowInfo>() == YK_OK);

        CHECK(sp.bind<&sdkOnInit>("sdk.on_init") == YK_OK);
        // 两个同签名 C++ 函数指针同时经运行期 space.bind(name, &fn) 绑定，验证静态分派槽互不覆盖
        CHECK(sp.bind("sdk.snap_vec", &sdkSnapEngineVec) == YK_OK);
        CHECK(sp.bind("sdk.flip_vec", &sdkFlipEngineVec) == YK_OK);
        CHECK(sp.bind<&sdkInspectAndBumpWin>("sdk.inspect_win") == YK_OK);
        CHECK(sp.bind("sdk.shape_metric", [](SdkEngineShape s) -> int64_t { return (s.tag == 1) ? (static_cast<int64_t>(s.payload.box.w) * s.payload.box.h) : 5LL; }) == YK_OK);
        CHECK(sp.bind<&sdkOpenTex>("sdk.tex_open") == YK_OK);
        CHECK(sp.bind("sdk.tex_mips", &sdkReadTexMips) == YK_OK);
        CHECK(sp.bind("sdk.tex_close", &sdkCloseTex) == YK_OK);

        CHECK(sp.provide("sdk.default_vec", SdkEngineVec2{16.0f, 9.0f}) == YK_OK);
        CHECK(sp.provide("sdk.main_window", SdkWindowInfo::construct("MainViewport", SdkEngineVec2{100.0f, 50.0f})) == YK_OK);
        CHECK(sp.provide_null<SdkWindowInfo>("sdk.popup_window") == YK_OK);
    };

    auto loadUiForMode = [&](yk::SpaceRef sp, LoadMode mode) -> YkStatus {
        if (mode == LoadMode::VmBytes) {
            return sp.load_module(uiYkb);
        }
        if (mode == LoadMode::AotFile) {
            return sp.load_module_file(uiYknPath.c_str());
        }
        return sp.load_module(uiYkn);
    };

    const LoadMode allModes[3] = {LoadMode::VmBytes, LoadMode::AotFile, LoadMode::AotBytes};
    for (LoadMode mode : allModes) {
        int texDestroys = 0;
        g_sdkTexDestroyPtr = &texDestroys;

        yk::Space space;
        CHECK(!space.external_enabled());
        CHECK(space.load_module_file(mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH) == YK_OK);
        configureUiSpace(space);

        int prevInits = g_sdkInitCount;
        CHECK(loadUiForMode(space, mode) == YK_OK);
        CHECK(g_sdkInitCount == prevInits + 1);

        // 1. 验证 WindowInfo::construct 延迟构造计划与 @Native val 物化
        CHECK(space.call<std::string>("sdk_ui", "getBootBanner") == "MainViewport:5025:nopop");
        yk::Rooted<SdkWindowInfo> mainWin = space.call<yk::Rooted<SdkWindowInfo>>("sdk_ui", "getMainWindow");
        CHECK(static_cast<bool>(mainWin));
        CHECK(mainWin.get_prop<"title">() == "MainViewport");
        CHECK(mainWin.call<"area">() == 5000.0f);

        // 2. 验证 space.make<WindowInfo>、强类型属性读写、只读拦截、方法调用与无 YkSpace* 借用 Ref<WindowInfo> 回调
        auto subWin = space.make<SdkWindowInfo>("Inspector", SdkEngineVec2{10.0f, 20.0f});
        CHECK(subWin.get_prop<std::string>("title") == "Inspector");
        SdkEngineVec2 initSz = subWin.get_prop<SdkEngineVec2>("size");
        CHECK(initSz.x == 10.0f && initSz.y == 20.0f);
        CHECK(subWin.set_prop("title", "ReadOnly") == YK_ERR_DENIED);
        CHECK(subWin.set_prop("size", SdkEngineVec2{15.0f, 30.0f}) == YK_OK);
        CHECK(subWin.call<float>("area") == 450.0f);

        yk::Ref<SdkWindowInfo> borrowedRef = subWin;
        CHECK(borrowedRef.call<float>("area") == 450.0f);

        // exerciseHostTypesAndNatives: snap(12.9,7.8)->(12,7), flip->(7,12), inspect(15x30 -> +5,+10 => 20x40=800, theme=1), metric=7*12+5=89
        std::string nativeSummary = space.call<std::string>("sdk_ui", "exerciseHostTypesAndNatives", subWin);
        CHECK(nativeSummary == "Inspector:450:800:1|89");
        SdkEngineVec2 scaledSz = subWin.call<"scale">(0.5f);
        CHECK(scaledSz.x == 10.0f && scaledSz.y == 20.0f);

        // 3. 验证自动类型标签 NativeHandle 唯一释放权与跨 C++ 类型误取防护
        CHECK(space.call<int32_t>("sdk_ui", "useGpuTexOnce", 8) == 809);
        CHECK(texDestroys == 1);
        space.collect_gc();
        CHECK(texDestroys == 1);

        SdkD3DShader localShader{3};
        auto shaderHandle = space.native_handle<SdkD3DShader>(&localShader);
        {
            SdkD3DTexture* wrongTag = nullptr;
            CHECK(yk::get_native_handle<SdkD3DTexture>(space, shaderHandle, wrongTag) == YK_ERR_INVALID_ARG && wrongTag == nullptr);
            CHECK(yk::take_native_handle<SdkD3DTexture>(space, shaderHandle, wrongTag) == YK_ERR_INVALID_ARG && wrongTag == nullptr);
        }
        CHECK(yk::take_native_handle<SdkD3DShader>(space, shaderHandle) == &localShader);
        shaderHandle.reset();

        // 4. 验证 Array<SdkEngineVec2> 创建与零拷贝 std::span 读写
        const SdkEngineVec2 rawVecs[2] = {{1.0f, 2.0f}, {3.0f, 4.0f}};
        auto vecArr = space.array<SdkEngineVec2>(rawVecs);
        CHECK(space.call<float>("sdk_ui", "sumAndShiftVecs", vecArr) == 10.0f);
        auto mutSpan = space.array_span_mut<SdkEngineVec2>(vecArr);
        CHECK(mutSpan.size() == 2u && mutSpan[1].x == 13.0f && mutSpan[1].y == 24.0f);
        mutSpan[0] = SdkEngineVec2{50.0f, 60.0f};
        auto roSpan = space.array_span_ro<SdkEngineVec2>(vecArr);
        CHECK(roSpan[0].x == 50.0f && roSpan[0].y == 60.0f);
        CHECK(space.call<float>("sdk_ui", "sumAndShiftVecs", vecArr) == (50.0f + 60.0f + 13.0f + 24.0f));
        vecArr.reset();

        // 5. 验证 yk::ValueRoot 保活含嵌套 GC 引用复合值
        SdkSnapshotBuf snapRaw = space.call<SdkSnapshotBuf>("sdk_ui", "makeSnapshot", "SnapA", subWin);
        auto snapRoot = space.value_root<SdkSnapshotBuf>(snapRaw);
        snapRaw = SdkSnapshotBuf{};
        bool prevStress = space.gc_stress();
        space.set_gc_stress(true);
        for (int r = 0; r < 4; ++r) {
            (void)yk_string_from_cstr(space, "sdk_cpp_stress");
            space.collect_gc();
        }
        space.set_gc_stress(prevStress);
        CHECK(space.call<std::string>("sdk_ui", "describeSnapshot", *snapRoot) == "SnapA:Inspector:210");
        snapRoot.reset();

        // 5b. 验证 space.copy_value_to 跨空间纯值拷贝
        {
            yk::Space dstSpace;
            CHECK(dstSpace.load_module_file(mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH) == YK_OK);
            configureUiSpace(dstSpace);
            CHECK(loadUiForMode(dstSpace, mode) == YK_OK);
            SdkEngineVec2 srcVec{42.5f, 88.25f};
            SdkEngineVec2 dstVec{};
            CHECK(space.copy_value_to(dstSpace, srcVec, dstVec) == YK_OK);
            CHECK(dstVec.x == 42.5f && dstVec.y == 88.25f);
        }

        // 6. 验证 space.closure<Sig>(callable, trackedRefs...) 双向引用环回收与移入 Rooted<WindowInfo> 捕获安全析构
        int cycDestroyed = 0;
        struct GuardCounter {
            int* cnt = nullptr;
            explicit GuardCounter(int* c) : cnt(c) {}
            GuardCounter(GuardCounter&& o) noexcept : cnt(o.cnt) {
                o.cnt = nullptr;
            }
            GuardCounter(const GuardCounter&) = delete;
            ~GuardCounter() {
                if (cnt != nullptr) {
                    ++(*cnt);
                }
            }
        };

        auto resizeClo = space.closure<float(SdkEngineVec2)>(
            [calls = 0, g = GuardCounter(&cycDestroyed)](YkSpace* innerSp, const void* const* caps, uint32_t capCount, SdkEngineVec2 next) mutable -> float {
                (void)g;
                calls += 1;
                float curArea = 0.0f;
                if (capCount == 1u && caps != nullptr && caps[0] != nullptr) {
                    curArea = yk::Ref<SdkWindowInfo>(const_cast<void*>(caps[0]), innerSp).call<"area">();
                }
                return curArea + next.x + next.y + static_cast<float>(calls * 100);
            },
            subWin);

        // 直接从 C++ 调用宿主闭包：area(10*20=200) + 2 + 3 + 100 = 305
        CHECK(resizeClo(SdkEngineVec2{2.0f, 3.0f}) == 305.0f);
        CHECK(subWin.set_prop<"onResize">(yk::NullableFn<float(SdkEngineVec2)>(resizeClo.get())) == YK_OK);
        resizeClo.reset();

        // 经 .yk 触发双向引用环回调：size=(10+5)x(20+10)=15x30 => area=450 + 15 + 30 + 200 = 695
        CHECK(space.call<float>("sdk_ui", "notifyWindowResize", subWin, 5.0f, 10.0f) == 695.0f);

        // 释放外部强根后，WindowInfo <-> HostClosure 引用环必须被 GC 100% 回收且延迟执行 C++ 捕获析构
        subWin.reset();
        mainWin.reset();
        space.collect_gc();
        CHECK(cycDestroyed == 1);

        int rootedCapDestroyed = 0;
        auto ephemClo = space.closure<float(float)>([heldWin = space.make<SdkWindowInfo>("HeldInLambda", SdkEngineVec2{4.0f, 5.0f}), g = GuardCounter(&rootedCapDestroyed)](float k) -> float {
            (void)g;
            return heldWin.call<"area">() * k;
        });
        CHECK(ephemClo(3.0f) == 60.0f);
        ephemClo.reset();
        space.collect_gc();
        CHECK(rootedCapDestroyed == 1);

        // 7. 验证契约错配在 init_fn 运行前拒绝装载
        {
            yk::Space badSpace;
            CHECK(badSpace.load_module_file(mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH) == YK_OK);
            configureUiSpace(badSpace);
            using BadWindowContract = yk::Class<"sdk_ui.WindowInfo", yk::Property<"title", std::string, true>>;
            CHECK(badSpace.bind_type<BadWindowContract>() == YK_OK);
            int beforeBad = g_sdkInitCount;
            CHECK(loadUiForMode(badSpace, mode) == YK_ERR_BAD_MODULE);
            CHECK(g_sdkInitCount == beforeBad);
            CHECK(badSpace.last_error().find("read-only") != std::string_view::npos);
        }
    }

    // 覆盖 C++20 yk::Space 双模混跑（AOT 上游 + VM 下游，以及 VM 上游 + AOT 下游）
    for (int dir = 0; dir < 2; ++dir) {
        yk::Space mixedSpace;
        CHECK(mixedSpace.load_module_file(YK_STD_YKN_PATH) == YK_OK);
        configureUiSpace(mixedSpace);
        if (dir == 0) {
            CHECK(mixedSpace.load_module(uiYkn) == YK_OK);
            CHECK(mixedSpace.load_module(peerYkb) == YK_OK);
        } else {
            CHECK(mixedSpace.load_module(uiYkb) == YK_OK);
            CHECK(mixedSpace.load_module(peerYkn) == YK_OK);
        }
        auto extraWin = mixedSpace.make<SdkWindowInfo>("PeerExtra", SdkEngineVec2{6.0f, 8.0f});
        // MAIN_WINDOW(5000) + extraWin(48) + DEFAULT_VEC.y(9) = 5057
        CHECK(mixedSpace.call<int32_t>("sdk_peer", "peerCombineWindows", extraWin) == 5057);
    }

    g_sdkTexDestroyPtr = nullptr;
    std::filesystem::remove_all(tmpDir, ec);
}

static const char* const kCallbackHostCallbackSrc = R"(
namespace callback_cb_mod

import std.ffi.*

internal struct WndClassExW(
    internal var cbSize: UInt,
    internal var style: UInt,
    internal var lpfnWndProc: NInt,
    internal var cbClsExtra: Int,
    internal var cbWndExtra: Int,
    internal var hInstance: NInt,
    internal var hIcon: NInt,
    internal var hCursor: NInt,
    internal var hbrBackground: NInt,
    internal var lpszMenuName: NInt,
    internal var lpszClassName: NInt,
    internal var hIconSm: NInt
)

@External("kernel32.dll", name = "GetCurrentProcessId")
internal fun getCurrentProcessId(): UInt

@External("kernel32.dll", name = "GetCurrentThreadId")
internal fun getCurrentThreadId(): UInt

@External("kernel32.dll", name = "GetModuleHandleW")
internal fun getModuleHandleW(@WideString name: String?): NInt

@External("user32.dll", name = "EnumWindows")
internal fun enumWindows(lpEnumFunc: NInt, lParam: NInt): Int

@External("user32.dll", name = "RegisterClassExW")
internal fun registerClassExW(@Pointer wcx: WndClassExW): UShort

@External("user32.dll", name = "UnregisterClassW")
internal fun unregisterClassW(lpClassName: NInt, hInstance: NInt): Int

@External("user32.dll", name = "CreateWindowExW")
internal fun createWindowExW(
    dwExStyle: UInt,
    lpClassName: NInt,
    @WideString lpWindowName: String?,
    dwStyle: UInt,
    x: Int,
    y: Int,
    nWidth: Int,
    nHeight: Int,
    hWndParent: NInt,
    hMenu: NInt,
    hInstance: NInt,
    lpParam: NInt
): NInt

@External("user32.dll", name = "SendMessageW")
internal fun sendMessageW(hWnd: NInt, msg: UInt, wParam: NUInt, lParam: NInt): NInt

@External("user32.dll", name = "DefWindowProcW")
internal fun defWindowProcW(hWnd: NInt, msg: UInt, wParam: NUInt, lParam: NInt): NInt

@External("user32.dll", name = "DestroyWindow")
internal fun destroyWindow(hWnd: NInt): Int

@Native("callback.host_gc")
internal fun hostForceGc()

@Native("callback.call_c_i32")
internal fun hostCallCI32(fnAddr: NInt, arg: Int): Int

internal class CycleComponent(internal val id: Int) {
    internal var cb: NativeCallback<(Int) -> Int>? = null
    internal var hits: Int = 0
}

internal var gHeldPool = ArrayList<NativeCallback<(Int) -> Int>>()
internal var gLongLivedCb: NativeCallback<(Int) -> Int>? = null
internal var gSelfClosingCb: NativeCallback<(Int) -> Int>? = null
internal var gBoundaryCb: NativeCallback<(Int) -> Int>? = null

public fun fillAll512Slots(): Int {
    gHeldPool = ArrayList<NativeCallback<(Int) -> Int>>()
    var i = 0
    while (i < 512) {
        val base = i
        gHeldPool.add(nativeCallback { x: Int -> x + base })
        i++
    }
    val tryExtra = tryNativeCallback { x: Int -> x }
    if (!tryExtra.isErr()) {
        return -1
    }
    return gHeldPool.size
}

public fun panicOn513thSlot(): Int {
    val cb = nativeCallback { x: Int -> x + 999 }
    cb.close()
    return 1
}

public fun releaseHeldPool(): Int {
    val n = gHeldPool.size
    var i = 0
    while (i < n) {
        gHeldPool[i].close()
        gHeldPool[i].close()
        i++
    }
    gHeldPool = ArrayList<NativeCallback<(Int) -> Int>>()
    return n
}

public fun allocateAndCloseAll512(): Int {
    val tmp = ArrayList<NativeCallback<(Int) -> Int>>()
    var i = 0
    while (i < 512) {
        when (val r = tryNativeCallback { x: Int -> x + 1 }) {
            is Ok -> tmp.add(r.value)
            is Err -> {
                var j = 0
                while (j < tmp.size) {
                    tmp[j].close()
                    j++
                }
                return i
            }
        }
        i++
    }
    var j = 0
    while (j < tmp.size) {
        tmp[j].close()
        j++
    }
    return tmp.size
}

public fun panicReadingClosedAddress(): NInt {
    val cb = nativeCallback { x: Int -> x * 2 }
    cb.close()
    return cb.address
}

public fun stashOrphansWithoutClose(count: Int): Int {
    gHeldPool = ArrayList<NativeCallback<(Int) -> Int>>()
    var i = 0
    while (i < count) {
        gHeldPool.add(nativeCallback { x: Int -> x + 1 })
        i++
    }
    return gHeldPool.size
}

public fun leakCallbacksThenPanic(count: Int): Int {
    var sumAddr: Long = 0L
    var i = 0
    while (i < count) {
        val tag = "orphan_$i"
        val cb = nativeCallback { x: Int -> x + tag.length }
        if (cb.address != 0L.toNInt()) {
            sumAddr += 1L
        }
        i++
    }
    if (sumAddr == count.toLong()) {
        panic("skip-use-orphan-boom")
    }
    return sumAddr.toInt()
}

public fun createAndDropComponentCycles(count: Int): Int {
    var total = 0
    var i = 0
    while (i < count) {
        val comp = CycleComponent(i + 10)
        val cb = nativeCallback { x: Int ->
            comp.hits += 1
            comp.id + x + comp.hits
        }
        comp.cb = cb
        total += hostCallCI32(cb.address, 5)
        i++
    }
    return total
}

public fun startLongLivedCallback(seed: Int): NInt {
    val prefix = "long_lived_payload_$seed"
    val history = ArrayList<Int>()
    history.add(seed)
    val cb = nativeCallback { x: Int ->
        val snap = "$prefix:$x"
        history.add(x + snap.length - snap.length)
        seed + history.size + x
    }
    gLongLivedCb = cb
    return cb.address
}

public fun stopLongLivedCallback(): Boolean {
    val cb = gLongLivedCb
    gLongLivedCb = null
    cb?.close()
    return cb?.isClosed ?: false
}

public fun runSelfCloseAndGcDuringCallback(): Int {
    val capturedBanner = "active_root_guard_banner"
    val capturedNums = arrayOf(100, 200, 300)
    var outerAddr: NInt = 0L.toNInt()
    val cb = nativeCallback { x: Int ->
        hostForceGc()
        val selfRef = gSelfClosingCb
        gSelfClosingCb = null
        selfRef?.close()
        val closedNow = selfRef?.isClosed ?: false
        val cb2 = nativeCallback { y: Int -> y * 10 + 7 }
        val addrDistinct = (cb2.address != 0L.toNInt() && cb2.address != outerAddr)
        hostForceGc()
        val innerRes = hostCallCI32(cb2.address, 4)
        cb2.close()
        if (!closedNow || !addrDistinct || capturedBanner.length != 24) {
            -999
        } else {
            capturedNums[1] + innerRes + x
        }
    }
    gSelfClosingCb = cb
    outerAddr = cb.address
    return hostCallCI32(outerAddr, 3)
}

public fun runNestedReenterWithGc(depth: Int): Int {
    var holder: NativeCallback<(Int) -> Int>? = null
    return nativeCallback { d: Int ->
        hostForceGc()
        if (d <= 0) {
            11
        } else {
            d * 100 + hostCallCI32(holder!!.address, d - 1)
        }
    }.use { cb ->
        holder = cb
        hostCallCI32(cb.address, depth)
    }
}

public fun runRealWin32CallbackSuite(salt: Int): Int {
    var enumOkFlag = false
    val enumRc = nativeCallback { _: NInt, lParam: NInt ->
        enumOkFlag = (lParam == 0x3377L.toNInt())
        0
    }.use { cb -> enumWindows(cb.address, 0x3377L.toNInt()) }
    if (enumRc == 0 && !enumOkFlag) {
        return -10
    }

    var customHits = 0
    var msgOut: NInt = 0L.toNInt()
    val clsName = "YkCallbackHost_${getCurrentProcessId()}_${getCurrentThreadId()}_$salt"
    val hInst = getModuleHandleW(null)
    nativeCallback { hwnd: NInt, msg: UInt, wParam: NUInt, lParam: NInt ->
        if (msg == 0x8007u) {
            customHits += 1
            (wParam.toLong() * 100L + lParam.toLong()).toNInt()
        } else {
            defWindowProcW(hwnd, msg, wParam, lParam)
        }
    }.use { wndCb ->
        memScope {
            val pCls = wideString(clsName)
            var wcx = WndClassExW(
                80u,
                0u,
                wndCb.address,
                0,
                0,
                hInst,
                0L.toNInt(),
                0L.toNInt(),
                0L.toNInt(),
                0L.toNInt(),
                pCls,
                0L.toNInt()
            )
            val atom = registerClassExW(wcx)
            if (atom != 0u.toUShort()) {
                val hwnd = createWindowExW(
                    0u,
                    pCls,
                    "YkHostAcgMsg",
                    0u,
                    0,
                    0,
                    0,
                    0,
                    (-3L).toNInt(),
                    0L.toNInt(),
                    hInst,
                    0L.toNInt()
                )
                if (hwnd != 0L.toNInt()) {
                    msgOut = sendMessageW(hwnd, 0x8007u, 15uL.toNUInt(), 8L.toNInt())
                    destroyWindow(hwnd)
                }
                unregisterClassW(pCls, hInst)
            }
        }
    }
    return if (customHits == 1) msgOut.toInt() else -20
}

internal fun innerBoomFrame(v: Int): Int {
    if (v >= 0) {
        panic("bare-cb-boom:$v")
    }
    return v
}

public fun getPanickingClosure(): (Int) -> Int {
    return { x: Int -> innerBoomFrame(x) }
}

public fun makeBoundaryCallback(doPanic: Boolean): NInt {
    val cb = nativeCallback { x: Int ->
        if (doPanic) {
            innerBoomFrame(x)
        } else {
            x + 100
        }
    }
    gBoundaryCb = cb
    return cb.address
}

public fun closeBoundaryCallback() {
    gBoundaryCb?.close()
    gBoundaryCb = null
}
)";

void callbackHostForceGc(YkSpace* space) {
    yk_gc_collect(space);
}

int32_t callbackHostCallCI32(yk::NInt fnAddr, int32_t arg) {
    using RawFn = int32_t (*)(int32_t);
    return reinterpret_cast<RawFn>(fnAddr.value)(arg);
}

void bindCallbackHostNatives(YkSpace* sp) {
    CHECK(yk_space_register_std_natives(sp) == YK_OK);
    CHECK(yk::bind_native<&callbackHostForceGc>(sp, "callback.host_gc") == YK_OK);
    CHECK(yk::bind_native<&callbackHostCallCI32>(sp, "callback.call_c_i32") == YK_OK);
}

void callbackChildPanicHook(YkSpace* /*space*/, const char* message, const YkStackFrameInfo* frames, uint32_t frameCount, void* /*userData*/) {
    std::fprintf(stderr, "[CALLBACK_HOOK:%s:frames=%u", message != nullptr ? message : "", frameCount);
    for (uint32_t i = 0; i < frameCount; ++i) {
        if (frames[i].func_name != nullptr) {
            std::fprintf(stderr, ":%s", frames[i].func_name);
        }
    }
    std::fprintf(stderr, "]\n");
    std::fflush(stderr);
}

void runNativeCallbackLifecycleAndBoundaryTests(const char* selfExePath) {
    std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / ("yk_callback_cb_host_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    auto callbackBc = compileInlineSourceToBytecode("callback_cb_mod", kCallbackHostCallbackSrc);
    std::filesystem::path callbackYknPath = buildInlineSourceToYkn(tmpDir / "callback_aot", "callback_cb_mod", kCallbackHostCallbackSrc);
    auto callbackYknBytes = readFileBytes(callbackYknPath.string().c_str());

    const LoadMode allModes[3] = {LoadMode::VmBytes, LoadMode::AotFile, LoadMode::AotBytes};
    auto loadCallbackForMode = [&](YkSpace* s, LoadMode mode) -> YkStatus {
        if (mode == LoadMode::VmBytes) {
            return yk_space_load_module(s, callbackBc.data(), callbackBc.size(), nullptr, 0u);
        }
        if (mode == LoadMode::AotFile) {
            return yk_space_load_module_file(s, callbackYknPath.string().c_str(), nullptr, 0u);
        }
        return yk_space_load_module(s, callbackYknBytes.data(), callbackYknBytes.size(), nullptr, 0u);
    };

    for (LoadMode mode : allModes) {
        YkSpace* sp = yk_space_create();
        CHECK(sp != nullptr);
        yk_space_set_external_enabled(sp, 1);
        bindCallbackHostNatives(sp);
        CHECK(yk_space_load_module_file(sp, mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
        CHECK(loadCallbackForMode(sp, mode) == YK_OK);

        // 0. 512 槽上限、耗尽 panic、幂等 close()、已关闭 cb.address panic 与 yk_space_destroy 孤儿槽兜底回收
        int32_t filled = 0;
        CHECK(hostCall0(sp, "callback_cb_mod", "fillAll512Slots", "Int", &filled) == YK_OK);
        CHECK(filled == 512);

        int32_t extraOut = 0;
        CHECK(hostCall0(sp, "callback_cb_mod", "panicOn513thSlot", "Int", &extraOut) == YK_ERR_PANIC);
        CHECK(std::string(yk_space_last_error(sp)).find("native callback trampoline pool exhausted") != std::string::npos);

        int32_t released = 0;
        CHECK(hostCall0(sp, "callback_cb_mod", "releaseHeldPool", "Int", &released) == YK_OK);
        CHECK(released == 512);

        intptr_t badClosedAddr = 0;
        CHECK(hostCall0(sp, "callback_cb_mod", "panicReadingClosedAddress", "NInt", &badClosedAddr) == YK_ERR_PANIC);
        CHECK(std::string(yk_space_last_error(sp)).find("NativeCallback has already been closed") != std::string::npos);

        {
            YkSpace* eph = yk_space_create();
            yk_space_set_external_enabled(eph, 1);
            bindCallbackHostNatives(eph);
            CHECK(yk_space_load_module_file(eph, mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
            CHECK(loadCallbackForMode(eph, mode) == YK_OK);
            int32_t stashCnt = 200;
            int32_t stashed = 0;
            CHECK(hostCall(eph, "callback_cb_mod", "stashOrphansWithoutClose", {"Int"}, "Int", &stashCnt, &stashed) == YK_OK);
            CHECK(stashed == 200);
            yk_space_destroy(eph);
        }
        int32_t availAfterDestroy = 0;
        CHECK(hostCall0(sp, "callback_cb_mod", "allocateAndCloseAll512", "Int", &availAfterDestroy) == YK_OK);
        CHECK(availAfterDestroy == 512);

        // 场景 ①：可恢复 panic 跳过 use 导致回调遗忘 close() -> yk_gc_collect 100% 回收孤儿槽（累计泄漏 800 > 512 个）
        for (int round = 0; round < 20; ++round) {
            int32_t leakBatch = 40;
            int32_t dummy = 0;
            CHECK(hostCall(sp, "callback_cb_mod", "leakCallbacksThenPanic", {"Int"}, "Int", &leakBatch, &dummy) == YK_ERR_PANIC);
            CHECK(std::string(yk_space_last_error(sp)).find("skip-use-orphan-boom") != std::string::npos);
            yk_gc_collect(sp);
        }
        int32_t availAfterOrphans = 0;
        CHECK(hostCall0(sp, "callback_cb_mod", "allocateAndCloseAll512", "Int", &availAfterOrphans) == YK_OK);
        CHECK(availAfterOrphans == 512);

        // 场景 ②：Component <-> 闭包 <-> NativeCallback 自引用环无外部引用后经 yk_gc_collect 整环与槽位 100% 回收（累计 800 环 > 512 槽）
        yk_gc_collect(sp);
        YkGcStats statsBeforeCycles{};
        yk_gc_stats(sp, &statsBeforeCycles);
        for (int round = 0; round < 20; ++round) {
            int32_t batch = 40;
            int32_t cycSum = 0;
            CHECK(hostCall(sp, "callback_cb_mod", "createAndDropComponentCycles", {"Int"}, "Int", &batch, &cycSum) == YK_OK);
            // sum_{i=0..39} ((i + 10) + 5 + 1) = sum_{i=0..39}(i + 16) = 40*16 + 39*40/2 = 640 + 780 = 1420
            CHECK(cycSum == 1420);
            yk_gc_collect(sp);
        }
        YkGcStats statsAfterCycles{};
        yk_gc_stats(sp, &statsAfterCycles);
        CHECK(statsAfterCycles.live_objects == statsBeforeCycles.live_objects);
        int32_t availAfterCycles = 0;
        CHECK(hostCall0(sp, "callback_cb_mod", "allocateAndCloseAll512", "Int", &availAfterCycles) == YK_OK);
        CHECK(availAfterCycles == 512);

        // 场景 ③：脚本强持有的长寿命回调在 YK_GC_STRESS=1 与 120+ 次顶层 C 直调 + GC 周期下绝不被误收
        int prevStress = yk_space_get_gc_stress(sp);
        yk_space_set_gc_stress(sp, 1);
        int32_t seed = 50;
        intptr_t longAddr = 0;
        CHECK(hostCall(sp, "callback_cb_mod", "startLongLivedCallback", {"Int"}, "NInt", &seed, &longAddr) == YK_OK);
        CHECK(longAddr != 0);
        auto rawLongCb = reinterpret_cast<int32_t (*)(int32_t)>(longAddr);
        for (int i = 1; i <= 120; ++i) {
            (void)yk_string_from_cstr(sp, "callback_gc_pressure_alloc");
            if ((i % 10) == 0) {
                yk_gc_collect(sp);
            }
            // 从 C++ 宿主顶层直接通过裸 C 函数指针进入（enter_depth == 0）
            int32_t got = rawLongCb(i);
            // history 初始 1 个元素，第 i 次调用 push 后 size = i + 1 => seed(50) + (i + 1) + i = 51 + 2*i
            CHECK(got == 51 + 2 * i);
        }
        uint8_t stoppedOk = 0;
        CHECK(hostCall0(sp, "callback_cb_mod", "stopLongLivedCallback", "Boolean", &stoppedOk) == YK_OK);
        CHECK(stoppedOk == 1u);
        yk_space_set_gc_stress(sp, prevStress);

        // 场景 ④：回调执行体内触发 yk_gc_collect、自调 cb.close() + 紧接新建 nativeCallback（零槽位抢占）+ 3 层嵌套重入
        int32_t selfCloseRes = 0;
        CHECK(hostCall0(sp, "callback_cb_mod", "runSelfCloseAndGcDuringCallback", "Int", &selfCloseRes) == YK_OK);
        // capturedNums[1](200) + innerRes(4*10+7=47) + x(3) = 250
        CHECK(selfCloseRes == 250);
        int32_t availAfterSelfClose = 0;
        CHECK(hostCall0(sp, "callback_cb_mod", "allocateAndCloseAll512", "Int", &availAfterSelfClose) == YK_OK);
        CHECK(availAfterSelfClose == 512);

        int32_t depthArg = 3;
        int32_t nestedGcRes = 0;
        CHECK(hostCall(sp, "callback_cb_mod", "runNestedReenterWithGc", {"Int"}, "Int", &depthArg, &nestedGcRes) == YK_OK);
        // 300 + 200 + 100 + 11 = 611
        CHECK(nestedGcRes == 611);

        // 真实 Win32 EnumWindows + HWND_MESSAGE WndProc 双模宿主验证
        int32_t winSalt = static_cast<int32_t>(mode) + 1;
        int32_t winRes = 0;
        CHECK(hostCall(sp, "callback_cb_mod", "runRealWin32CallbackSuite", {"Int"}, "Int", &winSalt, &winRes) == YK_OK);
        CHECK(winRes == 1508);

        yk_space_destroy(sp);
    }

    // 多空间多线程并发分配/调用/释放池锁压力验证（4 线程各自独立 YkSpace，每线程 80 槽 x 6 轮）
    {
        std::vector<std::thread> workers;
        for (int tid = 0; tid < 4; ++tid) {
            workers.emplace_back([&, tid]() {
                YkSpace* wsp = yk_space_create();
                CHECK(wsp != nullptr);
                yk_space_set_external_enabled(wsp, 1);
                bindCallbackHostNatives(wsp);
                LoadMode m = (tid % 2 == 0) ? LoadMode::AotBytes : LoadMode::VmBytes;
                CHECK(yk_space_load_module_file(wsp, m == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
                CHECK(loadCallbackForMode(wsp, m) == YK_OK);
                for (int r = 0; r < 6; ++r) {
                    int32_t cnt = 80;
                    int32_t got = 0;
                    CHECK(hostCall(wsp, "callback_cb_mod", "stashOrphansWithoutClose", {"Int"}, "Int", &cnt, &got) == YK_OK);
                    CHECK(got == 80);
                    int32_t rel = 0;
                    CHECK(hostCall0(wsp, "callback_cb_mod", "releaseHeldPool", "Int", &rel) == YK_OK);
                    CHECK(rel == 80);
                }
                yk_space_destroy(wsp);
            });
        }
        for (auto& th : workers) {
            th.join();
        }
    }

    // 场景 ⑤：子进程验证非注册系统线程回调确定性拦截与已关闭槽位确定性拦截
    for (const char* subMode : {"aot-file", "aot-bytes", "vm"}) {
        std::string cmd = std::string("--child-cb-wrong-thread ") + subMode + " \"" + callbackYknPath.string() + "\"";
        SubprocResult r = runSelfMode(selfExePath, cmd);
        CHECK(r.exitCode != 0);
        CHECK(r.stderrText.find("native callback invoked on non-registered thread") != std::string::npos);
    }
    {
        std::string cmd = std::string("--child-cb-use-after-close \"") + callbackYknPath.string() + "\"";
        SubprocResult r = runSelfMode(selfExePath, cmd);
        CHECK(r.exitCode != 0);
        CHECK(r.stderrText.find("inactive") != std::string::npos);
    }

    // 场景 ⑥：子进程验证同一宿主空间内 yk_closure_call 继续返回 YK_ERR_PANIC，而裸原生回调内未捕获 panic 打印源码栈、触发 panic_hook 并终止进程
    for (const char* subMode : {"aot-file", "aot-bytes", "vm"}) {
        std::string cmd = std::string("--child-cb-panic ") + subMode + " \"" + callbackYknPath.string() + "\"";
        SubprocResult r = runSelfMode(selfExePath, cmd);
        CHECK(r.exitCode != 0);
        CHECK(r.stderrText.find("[CALLBACK_HOOK:bare-cb-boom:99:frames=") != std::string::npos);
        CHECK(r.stderrText.find("innerBoomFrame") != std::string::npos);
        CHECK(r.stderrText.find("bare-cb-boom:99") != std::string::npos);
    }

    // ACG（ProhibitDynamicCode = 1）子进程下文件装载 .ykn 并驱动真实 Win32 EnumWindows + HWND_MESSAGE WndProc 回调
    {
        std::string cmd = std::string("--child-acg-win32-cb \"") + callbackYknPath.string() + "\"";
        SubprocResult acgCb = runSelfMode(selfExePath, cmd);
        if (acgCb.exitCode != 0) {
            std::cerr << "ACG Win32 callback child failed (rc=" << acgCb.exitCode << "): " << acgCb.stderrText << "\n";
            std::exit(1);
        }
    }

    std::filesystem::remove_all(tmpDir, ec);
}

/* ---- 安全点原子热替换、存量对象分派迁移、闭包/NativeCallback 迁移与拒绝矩阵测试 ---- */

static int32_t g_swapBootSideEffects = 0;
static int32_t g_swapBrokenSingletonTries = 0;
static std::string g_swapOrderLog;
static YkSpace* g_swapActiveSpace = nullptr;
static const std::vector<uint8_t>* g_swapReentryPatch = nullptr;
static YkStatus g_swapReentryStatus = YK_OK;

int32_t swapTrackBoot() {
    ++g_swapBootSideEffects;
    if (!g_swapOrderLog.empty()) {
        g_swapOrderLog += ",";
    }
    g_swapOrderLog += "boot1";
    return 100 + g_swapBootSideEffects;
}

int32_t swapTrackBrokenSingleton() {
    ++g_swapBrokenSingletonTries;
    return g_swapBrokenSingletonTries;
}

void swapNotifyStage2Ctor(std::string_view tag) {
    if (!g_swapOrderLog.empty()) {
        g_swapOrderLog += ",";
    }
    g_swapOrderLog += "stage2:" + std::string(tag);
}

std::string swapTrackStage3(std::string_view fromStage2) {
    if (!g_swapOrderLog.empty()) {
        g_swapOrderLog += ",";
    }
    g_swapOrderLog += "stage3:" + std::string(fromStage2);
    return "s3[" + std::string(fromStage2) + "]";
}

int32_t swapAttemptHotSwapInsideNative() {
    if (g_swapActiveSpace != nullptr && g_swapReentryPatch != nullptr) {
        g_swapReentryStatus = yk_space_hot_replace_module(g_swapActiveSpace, g_swapReentryPatch->data(), g_swapReentryPatch->size());
        return static_cast<int32_t>(g_swapReentryStatus);
    }
    return -1;
}

int32_t swapDriveCallbackWithReentryProbe(yk::NInt cbAddr, int32_t a, int32_t b) {
    auto fn = reinterpret_cast<int32_t (*)(int32_t, int32_t)>(cbAddr.value);
    return fn(a, b);
}

static void writeSwapLfFile(const std::filesystem::path& p, const std::string& content) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    CHECK(static_cast<bool>(ofs));
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

static void runYaniBuild(const std::filesystem::path& modDir, bool aot, const std::filesystem::path& outDir) {
    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);
    std::string cmd = "\"" + std::string(YK_YANI_EXE_PATH) + "\" build " + (aot ? "--aot \"" : "--bytecode \"") + modDir.string() + "\" --out \"" + outDir.string() + "\"";
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::string mutableCmd = cmd;
    BOOL ok = CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    CHECK(ok != 0);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CHECK(exitCode == 0);
}

void runSafePointHotSwapAndLiveObjectMigrationTests() {
    std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / ("yk_host_swap_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    // ---- 构建核心 UI/回调模块 v1、v2、panic 回滚版与各种不兼容拒绝变体，同时构建混跑 AOT 调用方模块 hs_aot.ykn ----
    const std::string hsUiV1 = R"(
namespace hs_ui

import std.ffi.*

@Native("swap.track_boot")
internal fun trackBoot(): Int

@Native("swap.track_broken")
internal fun trackBroken(): Int

@Native("swap.notify_stage2")
internal fun notifyStage2(tag: String)

@Native("swap.track_stage3")
internal fun trackStage3(tag: String): String

@Native("swap.try_reenter_hotswap")
internal fun tryReenterHotSwap(): Int

@Native("swap.drive_cb")
internal fun driveCb(addr: NInt, a: Int, b: Int): Int

public const val EXPORTED_CONST: Int = 7

public inline fun exportedInline(v: Int): Int = v + 1

public interface Drawable {
    public fun draw(): String
}

public struct Pt(public val x: Int, public val y: Int)

public enum Badge {
    None,
    Code(n: Int),
}

public class TagBox(public val tag: String) {
    init {
        if (tag == "BOOM_STAGE2") {
            panic("stage2-ctor-panic")
        }
        notifyStage2(tag)
    }
}

public class Button(public val label: String, public var clicks: Int) : Drawable {
    internal companion {
        public var themePrefix: String = "v1"
        public fun describeCompanion(): String = "comp1:" + themePrefix
    }

    public override fun draw(): String = "v1:draw:" + label + ":" + clicks.toString() + ":" + Button.themePrefix
    public fun toString(): String = "v1:str:" + label + "#" + clicks.toString()
    public fun equals(other: Button): Boolean = label == other.label && clicks == other.clicks
    public fun hashCode(): Int = clicks + 100
    public fun calcScore(mult: Int): Int = clicks * mult + 1
}

public class Ephemeral(public val code: Int)

public object Theme {
    public var accent: String = "blue"
    public fun summary(): String = "theme1:" + accent
}

public object BrokenOnce {
    public val v: Int = initBroken()
}

internal fun initBroken(): Int {
    val n = trackBroken()
    panic("broken-singleton-v1:" + n.toString())
}

@Native("swap.seed")
public val SEED: Int

public var bootMark: Int = trackBoot()
public var liveTitle: String = "initial"
public lateinit var lateMemo: String

internal var gOpenCb: NativeCallback<(Int, Int) -> Int>? = null
internal var gReentryProbeMode: Boolean = false

public fun topCalc(a: Int, b: Int): Int {
    if (gReentryProbeMode) {
        return tryReenterHotSwap()
    }
    return a + b + SEED
}

public fun makeButton(label: String, clicks: Int): Button = Button(label, clicks)
public fun makeDrawable(label: String, clicks: Int): Drawable = Button(label, clicks)
public fun makeAnonDrawable(suffix: String): Drawable {
    return object : Drawable {
        public override fun draw(): String = "v1:anon:" + liveTitle + suffix
    }
}

public fun makeTopClosure(): (Int, Int) -> Int = ::topCalc
public fun makeBoundClosure(btn: Button): (Int) -> Int = btn::calcScore

public fun makeCompatLambda(scale: Int): (Int) -> String {
    val pfx = "cap"
    return { x: Int -> "v1:compat:" + pfx + ":" + (x * scale).toString() }
}

public fun makeIncompatLambda(base: Int): (Int) -> String {
    return { x: Int -> "v1:incompat:" + liveTitle + ":" + (base + x).toString() }
}

public fun installOpenCallback(): NInt {
    val cb = nativeCallback(::topCalc)
    gOpenCb = cb
    return cb.address
}

public fun closeOpenCallback() {
    val cb = gOpenCb
    gOpenCb = null
    cb?.close()
}

public fun testHotSwapInsideActiveCallback(): Int {
    val addr = gOpenCb!!.address
    gReentryProbeMode = true
    val rc = driveCb(addr, 1, 2)
    gReentryProbeMode = false
    return rc
}

public fun testHotSwapInsideNative(): Int = tryReenterHotSwap()

public fun mutateV1State(newTitle: String, memo: String, accent: String, compPrefix: String) {
    liveTitle = newTitle
    lateMemo = memo
    Theme.accent = accent
    Button.themePrefix = compPrefix
}

public fun readThemeInstance(): AnyRef = Theme
public fun readCompanionInstance(): AnyRef = Button
public fun touchBrokenSingleton(): Int = BrokenOnce.v
public fun readStateDigest(): String = SEED.toString() + "|" + bootMark.toString() + "|" + liveTitle + "|" + lateMemo + "|" + Theme.summary() + "|" + Button.describeCompanion()
public fun renderForAot(x: Int): String = "v1:export:" + (x + SEED).toString()
public fun makeEphemeral(c: Int): AnyRef = Ephemeral(c)
public fun drawViaVm(d: Drawable): String = d.draw()
public fun strViaVm(a: AnyRef): String = a.toString()
public fun hashViaVm(a: AnyRef): Int = a.hashCode()
public fun eqViaVm(a: AnyRef, b: AnyRef): Boolean = (a == b)
)";

    const std::string hsAotCallerSrc = R"(
namespace hs_aot

import hs_ui.*

internal var stashedDrawable: Drawable? = null

public fun stashInAot(d: Drawable) {
    stashedDrawable = d
}

public fun drawStashedFromAot(): String = stashedDrawable!!.draw()
public fun strFromAot(a: AnyRef): String = a.toString()
public fun hashFromAot(a: AnyRef): Int = a.hashCode()
public fun eqFromAot(a: AnyRef, b: AnyRef): Boolean = (a == b)
public fun callVmExportFromAot(x: Int): String = renderForAot(x) + "|c=" + EXPORTED_CONST.toString() + "|i=" + exportedInline(x).toString()
)";

    // v2：在既有顶层变量与 @Native val 之前插入全新的 @Native val PREFIX_BOX 与全新的普通顶层 val insertedStage3（使后续所有全局槽下标整体后移），
    // 同时更新 Button.draw / toString / equals / hashCode、兼容匿名对象、topCalc、calcScore、兼容 Lambda，改变不兼容 Lambda 捕获列表，并新增 object AddedInV2
    const std::string hsUiV2 = R"(
namespace hs_ui

import std.ffi.*

@Native("swap.track_boot")
internal fun trackBoot(): Int

@Native("swap.track_broken")
internal fun trackBroken(): Int

@Native("swap.notify_stage2")
internal fun notifyStage2(tag: String)

@Native("swap.track_stage3")
internal fun trackStage3(tag: String): String

@Native("swap.try_reenter_hotswap")
internal fun tryReenterHotSwap(): Int

@Native("swap.drive_cb")
internal fun driveCb(addr: NInt, a: Int, b: Int): Int

public const val EXPORTED_CONST: Int = 7

public inline fun exportedInline(v: Int): Int = v + 1

public interface Drawable {
    public fun draw(): String
}

public struct Pt(public val x: Int, public val y: Int)

public enum Badge {
    None,
    Code(n: Int),
}

public class TagBox(public val tag: String) {
    init {
        if (tag == "BOOM_STAGE2") {
            panic("stage2-ctor-panic")
        }
        notifyStage2(tag)
    }
}

public class Button(public val label: String, public var clicks: Int) : Drawable {
    internal companion {
        public var themePrefix: String = "v1"
        public fun describeCompanion(): String = "comp2:" + themePrefix
    }

    public override fun draw(): String = "v2:draw:[" + label + "/" + clicks.toString() + "/" + Button.themePrefix + "]"
    public fun toString(): String = "v2:str:[" + label + "=" + clicks.toString() + "]"
    public fun equals(other: Button): Boolean = label == other.label
    public fun hashCode(): Int = clicks * 10 + 777
    public fun calcScore(mult: Int): Int = clicks * mult + 2000
}

public class Ephemeral(public val code: Int)

public object Theme {
    public var accent: String = "blue"
    public fun summary(): String = "theme2:" + accent
}

public object BrokenOnce {
    public val v: Int = initBroken()
}

public object AddedInV2 {
    public val msg: String = "fresh-v2:" + liveTitle
}

internal fun initBroken(): Int {
    val n = trackBroken()
    panic("broken-singleton-v2:" + n.toString())
}

@Native("swap.prefix_box")
public val PREFIX_BOX: TagBox

public val insertedStage3: String = trackStage3(PREFIX_BOX.tag)

@Native("swap.seed")
public val SEED: Int

public var bootMark: Int = trackBoot()
public var liveTitle: String = "should-not-overwrite"
public lateinit var lateMemo: String

internal var gOpenCb: NativeCallback<(Int, Int) -> Int>? = null
internal var gReentryProbeMode: Boolean = false

public fun topCalc(a: Int, b: Int): Int {
    if (gReentryProbeMode) {
        return tryReenterHotSwap()
    }
    return (a * 100) + b + SEED
}

public fun makeButton(label: String, clicks: Int): Button = Button(label, clicks)
public fun makeDrawable(label: String, clicks: Int): Drawable = Button(label, clicks)
public fun makeAnonDrawable(suffix: String): Drawable {
    return object : Drawable {
        public override fun draw(): String = "v2:anon:[" + liveTitle + suffix + "]"
    }
}

public fun makeTopClosure(): (Int, Int) -> Int = ::topCalc
public fun makeBoundClosure(btn: Button): (Int) -> Int = btn::calcScore

public fun makeCompatLambda(scale: Int): (Int) -> String {
    val pfx = "cap"
    return { x: Int -> "v2:compat:" + pfx + ":" + (x * scale + 900).toString() }
}

public fun makeIncompatLambda(base: Int): (Int) -> String {
    return { x: Int -> "v2:incompat:" + liveTitle + ":" + (base + x).toString() }
}

public fun installOpenCallback(): NInt {
    val cb = nativeCallback(::topCalc)
    gOpenCb = cb
    return cb.address
}

public fun closeOpenCallback() {
    val cb = gOpenCb
    gOpenCb = null
    cb?.close()
}

public fun testHotSwapInsideActiveCallback(): Int {
    val addr = gOpenCb!!.address
    gReentryProbeMode = true
    val rc = driveCb(addr, 1, 2)
    gReentryProbeMode = false
    return rc
}

public fun testHotSwapInsideNative(): Int = tryReenterHotSwap()

public fun mutateV1State(newTitle: String, memo: String, accent: String, compPrefix: String) {
    liveTitle = newTitle
    lateMemo = memo
    Theme.accent = accent
    Button.themePrefix = compPrefix
}

public fun readThemeInstance(): AnyRef = Theme
public fun readCompanionInstance(): AnyRef = Button
public fun touchBrokenSingleton(): Int = BrokenOnce.v
public fun readAddedSingleton(): String = AddedInV2.msg
public fun readInsertedStage3(): String = insertedStage3
public fun readStateDigest(): String = SEED.toString() + "|" + bootMark.toString() + "|" + liveTitle + "|" + lateMemo + "|" + Theme.summary() + "|" + Button.describeCompanion()
public fun renderForAot(x: Int): String = "v2:export:" + (x * 10 + SEED).toString()
public fun makeEphemeral(c: Int): AnyRef = Ephemeral(c)
public fun drawViaVm(d: Drawable): String = d.draw()
public fun strViaVm(a: AnyRef): String = a.toString()
public fun hashViaVm(a: AnyRef): Int = a.hashCode()
public fun eqViaVm(a: AnyRef, b: AnyRef): Boolean = (a == b)
)";

    // v3Panic：新增顶层变量在初始化途中先分配若干对象再触发 panic，验证原子回滚后 v2 完全无损且无 GC UAF
    std::string hsUiV3InitPanic = hsUiV2 + R"(
internal fun boomDuringHotSwapInit(): Int {
    val tmpBtn = Button("rollback-garbage", 99)
    if (tmpBtn.clicks == 99) {
        panic("hot-swap-stage3-boom")
    }
    return 0
}
public val badNewGlobal: Int = boomDuringHotSwapInit()
)";

    // v3Stage2Panic：新增一个 @Native val，其延迟构造器触发 panic，验证阶段 ② 回滚
    std::string hsUiV3Stage2Panic = hsUiV2 + R"(
@Native("swap.boom_box")
public val BOOM_BOX: TagBox
)";

    writeSwapLfFile(tmpDir / "proj_v1/hs_ui/yaniko.module.yaml", "name: hs_ui\n");
    writeSwapLfFile(tmpDir / "proj_v1/hs_ui/src/Ui.yk", hsUiV1);
    writeSwapLfFile(tmpDir / "proj_v1/hs_aot/yaniko.module.yaml", "name: hs_aot\ndependencies:\n  hs_ui:\n    path: ../hs_ui\n    api: true\n");
    writeSwapLfFile(tmpDir / "proj_v1/hs_aot/src/AotCaller.yk", hsAotCallerSrc);

    runYaniBuild(tmpDir / "proj_v1/hs_aot", true, tmpDir / "out_aot");
    runYaniBuild(tmpDir / "proj_v1/hs_aot", false, tmpDir / "out_aot_ykb");

    auto uiV1Bytes = readFileBytes((tmpDir / "out_aot_ykb/hs_ui.ykb").string().c_str());
    auto aotCallerYknPath = tmpDir / "out_aot/hs_aot.ykn";
    auto aotCallerAsYkbBytes = readFileBytes((tmpDir / "out_aot_ykb/hs_aot.ykb").string().c_str());

    auto buildUiVariant = [&](const std::string& src) { return compileInlineSourceToBytecode("hs_ui", src); };

    auto uiV2Bytes = buildUiVariant(hsUiV2);
    auto uiV3PanicBytes = buildUiVariant(hsUiV3InitPanic);
    auto uiV3Stage2PanicBytes = buildUiVariant(hsUiV3Stage2Panic);

    // 预编译全部不兼容拒绝变体（基于 hsUiV2 单点篡改）
    auto replaceOnce = [](std::string s, const std::string& from, const std::string& to) {
        size_t pos = s.find(from);
        CHECK(pos != std::string::npos);
        s.replace(pos, from.size(), to);
        return s;
    };

    auto uiBadClassLayout = buildUiVariant(
        replaceOnce(hsUiV2, "public class Button(public val label: String, public var clicks: Int) : Drawable {", "public class Button(public val label: String, public var clicks: Int, public var extraField: Long = 0L) : Drawable {"));
    auto uiBadStructLayout = buildUiVariant(replaceOnce(hsUiV2, "public struct Pt(public val x: Int, public val y: Int)", "public struct Pt(public val x: Int, public val y: Int, public val z: Int)"));
    auto uiBadEnumLayout = buildUiVariant(replaceOnce(hsUiV2, "    Code(n: Int),", "    Code(n: Long, tag: String),"));
    auto uiBadIfaceList = buildUiVariant(replaceOnce(replaceOnce(hsUiV2, "public interface Drawable {", "public interface ExtraIface { public fun ping(): Int }\npublic interface Drawable {"),
                                                     "public class Button(public val label: String, public var clicks: Int) : Drawable {",
                                                     "public class Button(public val label: String, public var clicks: Int) : Drawable, ExtraIface {\n    public override fun ping(): Int = 1"));
    std::vector<uint8_t> uiBadIfaceSig;
    {
        std::string badIfSrc = hsUiV2;
        badIfSrc = replaceOnce(badIfSrc, "    public fun draw(): String", "    public fun draw(arg: Int): String");
        badIfSrc =
            replaceOnce(badIfSrc, "    public override fun draw(): String = \"v2:draw:[\" + label + \"/\" + clicks.toString() + \"/\" + Button.themePrefix + \"]\"", "    public override fun draw(arg: Int): String = label + arg.toString()");
        badIfSrc = replaceOnce(badIfSrc, "        public override fun draw(): String = \"v2:anon:[\" + liveTitle + suffix + \"]\"", "        public override fun draw(arg: Int): String = liveTitle + arg.toString()");
        badIfSrc = replaceOnce(badIfSrc, "public fun drawViaVm(d: Drawable): String = d.draw()", "public fun drawViaVm(d: Drawable): String = d.draw(0)");
        uiBadIfaceSig = buildUiVariant(badIfSrc);
    }
    auto uiBadDeletedLiveClass = buildUiVariant(
        replaceOnce(replaceOnce(hsUiV2, "public class Ephemeral(public val code: Int)", "// deleted Ephemeral"), "public fun makeEphemeral(c: Int): AnyRef = Ephemeral(c)", "public fun makeEphemeral(c: Int): AnyRef = \"gone\""));
    auto uiBadIncompatLambda = buildUiVariant(
        replaceOnce(hsUiV2, "    return { x: Int -> \"v2:incompat:\" + liveTitle + \":\" + (base + x).toString() }", "    val extraSalt = \"salt2\"\n    return { x: Int -> \"v2:incompat:\" + extraSalt + \":\" + (base + x).toString() }"));
    auto uiBadGlobalType = buildUiVariant(replaceOnce(hsUiV2, "public var bootMark: Int = trackBoot()", "public var bootMark: Long = 999L"));
    auto uiBadAotSig =
        buildUiVariant(replaceOnce(hsUiV2, "public fun renderForAot(x: Int): String = \"v2:export:\" + (x * 10 + SEED).toString()", "public fun renderForAot(x: Int, extra: Int): String = \"v2:export:\" + (x + extra).toString()"));
    auto uiBadAotConst = buildUiVariant(replaceOnce(hsUiV2, "public const val EXPORTED_CONST: Int = 7", "public const val EXPORTED_CONST: Int = 888"));
    auto uiBadAotInline = buildUiVariant(replaceOnce(hsUiV2, "public inline fun exportedInline(v: Int): Int = v + 1", "public inline fun exportedInline(v: Int): Int = v + 99"));

    // 在常规 GC 与 YK_GC_STRESS=1 双重压力下跑通完整热替换与存量对象/闭包/NativeCallback/AOT 混跑迁移矩阵
    for (int gcStress : {0, 1}) {
        g_swapBootSideEffects = 0;
        g_swapBrokenSingletonTries = 0;
        g_swapOrderLog.clear();

        YkSpace* sp = yk_space_create();
        yk_space_set_gc_stress(sp, gcStress);
        yk_space_set_external_enabled(sp, 1);
        CHECK(yk_space_register_std_natives(sp) == YK_OK);
        CHECK(yk::bind_native<&swapTrackBoot>(sp, "swap.track_boot") == YK_OK);
        CHECK(yk::bind_native<&swapTrackBrokenSingleton>(sp, "swap.track_broken") == YK_OK);
        CHECK(yk::bind_native<&swapNotifyStage2Ctor>(sp, "swap.notify_stage2") == YK_OK);
        CHECK(yk::bind_native<&swapTrackStage3>(sp, "swap.track_stage3") == YK_OK);
        CHECK(yk::bind_native<&swapAttemptHotSwapInsideNative>(sp, "swap.try_reenter_hotswap") == YK_OK);
        CHECK(yk::bind_native<&swapDriveCallbackWithReentryProbe>(sp, "swap.drive_cb") == YK_OK);

        CHECK(yk::provide_val(sp, "swap.seed", int32_t{5}) == YK_OK);
        CHECK(yk::provide_construct_args(sp, "swap.prefix_box", "hs_ui.TagBox", "cfgV2") == YK_OK);
        CHECK(yk::provide_construct_args(sp, "swap.boom_box", "hs_ui.TagBox", "BOOM_STAGE2") == YK_OK);

        CHECK(yk_space_load_module_file(sp, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
        CHECK(yk_space_load_module(sp, uiV1Bytes.data(), uiV1Bytes.size(), nullptr, 0u) == YK_OK);
        CHECK(yk_space_load_module_file(sp, aotCallerYknPath.string().c_str(), nullptr, 0u) == YK_OK);

        CHECK(g_swapBootSideEffects == 1);
        CHECK(g_swapOrderLog == "boot1");

        // 1. 热替换前创建存量堆对象（Button x3、兼容匿名对象、Ephemeral）、单例、闭包与打开的 NativeCallback
        auto makeBtn = [&](const char* lbl, int32_t clicks) -> void* {
            YkString* s = yk_string_from_cstr(sp, lbl);
            yk_root_add(sp, s);
            struct {
                YkString* label;
                int32_t clicks;
            } args = {s, clicks};
            void* out = nullptr;
            CHECK(hostCall(sp, "hs_ui", "makeButton", {"String", "Int"}, "hs_ui.Button", &args, &out) == YK_OK);
            yk_root_remove(sp, s);
            CHECK(out != nullptr);
            yk_root_add(sp, out);
            return out;
        };

        void* btnA = makeBtn("Save", 10);
        void* btnB = makeBtn("Save", 10);
        void* btnDiffClicks = makeBtn("Save", 99);
        CHECK(yk::set_prop(sp, "hs_ui.Button", btnA, "clicks", int32_t{42}) == YK_OK);
        CHECK(yk::set_prop(sp, "hs_ui.Button", btnB, "clicks", int32_t{42}) == YK_OK);
        int32_t idHashBefore = yk_object_identity_hash(sp, btnA);

        // 将存量 btnA 存入 AOT 模块的全局 Drawable 槽位
        CHECK(hostCall(sp, "hs_aot", "stashInAot", {"hs_ui.Drawable"}, "Unit", &btnA, nullptr) == YK_OK);

        // 创建存量匿名对象 object : Drawable 与 Ephemeral 实例
        void* anonBefore = nullptr;
        {
            YkString* sfx = yk_string_from_cstr(sp, "!");
            yk_root_add(sp, sfx);
            CHECK(hostCall(sp, "hs_ui", "makeAnonDrawable", {"String"}, "hs_ui.Drawable", &sfx, &anonBefore) == YK_OK);
            yk_root_remove(sp, sfx);
            CHECK(anonBefore != nullptr);
            yk_root_add(sp, anonBefore);
        }
        void* liveEphemeral = nullptr;
        {
            int32_t code = 77;
            CHECK(hostCall(sp, "hs_ui", "makeEphemeral", {"Int"}, "AnyRef", &code, &liveEphemeral) == YK_OK);
            yk_root_add(sp, liveEphemeral);
        }

        // 修改 v1 顶层变量、lateinit var、object Theme 与 Button.Companion，并触发 BrokenOnce 永久失败态
        {
            YkString* s1 = yk_string_from_cstr(sp, "edited-title");
            yk_root_add(sp, s1);
            YkString* s2 = yk_string_from_cstr(sp, "ready-memo");
            yk_root_add(sp, s2);
            YkString* s3 = yk_string_from_cstr(sp, "crimson");
            yk_root_add(sp, s3);
            YkString* s4 = yk_string_from_cstr(sp, "dark");
            yk_root_add(sp, s4);
            struct {
                YkString* a;
                YkString* b;
                YkString* c;
                YkString* d;
            } margs = {s1, s2, s3, s4};
            CHECK(hostCall(sp, "hs_ui", "mutateV1State", {"String", "String", "String", "String"}, "Unit", &margs, nullptr) == YK_OK);
            CHECK(hostUnbind(sp, "hs_ui", "mutateV1State", {"String", "String", "String", "String"}, "Unit") == YK_OK);
            yk_root_remove(sp, s4);
            yk_root_remove(sp, s3);
            yk_root_remove(sp, s2);
            yk_root_remove(sp, s1);
        }

        void* themePtrV1 = nullptr;
        void* compPtrV1 = nullptr;
        CHECK(hostCall0(sp, "hs_ui", "readThemeInstance", "AnyRef", &themePtrV1) == YK_OK);
        CHECK(themePtrV1 != nullptr);
        yk_root_add(sp, themePtrV1);
        CHECK(hostCall0(sp, "hs_ui", "readCompanionInstance", "AnyRef", &compPtrV1) == YK_OK);
        CHECK(compPtrV1 != nullptr);
        yk_root_add(sp, compPtrV1);

        int32_t dummyBroken = 0;
        CHECK(hostCall0(sp, "hs_ui", "touchBrokenSingleton", "Int", &dummyBroken) == YK_ERR_PANIC);
        CHECK(g_swapBrokenSingletonTries == 1);

        // 创建顶层函数引用闭包、绑定方法闭包、兼容 Lambda、不兼容 Lambda 及打开的 NativeCallback
        YkClosure* topClo = nullptr;
        YkClosure* boundClo = nullptr;
        YkClosure* compatLam = nullptr;
        YkClosure* incompatLamV1 = nullptr;
        CHECK(hostCall0(sp, "hs_ui", "makeTopClosure", "Fn(Int,Int)->Int", &topClo) == YK_OK);
        yk_root_add(sp, topClo);
        CHECK(hostCall(sp, "hs_ui", "makeBoundClosure", {"hs_ui.Button"}, "Fn(Int)->Int", &btnA, &boundClo) == YK_OK);
        yk_root_add(sp, boundClo);
        int32_t scaleArg = 3;
        int32_t baseArg = 50;
        CHECK(hostCall(sp, "hs_ui", "makeCompatLambda", {"Int"}, "Fn(Int)->String", &scaleArg, &compatLam) == YK_OK);
        yk_root_add(sp, compatLam);
        CHECK(hostCall(sp, "hs_ui", "makeIncompatLambda", {"Int"}, "Fn(Int)->String", &baseArg, &incompatLamV1) == YK_OK);
        yk_root_add(sp, incompatLamV1);

        intptr_t cbAddr = 0;
        CHECK(hostCall0(sp, "hs_ui", "installOpenCallback", "NInt", &cbAddr) == YK_OK);
        CHECK(cbAddr != 0);
        auto rawNativeCb = reinterpret_cast<int32_t (*)(int32_t, int32_t)>(cbAddr);
        CHECK(rawNativeCb(8, 6) == 19); // v1: 8 + 6 + 5 = 19

        // 核对 v1 基准虚分派（VM 与 AOT 两侧）
        auto callStr1 = [&](const char* mod, const char* fn, const char* paramSig, void* arg) -> std::string {
            YkString* out = nullptr;
            CHECK(hostCall(sp, mod, fn, {paramSig}, "String", &arg, &out) == YK_OK);
            return std::string(yk_string_data(out), yk_string_len(out));
        };
        auto callStr0 = [&](const char* mod, const char* fn) -> std::string {
            YkString* out = nullptr;
            CHECK(hostCall0(sp, mod, fn, "String", &out) == YK_OK);
            return std::string(yk_string_data(out), yk_string_len(out));
        };

        CHECK(callStr1("hs_ui", "drawViaVm", "hs_ui.Drawable", btnA) == "v1:draw:Save:42:dark");
        CHECK(callStr0("hs_aot", "drawStashedFromAot") == "v1:draw:Save:42:dark");
        CHECK(callStr1("hs_aot", "strFromAot", "AnyRef", btnA) == "v1:str:Save#42");
        CHECK(callStr1("hs_ui", "drawViaVm", "hs_ui.Drawable", anonBefore) == "v1:anon:edited-title!");
        {
            int32_t h1 = 0;
            CHECK(hostCall(sp, "hs_aot", "hashFromAot", {"AnyRef"}, "Int", &btnA, &h1) == YK_OK);
            CHECK(h1 == 142);
            struct {
                void* a;
                void* b;
            } eqSame = {btnA, btnB}, eqDiff = {btnA, btnDiffClicks};
            uint8_t eq1 = 0u, eq2 = 1u;
            CHECK(hostCall(sp, "hs_aot", "eqFromAot", {"AnyRef", "AnyRef"}, "Boolean", &eqSame, &eq1) == YK_OK);
            CHECK(hostCall(sp, "hs_aot", "eqFromAot", {"AnyRef", "AnyRef"}, "Boolean", &eqDiff, &eq2) == YK_OK);
            CHECK(eq1 == 1u);
            CHECK(eq2 == 0u); // v1 equals 同时比较 label 与 clicks
        }

        // 2. 非安全点拒绝测试：在 @Native 调用栈内、在活跃 NativeCallback 内、在非固定线程上调用热替换均返回 YK_ERR_DENIED
        g_swapActiveSpace = sp;
        g_swapReentryPatch = &uiV2Bytes;
        {
            int32_t stFromNative = 0;
            CHECK(hostCall0(sp, "hs_ui", "testHotSwapInsideNative", "Int", &stFromNative) == YK_OK);
            CHECK(stFromNative == static_cast<int32_t>(YK_ERR_DENIED));
            int32_t stFromCb = 0;
            CHECK(hostCall0(sp, "hs_ui", "testHotSwapInsideActiveCallback", "Int", &stFromCb) == YK_OK);
            CHECK(stFromCb == static_cast<int32_t>(YK_ERR_DENIED));
        }
        g_swapActiveSpace = nullptr;
        g_swapReentryPatch = nullptr;

        CHECK(yk_space_pin_current_thread(sp) == YK_OK);
        {
            YkStatus foreignSt = YK_OK;
            std::thread foreign([&]() { foreignSt = yk_space_hot_replace_module(sp, uiV2Bytes.data(), uiV2Bytes.size()); });
            foreign.join();
            CHECK(foreignSt == YK_ERR_DENIED);
        }
        CHECK(yk_space_unpin_thread(sp) == YK_OK);

        // 企图热替换已加载 AOT .ykn 模块（hs_aot）、重复模块批次与未加载模块均须被精确拒绝
        CHECK(yk_space_hot_replace_module(sp, aotCallerAsYkbBytes.data(), aotCallerAsYkbBytes.size()) == YK_ERR_DENIED);
        CHECK(std::string(yk_space_last_error(sp)).find("cannot hot-replace AOT module 'hs_aot'") != std::string::npos);
        {
            YkBytecodePatch dupPatches[2] = {{uiV2Bytes.data(), uiV2Bytes.size()}, {uiV2Bytes.data(), uiV2Bytes.size()}};
            CHECK(yk_space_hot_replace_modules(sp, dupPatches, 2u) == YK_ERR_INVALID_ARG);
            auto unloadedBytes = compileInlineSourceToBytecode("never_loaded_mod", "internal fun main(): Int = 0\n");
            CHECK(yk_space_hot_replace_module(sp, unloadedBytes.data(), unloadedBytes.size()) == YK_ERR_NOT_FOUND);
        }

        // 3. 在安全点执行 hs_ui v1 -> v2 热替换！
        CHECK(yk_space_hot_replace_module(sp, uiV2Bytes.data(), uiV2Bytes.size()) == YK_OK);

        // 3a. 核验新增 @Native val 与新增普通顶层变量严格按 阶段 ② -> 阶段 ③ 顺序执行，且既有顶层变量与 @Native val 绝不重跑初始化器
        CHECK(g_swapBootSideEffects == 1);
        CHECK(g_swapOrderLog == "boot1,stage2:cfgV2,stage3:cfgV2");
        CHECK(callStr0("hs_ui", "readInsertedStage3") == "s3[cfgV2]");
        CHECK(callStr0("hs_ui", "readStateDigest") == "5|101|edited-title|ready-memo|theme2:crimson|comp2:dark");

        // 3b. 单例状态核验：已初始化 object 与 companion 保持 === 指针身份与字段状态；永久失败单例保持永久失败不重试；新增单例按需懒初始化
        {
            void* themePtrV2 = nullptr;
            void* compPtrV2 = nullptr;
            CHECK(hostCall0(sp, "hs_ui", "readThemeInstance", "AnyRef", &themePtrV2) == YK_OK);
            CHECK(hostCall0(sp, "hs_ui", "readCompanionInstance", "AnyRef", &compPtrV2) == YK_OK);
            CHECK(themePtrV2 == themePtrV1);
            CHECK(compPtrV2 == compPtrV1);

            CHECK(hostCall0(sp, "hs_ui", "touchBrokenSingleton", "Int", &dummyBroken) == YK_ERR_PANIC);
            CHECK(g_swapBrokenSingletonTries == 1); // 绝不重跑失败单例初值！

            CHECK(callStr0("hs_ui", "readAddedSingleton") == "fresh-v2:edited-title");
        }

        // 3c. 存量对象动态分派迁移（VM 与 AOT 跨模块调用方两侧）：itable.draw()、toString()、equals()、hashCode() 全部进入 v2，字段与身份哈希不变
        CHECK(yk_object_identity_hash(sp, btnA) == idHashBefore);
        int32_t clicksAfter = 0;
        CHECK(yk::get_prop(sp, "hs_ui.Button", btnA, "clicks", clicksAfter) == YK_OK);
        CHECK(clicksAfter == 42);

        CHECK(callStr1("hs_ui", "drawViaVm", "hs_ui.Drawable", btnA) == "v2:draw:[Save/42/dark]");
        CHECK(callStr0("hs_aot", "drawStashedFromAot") == "v2:draw:[Save/42/dark]");
        CHECK(callStr1("hs_ui", "strViaVm", "AnyRef", btnA) == "v2:str:[Save=42]");
        CHECK(callStr1("hs_aot", "strFromAot", "AnyRef", btnA) == "v2:str:[Save=42]");
        CHECK(callStr1("hs_ui", "drawViaVm", "hs_ui.Drawable", anonBefore) == "v2:anon:[edited-title!]");
        {
            int32_t hVm = 0, hAot = 0;
            CHECK(hostCall(sp, "hs_ui", "hashViaVm", {"AnyRef"}, "Int", &btnA, &hVm) == YK_OK);
            CHECK(hostCall(sp, "hs_aot", "hashFromAot", {"AnyRef"}, "Int", &btnA, &hAot) == YK_OK);
            CHECK(hVm == 42 * 10 + 777 && hAot == 42 * 10 + 777);

            // v2 的 Button.equals 改为仅按 label 相等比较，因此存量 btnA(42) 与 btnDiffClicks(99) 现在在 VM 与 AOT 中都相等！
            struct {
                void* a;
                void* b;
            } eqDiff = {btnA, btnDiffClicks};
            uint8_t eqVm = 0u, eqAot = 0u;
            CHECK(hostCall(sp, "hs_ui", "eqViaVm", {"AnyRef", "AnyRef"}, "Boolean", &eqDiff, &eqVm) == YK_OK);
            CHECK(hostCall(sp, "hs_aot", "eqFromAot", {"AnyRef", "AnyRef"}, "Boolean", &eqDiff, &eqAot) == YK_OK);
            CHECK(eqVm == 1u && eqAot == 1u);

            // AOT 模块调用被热替换 VM 模块的导出函数同样立即路由到 v2
            int32_t xArg = 4;
            YkString* aotImpOut = nullptr;
            CHECK(hostCall(sp, "hs_aot", "callVmExportFromAot", {"Int"}, "String", &xArg, &aotImpOut) == YK_OK);
            CHECK(std::string(yk_string_data(aotImpOut), yk_string_len(aotImpOut)) == "v2:export:45|c=7|i=5");
        }

        // 3d. 存量闭包、打开的 NativeCallback、兼容 Lambda 与不兼容 Lambda（含多轮 GC 清扫保活！）
        {
            struct {
                int32_t a;
                int32_t b;
            } tcArgs = {8, 6};
            int32_t tcOut = 0;
            CHECK(hostCloCall(sp, topClo, {"Int", "Int"}, "Int", &tcArgs, &tcOut) == YK_OK);
            CHECK(tcOut == 811); // v2: 8*100 + 6 + 5 = 811

            int32_t multArg = 3, bcOut = 0;
            CHECK(hostCloCall(sp, boundClo, {"Int"}, "Int", &multArg, &bcOut) == YK_OK);
            CHECK(bcOut == 42 * 3 + 2000); // v2 calcScore

            // 原地保持同一裸 C 函数指针地址的 NativeCallback 下次调用自动执行 v2！
            CHECK(rawNativeCb(8, 6) == 811);

            int32_t lamIn = 4;
            YkString* compatOut = nullptr;
            CHECK(hostCloCall(sp, compatLam, {"Int"}, "String", &lamIn, &compatOut) == YK_OK);
            CHECK(std::string(yk_string_data(compatOut), yk_string_len(compatOut)) == "v2:compat:cap:912"); // 4*3 + 900

            // 兼容 Lambda 捕获未变，存量闭包直接迁入 v2 新体
            for (int gcRound = 0; gcRound < 3; ++gcRound) {
                yk_gc_collect(sp);
                YkString* incOldOut = nullptr;
                CHECK(hostCloCall(sp, incompatLamV1, {"Int"}, "String", &lamIn, &incOldOut) == YK_OK);
                CHECK(std::string(yk_string_data(incOldOut), yk_string_len(incOldOut)) == "v2:incompat:edited-title:54");
            }
            YkClosure* incompatLamV2 = nullptr;
            CHECK(hostCall(sp, "hs_ui", "makeIncompatLambda", {"Int"}, "Fn(Int)->String", &baseArg, &incompatLamV2) == YK_OK);
            yk_root_add(sp, incompatLamV2);
            YkString* incNewOut = nullptr;
            CHECK(hostCloCall(sp, incompatLamV2, {"Int"}, "String", &lamIn, &incNewOut) == YK_OK);
            CHECK(std::string(yk_string_data(incNewOut), yk_string_len(incNewOut)) == "v2:incompat:edited-title:54");
            yk_root_remove(sp, incompatLamV2);
        }

        // 4. 热替换初始化期 panic（阶段 ③ 新增普通顶层变量 panic 与阶段 ② 新增延迟构造 @Native val panic）原子回滚测试
        CHECK(yk_space_hot_replace_module(sp, uiV3PanicBytes.data(), uiV3PanicBytes.size()) == YK_ERR_PANIC);
        CHECK(std::string(yk_space_last_error(sp)).find("hot-swap-stage3-boom") != std::string::npos);
        yk_gc_collect(sp);

        CHECK(yk_space_hot_replace_module(sp, uiV3Stage2PanicBytes.data(), uiV3Stage2PanicBytes.size()) == YK_ERR_PANIC);
        CHECK(std::string(yk_space_last_error(sp)).find("stage2-ctor-panic") != std::string::npos);
        yk_gc_collect(sp);

        // 回滚后存量模块、存量对象、AOT 调用方与 NativeCallback 100% 保持 v2 正常执行
        CHECK(callStr0("hs_aot", "drawStashedFromAot") == "v2:draw:[Save/42/dark]");
        CHECK(callStr0("hs_ui", "readStateDigest") == "5|101|edited-title|ready-memo|theme2:crimson|comp2:dark");
        CHECK(rawNativeCb(7, 2) == 707);

        // 5. 不兼容变更拒绝矩阵：类/struct/enum 布局改变、接口列表/槽签名改变、删除有存活实例的类型、改变顶层变量类型、破坏 AOT 导入方契约
        CHECK(yk_space_hot_replace_module(sp, uiBadClassLayout.data(), uiBadClassLayout.size()) == YK_ERR_BAD_MODULE);
        CHECK(yk_space_hot_replace_module(sp, uiBadStructLayout.data(), uiBadStructLayout.size()) == YK_ERR_BAD_MODULE);
        CHECK(yk_space_hot_replace_module(sp, uiBadEnumLayout.data(), uiBadEnumLayout.size()) == YK_ERR_BAD_MODULE);
        CHECK(yk_space_hot_replace_module(sp, uiBadIfaceList.data(), uiBadIfaceList.size()) == YK_ERR_BAD_MODULE);
        CHECK(yk_space_hot_replace_module(sp, uiBadIfaceSig.data(), uiBadIfaceSig.size()) == YK_ERR_BAD_MODULE);
        CHECK(yk_space_hot_replace_module(sp, uiBadDeletedLiveClass.data(), uiBadDeletedLiveClass.size()) == YK_ERR_BAD_MODULE);
        CHECK(yk_space_hot_replace_module(sp, uiBadIncompatLambda.data(), uiBadIncompatLambda.size()) == YK_ERR_BAD_MODULE);
        CHECK(yk_space_hot_replace_module(sp, uiBadGlobalType.data(), uiBadGlobalType.size()) == YK_ERR_BAD_MODULE);
        CHECK(yk_space_hot_replace_module(sp, uiBadAotSig.data(), uiBadAotSig.size()) == YK_ERR_BAD_MODULE);
        CHECK(yk_space_hot_replace_module(sp, uiBadAotConst.data(), uiBadAotConst.size()) == YK_ERR_BAD_MODULE);
        CHECK(yk_space_hot_replace_module(sp, uiBadAotInline.data(), uiBadAotInline.size()) == YK_ERR_BAD_MODULE);

        // 热替换 B：即便释放最后一个存活实例并执行 GC，删除既有类型 Ephemeral 仍被静态拒绝
        yk_root_remove(sp, liveEphemeral);
        liveEphemeral = nullptr;
        yk_gc_collect(sp);
        CHECK(yk_space_hot_replace_module(sp, uiBadDeletedLiveClass.data(), uiBadDeletedLiveClass.size()) == YK_ERR_BAD_MODULE);
        CHECK(callStr0("hs_aot", "drawStashedFromAot") == "v2:draw:[Save/42/dark]");

        // 释放不兼容旧 Lambda 根并执行 GC 清扫，验证零泄漏零崩溃
        yk_root_remove(sp, incompatLamV1);
        incompatLamV1 = nullptr;
        yk_gc_collect(sp);

        CHECK(hostCall0(sp, "hs_ui", "closeOpenCallback", "Unit", nullptr) == YK_OK);
        yk_root_remove(sp, compatLam);
        yk_root_remove(sp, boundClo);
        yk_root_remove(sp, topClo);
        yk_root_remove(sp, compPtrV1);
        yk_root_remove(sp, themePtrV1);
        yk_root_remove(sp, anonBefore);
        yk_root_remove(sp, btnDiffClicks);
        yk_root_remove(sp, btnB);
        yk_root_remove(sp, btnA);
        yk_space_destroy(sp);
    }

    // ---- 6. 多模块成批原子热替换（yk_space_hot_replace_modules 同步替换 mm_lib.ykb + mm_app.ykb，跨越 const val / inline / 导出签名联动升级） ----
    {
        const std::string mmLibV1 = R"(
namespace mm_lib

public const val PROTO_VER: Int = 1
public var libTicks: Int = 10

public inline fun wrapTag(s: String): String = "[v1:" + s + "]"
public fun calcTotal(a: Int): Int = a + libTicks + PROTO_VER
public fun bumpLibTicks(d: Int) { libTicks += d }
)";
        const std::string mmAppV1 = R"(
namespace mm_app

import mm_lib.*

public var appRuns: Int = 0

public fun runBatchProbe(x: Int): String {
    appRuns += 1
    return wrapTag(calcTotal(x).toString()) + "#runs=" + appRuns.toString() + "#ver=" + PROTO_VER.toString()
}
)";
        const std::string mmLibV2 = R"(
namespace mm_lib

public const val PROTO_VER: Int = 2
public var libTicks: Int = 10

public inline fun wrapTag(s: String): String = "<v2:" + s + ">"
public fun calcTotal(a: Int): Int = a + libTicks + PROTO_VER
public fun calcTotalV2(a: Int, bonus: Int): Int = a * 10 + bonus + libTicks + PROTO_VER
public fun bumpLibTicks(d: Int) { libTicks += d }
)";
        const std::string mmAppV2 = R"(
namespace mm_app

import mm_lib.*

public var appRuns: Int = 0

public fun runBatchProbe(x: Int): String {
    appRuns += 1
    return wrapTag(calcTotalV2(x, 5).toString()) + "#runs=" + appRuns.toString() + "#ver=" + PROTO_VER.toString()
}
)";
        const std::string mmLibBadSig = R"(
namespace mm_lib

public const val PROTO_VER: Int = 2
public var libTicks: Int = 10

public inline fun wrapTag(s: String): String = "<v2:" + s + ">"
public fun calcTotal(a: Int, bonus: Int): Int = a * 10 + bonus + libTicks + PROTO_VER
public fun bumpLibTicks(d: Int) { libTicks += d }
)";
        const std::string mmAppBadSig = R"(
namespace mm_app

import mm_lib.*

public var appRuns: Int = 0

public fun runBatchProbe(x: Int): String {
    appRuns += 1
    return wrapTag(calcTotal(x, 5).toString()) + "#runs=" + appRuns.toString() + "#ver=" + PROTO_VER.toString()
}
)";

        writeSwapLfFile(tmpDir / "mm_v1/mm_lib/yaniko.module.yaml", "name: mm_lib\n");
        writeSwapLfFile(tmpDir / "mm_v1/mm_lib/src/Lib.yk", mmLibV1);
        writeSwapLfFile(tmpDir / "mm_v1/mm_app/yaniko.module.yaml", "name: mm_app\ndependencies:\n  mm_lib:\n    path: ../mm_lib\n");
        writeSwapLfFile(tmpDir / "mm_v1/mm_app/src/App.yk", mmAppV1);
        runYaniBuild(tmpDir / "mm_v1/mm_app", false, tmpDir / "mm_out_v1");

        writeSwapLfFile(tmpDir / "mm_v2/mm_lib/yaniko.module.yaml", "name: mm_lib\n");
        writeSwapLfFile(tmpDir / "mm_v2/mm_lib/src/Lib.yk", mmLibV2);
        writeSwapLfFile(tmpDir / "mm_v2/mm_app/yaniko.module.yaml", "name: mm_app\ndependencies:\n  mm_lib:\n    path: ../mm_lib\n");
        writeSwapLfFile(tmpDir / "mm_v2/mm_app/src/App.yk", mmAppV2);
        runYaniBuild(tmpDir / "mm_v2/mm_app", false, tmpDir / "mm_out_v2");

        writeSwapLfFile(tmpDir / "mm_bad/mm_lib/yaniko.module.yaml", "name: mm_lib\n");
        writeSwapLfFile(tmpDir / "mm_bad/mm_lib/src/Lib.yk", mmLibBadSig);
        writeSwapLfFile(tmpDir / "mm_bad/mm_app/yaniko.module.yaml", "name: mm_app\ndependencies:\n  mm_lib:\n    path: ../mm_lib\n");
        writeSwapLfFile(tmpDir / "mm_bad/mm_app/src/App.yk", mmAppBadSig);
        runYaniBuild(tmpDir / "mm_bad/mm_app", false, tmpDir / "mm_out_bad");

        auto mmLib1 = readFileBytes((tmpDir / "mm_out_v1/mm_lib.ykb").string().c_str());
        auto mmApp1 = readFileBytes((tmpDir / "mm_out_v1/mm_app.ykb").string().c_str());
        auto mmLib2 = readFileBytes((tmpDir / "mm_out_v2/mm_lib.ykb").string().c_str());
        auto mmApp2 = readFileBytes((tmpDir / "mm_out_v2/mm_app.ykb").string().c_str());
        auto mmLibBad = readFileBytes((tmpDir / "mm_out_bad/mm_lib.ykb").string().c_str());
        auto mmAppBad = readFileBytes((tmpDir / "mm_out_bad/mm_app.ykb").string().c_str());

        for (int gcStress : {0, 1}) {
            YkSpace* sp = yk_space_create();
            yk_space_set_gc_stress(sp, gcStress);
            CHECK(yk_space_register_std_natives(sp) == YK_OK);
            CHECK(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u) == YK_OK);
            CHECK(yk_space_load_module(sp, mmLib1.data(), mmLib1.size(), nullptr, 0u) == YK_OK);
            CHECK(yk_space_load_module(sp, mmApp1.data(), mmApp1.size(), nullptr, 0u) == YK_OK);

            int32_t dArg = 20;
            CHECK(hostCall(sp, "mm_lib", "bumpLibTicks", {"Int"}, "Unit", &dArg, nullptr) == YK_OK); // libTicks = 30
            int32_t xArg = 4;
            YkString* out1 = nullptr;
            CHECK(hostCall(sp, "mm_app", "runBatchProbe", {"Int"}, "String", &xArg, &out1) == YK_OK);
            CHECK(std::string(yk_string_data(out1), yk_string_len(out1)) == "[v1:35]#runs=1#ver=1");

            // 单独替换 mm_lib 或单独替换 mm_app 均因跨模块契约不一致被拒绝，且既有状态无损
            CHECK(yk_space_hot_replace_module(sp, mmLib2.data(), mmLib2.size()) == YK_ERR_BAD_MODULE);
            CHECK(yk_space_hot_replace_module(sp, mmApp2.data(), mmApp2.size()) == YK_ERR_BAD_MODULE);

            // 热替换 B：即便连同下游一起成批提交，修改既有函数 calcTotal 签名仍须被静态拒绝
            YkBytecodePatch badBatch[2] = {{mmAppBad.data(), mmAppBad.size()}, {mmLibBad.data(), mmLibBad.size()}};
            CHECK(yk_space_hot_replace_modules(sp, badBatch, 2u) == YK_ERR_BAD_MODULE);

            // 以逆拓扑序 [mm_app, mm_lib] 传入保留既有签名并新增 calcTotalV2 的成批热替换，原子成功并保留两模块顶层变量（libTicks=30, appRuns=1）
            YkBytecodePatch batch[2] = {{mmApp2.data(), mmApp2.size()}, {mmLib2.data(), mmLib2.size()}};
            CHECK(yk_space_hot_replace_modules(sp, batch, 2u) == YK_OK);

            YkString* out2 = nullptr;
            CHECK(hostCall(sp, "mm_app", "runBatchProbe", {"Int"}, "String", &xArg, &out2) == YK_OK);
            // calcTotalV2(4, 5) = 4*10 + 5 + 30 + 2 = 77, appRuns = 2
            CHECK(std::string(yk_string_data(out2), yk_string_len(out2)) == "<v2:77>#runs=2#ver=2");

            yk_space_destroy(sp);
        }
    }

    std::filesystem::remove_all(tmpDir, ec);
}

int32_t devHostBonus(int32_t x) {
    return x + 10;
}

void runEmbeddedDevHotReloadHostMatrixTests() {
    std::error_code ec;
    std::filesystem::path tmpDir = std::filesystem::temp_directory_path(ec) / ("yk_dev_host_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()));
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    const std::string devLibV1 = R"(
namespace dev_lib

import std.ffi.*

@Native("dev.seed")
public val hostSeed: Int

@Native("dev.bonus")
public fun hostBonus(x: Int): Int

public const val UNUSED_TAG: Int = 1
public const val MAX_ITEMS: Int = 100
public const val AOT_LIMIT: Int = 50

public interface Drawable {
    public fun draw(): String
}

public object Theme {
    public var mode: String = "light"
    public const val BORDER: Int = 2
}

public class Button(public val label: String, public var clicks: Int) : Drawable {
    public companion {
        public const val PAD: Int = 4
    }

    public override fun draw(): String = "v1:btn:" + label + ":" + clicks.toString() + ":" + Theme.mode
    public fun toString(): String = "v1:str:" + label + "#" + clicks.toString()
    public fun equals(other: Button): Boolean = label == other.label && clicks == other.clicks
    public fun hashCode(): Int = clicks + 10
}

public var libCounter: Int = 0
internal var gOpenCb: NativeCallback<(Int, Int) -> Int>? = null

public fun cbCalc(a: Int, b: Int): Int = a + b + hostSeed

public fun installOpenCb(): NInt {
    val cb = nativeCallback(::cbCalc)
    gOpenCb = cb
    return cb.address
}

public fun closeOpenCb() {
    val cb = gOpenCb
    gOpenCb = null
    cb?.close()
}

public fun makeButton(label: String, clicks: Int): Button = Button(label, clicks)
public fun setThemeMode(m: String) { Theme.mode = m }
public fun getThemeRef(): AnyRef = Theme
public fun bumpLibCounter(d: Int): Int {
    libCounter += d
    return libCounter + hostBonus(hostSeed)
}

public inline fun fmtBadge(s: String): String = "[v1:" + s + "]"
public fun calcWithDefault(x: Int, step: Int = 10): Int = x + step
public fun <T> specIdentity(v: T): T = v

public fun widgetHelper(x: AnyRef): String = "generic"

public fun <T: AnyRef> filterMatch(candidate: AnyRef, sample: T): String {
    if (candidate is T) {
        return "v1_hit:" + widgetHelper(sample)
    }
    return "v1_miss:" + widgetHelper(sample)
}
)";

    const std::string devAppV1 = R"(
namespace dev_app

import dev_lib.*

public var appRuns: Int = 0

public fun runApp(d: Drawable): String {
    appRuns += 1
    val num = MAX_ITEMS + Theme.BORDER + Button.PAD + calcWithDefault(5) + specIdentity<Int>(3)
    return fmtBadge(num.toString()) + "|" + d.draw() + "|runs=" + appRuns.toString()
}
)";

    const std::string devAotSrc = R"(
namespace dev_aot

import dev_lib.*

internal class MyWidget(public val title: String) : Drawable {
    public override fun draw(): String = "widget:" + title
}

internal var gStashedDrawable: Drawable? = null

public fun stashDrawable(d: Drawable) {
    gStashedDrawable = d
}

public fun clearStash() {
    gStashedDrawable = null
}

public fun inspectFromAot(other: AnyRef, matchSelf: Boolean): String {
    val d = gStashedDrawable!!
    val asAny: AnyRef = d
    val eq = asAny == other
    val w = MyWidget("panel")
    val cand: AnyRef = if (matchSelf) w else asAny
    return d.draw() + "|" + asAny.toString() + "|eq=" + eq.toString() + "|" + filterMatch<MyWidget>(cand, w) + "|lim=" + AOT_LIMIT.toString()
}
)";

    // 先构建 dev_aot.ykn 产物
    writeSwapLfFile(tmpDir / "build_aot/dev_lib/yaniko.module.yaml", "name: dev_lib\n");
    writeSwapLfFile(tmpDir / "build_aot/dev_lib/src/Lib.yk", devLibV1);
    writeSwapLfFile(tmpDir / "build_aot/dev_aot/yaniko.module.yaml", "name: dev_aot\ndependencies:\n  dev_lib:\n    path: ../dev_lib\n    api: true\n");
    writeSwapLfFile(tmpDir / "build_aot/dev_aot/src/Aot.yk", devAotSrc);
    runYaniBuild(tmpDir / "build_aot/dev_aot", true, tmpDir / "aot_out");
    std::filesystem::path devAotYkn = tmpDir / "aot_out/dev_aot.ykn";

    auto replaceOnce = [](std::string s, const std::string& from, const std::string& to) {
        size_t pos = s.find(from);
        CHECK(pos != std::string::npos);
        s.replace(pos, from.size(), to);
        return s;
    };

    for (int gcStress : {0, 1}) {
        std::filesystem::path wsDir = tmpDir / ("ws_" + std::to_string(gcStress));
        std::filesystem::path libYkFile = wsDir / "dev_lib/src/Lib.yk";
        std::filesystem::path appYkFile = wsDir / "dev_app/src/App.yk";
        writeSwapLfFile(wsDir / "dev_lib/yaniko.module.yaml", "name: dev_lib\n");
        writeSwapLfFile(libYkFile, devLibV1);
        writeSwapLfFile(wsDir / "dev_app/yaniko.module.yaml", "name: dev_app\ndependencies:\n  dev_lib:\n    path: ../dev_lib\n    api: true\n");
        writeSwapLfFile(appYkFile, devAppV1);

        YkSpace* sp = yk_space_create();
        yk_space_set_gc_stress(sp, gcStress);
        yk_space_set_external_enabled(sp, 1);
        CHECK(yk_space_register_std_natives(sp) == YK_OK);
        CHECK(yk::provide_val(sp, "dev.seed", int32_t{25}) == YK_OK);
        CHECK(yk::bind_native<&devHostBonus>(sp, "dev.bonus") == YK_OK);
        CHECK(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u) == YK_OK);

        YkDevSessionOptions devOpts{};
        devOpts.enable_file_watcher = 0;
        YkDevSession* dev = yk_dev_session_create(sp, &devOpts);
        CHECK(dev != nullptr);

        size_t callbackEvents = 0u;
        YkDevStatus lastCbStatus = YK_DEV_STATUS_IDLE;
        auto cbPair = std::make_pair(&callbackEvents, &lastCbStatus);
        yk_dev_set_event_callback(
            dev,
            [](const YkDevEvent* ev, void* ud) {
                auto* p = static_cast<std::pair<size_t*, YkDevStatus*>*>(ud);
                if (ev != nullptr) {
                    ++(*p->first);
                    *p->second = ev->status;
                }
            },
            &cbPair);

        std::string libDirStr = (wsDir / "dev_lib").generic_string();
        YkDevModuleSpec libSpec{};
        libSpec.module_name = "dev_lib";
        libSpec.root_dir = libDirStr.c_str();
        CHECK(yk_dev_add_bytecode_module(dev, &libSpec) == YK_OK);

        std::string appDirStr = (wsDir / "dev_app").generic_string();
        YkDevDepSpec appDep{"dev_lib", 1};
        YkDevModuleSpec appSpec{};
        appSpec.module_name = "dev_app";
        appSpec.root_dir = appDirStr.c_str();
        appSpec.deps = &appDep;
        appSpec.dep_count = 1u;
        CHECK(yk_dev_add_bytecode_module(dev, &appSpec) == YK_OK);

        CHECK(yk_dev_load_modules(dev) == YK_OK);
        CHECK(yk_space_load_module_file(sp, devAotYkn.string().c_str(), nullptr, 0u) == YK_OK);

        // 将 AOT 下游注册进 ykdev 会话并立即释放临时编译结果
        {
            YkSourceFile libSf{"dev_lib.yk", devLibV1.data(), devLibV1.size()};
            YkSourceFile aotSf{"dev_aot.yk", devAotSrc.data(), devAotSrc.size()};
            YkDepModule aotDepMod{"dev_lib", 1, &libSf, 1u};
            YkCompileModuleOptions aotCo{"dev_aot", &aotSf, 1u, &aotDepMod, 1u, YK_COMPILE_C11, YK_ARCH_X64};
            YkCompileResult* aotRes = yk_compile_module(&aotCo);
            CHECK(aotRes != nullptr && yk_compile_succeeded(aotRes) == 1);
            YkDevDepSpec aotDevDep{"dev_lib", 1};
            YkDevAotModuleSpec aotSpec{"dev_aot", aotRes, &aotDevDep, 1u};
            CHECK(yk_dev_register_aot_module(dev, &aotSpec) == YK_OK);
            yk_compile_result_destroy(aotRes);
        }

        auto makeBtn = [&](const char* lbl, int32_t clicks) -> void* {
            YkString* s = yk_string_from_cstr(sp, lbl);
            yk_root_add(sp, s);
            struct {
                YkString* l;
                int32_t c;
            } args = {s, clicks};
            void* out = nullptr;
            CHECK(hostCall(sp, "dev_lib", "makeButton", {"String", "Int"}, "dev_lib.Button", &args, &out) == YK_OK);
            yk_root_remove(sp, s);
            CHECK(out != nullptr);
            yk_root_add(sp, out);
            return out;
        };

        void* btnA = makeBtn("Play", 7);
        void* btnDiffClicks = makeBtn("Play", 99);
        CHECK(hostCall(sp, "dev_aot", "stashDrawable", {"dev_lib.Drawable"}, "Unit", &btnA, nullptr) == YK_OK);

        {
            YkString* dark = yk_string_from_cstr(sp, "dark");
            yk_root_add(sp, dark);
            CHECK(hostCall(sp, "dev_lib", "setThemeMode", {"String"}, "Unit", &dark, nullptr) == YK_OK);
            yk_root_remove(sp, dark);
        }
        void* themePtrV1 = nullptr;
        CHECK(hostCall0(sp, "dev_lib", "getThemeRef", "AnyRef", &themePtrV1) == YK_OK);
        CHECK(themePtrV1 != nullptr);
        yk_root_add(sp, themePtrV1);

        int32_t bumpDelta = 5;
        int32_t bumpOut = 0;
        CHECK(hostCall(sp, "dev_lib", "bumpLibCounter", {"Int"}, "Int", &bumpDelta, &bumpOut) == YK_OK);
        CHECK(bumpOut == 40); // libCounter=5, hostBonus(25)=35 -> 40

        intptr_t cbAddr = 0;
        CHECK(hostCall0(sp, "dev_lib", "installOpenCb", "NInt", &cbAddr) == YK_OK);
        CHECK(cbAddr != 0);
        auto rawCb = reinterpret_cast<int32_t (*)(int32_t, int32_t)>(cbAddr);
        CHECK(rawCb(10, 4) == 39); // 10 + 4 + 25 = 39

        auto callApp = [&]() {
            YkString* out = nullptr;
            CHECK(hostCall(sp, "dev_app", "runApp", {"dev_lib.Drawable"}, "String", &btnA, &out) == YK_OK);
            return std::string(yk_string_data(out), yk_string_len(out));
        };
        auto callAot = [&](void* other, bool matchSelf) {
            struct {
                void* o;
                uint8_t m;
            } args = {other, static_cast<uint8_t>(matchSelf ? 1u : 0u)};
            YkString* out = nullptr;
            CHECK(hostCall(sp, "dev_aot", "inspectFromAot", {"AnyRef", "Boolean"}, "String", &args, &out) == YK_OK);
            return std::string(yk_string_data(out), yk_string_len(out));
        };

        // 100 + 2 + 4 + 15 + 3 = 124
        CHECK(callApp() == "[v1:124]|v1:btn:Play:7:dark|runs=1");
        CHECK(callAot(btnDiffClicks, true) == "v1:btn:Play:7:dark|v1:str:Play#7|eq=false|v1_hit:generic|lim=50");

        std::string libFileUtf8 = libYkFile.generic_string();
        const YkDevEvent* ev = nullptr;

        // 1. 修改普通函数、Button.draw/toString/equals、NativeCallback 目标函数及未消费 UNUSED_TAG：仅热替换 dev_lib，零状态丢失
        std::string devLibV2 = devLibV1;
        devLibV2 = replaceOnce(devLibV2, "public const val UNUSED_TAG: Int = 1", "public const val UNUSED_TAG: Int = 999");
        devLibV2 = replaceOnce(devLibV2, "public override fun draw(): String = \"v1:btn:\" + label + \":\" + clicks.toString() + \":\" + Theme.mode",
                               "public override fun draw(): String = \"v2:btn:[\" + label + \"/\" + clicks.toString() + \"/\" + Theme.mode + \"]\"");
        devLibV2 = replaceOnce(devLibV2, "public fun toString(): String = \"v1:str:\" + label + \"#\" + clicks.toString()", "public fun toString(): String = \"v2:str:<\" + label + \">\"");
        devLibV2 = replaceOnce(devLibV2, "public fun equals(other: Button): Boolean = label == other.label && clicks == other.clicks", "public fun equals(other: Button): Boolean = label == other.label");
        devLibV2 = replaceOnce(devLibV2, "public fun cbCalc(a: Int, b: Int): Int = a + b + hostSeed", "public fun cbCalc(a: Int, b: Int): Int = a * 10 + b + hostSeed + libCounter");

        writeSwapLfFile(libYkFile, devLibV2);
        CHECK(yk_dev_notify_file_changed(dev, libFileUtf8.c_str()) == YK_OK);
        CHECK(yk_dev_wait_and_poll(dev, 60000u, &ev) == YK_DEV_STATUS_APPLIED);
        CHECK(ev != nullptr && ev->updated_module_count == 1u && std::string(ev->updated_modules[0]) == "dev_lib");
        CHECK(callbackEvents == 1u && lastCbStatus == YK_DEV_STATUS_APPLIED);

        void* themePtrV2 = nullptr;
        CHECK(hostCall0(sp, "dev_lib", "getThemeRef", "AnyRef", &themePtrV2) == YK_OK);
        CHECK(themePtrV2 == themePtrV1);
        CHECK(rawCb(10, 4) == 134); // 10*10 + 4 + 25 + 5 = 134
        CHECK(callApp() == "[v1:124]|v2:btn:[Play/7/dark]|runs=2");
        CHECK(callAot(btnDiffClicks, true) == "v2:btn:[Play/7/dark]|v2:str:<Play>|eq=true|v1_hit:generic|lim=50");

        // 2. 兼容修改共享泛型 filterMatch 函数体：重验 MyWidget 通过并签发 YkProvenBodyTransition，AOT 下游立即执行 v2_hit
        std::string devLibSharedV2 = replaceOnce(replaceOnce(devLibV2, "v1_hit:", "v2_hit:"), "v1_miss:", "v2_miss:");
        writeSwapLfFile(libYkFile, devLibSharedV2);
        CHECK(yk_dev_notify_file_changed(dev, libFileUtf8.c_str()) == YK_OK);
        CHECK(yk_dev_wait_and_poll(dev, 60000u, &ev) == YK_DEV_STATUS_APPLIED);
        CHECK(callAot(btnDiffClicks, true) == "v2:btn:[Play/7/dark]|v2:str:<Play>|eq=true|v2_hit:generic|lim=50");
        CHECK(callAot(btnDiffClicks, false) == "v2:btn:[Play/7/dark]|v2:str:<Play>|eq=true|v2_miss:generic|lim=50");

        // 3. 新增重载 widgetHelper(d: Drawable) 破坏 dev_aot 中 MyWidget 的 B7-8 共享许可：拒绝（RESTART_REQUIRED）且现态无损
        std::string devLibBreakShare =
            replaceOnce(devLibSharedV2, "public fun widgetHelper(x: AnyRef): String = \"generic\"", "public fun widgetHelper(x: AnyRef): String = \"generic\"\npublic fun widgetHelper(d: Drawable): String = d.draw()");
        writeSwapLfFile(libYkFile, devLibBreakShare);
        CHECK(yk_dev_notify_file_changed(dev, libFileUtf8.c_str()) == YK_OK);
        CHECK(yk_dev_wait_and_poll(dev, 60000u, &ev) == YK_DEV_STATUS_RESTART_REQUIRED);
        CHECK(callAot(btnDiffClicks, true) == "v2:btn:[Play/7/dark]|v2:str:<Play>|eq=true|v2_hit:generic|lim=50");

        // 4. 修改仅被字节码 dev_app 消费的顶层/object/companion const val、inline 函数、默认参数与值特化泛型：自动成批重编 [dev_lib, dev_app]
        std::string devLibBatchApp = devLibSharedV2;
        devLibBatchApp = replaceOnce(devLibBatchApp, "public const val MAX_ITEMS: Int = 100", "public const val MAX_ITEMS: Int = 200");
        devLibBatchApp = replaceOnce(devLibBatchApp, "public const val BORDER: Int = 2", "public const val BORDER: Int = 20");
        devLibBatchApp = replaceOnce(devLibBatchApp, "public const val PAD: Int = 4", "public const val PAD: Int = 40");
        devLibBatchApp = replaceOnce(devLibBatchApp, "public inline fun fmtBadge(s: String): String = \"[v1:\" + s + \"]\"", "public inline fun fmtBadge(s: String): String = \"<v2:\" + s + \">\"");
        devLibBatchApp = replaceOnce(devLibBatchApp, "public fun calcWithDefault(x: Int, step: Int = 10): Int = x + step", "public fun calcWithDefault(x: Int, step: Int = 30): Int = x + step");
        devLibBatchApp = replaceOnce(devLibBatchApp, "public fun <T> specIdentity(v: T): T = v", "public fun <T> specIdentity(v: T): T {\n    val keep = v\n    return keep\n}");
        writeSwapLfFile(libYkFile, devLibBatchApp);
        CHECK(yk_dev_notify_file_changed(dev, libFileUtf8.c_str()) == YK_OK);
        {
            YkDevStatus batchSt = yk_dev_wait_and_poll(dev, 60000u, &ev);
            if (batchSt != YK_DEV_STATUS_APPLIED) {
                std::cerr << "dev batch status=" << static_cast<int>(batchSt) << " message=" << ((ev != nullptr && ev->message != nullptr) ? ev->message : "") << " last_error=" << yk_dev_last_error(dev) << "\n";
            }
            CHECK(batchSt == YK_DEV_STATUS_APPLIED);
        }
        CHECK(ev != nullptr && ev->updated_module_count == 2u);
        // 200 + 20 + 40 + (5 + 30) + 3 = 298, appRuns preserved (2 -> 3)
        CHECK(callApp() == "<v2:298>|v2:btn:[Play/7/dark]|runs=3");

        // 5. 修改被 AOT 下游内嵌的 AOT_LIMIT、类字段布局、接口签名以及语法错误：均安全报告 RESTART_REQUIRED / COMPILE_ERROR 且之后合法编辑可恢复
        std::string badAotLimit = replaceOnce(devLibBatchApp, "public const val AOT_LIMIT: Int = 50", "public const val AOT_LIMIT: Int = 500");
        writeSwapLfFile(libYkFile, badAotLimit);
        CHECK(yk_dev_notify_file_changed(dev, libFileUtf8.c_str()) == YK_OK);
        CHECK(yk_dev_wait_and_poll(dev, 60000u, &ev) == YK_DEV_STATUS_RESTART_REQUIRED);

        std::string badClassLayout =
            replaceOnce(devLibBatchApp, "public class Button(public val label: String, public var clicks: Int) : Drawable {", "public class Button(public val label: String, public var clicks: Int, public var extra: Int = 0) : Drawable {");
        writeSwapLfFile(libYkFile, badClassLayout);
        CHECK(yk_dev_notify_file_changed(dev, libFileUtf8.c_str()) == YK_OK);
        CHECK(yk_dev_wait_and_poll(dev, 60000u, &ev) == YK_DEV_STATUS_RESTART_REQUIRED);

        std::string badIfaceSlot = replaceOnce(devLibBatchApp, "public interface Drawable {\n    public fun draw(): String\n}", "public interface Drawable {\n    public fun draw(): String\n    public fun extraSlot(): Int = 0\n}");
        writeSwapLfFile(libYkFile, badIfaceSlot);
        CHECK(yk_dev_notify_file_changed(dev, libFileUtf8.c_str()) == YK_OK);
        CHECK(yk_dev_wait_and_poll(dev, 60000u, &ev) == YK_DEV_STATUS_RESTART_REQUIRED);

        writeSwapLfFile(libYkFile, "namespace dev_lib\npublic fun broken(: Int {\n");
        CHECK(yk_dev_notify_file_changed(dev, libFileUtf8.c_str()) == YK_OK);
        CHECK(yk_dev_wait_and_poll(dev, 60000u, &ev) == YK_DEV_STATUS_COMPILE_ERROR);
        CHECK(ev != nullptr && ev->diagnostic_count >= 1u);
        CHECK(callApp() == "<v2:298>|v2:btn:[Play/7/dark]|runs=4");

        std::string devLibV3Recover = replaceOnce(devLibBatchApp, "v2:btn:[", "v3:recovered:[");
        writeSwapLfFile(libYkFile, devLibV3Recover);
        CHECK(yk_dev_notify_file_changed(dev, libFileUtf8.c_str()) == YK_OK);
        CHECK(yk_dev_wait_and_poll(dev, 60000u, &ev) == YK_DEV_STATUS_APPLIED);
        CHECK(callApp() == "<v2:298>|v3:recovered:[Play/7/dark]|runs=5");
        CHECK(callAot(btnDiffClicks, true) == "v3:recovered:[Play/7/dark]|v2:str:<Play>|eq=true|v2_hit:generic|lim=50");

        CHECK(hostCall0(sp, "dev_aot", "clearStash", "Unit", nullptr) == YK_OK);
        CHECK(hostCall0(sp, "dev_lib", "closeOpenCb", "Unit", nullptr) == YK_OK);
        yk_root_remove(sp, themePtrV1);
        yk_root_remove(sp, btnDiffClicks);
        yk_root_remove(sp, btnA);
        yk_dev_session_destroy(dev);
        yk_space_destroy(sp);
    }

    std::filesystem::remove_all(tmpDir, ec);
}

struct ArchiveVec2i {
    int32_t x;
    int32_t y;
};

using ArchiveHostVec2Contract = yk::Struct<"host_pkg.Vec2i", ArchiveVec2i, yk::Member<"x", &ArchiveVec2i::x>, yk::Member<"y", &ArchiveVec2i::y>>;

using ArchiveHostWalletContract = yk::Class<"host_pkg.Wallet", yk::Constructor<std::string, int32_t>, yk::Constructor<std::string>, yk::Property<"owner", std::string, false>, yk::Property<"coins", int32_t, true>,
                                            yk::Method<"credit", int32_t(int32_t)>, yk::Method<"summary", std::string()>>;

int32_t archiveHostBonusSeed(ArchiveVec2i v) {
    return v.x * 10 + v.y;
}

void runPrecompiledYklibMixedModeAndBindHostTests() {
    std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / ("yk_host_archive_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    std::filesystem::path pkgSrcDir = tmpDir / "src_host_pkg";
    std::filesystem::path distDir = tmpDir / "dist";
    std::filesystem::path pkgYklibPath = distDir / "host_pkg.yklib";
    std::filesystem::create_directories(distDir, ec);

    const std::string hostPkgSrc = R"(namespace host_pkg

import std.collections.*

public const val PKG_RATE: Int = 5

public struct Vec2i(public var x: Int, public var y: Int)

public struct GuardedCounter(public var count: Int, private var step: Int = 3) {
    public mutating fun tick(): Int {
        count += step
        return count
    }
}

public class Wallet(public val owner: String, public var coins: Int) {
    public constructor(ownerOnly: String) : this(ownerOnly, 50)

    public fun credit(delta: Int): Int {
        coins += delta
        return coins
    }

    public fun summary(): String = owner + ":" + coins.toString()
}

@Native("hpkg.bonus_seed")
public fun hostBonusSeed(v: Vec2i): Int

public inline fun calcInlineBonus(v: Vec2i): Int = hostBonusSeed(v) + PKG_RATE

public fun <T> pickMatching(items: List<AnyRef?>): ArrayList<T> {
    val out = ArrayList<T>()
    for (it in items) {
        if (it is T) {
            out.add(it as T)
        }
    }
    return out
}
)";

    writeUtf8File(pkgSrcDir / "yaniko.module.yaml", "name: host_pkg\nversion: 1.0.0\n");
    writeUtf8File(pkgSrcDir / "src/HostPkg.yk", hostPkgSrc);
    runCommandExpectZero("\"" + std::string(YK_YANI_EXE_PATH) + "\" pack \"" + pkgSrcDir.string() + "\" --out \"" + pkgYklibPath.string() + "\"");
    CHECK(std::filesystem::exists(pkgYklibPath));

    // 物理彻底移除上游 host_pkg 源码目录！
    std::filesystem::remove_all(pkgSrcDir, ec);
    CHECK(!std::filesystem::exists(pkgSrcDir));

    const std::string consumerSrc = R"(namespace host_consumer

import host_pkg.*
import std.collections.*

public fun inspectFromConsumer(injected: Wallet, vx: Int, vy: Int): String {
    val bonus = calcInlineBonus(Vec2i(vx, vy))
    val afterCredit = injected.credit(bonus)
    var gc = GuardedCounter(10)
    val ticked = gc.tick()

    val pool = ArrayList<AnyRef?>()
    pool.add("noise")
    pool.add(injected)
    pool.add(null)
    pool.add(Wallet("peer"))
    val wallets = pickMatching<Wallet>(pool)
    return injected.summary() + "|c=" + afterCredit.toString() + "|t=" + ticked.toString() + "|w=" + wallets.size.toString()
}
)";

    std::filesystem::path consumerDir = tmpDir / "host_consumer";
    writeUtf8File(consumerDir / "yaniko.module.yaml", "name: host_consumer\ndependencies:\n  host_pkg:\n    path: ../dist/host_pkg.yklib\n    api: true\n");
    writeUtf8File(consumerDir / "src/Consumer.yk", consumerSrc);

    std::filesystem::path outBcDir = tmpDir / "out_bc";
    std::filesystem::path outAotDir = tmpDir / "out_aot";
    runCommandExpectZero("\"" + std::string(YK_YANI_EXE_PATH) + "\" build --bytecode \"" + consumerDir.string() + "\" --out \"" + outBcDir.string() + "\"");
    runCommandExpectZero("\"" + std::string(YK_YANI_EXE_PATH) + "\" build --aot \"" + consumerDir.string() + "\" --out \"" + outAotDir.string() + "\"");

    auto pkgYklibBytes = readFileBytes(pkgYklibPath.string().c_str());
    auto consumerYkbBytes = readFileBytes((outBcDir / "host_consumer.ykb").string().c_str());
    std::string consumerYknPathStr = (outAotDir / "host_consumer.ykn").string();
    std::string pkgYklibPathStr = pkgYklibPath.string();

    // 验证纯 C11 提取辅助函数
    char valModName[64] = {0};
    char valErr[256] = {0};
    CHECK(yk_yklib_validate(pkgYklibBytes.data(), pkgYklibBytes.size(), valModName, sizeof(valModName), valErr, sizeof(valErr)) == YK_OK);
    CHECK(std::string(valModName) == "host_pkg");
    const uint8_t* extBc = nullptr;
    size_t extBcLen = 0;
    CHECK(yk_yklib_extract_bytecode(pkgYklibBytes.data(), pkgYklibBytes.size(), &extBc, &extBcLen, valErr, sizeof(valErr)) == YK_OK);
    CHECK(extBc != nullptr && extBcLen > 0u);
    const uint8_t* extAot = nullptr;
    size_t extAotLen = 0;
    CHECK(yk_yklib_extract_aot(pkgYklibBytes.data(), pkgYklibBytes.size(), YK_RT_ARCH_HOST, &extAot, &extAotLen, valErr, sizeof(valErr)) == YK_OK);
    CHECK(extAot != nullptr && extAotLen > 0u);

    // 四象限混跑与同模矩阵（AOT .yklib + VM app.ykb、VM .yklib + AOT app.ykn、纯 AOT、纯 VM），常规 + GC 压力双轮运行
    struct ArchiveMixCase {
        bool pkgAot;
        bool pkgFromFile;
        bool consumerAot;
    };
    const ArchiveMixCase mixCases[] = {
        {true, false, false}, // 内存 AOT .yklib + VM .ykb 混跑
        {false, true, true}, // 文件 VM .yklib + AOT .ykn 混跑
        {true, true, true}, // 文件 AOT .yklib + AOT .ykn
        {false, false, false}, // 内存 VM .yklib + VM .ykb
    };

    for (int stress : {0, 1}) {
        for (const auto& mc : mixCases) {
            yk::Space space;
            yk_space_set_gc_stress(space.raw(), stress);
            CHECK(space.load_module_file(mc.pkgAot ? YK_STD_YKN_PATH : YK_STD_YKB_PATH) == YK_OK);

            // 使用 C++20 bind.hpp 绑定无源码 host_pkg.yklib 中的 public struct Vec2i、public class Wallet 与 @Native fun
            CHECK(space.bind_type<ArchiveHostVec2Contract>() == YK_OK);
            CHECK(space.bind_type<ArchiveHostWalletContract>() == YK_OK);
            CHECK(space.bind<&archiveHostBonusSeed>("hpkg.bonus_seed") == YK_OK);

            char loadedPkgName[64] = {0};
            if (mc.pkgFromFile) {
                CHECK(yk_space_load_yklib_file(space.raw(), pkgYklibPathStr.c_str(), mc.pkgAot ? 1 : 0, loadedPkgName, sizeof(loadedPkgName)) == YK_OK);
            } else {
                CHECK(yk_space_load_yklib(space.raw(), pkgYklibBytes.data(), pkgYklibBytes.size(), mc.pkgAot ? 1 : 0, loadedPkgName, sizeof(loadedPkgName)) == YK_OK);
            }
            CHECK(std::string(loadedPkgName) == "host_pkg");

            if (mc.consumerAot) {
                CHECK(yk_space_load_module_file(space.raw(), consumerYknPathStr.c_str(), nullptr, 0u) == YK_OK);
            } else {
                CHECK(yk_space_load_module(space.raw(), consumerYkbBytes.data(), consumerYkbBytes.size(), nullptr, 0u) == YK_OK);
            }

            // 宿主经 bind.hpp 直接构造 host_pkg.Wallet、读写属性、调用方法，再传入下游模块执行跨模 TypeWitness 泛型与 inline 调用
            auto wallet = space.make<ArchiveHostWalletContract>(std::string("Linus"));
            CHECK(wallet.get_prop<"owner">() == "Linus");
            CHECK(wallet.get_prop<"coins">() == 50);
            CHECK(wallet.set_prop<"coins">(100) == YK_OK);
            CHECK((wallet.call<"credit">(20) == 120));

            // 宿主直接构造并调用非 POD struct GuardedCounter 的 mutating fun tick
            alignas(16) uint8_t counterBuf[32] = {0};
            CHECK(yk::construct_into(space.raw(), "host_pkg.GuardedCounter", counterBuf, 20, 4) == YK_OK);
            int32_t tickedHost = 0;
            CHECK(yk::call_method<int32_t>(space.raw(), "host_pkg.GuardedCounter", counterBuf, "tick", &tickedHost) == YK_OK);
            CHECK(tickedHost == 24);

            // bonus = (3 * 10 + 4) + 5 = 39; coins = 120 + 39 = 159; ticked = 10 + 3 = 13; wallets = 2
            std::string resStr = space.call<std::string>("host_consumer", "inspectFromConsumer", wallet, 3, 4);
            CHECK(resStr == "Linus:159|c=159|t=13|w=2");
            CHECK(wallet.get_prop<"coins">() == 159);
        }
    }

    std::filesystem::remove_all(tmpDir, ec);
}

int32_t g_overloadForbiddenHits = 0;
int32_t g_overloadTraceBodyHits = 0;
int32_t g_overloadTestEntryHits = 0;
YkClosure* g_overloadSpoofedNativeRetClosure = nullptr;

int32_t overloadTrackForbidden() {
    ++g_overloadForbiddenHits;
    return g_overloadForbiddenHits;
}

int32_t overloadTrackTraceBody() {
    ++g_overloadTraceBodyHits;
    return 1;
}

void overloadTrackTestHit(int32_t delta) {
    g_overloadTestEntryHits += delta;
}

void overloadRawNativeReturnSpoofedClosure(YkSpace* space, void* args, void* ret) {
    (void)space;
    (void)args;
    if (ret != nullptr) {
        std::memcpy(ret, &g_overloadSpoofedNativeRetClosure, sizeof(YkClosure*));
    }
}

int overloadMiniTestDiscoverPass(const YkPluginApi* api, YkPluginContext c, void* data) noexcept {
    (void)data;
    size_t total = api->count(c, 0);
    for (size_t i = 0; i < total; ++i) {
        YkHandle f = api->child(c, 0, i);
        YkNodeInfo info{};
        if (!api->inspect(c, f, &info)) {
            return 0;
        }
        if (!info.is_dependency && info.kind == YK_NODE_FUNCTION && info.name != nullptr && std::string_view(info.name) == "internalUnitCase") {
            YkHandle entry = api->declare_unit(c, "ykTestEntry0");
            YkHandle call = api->make(c, entry, YK_BUILD_CALL, 0, f, nullptr, 0);
            if (!api->install(c, entry, YK_BODY_REPLACE, call, 0)) {
                return 0;
            }
        }
    }
    return 1;
}

void runYaniExpectZero(const std::string& args) {
    std::string cmd = "\"" + std::string(YK_YANI_EXE_PATH) + "\" " + args;
    runCommandExpectZero(cmd);
}

struct OverloadBoxTag : yk::Class<"r03_mod.Box", yk::Constructor<int32_t>, yk::Property<"v", int32_t, false>> {};

void runOverloadAndBindingTests() {
    std::error_code ec;
    std::filesystem::path tmpDir = std::filesystem::temp_directory_path(ec) / ("yk_overload_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()));
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    std::filesystem::path binDir = std::filesystem::path(YK_YANI_EXE_PATH).parent_path();
    std::filesystem::path ctxPluginDll = binDir / "yk_plugin_context.dll";
    CHECK(std::filesystem::exists(ctxPluginDll));

    // =========================================================================
    // 1. R01 C++20 重载解析（与声明顺序无关）、子命名空间、非 public / 隐藏 $context / 返回错配零执行拦截、专用 main 与测试注册表入口
    // =========================================================================
    {
        const std::string r01RootSrc = R"(namespace r01_mod

public annotation class Trace
public fun context(): Int = 7
public fun enter(v: Int) {}
public fun leave(v: Int) {}

@Native("overload.forbidden_hit")
internal fun trackForbidden(): Int

@Native("overload.trace_body")
internal fun trackTraceBody(): Int

public fun select(v: Int): Int = 1
public fun select(v: Float): Int = 2

public fun selectRev(v: Float): Int = 2
public fun selectRev(v: Int): Int = 1

public fun checkScriptSelect(): Int = select(42.0f) * 10 + selectRev(42.0f)

private fun privFn(x: Int): Int = trackForbidden() + x
internal fun internalFn(x: Int): Int = trackForbidden() + x

@PublishedApi
internal fun pubApiInternalFn(x: Int): Int = trackForbidden() + x

public fun retMismatchProbe(x: Int): Int = trackForbidden() + x

@Trace
public fun tracedWithCtx(x: Int): Int = trackTraceBody() + x

public fun callTracedInsideScript(x: Int): Int = tracedWithCtx(x)

internal fun main(): Int = 77
)";
        const std::string r01SubSrc = R"(namespace r01_mod.sub

public fun subPick(v: Int): Int = 10
public fun subPick(v: Float): Int = 20
)";

        std::filesystem::path r01ModDir = tmpDir / "r01_mod";
        std::filesystem::path r01OutDir = tmpDir / "r01_out";
        writeSwapLfFile(r01ModDir / "yaniko.module.yaml", "name: r01_mod\n");
        writeSwapLfFile(r01ModDir / "src/Root.yk", r01RootSrc);
        writeSwapLfFile(r01ModDir / "src/Sub.yk", r01SubSrc);

        std::string pluginArg = "\"--plugin=" + ctxPluginDll.string() + "\"";
        runYaniExpectZero("build --bytecode " + pluginArg + " \"" + r01ModDir.string() + "\" --out \"" + r01OutDir.string() + "\"");
        runYaniExpectZero("build --aot " + pluginArg + " \"" + r01ModDir.string() + "\" --out \"" + r01OutDir.string() + "\"");

        std::filesystem::path r01YkbPath = r01OutDir / "r01_mod.ykb";
        std::filesystem::path r01YknPath = r01OutDir / "r01_mod.ykn";
        auto r01YkbBytes = readFileBytes(r01YkbPath.string().c_str());
        auto r01YknBytes = readFileBytes(r01YknPath.string().c_str());

        const LoadMode allModes[3] = {LoadMode::VmBytes, LoadMode::AotFile, LoadMode::AotBytes};
        for (LoadMode mode : allModes) {
            yk::Space space;
            CHECK(space.bind<&overloadTrackForbidden>("overload.forbidden_hit") == YK_OK);
            CHECK(space.bind<&overloadTrackTraceBody>("overload.trace_body") == YK_OK);
            CHECK(space.load_module_file(mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH) == YK_OK);
            if (mode == LoadMode::VmBytes) {
                CHECK(space.load_module(r01YkbBytes) == YK_OK);
            } else if (mode == LoadMode::AotFile) {
                CHECK(space.load_module_file(r01YknPath.string().c_str()) == YK_OK);
            } else {
                CHECK(space.load_module(r01YknBytes) == YK_OK);
            }

            // Overload.yk / Overload.cpp：无论 Int 在前还是 Float 在前，传入 42.0f 均精确命中 Float 重载并返回 2
            CHECK(space.call<int32_t>("r01_mod", "select", 42.0f) == 2);
            CHECK(space.call<int32_t>("r01_mod", "selectRev", 42.0f) == 2);
            CHECK(space.call<int32_t>("r01_mod", "select", int32_t{42}) == 1);
            CHECK(space.call<int32_t>("r01_mod", "selectRev", int32_t{42}) == 1);
            CHECK(space.call<int32_t>("r01_mod", "checkScriptSelect") == 22);

            auto hSelFloat = space.resolve<int32_t(float)>("r01_mod", "select");
            auto hSelRevFloat = space.resolve<int32_t(float)>("r01_mod", "r01_mod.selectRev");
            CHECK(hSelFloat(42.0f) == 2);
            CHECK(hSelRevFloat(42.0f) == 2);

            // 子命名空间导出解析：带 '.' 支持相对子路径与完整限定名；不带 '.' 仅匹配根命名空间
            CHECK(space.call<int32_t>("r01_mod", "sub.subPick", 3.5f) == 20);
            CHECK(space.call<int32_t>("r01_mod", "r01_mod.sub.subPick", 3.5f) == 20);
            CHECK(space.call<int32_t>("r01_mod", "sub.subPick", int32_t{3}) == 10);
            int32_t tmpOut = 0;
            CHECK(space.try_call<int32_t>("r01_mod", "subPick", &tmpOut, 3.5f) == YK_ERR_NOT_FOUND);

            // 跨空间使用或释放 YkFuncHandle 必须返回 YK_ERR_INVALID_ARG 且原句柄保持有效
            {
                yk::Space otherSpace;
                float f42 = 42.0f;
                int32_t rawOut = 0;
                CHECK(yk_func_handle_call(otherSpace, hSelFloat.raw(), &f42, &rawOut) == YK_ERR_INVALID_ARG);
                CHECK(yk_func_handle_release(otherSpace, hSelFloat.raw()) == YK_ERR_INVALID_ARG);
                CHECK(hSelFloat(42.0f) == 2);
            }

            // 拒绝 private / internal / @PublishedApi internal / 返回类型错配 / 参数重载错配 / 隐藏 $context（断言函数体零执行）
            g_overloadForbiddenHits = 0;
            g_overloadTraceBodyHits = 0;
            yk::FuncHandle<int32_t(int32_t)> badI32Handle;
            yk::FuncHandle<float(int32_t)> badRetHandle;
            float badFloatOut = 0.0f;

            CHECK(space.try_call<int32_t>("r01_mod", "privFn", &tmpOut, int32_t{5}) == YK_ERR_DENIED);
            CHECK(space.try_resolve<int32_t(int32_t)>("r01_mod", "privFn", badI32Handle) == YK_ERR_DENIED);
            CHECK(space.try_call<int32_t>("r01_mod", "internalFn", &tmpOut, int32_t{5}) == YK_ERR_DENIED);
            CHECK(space.try_resolve<int32_t(int32_t)>("r01_mod", "internalFn", badI32Handle) == YK_ERR_DENIED);
            CHECK(space.try_call<int32_t>("r01_mod", "pubApiInternalFn", &tmpOut, int32_t{5}) == YK_ERR_DENIED);
            CHECK(space.try_resolve<int32_t(int32_t)>("r01_mod", "pubApiInternalFn", badI32Handle) == YK_ERR_DENIED);

            CHECK(space.try_call<float>("r01_mod", "retMismatchProbe", &badFloatOut, int32_t{5}) == YK_ERR_INVALID_ARG);
            CHECK(space.try_resolve<float(int32_t)>("r01_mod", "retMismatchProbe", badRetHandle) == YK_ERR_INVALID_ARG);
            CHECK(space.try_call<int32_t>("r01_mod", "select", &tmpOut, 42.0) == YK_ERR_INVALID_ARG);
            CHECK(space.try_call<int32_t>("r01_mod", "nonExistentExport", &tmpOut) == YK_ERR_NOT_FOUND);
            CHECK(g_overloadForbiddenHits == 0);

            // 编译器插件前置隐藏 $context：既拒绝按逻辑签名裸调，也无法通过显式多传一个 Int 伪造 $context
            CHECK(space.try_call<int32_t>("r01_mod", "tracedWithCtx", &tmpOut, int32_t{5}) == YK_ERR_DENIED);
            CHECK(space.last_error().find("hidden context") != std::string_view::npos);
            CHECK(space.try_resolve<int32_t(int32_t)>("r01_mod", "tracedWithCtx", badI32Handle) == YK_ERR_DENIED);
            CHECK(space.try_call<int32_t>("r01_mod", "tracedWithCtx", &tmpOut, int32_t{7}, int32_t{5}) == YK_ERR_INVALID_ARG);
            CHECK(g_overloadTraceBodyHits == 0);
            CHECK(space.call<int32_t>("r01_mod", "callTracedInsideScript", int32_t{5}) == 6);
            CHECK(g_overloadTraceBodyHits == 1);

            // 专用 main 入口：显式 internal fun main(): Int = 77 可经 yk_space_call_main 执行，但拒绝经 yk_space_call / yk_space_resolve_func 调用
            int32_t mainExit = 0;
            CHECK(space.call_main("r01_mod", &mainExit) == YK_OK && mainExit == 77);
            yk::FuncHandle<int32_t()> badMainHandle;
            CHECK(space.try_call<int32_t>("r01_mod", "main", &tmpOut) == YK_ERR_DENIED);
            CHECK(space.try_resolve<int32_t()>("r01_mod", "main", badMainHandle) == YK_ERR_DENIED);
        }

        // 专用单元测试注册表入口：api->declare_unit 生成的 ykTestEntry0 仅走 yk_space_call_test_entry，且普通函数不可走该入口
        {
            const std::string unitModSrc = R"(namespace r01_unit_mod

@Native("overload.test_hit")
internal fun trackTestHit(delta: Int)

internal fun internalUnitCase() {
    trackTestHit(10)
}

public fun normalPublicFn() {
    trackTestHit(99)
}

private fun normalPrivateFn() {
    trackTestHit(999)
}
)";
            YkPluginPass pass{YK_PLUGIN_ABI_VERSION, "test", "discover", &overloadMiniTestDiscoverPass, nullptr};
            YkSourceFile uf{"UnitMod.yk", unitModSrc.data(), unitModSrc.size()};
            YkCompileModuleOptions uopts{};
            uopts.module_name = "r01_unit_mod";
            uopts.files = &uf;
            uopts.file_count = 1u;
            uopts.mode = YK_COMPILE_BYTECODE;
#if defined(_M_ARM64) || defined(__aarch64__)
            uopts.arch = YK_ARCH_ARM64;
#else
            uopts.arch = YK_ARCH_X64;
#endif
            YkCompileResult* ures = yk_compile_with_plugins(&uopts, &pass, 1u);
            CHECK(ures != nullptr && yk_compile_succeeded(ures) == 1);
            size_t ulen = 0;
            const uint8_t* uptr = yk_compile_output_bytes(ures, &ulen);
            std::vector<uint8_t> ubc(uptr, uptr + ulen);
            yk_compile_result_destroy(ures);

            yk::Space space;
            CHECK(space.bind<&overloadTrackTestHit>("overload.test_hit") == YK_OK);
            CHECK(space.load_module_file(YK_STD_YKB_PATH) == YK_OK);
            CHECK(space.load_module(ubc) == YK_OK);

            g_overloadTestEntryHits = 0;
            CHECK(space.call_test_entry("r01_unit_mod", "ykTestEntry0") == YK_OK);
            CHECK(g_overloadTestEntryHits == 10);
            CHECK(space.try_call<void>("r01_unit_mod", "ykTestEntry0", nullptr) == YK_ERR_NOT_FOUND);
            CHECK(space.try_call<void>("r01_unit_mod", "internalUnitCase", nullptr) == YK_ERR_DENIED);
            CHECK(space.call_test_entry("r01_unit_mod", "normalPublicFn") == YK_ERR_NOT_FOUND);
            CHECK(space.call_test_entry("r01_unit_mod", "normalPrivateFn") == YK_ERR_NOT_FOUND);
            CHECK(space.call_test_entry("r01_unit_mod", "internalUnitCase") == YK_ERR_NOT_FOUND);
            CHECK(g_overloadTestEntryHits == 10);
        }

        // CLI 端到端验证 `yani test`（VM 与 --aot）通过 yk_space_call_test_entry 运行显式 internal 与 public @Test 用例
        {
            std::filesystem::path cliTestWs = tmpDir / "cli_test_ws";
            writeSwapLfFile(cliTestWs / "test/yaniko.module.yaml", "name: test\n");
            writeSwapLfFile(cliTestWs / "test/src/Test.yk", "namespace test\npublic annotation class Test\n");
            writeSwapLfFile(cliTestWs / "app_tests/yaniko.module.yaml", "name: app_tests\ndependencies:\n  test:\n    path: ../test\n");
            const std::string cliTestCasesSrc = "namespace app_tests\n"
                                                "import test.Test\n"
                                                "internal var ranCount: Int = 0\n"
                                                "@Test\n"
                                                "internal fun caseInternal() {\n"
                                                "    ranCount += 1\n"
                                                "}\n"
                                                "@Test\n"
                                                "public fun casePublic() {\n"
                                                "    if (ranCount < 1) { panic(\"order\") }\n"
                                                "}\n";
            writeSwapLfFile(cliTestWs / "app_tests/src/Cases.yk", cliTestCasesSrc);
            runYaniExpectZero("test \"" + (cliTestWs / "app_tests").string() + "\"");
            runYaniExpectZero("test --aot \"" + (cliTestWs / "app_tests").string() + "\"");
        }
    }

    // =========================================================================
    // 2. R01 热替换导出契约保护（直接 VM 热替换 + ykdev 会话，覆盖显式句柄、一次性隐式绑定、失败解析零残留与解除绑定）
    // =========================================================================
    {
        const std::string v1Src = "namespace hr_r01\ninternal fun secret(): Int = 9\npublic fun read(): Int = 1\n";
        const std::string v1Body2Src = "namespace hr_r01\ninternal fun secret(): Int = 9\npublic fun read(): Int = 2\n";
        const std::string v2FloatSrc = "namespace hr_r01\ninternal fun secret(): Int = 9\npublic fun read(): Float = 3.5f\n";
        const std::string v2InternalSrc = "namespace hr_r01\ninternal fun secret(): Int = 9\ninternal fun read(): Int = 2\n";
        const std::string v2DeletedSrc = "namespace hr_r01\ninternal fun secret(): Int = 9\npublic fun other(): Int = 2\n";
        const std::string v2ParamSrc = "namespace hr_r01\ninternal fun secret(): Int = 9\npublic fun read(x: Int): Int = x\n";

        // 2a. 直接 VM yk_space_hot_replace_module 路径
        {
            auto bcV1 = compileInlineSourceToBytecode("hr_r01", v1Src);
            auto bcV1Body2 = compileInlineSourceToBytecode("hr_r01", v1Body2Src);
            auto bcV2Float = compileInlineSourceToBytecode("hr_r01", v2FloatSrc);
            auto bcV2Internal = compileInlineSourceToBytecode("hr_r01", v2InternalSrc);
            auto bcV2Deleted = compileInlineSourceToBytecode("hr_r01", v2DeletedSrc);
            auto bcV2Param = compileInlineSourceToBytecode("hr_r01", v2ParamSrc);

            yk::Space space;
            CHECK(space.load_module_file(YK_STD_YKB_PATH) == YK_OK);
            CHECK(space.load_module(bcV1) == YK_OK);

            // 失败的解析/调用绝不登记任何隐式保护契约；热替换 B 下删除或改签既有函数一律静态拒绝
            yk::FuncHandle<float()> failedHandle;
            int32_t tmpI32 = 0;
            CHECK(space.try_resolve<float()>("hr_r01", "read", failedHandle) == YK_ERR_INVALID_ARG);
            CHECK(space.try_call<int32_t>("hr_r01", "secret", &tmpI32) == YK_ERR_DENIED);
            CHECK(yk_space_hot_replace_module(space, bcV2Float.data(), bcV2Float.size()) == YK_ERR_BAD_MODULE);

            // 显式句柄保护：兼容实现替换自动走新版，破坏契约（改返回类型/改可见性/删除/改参数）一律静态拒绝
            auto hRead = space.resolve<int32_t()>("hr_r01", "read");
            CHECK(hRead() == 1);
            CHECK(yk_space_hot_replace_module(space, bcV1Body2.data(), bcV1Body2.size()) == YK_OK);
            CHECK(hRead() == 2);

            CHECK(yk_space_hot_replace_module(space, bcV2Float.data(), bcV2Float.size()) == YK_ERR_BAD_MODULE);
            // 导出收窄在静态契约阶段拒绝，先于宿主句柄的权限复核
            CHECK(yk_space_hot_replace_module(space, bcV2Internal.data(), bcV2Internal.size()) == YK_ERR_BAD_MODULE);
            CHECK(yk_space_hot_replace_module(space, bcV2Deleted.data(), bcV2Deleted.size()) == YK_ERR_BAD_MODULE);
            CHECK(yk_space_hot_replace_module(space, bcV2Param.data(), bcV2Param.size()) == YK_ERR_BAD_MODULE);
            CHECK(hRead() == 2);

            // 登记一次性隐式调用绑定后释放显式句柄：仍拒绝改签；显式解绑接口工作正常，热替换 B 下仍拒绝删除/改签
            CHECK(space.call<int32_t>("hr_r01", "read") == 2);
            hRead.reset();
            CHECK(yk_space_hot_replace_module(space, bcV2Float.data(), bcV2Float.size()) == YK_ERR_BAD_MODULE);
            CHECK(space.call<int32_t>("hr_r01", "read") == 2);
            CHECK(space.unbind_call<int32_t()>("hr_r01", "read") == YK_OK);
            CHECK(space.unbind_call<int32_t()>("hr_r01", "read") == YK_ERR_NOT_FOUND);
            CHECK(yk_space_hot_replace_module(space, bcV2Float.data(), bcV2Float.size()) == YK_ERR_BAD_MODULE);
            CHECK(yk_space_hot_replace_module(space, bcV1.data(), bcV1.size()) == YK_OK);
            CHECK(space.call<int32_t>("hr_r01", "read") == 1);
        }

        // 2b. ykdev 会话路径（精确覆盖 Audit.cpp:60-68 反例 + 显式句柄 + 解除绑定）
        {
            yk::Space space;
            CHECK(space.load_module_file(YK_STD_YKB_PATH) == YK_OK);
            YkDevSessionOptions devOpts{};
            devOpts.enable_file_watcher = 0;
            YkDevSession* dev = yk_dev_session_create(space, &devOpts);
            CHECK(dev != nullptr);

            YkSourceFile initFile{"Main.yk", v1Src.data(), v1Src.size()};
            YkDevModuleSpec spec{};
            spec.module_name = "hr_r01";
            spec.memory_files = &initFile;
            spec.memory_file_count = 1u;
            CHECK(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
            CHECK(yk_dev_load_modules(dev) == YK_OK);
            CHECK(yk_dev_generation(dev) == 1u);

            auto queueAndPoll = [&](const std::string& nextSrc, const YkDevEvent** outEv = nullptr) -> YkDevStatus {
                YkSourceFile sf{"Main.yk", nextSrc.data(), nextSrc.size()};
                CHECK(yk_dev_set_module_sources(dev, "hr_r01", &sf, 1u) == YK_OK);
                return yk_dev_wait_and_poll(dev, 60000u, outEv);
            };

            auto hRead = space.resolve<int32_t()>("hr_r01", "read");
            CHECK(hRead() == 1);
            CHECK(space.call<int32_t>("hr_r01", "read") == 1);

            // 仅修改函数体：ykdev 热替换成功（generation 1 -> 2），既有句柄与一次性调用均自动走新版实现
            CHECK(queueAndPoll(v1Body2Src) == YK_DEV_STATUS_APPLIED);
            CHECK(yk_dev_generation(dev) == 2u);
            CHECK(hRead() == 2);
            CHECK(space.call<int32_t>("hr_r01", "read") == 2);

            // 热替换 B：改返回类型在静态兼容预检阶段拒绝（代数保持 2），无论是否解除绑定
            const YkDevEvent* ev = nullptr;
            CHECK(queueAndPoll(v2FloatSrc, &ev) == YK_DEV_STATUS_RESTART_REQUIRED);
            CHECK(yk_dev_generation(dev) == 2u);
            CHECK(ev != nullptr && std::string(ev->message != nullptr ? ev->message : "").find("cannot delete or change signature") != std::string::npos);
            CHECK(hRead() == 2);

            hRead.reset();
            CHECK(queueAndPoll(v2FloatSrc, &ev) == YK_DEV_STATUS_RESTART_REQUIRED);
            CHECK(yk_dev_generation(dev) == 2u);
            CHECK(space.call<int32_t>("hr_r01", "read") == 2);

            CHECK(space.unbind_call<int32_t()>("hr_r01", "read") == YK_OK);
            CHECK(queueAndPoll(v2FloatSrc) == YK_DEV_STATUS_RESTART_REQUIRED);
            CHECK(yk_dev_generation(dev) == 2u);
            CHECK(queueAndPoll(v1Src) == YK_DEV_STATUS_APPLIED);
            CHECK(yk_dev_generation(dev) == 3u);
            CHECK(space.call<int32_t>("hr_r01", "read") == 1);

            yk_dev_session_destroy(dev);
        }
    }

    // =========================================================================
    // 3. R03 C++20 闭包真实签名契约、泛型闭包强制特化、复合值/类/可空边界深度核验及热替换存量闭包签名
    // =========================================================================
    {
        const std::string r03Src = R"(namespace r03_mod

@Native("audit.cb")
public val CB: (Int) -> Int

@Native("overload.spoof_ret")
internal fun nativeSpoofRet(): (Int) -> Int

public class Box(public val v: Int)

public struct FnBundle(public val tag: Int, public val cb: (Int) -> Int)

public enum FnChoice {
    Idle,
    Active(cb: (Int) -> Int)
}

public class FnHolder(public var cb: (Int) -> Int) {
    public fun applyBoth(extra: (Int) -> Int, x: Int): Int = cb.invoke(x) + extra(x)
}

public fun <T> makeId(): (T) -> T = { x: T -> x }
public fun <T> makePred(): (AnyRef) -> Boolean = { a: AnyRef -> a is T }

public fun getIdInt(): (Int) -> Int = makeId<Int>()
public fun getIdFloat(): (Float) -> Float = makeId<Float>()
public fun getIdBox(): (Box) -> Box = makeId<Box>()
public fun getPredBox(): (AnyRef) -> Boolean = makePred<Box>()

public fun runInjectedCb(x: Int): Int = CB(x)
public fun runOptionalCb(cb: ((Int) -> Int)?, x: Int): Int = cb?.invoke(x) ?: -1
public fun runHigherOrder(h: ((Int) -> Float) -> Boolean): Boolean = h { n: Int -> n.toFloat() + 0.5f }
public fun evalBundle(b: FnBundle, x: Int): Int = b.tag + b.cb.invoke(x)
public fun evalChoice(c: FnChoice, x: Int): Int = when (c) {
    is FnChoice.Idle -> 0
    is FnChoice.Active -> c.cb.invoke(x)
}
public fun evalInlineFns(arr: InlineArray<(Int) -> Int, 2>, x: Int): Int = arr[0](x) + arr[1](x)
public fun triggerSpoofedNativeReturn(): Int = nativeSpoofRet()(5)
)";

        std::filesystem::path r03ModDir = tmpDir / "r03_mod";
        std::filesystem::path r03OutDir = tmpDir / "r03_out";
        writeSwapLfFile(r03ModDir / "yaniko.module.yaml", "name: r03_mod\n");
        writeSwapLfFile(r03ModDir / "src/Main.yk", r03Src);
        runYaniBuild(r03ModDir, false, r03OutDir);
        runYaniBuild(r03ModDir, true, r03OutDir);

        std::filesystem::path r03YkbPath = r03OutDir / "r03_mod.ykb";
        std::filesystem::path r03YknPath = r03OutDir / "r03_mod.ykn";
        auto r03YkbBytes = readFileBytes(r03YkbPath.string().c_str());
        auto r03YknBytes = readFileBytes(r03YknPath.string().c_str());

        const LoadMode allModes[3] = {LoadMode::VmBytes, LoadMode::AotFile, LoadMode::AotBytes};
        for (LoadMode mode : allModes) {
            // 3a. Bindings.cpp / Signature.yk 精确复现：将 Float -> Float 冒充 Fn(Int)->Int 注入 provide_ref 在初始化前即刻失败
            {
                yk::Space badSpace;
                CHECK(badSpace.load_module_file(mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH) == YK_OK);
                auto badClo = badSpace.closure<float(float)>([](float x) { return x * 2.0f; });
                CHECK(yk_space_provide_ref(badSpace, "audit.cb", "Fn(Int)->Int", badClo.raw()) == YK_ERR_INVALID_ARG);
                CHECK(badSpace.last_error().find("closure signature mismatch") != std::string_view::npos);
                YkHostArg badCtorArg = yk_host_arg_ref("Fn(Int)->Int", badClo.raw());
                CHECK(yk_space_provide_construct(badSpace, "audit.holder", "r03_mod.FnHolder", 1u, &badCtorArg) == YK_ERR_INVALID_ARG);
            }

            // 3b. 同签名 Int -> Int 注入成功，全面核验泛型特化闭包、嵌套函数类型、可空闭包、struct/enum/InlineArray/class 边界与原生返回核验
            yk::Space space;
            CHECK(space.load_module_file(mode == LoadMode::VmBytes ? YK_STD_YKB_PATH : YK_STD_YKN_PATH) == YK_OK);
            CHECK(space.bind_type<OverloadBoxTag>() == YK_OK);
            CHECK(space.bind_raw("overload.spoof_ret", &overloadRawNativeReturnSpoofedClosure, {}, "Fn(Int)->Int") == YK_OK);

            auto goodClo = space.closure<int32_t(int32_t)>([](int32_t x) { return x + 5; });
            auto floatClo = space.closure<float(float)>([](float x) { return x * 3.0f; });
            CHECK(yk_space_provide_ref(space, "audit.cb", "Fn(Int)->Int", goodClo.raw()) == YK_OK);

            if (mode == LoadMode::VmBytes) {
                CHECK(space.load_module(r03YkbBytes) == YK_OK);
            } else if (mode == LoadMode::AotFile) {
                CHECK(space.load_module_file(r03YknPath.string().c_str()) == YK_OK);
            } else {
                CHECK(space.load_module(r03YknBytes) == YK_OK);
            }

            CHECK(space.call<int32_t>("r03_mod", "runInjectedCb", int32_t{37}) == 42);

            // 泛型函数创建闭包必须携带具体逻辑类型签名，绝不擦除为 Fn(AnyRef)->AnyRef；不提及 T 的 makePred<Box> 保持 Fn(AnyRef)->Boolean
            YkClosure* idInt = nullptr;
            YkClosure* idFloat = nullptr;
            YkClosure* idBox = nullptr;
            YkClosure* predBox = nullptr;
            CHECK(hostCall0(space, "r03_mod", "getIdInt", "Fn(Int)->Int", &idInt) == YK_OK && idInt != nullptr);
            yk_root_add(space, idInt);
            CHECK(hostCall0(space, "r03_mod", "getIdFloat", "Fn(Float)->Float", &idFloat) == YK_OK && idFloat != nullptr);
            yk_root_add(space, idFloat);
            CHECK(hostCall0(space, "r03_mod", "getIdBox", "Fn(r03_mod.Box)->r03_mod.Box", &idBox) == YK_OK && idBox != nullptr);
            yk_root_add(space, idBox);
            CHECK(hostCall0(space, "r03_mod", "getPredBox", "Fn(AnyRef)->Boolean", &predBox) == YK_OK && predBox != nullptr);
            yk_root_add(space, predBox);

            CHECK(idInt->type_sig != nullptr && std::string(idInt->type_sig) == "Fn(Int)->Int");
            CHECK(idFloat->type_sig != nullptr && std::string(idFloat->type_sig) == "Fn(Float)->Float");
            CHECK(idBox->type_sig != nullptr && std::string(idBox->type_sig) == "Fn(r03_mod.Box)->r03_mod.Box");
            CHECK(predBox->type_sig != nullptr && std::string(predBox->type_sig) == "Fn(AnyRef)->Boolean");

            int32_t iArg = 19, iOut = 0;
            float fArg = 4.5f, fOut = 0.0f;
            CHECK(hostCloCall(space, idInt, {"Int"}, "Int", &iArg, &iOut) == YK_OK && iOut == 19);
            CHECK(hostCloCall(space, idInt, {"Float"}, "Float", &fArg, &fOut) == YK_ERR_INVALID_ARG);
            CHECK(hostCloCall(space, idFloat, {"Float"}, "Float", &fArg, &fOut) == YK_OK && fOut == 4.5f);
            CHECK(hostCloCall(space, idFloat, {"Int"}, "Int", &iArg, &iOut) == YK_ERR_INVALID_ARG);

            auto boxObj = space.make<OverloadBoxTag>(int32_t{88});
            void* rawBoxIn = boxObj.raw();
            void* rawBoxOut = nullptr;
            CHECK(hostCloCall(space, idBox, {"r03_mod.Box"}, "r03_mod.Box", &rawBoxIn, &rawBoxOut) == YK_OK && rawBoxOut == rawBoxIn);
            CHECK(hostCloCall(space, idBox, {"AnyRef"}, "AnyRef", &rawBoxIn, &rawBoxOut) == YK_ERR_INVALID_ARG);

            uint8_t predRes = 0u;
            CHECK(hostCloCall(space, predBox, {"AnyRef"}, "Boolean", &rawBoxIn, &predRes) == YK_OK && predRes == 1u);
            YkString* strSample = yk_string_from_cstr(space, "not-a-box");
            yk_root_add(space, strSample);
            void* rawStrIn = strSample;
            CHECK(hostCloCall(space, predBox, {"AnyRef"}, "Boolean", &rawStrIn, &predRes) == YK_OK && predRes == 0u);
            yk_root_remove(space, strSample);

            // 可空函数类型 ((Int) -> Int)?：允许 nullptr，允许同签名闭包，拒绝错签名非空闭包
            {
                struct {
                    YkClosure* cb;
                    int32_t x;
                } optNull{nullptr, 10}, optGood{goodClo.get().closure, 10}, optBad{floatClo.get().closure, 10};
                int32_t optOut = 0;
                CHECK(hostCall(space, "r03_mod", "runOptionalCb", {"(Fn(Int)->Int)?", "Int"}, "Int", &optNull, &optOut) == YK_OK && optOut == -1);
                CHECK(hostCall(space, "r03_mod", "runOptionalCb", {"(Fn(Int)->Int)?", "Int"}, "Int", &optGood, &optOut) == YK_OK && optOut == 15);
                CHECK(hostCall(space, "r03_mod", "runOptionalCb", {"(Fn(Int)->Int)?", "Int"}, "Int", &optBad, &optOut) == YK_ERR_INVALID_ARG);
            }

            // 高阶嵌套函数类型 ((Int) -> Float) -> Boolean：同签名通过，错嵌套签名拒绝
            {
                const char* hoGoodParam = "Fn(Int)->Float";
                YkHostFuncSig hoGoodSig{0u, 1u, &hoGoodParam, "Boolean"};
                YkClosure* hoGoodClo = nullptr;
                CHECK(yk_closure_from_host(
                          space, &hoGoodSig,
                          +[](YkSpace* sp, void* ud, const void* const* caps, uint32_t capCnt, void* args, void* ret) {
                              (void)ud;
                              (void)caps;
                              (void)capCnt;
                              YkClosure* inner = nullptr;
                              std::memcpy(&inner, args, sizeof(YkClosure*));
                              int32_t n = 4;
                              float outF = 0.0f;
                              const char* ip = "Int";
                              YkHostFuncSig isig{0u, 1u, &ip, "Float"};
                              YkStatus st = yk_closure_call(sp, inner, &isig, &n, &outF);
                              uint8_t ok = (st == YK_OK && outF == 4.5f) ? 1u : 0u;
                              std::memcpy(ret, &ok, 1u);
                          },
                          nullptr, nullptr, 0u, nullptr, &hoGoodClo) == YK_OK);
                yk_root_add(space, hoGoodClo);

                const char* hoBadParam = "Fn(Int)->Int";
                YkHostFuncSig hoBadSig{0u, 1u, &hoBadParam, "Boolean"};
                YkClosure* hoBadClo = nullptr;
                CHECK(yk_closure_from_host(
                          space, &hoBadSig,
                          +[](YkSpace*, void*, const void* const*, uint32_t, void*, void* ret) {
                              uint8_t z = 0u;
                              std::memcpy(ret, &z, 1u);
                          },
                          nullptr, nullptr, 0u, nullptr, &hoBadClo) == YK_OK);
                yk_root_add(space, hoBadClo);

                uint8_t hoRes = 0u;
                CHECK(hostCall(space, "r03_mod", "runHigherOrder", {"Fn(Fn(Int)->Float)->Boolean"}, "Boolean", &hoGoodClo, &hoRes) == YK_OK && hoRes == 1u);
                CHECK(hostCall(space, "r03_mod", "runHigherOrder", {"Fn(Fn(Int)->Float)->Boolean"}, "Boolean", &hoBadClo, &hoRes) == YK_ERR_INVALID_ARG);
                yk_root_remove(space, hoBadClo);
                yk_root_remove(space, hoGoodClo);
            }

            // class 构造、属性写入与方法调用边界的闭包签名核验
            {
                const char* ctorP[1] = {"Fn(Int)->Int"};
                YkClosure* goodRaw = goodClo.get().closure;
                YkClosure* badRaw = floatClo.get().closure;
                void* holderObj = nullptr;
                CHECK(yk_space_construct(space, "r03_mod.FnHolder", 1u, ctorP, &badRaw, &holderObj) == YK_ERR_INVALID_ARG && holderObj == nullptr);
                CHECK(yk_space_construct(space, "r03_mod.FnHolder", 1u, ctorP, &goodRaw, &holderObj) == YK_OK && holderObj != nullptr);
                yk_root_add(space, holderObj);

                CHECK(yk_space_set_prop(space, "r03_mod.FnHolder", holderObj, "cb", "Fn(Int)->Int", &badRaw) == YK_ERR_INVALID_ARG);
                CHECK(yk_space_set_prop(space, "r03_mod.FnHolder", holderObj, "cb", "Fn(Int)->Int", &idInt) == YK_OK);

                const char* mParams[2] = {"Fn(Int)->Int", "Int"};
                struct {
                    YkClosure* extra;
                    int32_t x;
                } mBad{badRaw, 10}, mGood{goodRaw, 10};
                int32_t mOut = 0;
                CHECK(yk_space_call_method(space, "r03_mod.FnHolder", holderObj, "applyBoth", 2u, mParams, "Int", &mBad, &mOut) == YK_ERR_INVALID_ARG);
                CHECK(yk_space_call_method(space, "r03_mod.FnHolder", holderObj, "applyBoth", 2u, mParams, "Int", &mGood, &mOut) == YK_OK && mOut == 25);
                yk_root_remove(space, holderObj);
            }

            // struct / enum / InlineArray / YkValueRoot 嵌套闭包的深度签名核验（拒绝裸字节伪造的错签名闭包）
            {
                struct RawFnBundle {
                    int32_t tag;
                    int32_t pad;
                    YkClosure* cb;
                };
                RawFnBundle goodBundle{100, 0, goodClo.get().closure};
                RawFnBundle badBundle{100, 0, floatClo.get().closure};
                struct {
                    RawFnBundle b;
                    int32_t x;
                } callGoodB{goodBundle, 7}, callBadB{badBundle, 7};
                int32_t bOut = 0;
                CHECK(hostCall(space, "r03_mod", "evalBundle", {"r03_mod.FnBundle", "Int"}, "Int", &callGoodB, &bOut) == YK_OK && bOut == 112);
                CHECK(hostCall(space, "r03_mod", "evalBundle", {"r03_mod.FnBundle", "Int"}, "Int", &callBadB, &bOut) == YK_ERR_INVALID_ARG);

                const char* ebParams[2] = {"r03_mod.FnBundle", "Int"};
                YkHostFuncSig ebSig{0u, 2u, ebParams, "Int"};
                YkFuncHandle* hEvalBundle = nullptr;
                CHECK(yk_space_resolve_func(space, "r03_mod", "evalBundle", &ebSig, &hEvalBundle) == YK_OK);
                CHECK(yk_func_handle_call(space, hEvalBundle, &callBadB, &bOut) == YK_ERR_INVALID_ARG);
                CHECK(yk_func_handle_call(space, hEvalBundle, &callGoodB, &bOut) == YK_OK && bOut == 112);
                CHECK(yk_func_handle_release(space, hEvalBundle) == YK_OK);

                YkValueRoot* vroot = nullptr;
                CHECK(yk_value_root_create(space, "r03_mod.FnBundle", &badBundle, &vroot) == YK_ERR_INVALID_ARG && vroot == nullptr);
                CHECK(yk_value_root_create(space, "r03_mod.FnBundle", &goodBundle, &vroot) == YK_OK && vroot != nullptr);
                CHECK(yk_value_root_set(vroot, &badBundle) == YK_ERR_INVALID_ARG);
                yk_value_root_destroy(vroot);

                struct RawFnChoice {
                    int32_t tag;
                    int32_t pad;
                    YkClosure* cb;
                };
                struct {
                    RawFnChoice c;
                    int32_t x;
                } choiceGood{{1, 0, goodClo.get().closure}, 8}, choiceBad{{1, 0, floatClo.get().closure}, 8};
                int32_t cOut = 0;
                CHECK(hostCall(space, "r03_mod", "evalChoice", {"r03_mod.FnChoice", "Int"}, "Int", &choiceGood, &cOut) == YK_OK && cOut == 13);
                CHECK(hostCall(space, "r03_mod", "evalChoice", {"r03_mod.FnChoice", "Int"}, "Int", &choiceBad, &cOut) == YK_ERR_INVALID_ARG);

                struct {
                    YkClosure* fns[2];
                    int32_t x;
                } inlGood{{goodClo.get().closure, idInt}, 6}, inlBad{{goodClo.get().closure, floatClo.get().closure}, 6};
                int32_t inlOut = 0;
                CHECK(hostCall(space, "r03_mod", "evalInlineFns", {"InlineArray<Fn(Int)->Int,2>", "Int"}, "Int", &inlGood, &inlOut) == YK_OK && inlOut == 17);
                CHECK(hostCall(space, "r03_mod", "evalInlineFns", {"InlineArray<Fn(Int)->Int,2>", "Int"}, "Int", &inlBad, &inlOut) == YK_ERR_INVALID_ARG);
            }

            // @Native fun 返回边界：裸 C 回调向 ret 写入错签名闭包或跨空间闭包时确定性触发 YK_ERR_PANIC
            {
                g_overloadSpoofedNativeRetClosure = floatClo.get().closure;
                int32_t badRetOut = 0;
                CHECK(space.try_call<int32_t>("r03_mod", "triggerSpoofedNativeReturn", &badRetOut) == YK_ERR_PANIC);
                CHECK(space.last_error().find("closure signature mismatch") != std::string_view::npos);

                yk::Space foreignSpace;
                auto foreignGoodClo = foreignSpace.closure<int32_t(int32_t)>([](int32_t x) { return x; });
                g_overloadSpoofedNativeRetClosure = foreignGoodClo.get().closure;
                CHECK(space.try_call<int32_t>("r03_mod", "triggerSpoofedNativeReturn", &badRetOut) == YK_ERR_PANIC);
                g_overloadSpoofedNativeRetClosure = nullptr;
            }

            yk_root_remove(space, predBox);
            yk_root_remove(space, idBox);
            yk_root_remove(space, idFloat);
            yk_root_remove(space, idInt);
        }

        // 3c. 热替换前后持有的存量闭包签名契约（兼容迁移 Lambda vs 签名改变的不兼容旧 Lambda vs 新版 Lambda）
        {
            const std::string hsCloV1 = R"(namespace r03_hs
public fun makeCompat(k: Int): (Int) -> Int = { x: Int -> x + k }
public fun makeChanging(): (Int) -> Int = { x: Int -> x * 3 }
)";
            const std::string hsCloV2Bad = R"(namespace r03_hs
public fun makeCompat(k: Int): (Int) -> Int = { x: Int -> x + k + 100 }
public fun makeChanging(): (Float) -> Float = { x: Float -> x * 2.5f }
)";
            const std::string hsCloV2Compat = R"(namespace r03_hs
public fun makeCompat(k: Int): (Int) -> Int = { x: Int -> x + k + 100 }
public fun makeChanging(): (Int) -> Int = { x: Int -> x * 3 }
public fun makeFloat(): (Float) -> Float = { x: Float -> x * 2.5f }
)";
            auto bc1 = compileInlineSourceToBytecode("r03_hs", hsCloV1);
            auto bc2Bad = compileInlineSourceToBytecode("r03_hs", hsCloV2Bad);
            auto bc2Compat = compileInlineSourceToBytecode("r03_hs", hsCloV2Compat);

            yk::Space space;
            CHECK(space.load_module_file(YK_STD_YKB_PATH) == YK_OK);
            CHECK(space.load_module(bc1) == YK_OK);

            int32_t kArg = 7;
            YkClosure* compatV1 = nullptr;
            YkClosure* changingV1 = nullptr;
            CHECK(hostCall(space, "r03_hs", "makeCompat", {"Int"}, "Fn(Int)->Int", &kArg, &compatV1) == YK_OK && compatV1 != nullptr);
            yk_root_add(space, compatV1);
            CHECK(hostCall0(space, "r03_hs", "makeChanging", "Fn(Int)->Int", &changingV1) == YK_OK && changingV1 != nullptr);
            yk_root_add(space, changingV1);
            CHECK(hostUnbind(space, "r03_hs", "makeCompat", {"Int"}, "Fn(Int)->Int") == YK_OK);
            CHECK(hostUnbind(space, "r03_hs", "makeChanging", {}, "Fn(Int)->Int") == YK_OK);

            // 热替换 B：即便解除显式绑定，改签 makeChanging() 为 (Float)->Float 仍须在预检阶段拒绝，存量闭包维持 v1 契约与行为
            int32_t xI = 5, outI = 0;
            float xF = 4.0f, outF = 0.0f;
            CHECK(yk_space_hot_replace_module(space, bc2Bad.data(), bc2Bad.size()) == YK_ERR_BAD_MODULE);
            CHECK(compatV1->type_sig != nullptr && std::string(compatV1->type_sig) == "Fn(Int)->Int");
            CHECK(hostCloCall(space, compatV1, {"Int"}, "Int", &xI, &outI) == YK_OK && outI == 12);
            CHECK(changingV1->type_sig != nullptr && std::string(changingV1->type_sig) == "Fn(Int)->Int");
            CHECK(hostCloCall(space, changingV1, {"Int"}, "Int", &xI, &outI) == YK_OK && outI == 15);
            CHECK(hostCloCall(space, changingV1, {"Float"}, "Float", &xF, &outF) == YK_ERR_INVALID_ARG);

            // 正例：保留 makeChanging 原签名并新增 makeFloat，兼容改体后存量 compatV1 迁入 v2 并保持 Fn(Int)->Int 签名
            CHECK(yk_space_hot_replace_module(space, bc2Compat.data(), bc2Compat.size()) == YK_OK);
            CHECK(compatV1->type_sig != nullptr && std::string(compatV1->type_sig) == "Fn(Int)->Int");
            CHECK(hostCloCall(space, compatV1, {"Int"}, "Int", &xI, &outI) == YK_OK && outI == 112);
            CHECK(hostCloCall(space, compatV1, {"Float"}, "Float", &xF, &outF) == YK_ERR_INVALID_ARG);
            CHECK(changingV1->type_sig != nullptr && std::string(changingV1->type_sig) == "Fn(Int)->Int");
            CHECK(hostCloCall(space, changingV1, {"Int"}, "Int", &xI, &outI) == YK_OK && outI == 15);
            CHECK(hostCloCall(space, changingV1, {"Float"}, "Float", &xF, &outF) == YK_ERR_INVALID_ARG);

            // 新增 makeFloat() 创建的闭包携带 Fn(Float)->Float 契约
            YkClosure* floatV2 = nullptr;
            CHECK(hostCall0(space, "r03_hs", "makeFloat", "Fn(Float)->Float", &floatV2) == YK_OK && floatV2 != nullptr);
            yk_root_add(space, floatV2);
            CHECK(floatV2->type_sig != nullptr && std::string(floatV2->type_sig) == "Fn(Float)->Float");
            CHECK(hostCloCall(space, floatV2, {"Float"}, "Float", &xF, &outF) == YK_OK && outF == 10.0f);
            CHECK(hostCloCall(space, floatV2, {"Int"}, "Int", &xI, &outI) == YK_ERR_INVALID_ARG);

            yk_root_remove(space, floatV2);
            yk_root_remove(space, changingV1);
            yk_root_remove(space, compatV1);
        }
    }

    std::filesystem::remove_all(tmpDir, ec);
}

} // namespace

int main(int argc, char** argv) {
    yk_vm_install();

    if (argc >= 2) {
        std::string mode = argv[1];
        if (mode == "--child-concurrent-space") {
            auto hostYkn = readFileBytes(YK_HOST_MOD_YKN_PATH);
            g_concReadyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            g_concDoneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            YkSpace* sp = yk_space_create();
            registerAllTestNatives(sp);
            CHECK(yk::bind_native<&cppHoldSpaceForConcurrencyTest>(sp, "host.add_i32") == YK_OK);
            CHECK(yk_space_load_module(sp, hostYkn.data(), hostYkn.size(), nullptr, 0u) == YK_OK);

            std::thread other([sp]() {
                WaitForSingleObject(g_concReadyEvent, 5000);
                int32_t arg = 1;
                int32_t res = 0;
                // 另一线程并发进入同一空间应立即触发单线程守卫 panic
                (void)hostCall(sp, "host_mod", "stepCounter", {"Int"}, "Int", &arg, &res);
                SetEvent(g_concDoneEvent);
            });

            struct {
                int32_t a;
                int32_t b;
            } args = {1, 2};
            int32_t out = 0;
            (void)hostCall(sp, "host_mod", "computeNative", {"Int", "Int"}, "Int", &args, &out);
            other.join();
            yk_space_destroy(sp);
            return 0;
        }
        if (mode == "--child-native-panic-aot-file" || mode == "--child-native-panic-aot-bytes" || mode == "--child-native-panic-vm") {
            YkSpace* sp = yk_space_create();
            registerAllTestNatives(sp);
            if (mode == "--child-native-panic-aot-file") {
                CHECK(yk_space_load_module_file(sp, YK_HOST_MOD_YKN_PATH, nullptr, 0u) == YK_OK);
            } else if (mode == "--child-native-panic-aot-bytes") {
                auto hostYkn = readFileBytes(YK_HOST_MOD_YKN_PATH);
                CHECK(yk_space_load_module(sp, hostYkn.data(), hostYkn.size(), nullptr, 0u) == YK_OK);
            } else {
                auto bc = compileHostModBytecode();
                CHECK(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u) == YK_OK);
            }
            (void)hostCall0(sp, "host_mod", "triggerNativeAbort", "Unit", nullptr);
            return 0;
        }
        if (mode == "--child-finalizer-alloc") {
            YkSpace* sp = yk_space_create();
            g_badFinalizerSpace = sp;
            int dummyRes = 1;
            (void)yk_native_handle_new(sp, 1ULL, &dummyRes, badAllocFinalizer);
            yk_gc_collect(sp);
            yk_space_destroy(sp);
            if (g_badFinalizerRejected == 1) {
                std::cerr << "finalizer re-entry rejected\n";
                return 7;
            }
            std::cerr << "finalizer re-entry was not rejected (state " << g_badFinalizerRejected << ")\n";
            return 0;
        }
        if (mode == "--child-cpp-exception-aot-file" || mode == "--child-cpp-exception-aot-bytes" || mode == "--child-cpp-exception-vm") {
            YkSpace* sp = yk_space_create();
            registerAllTestNatives(sp);
            if (mode == "--child-cpp-exception-aot-file") {
                CHECK(yk_space_load_module_file(sp, YK_HOST_MOD_YKN_PATH, nullptr, 0u) == YK_OK);
            } else if (mode == "--child-cpp-exception-aot-bytes") {
                auto hostYkn = readFileBytes(YK_HOST_MOD_YKN_PATH);
                CHECK(yk_space_load_module(sp, hostYkn.data(), hostYkn.size(), nullptr, 0u) == YK_OK);
            } else {
                auto bc = compileHostModBytecode();
                CHECK(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u) == YK_OK);
            }
            int32_t dummy = 0;
            (void)hostCall0(sp, "host_mod", "triggerCppExceptionFromNative", "Int", &dummy);
            return 0;
        }
        if (mode == "--child-host-closure-cpp-exception") {
            YkSpace* sp = yk_space_create();
            yk::Fn<int32_t(int32_t)> boomClo{};
            CHECK(yk::make_host_closure<int32_t(int32_t)>(sp, [](int32_t) -> int32_t { throw std::runtime_error("host closure cpp exception"); }, boomClo) == YK_OK);
            int32_t arg = 1;
            int32_t out = 0;
            (void)hostCloCall(sp, boomClo.closure, {"Int"}, "Int", &arg, &out);
            yk_space_destroy(sp);
            return 0;
        }
        if (mode == "--child-acg") {
            PROCESS_MITIGATION_DYNAMIC_CODE_POLICY policy{};
            policy.ProhibitDynamicCode = 1;
            BOOL ok = SetProcessMitigationPolicy(ProcessDynamicCodePolicy, &policy, sizeof(policy));
            if (!ok) {
                std::cerr << "SetProcessMitigationPolicy(ProcessDynamicCodePolicy) failed: " << GetLastError() << "\n";
                return 2;
            }
            auto hostYkn = readFileBytes(YK_HOST_MOD_YKN_PATH);
            YkSpace* sp = yk_space_create();
            registerAllTestNatives(sp);

            // ACG 策略下：字节自装载必须返回 YK_ERR_DENIED
            YkStatus memSt = yk_space_load_module(sp, hostYkn.data(), hostYkn.size(), nullptr, 0u);
            if (memSt != YK_ERR_DENIED) {
                std::cerr << "expected YK_ERR_DENIED under ACG byte load, got " << static_cast<int>(memSt) << " (" << yk_space_last_error(sp) << ")\n";
                yk_space_destroy(sp);
                return 3;
            }

            // ACG 策略下：文件装载（LoadLibraryW）必须正常成功并可执行
            YkStatus fileSt = yk_space_load_module_file(sp, YK_HOST_MOD_YKN_PATH, nullptr, 0u);
            if (fileSt != YK_OK) {
                std::cerr << "expected YK_OK under ACG file load, got " << static_cast<int>(fileSt) << " (" << yk_space_last_error(sp) << ")\n";
                yk_space_destroy(sp);
                return 4;
            }
            int32_t delta = 7;
            int32_t out = 0;
            if (hostCall(sp, "host_mod", "stepCounter", {"Int"}, "Int", &delta, &out) != YK_OK || out != 17) {
                std::cerr << "ACG loaded module call failed: out=" << out << "\n";
                yk_space_destroy(sp);
                return 5;
            }
            yk_space_destroy(sp);
            return 0;
        }
        if (mode == "--child-cb-wrong-thread" && argc >= 4) {
            std::string subMode = argv[2];
            std::string yknFile = argv[3];
            YkSpace* sp = yk_space_create();
            yk_space_set_external_enabled(sp, 1);
            bindCallbackHostNatives(sp);
            CHECK(yk_space_load_module_file(sp, subMode == "vm" ? YK_STD_YKB_PATH : YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
            if (subMode == "aot-file") {
                CHECK(yk_space_load_module_file(sp, yknFile.c_str(), nullptr, 0u) == YK_OK);
            } else if (subMode == "aot-bytes") {
                auto bytes = readFileBytes(yknFile.c_str());
                CHECK(yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u) == YK_OK);
            } else {
                auto bc = compileInlineSourceToBytecode("callback_cb_mod", kCallbackHostCallbackSrc);
                CHECK(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u) == YK_OK);
            }
            uint8_t doPanic = 0u;
            intptr_t cbAddr = 0;
            CHECK(hostCall(sp, "callback_cb_mod", "makeBoundaryCallback", {"Boolean"}, "NInt", &doPanic, &cbAddr) == YK_OK);
            CHECK(cbAddr != 0);
            std::thread foreign([cbAddr]() {
                auto rawFn = reinterpret_cast<int32_t (*)(int32_t)>(cbAddr);
                (void)rawFn(7);
            });
            foreign.join();
            yk_space_destroy(sp);
            return 0;
        }
        if (mode == "--child-cb-use-after-close" && argc >= 3) {
            std::string yknFile = argv[2];
            YkSpace* sp = yk_space_create();
            yk_space_set_external_enabled(sp, 1);
            bindCallbackHostNatives(sp);
            CHECK(yk_space_load_module_file(sp, YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
            CHECK(yk_space_load_module_file(sp, yknFile.c_str(), nullptr, 0u) == YK_OK);
            uint8_t doPanic = 0u;
            intptr_t cbAddr = 0;
            CHECK(hostCall(sp, "callback_cb_mod", "makeBoundaryCallback", {"Boolean"}, "NInt", &doPanic, &cbAddr) == YK_OK);
            CHECK(cbAddr != 0);
            CHECK(hostCall0(sp, "callback_cb_mod", "closeBoundaryCallback", "Unit", nullptr) == YK_OK);
            auto rawFn = reinterpret_cast<int32_t (*)(int32_t)>(cbAddr);
            (void)rawFn(7);
            yk_space_destroy(sp);
            return 0;
        }
        if (mode == "--child-cb-panic" && argc >= 4) {
            std::string subMode = argv[2];
            std::string yknFile = argv[3];
            YkSpace* sp = yk_space_create();
            yk_space_set_external_enabled(sp, 1);
            bindCallbackHostNatives(sp);
            CHECK(yk_space_load_module_file(sp, subMode == "vm" ? YK_STD_YKB_PATH : YK_STD_YKN_PATH, nullptr, 0u) == YK_OK);
            if (subMode == "aot-file") {
                CHECK(yk_space_load_module_file(sp, yknFile.c_str(), nullptr, 0u) == YK_OK);
            } else if (subMode == "aot-bytes") {
                auto bytes = readFileBytes(yknFile.c_str());
                CHECK(yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u) == YK_OK);
            } else {
                auto bc = compileInlineSourceToBytecode("callback_cb_mod", kCallbackHostCallbackSrc);
                CHECK(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u) == YK_OK);
            }

            // 同一宿主空间内，yk_closure_call 建立恢复锚点，panic 必须继续返回 YK_ERR_PANIC
            YkClosure* clo = nullptr;
            CHECK(hostCall0(sp, "callback_cb_mod", "getPanickingClosure", "Fn(Int)->Int", &clo) == YK_OK);
            CHECK(clo != nullptr);
            yk_root_add(sp, clo);
            int32_t cloArg = 42;
            int32_t cloOut = 0;
            CHECK(hostCloCall(sp, clo, {"Int"}, "Int", &cloArg, &cloOut) == YK_ERR_PANIC);
            CHECK(std::string(yk_space_last_error(sp)).find("bare-cb-boom:42") != std::string::npos);
            yk_root_remove(sp, clo);

            // 随后安装 panic_hook 并经裸 C 函数指针触发原生回调未捕获 panic：必须打印源码栈、触发 panic_hook 并终止进程
            yk_space_set_panic_hook(sp, &callbackChildPanicHook, nullptr);
            uint8_t doPanic = 1u;
            intptr_t cbAddr = 0;
            CHECK(hostCall(sp, "callback_cb_mod", "makeBoundaryCallback", {"Boolean"}, "NInt", &doPanic, &cbAddr) == YK_OK);
            CHECK(cbAddr != 0);
            auto rawFn = reinterpret_cast<int32_t (*)(int32_t)>(cbAddr);
            (void)rawFn(99);
            yk_space_destroy(sp);
            return 0;
        }
        if (mode == "--child-load-acg" && argc >= 3) {
            return runLoadAcgChild(argv[2]);
        }
        if (mode == "--child-acg-win32-cb" && argc >= 3) {
            std::string yknFile = argv[2];
            PROCESS_MITIGATION_DYNAMIC_CODE_POLICY policy{};
            policy.ProhibitDynamicCode = 1;
            BOOL ok = SetProcessMitigationPolicy(ProcessDynamicCodePolicy, &policy, sizeof(policy));
            if (!ok) {
                std::cerr << "SetProcessMitigationPolicy(ProcessDynamicCodePolicy) failed: " << GetLastError() << "\n";
                return 2;
            }
            YkSpace* sp = yk_space_create();
            yk_space_set_external_enabled(sp, 1);
            bindCallbackHostNatives(sp);
            if (yk_space_load_module_file(sp, YK_STD_YKN_PATH, nullptr, 0u) != YK_OK) {
                std::cerr << "ACG std.ykn load failed: " << yk_space_last_error(sp) << "\n";
                yk_space_destroy(sp);
                return 3;
            }
            if (yk_space_load_module_file(sp, yknFile.c_str(), nullptr, 0u) != YK_OK) {
                std::cerr << "ACG callback_cb_mod.ykn load failed: " << yk_space_last_error(sp) << "\n";
                yk_space_destroy(sp);
                return 4;
            }
            int32_t salt = 999;
            int32_t winRes = 0;
            if (hostCall(sp, "callback_cb_mod", "runRealWin32CallbackSuite", {"Int"}, "Int", &salt, &winRes) != YK_OK || winRes != 1508) {
                std::cerr << "ACG real Win32 callback suite failed: winRes=" << winRes << " err=" << yk_space_last_error(sp) << "\n";
                yk_space_destroy(sp);
                return 5;
            }
            yk_space_destroy(sp);
            return 0;
        }
    }

    // 全量和按组运行共用注册表，主段包括末尾的子进程断言
    struct Group {
        const char* name;
        int (*run)(const char*);
    };
    const Group groups[] = {
        {"load-instances", runLoadInstancesTests},
        {"hotswap-routing", [](const char*) { return runHotswapRoutingTests(); }},
        {"dev-candidates", [](const char*) { return runDevCandidatesTests(); }},
        {"thread-binding", [](const char*) { return runThreadBindingTests(); }},
        {"space-access", [](const char*) { return runSpaceAccessTests(); }},
        {"binding-contracts", [](const char*) { return runBindingContractsTests(); }},
        {"transactions", [](const char*) { return runTransactionsTests(); }},
        {"retirement", [](const char*) { return runRetirementTests(); }},
        {"dev-saves", [](const char*) { return runDevSavesTests(); }},
        {"execution-eligibility", [](const char*) { return runExecutionEligibilityTests(); }},
        {"construction", [](const char*) { return runConstructionTests(); }},
        {"representation", [](const char*) { return runRepresentationTests(); }},
        {"concrete", [](const char*) { return runConcreteTests(); }},
        {"candidate-view", [](const char*) { return runCandidateViewTests(); }},
        {"signatures", [](const char*) { return runSignaturesTests(); }},
        {"artifacts", [](const char*) { return runArtifactsTests(); }},
        {"dev-recovery", [](const char*) { return runDevRecoveryTests(); }},
        {"coroutine-workflow", [](const char*) { return run_coroutine_workflow(1, 1) + run_coroutine_workflow(1, 0) + run_coroutine_workflow(0, 1) + run_coroutine_workflow(0, 0); }},
        {"coroutine-completion", [](const char*) { return runCoroutineCompletionTests(); }},
        {"coroutine-scheduler", [](const char*) { return runCoroutineSchedulerTests(); }},
        {"coroutine-witness", [](const char*) { return runCoroutineWitnessTests(); }},
        {"coroutine-execution", [](const char*) { return runCoroutineExecutionTests(); }},
        {"coroutine-ffi", [](const char*) { return runCoroutineFfiTests(); }},
        {"coroutine-lifecycle", [](const char*) { return runCoroutineLifecycleTests(); }},
        {"coroutine-hotswap", [](const char*) { return runCoroutineHotSwapTests(); }},
        {"coroutine-structure", [](const char*) { return runCoroutineStructureTests(); }},
        {"hotswap-b", [](const char*) { return runHotSwapBMatrixTests(); }},
    };
    if (argc == 2 && std::string(argv[1]) == "--list") {
        std::cout << "main\n";
        for (const auto& group : groups)
            std::cout << group.name << "\n";
        return 0;
    }
    if (argc > 1 && !((argc == 2 && std::string(argv[1]) == "--only-main") || (argc == 3 && std::string(argv[1]) == "--only" && std::string(argv[2]) == "main"))) {
        if (argc == 3 && std::string(argv[1]) == "--only") {
            for (const auto& group : groups) {
                if (std::string(argv[2]) == group.name)
                    return group.run(argv[0]) == 0 ? 0 : 1;
            }
        }
        std::cerr << "Unknown host test selection. Use --list, --only-main or --only <group>.\n";
        return 2;
    }

    auto hostYkn = readFileBytes(YK_HOST_MOD_YKN_PATH);
    auto initPanicYkn = readFileBytes(YK_HOST_INIT_PANIC_YKN_PATH);
    auto bc = compileHostModBytecode();
    auto peerBc = compilePeerVmBytecode();

    const LoadMode allModes[3] = {LoadMode::AotFile, LoadMode::AotBytes, LoadMode::VmBytes};
    for (LoadMode mode : allModes) {
        runSpaceTests(mode, hostYkn, bc);
        runGcHostTests(mode, hostYkn, bc);
        runOopHostTests(mode, hostYkn, bc);
        runNullableHostTests(mode, hostYkn, bc);
    }
    runClosureHostTests(hostYkn, initPanicYkn, bc, peerBc);
    runImageLoaderAndSecurityTests(hostYkn, bc, peerBc);
    runExternalPermissionAndAlignHostTests();
    runFfiHostTests();
    runHostContractValidationTests();
    runHostConstructNativeValAndRollbackTests();
    runNativeHandleArrayRootCopyClosureTests();
    runCpp20SdkAndDualHostTests();
    runNativeCallbackLifecycleAndBoundaryTests(argv[0]);
    runSafePointHotSwapAndLiveObjectMigrationTests();
    runEmbeddedDevHotReloadHostMatrixTests();
    runPrecompiledYklibMixedModeAndBindHostTests();
    runOverloadAndBindingTests();
    if (argc == 1) {
        for (const auto& group : groups) {
            std::cout << "Running host group: " << group.name << std::endl;
            CHECK(group.run(argv[0]) == 0);
        }
    }

    // 子进程异常退出与 ACG 策略断言
    SubprocResult conc = runSelfMode(argv[0], "--child-concurrent-space");
    CHECK(conc.exitCode != 0);
    CHECK(conc.stderrText.find("concurrently") != std::string::npos);

    for (const char* flag : {"--child-native-panic-aot-file", "--child-native-panic-aot-bytes", "--child-native-panic-vm"}) {
        SubprocResult r = runSelfMode(argv[0], flag);
        CHECK(r.exitCode != 0);
        CHECK(r.stderrText.find("panic inside native callback") != std::string::npos);
    }

    SubprocResult finAlloc = runSelfMode(argv[0], "--child-finalizer-alloc");
    CHECK(finAlloc.exitCode == 7);
    CHECK(finAlloc.stderrText.find("finalizer re-entry rejected") != std::string::npos);

    for (const char* flag : {"--child-cpp-exception-aot-file", "--child-cpp-exception-aot-bytes", "--child-cpp-exception-vm"}) {
        SubprocResult r = runSelfMode(argv[0], flag);
        CHECK(r.exitCode != 0);
        CHECK(r.stderrText.find("host cpp exception") != std::string::npos);
    }

    SubprocResult hostCloEx = runSelfMode(argv[0], "--child-host-closure-cpp-exception");
    CHECK(hostCloEx.exitCode != 0);
    CHECK(hostCloEx.stderrText.find("host closure cpp exception") != std::string::npos);

    SubprocResult acg = runSelfMode(argv[0], "--child-acg");
    if (acg.exitCode != 0) {
        std::cerr << "ACG child failed (rc=" << acg.exitCode << "): " << acg.stderrText << "\n";
        return 1;
    }

    std::cout << "Host main passed (AOT file + AOT bytes + VM + ACG + @External + @Align)!\n";
    return 0;
}
