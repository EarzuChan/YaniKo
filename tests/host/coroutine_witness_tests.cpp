#include "host_groups.h"
#include "host_support.hpp"
#include "core/space_internal.h"

namespace {

void quietPanic(YkSpace*, const char*, const YkStackFrameInfo*, uint32_t, void*) {}

void checkRetiredWitness() {
    using namespace hosttest;
    const std::string library = R"(namespace castlib
var saved: () -> Int = { 0 }

public fun <T : AnyRef> bind(x: AnyRef) {
    saved = {
        val y = x as T
        if (x === y) 1 else 0
    }
}

public fun evaluate(): Int = saved()
)";
    const std::string caller = R"(namespace owner
import castlib.*
class RetiredTarget
public fun setup(): Int {
    bind<RetiredTarget>("incompatible")
    return 1
}
)";
    const auto before = compileVmWithDep("owner", caller, "castlib", library);
    const auto after = compileVmWithDep("owner", caller + "public fun marker(): Int = 7\n", "castlib", library);
    YkSpace* space = newVmSpace();
    HOST_REQUIRE(yk_space_set_panic_hook(space, quietPanic, nullptr) == YK_OK);
    HOST_REQUIRE(loadVm(space, "castlib", library) == YK_OK);
    HOST_REQUIRE(yk_space_load_module(space, before.data(), before.size(), nullptr, 0) == YK_OK);
    HOST_REQUIRE(callInt(space, "owner", "setup") == 1);
    HOST_REQUIRE(yk_space_hot_replace_module(space, after.data(), after.size()) == YK_OK);
    HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
    uint32_t active = 0, aot = 0, retired = 0;
    ykrt_space_debug_version_stats(space, &active, &aot, &retired);
    HOST_EXPECT(retired == 0, "captured witness does not pin the old caller version");
    YkStatus status = YK_OK;
    callInt(space, "castlib", "evaluate", &status);
    HOST_EXPECT(status == YK_ERR_PANIC && lastError(space).find("RetiredTarget") != std::string::npos, "cast retains target name after retirement: " + lastError(space));
    HOST_EXPECT(yk_space_destroy(space) == YK_OK, "retired witness teardown");
}

} // namespace

int runCoroutineWitnessTests() {
    int before = hosttest::failures();
    YkSpace* space = yk_space_create();
    HOST_REQUIRE(space);
    std::string source = "Original";
    auto* kept = ykrt_intern_type_name(space, source.c_str());
    source[0] = 'X';
    for (int i = 0; i < 500; ++i)
        ykrt_intern_type_name(space, ("Generated" + std::to_string(i)).c_str());
    HOST_EXPECT(!strcmp(kept, "Original") && kept == ykrt_intern_type_name(space, "Original"), "interned storage survives table growth");
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
    checkRetiredWitness();
    return hosttest::failures() - before;
}
