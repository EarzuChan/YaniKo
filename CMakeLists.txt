cmake_minimum_required(VERSION 3.26)
project(YaniKo LANGUAGES C CXX)

set(YK_CRT "MD" CACHE STRING "MSVC runtime library linkage (MD or MT)")
set_property(CACHE YK_CRT PROPERTY STRINGS MD MT)
if(YK_CRT STREQUAL "MT")
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
else()
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
endif()

set(YK_TARGET_ARCH "x64" CACHE STRING "Target architecture (x64 or arm64)")
set_property(CACHE YK_TARGET_ARCH PROPERTY STRINGS x64 arm64)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

function(yk_apply_common_flags target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE
            /utf-8
            /W4
            /WX
            /permissive-
            $<$<COMPILE_LANGUAGE:C>:/std:c11>
            $<$<COMPILE_LANGUAGE:CXX>:/std:c++20>
            $<$<COMPILE_LANGUAGE:CXX>:/bigobj>
        )
        target_compile_definitions(${target_name} PRIVATE
            WIN32_LEAN_AND_MEAN
            NOMINMAX
        )
    endif()
endfunction()

# 运行时核心（C11，严禁引用 ykrt_vm 符号）
add_library(ykrt_core STATIC
    ykrt/core/space.c
    ykrt/core/pe_loader.c
    ykrt/core/gc_string.c
    ykrt/core/format.c
    ykrt/core/space_internal.h
    ykrt/core/vm_bridge.h
)
target_include_directories(ykrt_core
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/ykrt"
)
yk_apply_common_flags(ykrt_core)

# 构建期检查：确认 ykrt_core 未引用任何 ykrt_vm 符号
add_custom_command(TARGET ykrt_core POST_BUILD
    COMMAND "${CMAKE_COMMAND}"
        "-DYKRT_CORE_LIB=$<TARGET_FILE:ykrt_core>"
        "-DYK_C_COMPILER=${CMAKE_C_COMPILER}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckCoreNoVm.cmake"
    COMMENT "Checking ykrt_core does not reference ykrt_vm symbols"
    VERBATIM
)

# 字节码虚拟机（C11，向 ykrt_core 注册）
add_library(ykrt_vm STATIC
    ykrt/vm/ykb_format.h
    ykrt/vm/ykb_internal.h
    ykrt/vm/ykb_loader.c
    ykrt/vm/vm.c
)
target_include_directories(ykrt_vm
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/ykrt"
)
target_link_libraries(ykrt_vm PUBLIC ykrt_core)
yk_apply_common_flags(ykrt_vm)

file(GLOB_RECURSE YK_STD_YK_FILES "${CMAKE_CURRENT_SOURCE_DIR}/std/src/*.yk")
foreach(STD_F IN LISTS YK_STD_YK_FILES)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${STD_F}")
endforeach()
set(YK_STD_EMBED_HPP "${CMAKE_BINARY_DIR}/generated/yk_std_sources.hpp")
execute_process(
    COMMAND "${CMAKE_COMMAND}"
        "-DSTD_SRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}/std/src"
        "-DOUT_DIR=${CMAKE_BINARY_DIR}/generated"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenStdEmbed.cmake"
    RESULT_VARIABLE YK_STD_GEN_RES
)
if(NOT YK_STD_GEN_RES EQUAL 0)
    message(FATAL_ERROR "Failed to generate yk_std_sources.hpp")
endif()
add_custom_command(
    OUTPUT "${YK_STD_EMBED_HPP}"
    COMMAND "${CMAKE_COMMAND}"
        "-DSTD_SRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}/std/src"
        "-DOUT_DIR=${CMAKE_BINARY_DIR}/generated"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenStdEmbed.cmake"
    DEPENDS ${YK_STD_YK_FILES} "${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenStdEmbed.cmake"
    COMMENT "Generating yk_std_sources.hpp from std/src/*.yk"
    VERBATIM
)

# 编译器库（C++20）
add_library(ykc STATIC
    ykc/common/diagnostic.hpp
    ykc/common/manifest.hpp
    ykc/common/manifest.cpp
    ykc/common/types.hpp
    ykc/common/types.cpp
    ykc/frontend/token.hpp
    ykc/frontend/lexer.hpp
    ykc/frontend/lexer.cpp
    ykc/frontend/ast.hpp
    ykc/frontend/parser.hpp
    ykc/frontend/parser.cpp
    ykc/frontend/hir.hpp
    ykc/frontend/typechecker.hpp
    ykc/frontend/typechecker.cpp
    ykc/frontend/typechecker_expr.cpp
    ykc/frontend/typechecker_generics.cpp
    ykc/frontend/typechecker_modules.cpp
    ykc/frontend/hir_inliner.hpp
    ykc/frontend/hir_inliner.cpp
    ykc/lowering/lir.hpp
    ykc/lowering/lowering.hpp
    ykc/lowering/lowering.cpp
    ykc/backend/bytecode_emitter.hpp
    ykc/backend/bytecode_emitter.cpp
    ykc/backend/mangler.hpp
    ykc/backend/mangler.cpp
    ykc/backend/c11_emitter.hpp
    ykc/backend/c11_emitter.cpp
    ykc/compiler_api.cpp
)
target_include_directories(ykc
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/ykc"
        "${CMAKE_CURRENT_SOURCE_DIR}/ykrt"
        "${CMAKE_BINARY_DIR}/generated"
)
yk_apply_common_flags(ykc)

# 零 CRT 原生模块映像支持目标文件（与宿主 CRT 及 Debug /RTC 完全解耦）
set(YK_IMAGE_SUPPORT_OBJ "${CMAKE_BINARY_DIR}/lib/ykimage_support_${YK_TARGET_ARCH}.obj")
set(YK_IMAGE_SUPPORT_DEFAULT_OBJ "${CMAKE_BINARY_DIR}/lib/ykimage_support.obj")
add_custom_command(
    OUTPUT "${YK_IMAGE_SUPPORT_OBJ}" "${YK_IMAGE_SUPPORT_DEFAULT_OBJ}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/lib"
    COMMAND "${CMAKE_C_COMPILER}" /nologo /std:c11 /utf-8 /W4 /WX /permissive- /O2 /GS- /guard:cf- /Zl /DWIN32_LEAN_AND_MEAN /DNOMINMAX
        "/I${CMAKE_CURRENT_SOURCE_DIR}/include"
        /c "${CMAKE_CURRENT_SOURCE_DIR}/ykrt/core/image_support.c"
        "/Fo${YK_IMAGE_SUPPORT_OBJ}"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${YK_IMAGE_SUPPORT_OBJ}" "${YK_IMAGE_SUPPORT_DEFAULT_OBJ}"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/ykrt/core/image_support.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/yaniko/aot.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/yaniko/runtime.h"
    COMMENT "Building zero-CRT ykimage_support_${YK_TARGET_ARCH}.obj"
    VERBATIM
)
add_custom_target(ykimage_support ALL DEPENDS "${YK_IMAGE_SUPPORT_OBJ}" "${YK_IMAGE_SUPPORT_DEFAULT_OBJ}")

# 最小宿主壳：yani-host.exe（依赖 ykrt_core + ykrt_vm，通过公开 runtime.h 装载 .ykb / .ykn）
add_executable(yani_host
    cli/host_main.c
)
set_target_properties(yani_host PROPERTIES OUTPUT_NAME "yani-host")
target_include_directories(yani_host PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(yani_host PRIVATE ykrt_vm ykrt_core)
yk_apply_common_flags(yani_host)

# CLI：yani.exe
add_executable(yani
    cli/main.cpp
    cli/msvc_toolchain.hpp
    cli/msvc_toolchain.cpp
)
target_include_directories(yani PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/cli"
    "${CMAKE_CURRENT_SOURCE_DIR}/ykc"
)
target_link_libraries(yani PRIVATE ykc ykrt_vm ykrt_core)
target_compile_definitions(yani PRIVATE
    "YK_DEFAULT_INCLUDE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/include\""
    "YK_DEFAULT_LIB_DIR=\"${CMAKE_BINARY_DIR}/lib\""
    "YK_DEFAULT_BIN_DIR=\"${CMAKE_BINARY_DIR}/bin\""
    "YK_DEFAULT_STD_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/std\""
    "YK_DEFAULT_IMAGE_SUPPORT_SRC=\"${CMAKE_CURRENT_SOURCE_DIR}/ykrt/core/image_support.c\""
)
yk_apply_common_flags(yani)
add_dependencies(yani ykimage_support)

# 对外头文件纯 C11 编译检查（含常规模式与 YK_AOT_IMAGE 映像编译模式）
add_library(c_header_check OBJECT
    tests/c_header_check.c
    tests/c_aot_header_check.c
)
target_include_directories(c_header_check PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
yk_apply_common_flags(c_header_check)

add_library(c_aot_image_header_check OBJECT
    tests/c_aot_image_header_check.c
)
target_include_directories(c_aot_image_header_check PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
yk_apply_common_flags(c_aot_image_header_check)

# 独立输出目录下的 @External 测试原生 C DLL（不在 bin/ 下，验证空间搜索目录隔离）
add_library(yk_ext_test SHARED
    tests/ext_dll/ext_test.c
)
yk_apply_common_flags(yk_ext_test)
set_target_properties(yk_ext_test PROPERTIES
    OUTPUT_NAME "yk_ext_test"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ext_test_dll"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ext_test_dll"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ext_test_dll"
)

add_library(yk_ext_iso_a SHARED
    tests/ext_dll/ext_iso_a.c
)
yk_apply_common_flags(yk_ext_iso_a)
set_target_properties(yk_ext_iso_a PROPERTIES
    OUTPUT_NAME "yk_ext_iso"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ext_iso_a"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ext_iso_a"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ext_iso_a"
)

add_library(yk_ext_iso_b SHARED
    tests/ext_dll/ext_iso_b.c
)
yk_apply_common_flags(yk_ext_iso_b)
set_target_properties(yk_ext_iso_b PROPERTIES
    OUTPUT_NAME "yk_ext_iso"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ext_iso_b"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ext_iso_b"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ext_iso_b"
)

# 测试套件与双模运行器
add_executable(yk_tests
    tests/test_framework.hpp
    tests/main.cpp
    tests/unit/test_frontend.cpp
    tests/unit/test_lowering.cpp
    tests/unit/test_runtime_vm.cpp
    tests/unit/test_aot.cpp
    tests/unit/test_multimodule.cpp
    tests/runner/case_runner.hpp
    tests/runner/case_runner.cpp
)
target_include_directories(yk_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/ykc"
    "${CMAKE_CURRENT_SOURCE_DIR}/ykrt"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
)
target_link_libraries(yk_tests PRIVATE ykc ykrt_vm ykrt_core c_header_check)
target_compile_definitions(yk_tests PRIVATE
    "YK_DEFAULT_STD_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/std\""
    "YK_DEFAULT_BIN_DIR=\"${CMAKE_BINARY_DIR}/bin\""
    "YK_STD_YKB_PATH=\"${CMAKE_BINARY_DIR}/bin/std.ykb\""
    "YK_STD_YKN_PATH=\"${CMAKE_BINARY_DIR}/bin/std_${YK_TARGET_ARCH}.ykn\""
)
add_dependencies(yk_tests c_aot_image_header_check yk_ext_test)
yk_apply_common_flags(yk_tests)

set(YK_HOST_IS_ARM64 FALSE)
if(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "ARM64|arm64|aarch64")
    set(YK_HOST_IS_ARM64 TRUE)
endif()
set(YK_IS_CROSS FALSE)
if(YK_TARGET_ARCH STREQUAL "arm64" AND NOT YK_HOST_IS_ARM64)
    set(YK_IS_CROSS TRUE)
endif()

# 标准库独立模块产物 std.ykb / std_<arch>.ykn 与测试集成目标（本机非交叉编译时构建）
if(NOT YK_IS_CROSS)
    set(YK_STD_YKB_OUT "${CMAKE_BINARY_DIR}/bin/std.ykb")
    set(YK_STD_YKN_OUT "${CMAKE_BINARY_DIR}/bin/std_${YK_TARGET_ARCH}.ykn")
    add_custom_command(
        OUTPUT "${YK_STD_YKB_OUT}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/bin"
        COMMAND yani build "${CMAKE_CURRENT_SOURCE_DIR}/std" --bytecode --out "${YK_STD_YKB_OUT}"
        DEPENDS yani "${CMAKE_CURRENT_SOURCE_DIR}/std/yani.yaml" ${YK_STD_YK_FILES}
        COMMENT "Building standard library bytecode module std.ykb"
        VERBATIM
    )
    add_custom_command(
        OUTPUT "${YK_STD_YKN_OUT}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/bin"
        COMMAND yani build "${CMAKE_CURRENT_SOURCE_DIR}/std" --aot --target "${YK_TARGET_ARCH}" --out "${YK_STD_YKN_OUT}"
        DEPENDS yani ykimage_support "${CMAKE_CURRENT_SOURCE_DIR}/std/yani.yaml" ${YK_STD_YK_FILES}
        COMMENT "Building standard library native module std_${YK_TARGET_ARCH}.ykn"
        VERBATIM
    )
    add_custom_target(yk_std_modules ALL DEPENDS "${YK_STD_YKB_OUT}" "${YK_STD_YKN_OUT}")
    add_dependencies(yk_tests yk_std_modules)

    set(PURE_AOT_MOD_YKN "${CMAKE_BINARY_DIR}/generated/pure_aot_mod.ykn")
    add_custom_command(
        OUTPUT "${PURE_AOT_MOD_YKN}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/generated"
        COMMAND yani build "${CMAKE_CURRENT_SOURCE_DIR}/tests/pure_aot/pure_aot_mod.yk" --aot --target "${YK_TARGET_ARCH}" --out "${CMAKE_BINARY_DIR}/generated"
        DEPENDS yani ykimage_support "${CMAKE_CURRENT_SOURCE_DIR}/tests/pure_aot/pure_aot_mod.yk"
        COMMENT "Building native image pure_aot_mod.ykn"
        VERBATIM
    )
    add_custom_target(pure_aot_mod_image DEPENDS "${PURE_AOT_MOD_YKN}")

    add_executable(pure_aot_test
        tests/pure_aot/pure_aot_host.c
    )
    target_include_directories(pure_aot_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_compile_definitions(pure_aot_test PRIVATE
        "YK_PURE_AOT_YKN_PATH=\"${PURE_AOT_MOD_YKN}\""
        "YK_STD_YKN_PATH=\"${YK_STD_YKN_OUT}\""
    )
    target_link_libraries(pure_aot_test PRIVATE ykrt_core)
    yk_apply_common_flags(pure_aot_test)
    add_dependencies(pure_aot_test pure_aot_mod_image yk_std_modules)

    set(HOST_MOD_YKN "${CMAKE_BINARY_DIR}/generated/host_mod.ykn")
    add_custom_command(
        OUTPUT "${HOST_MOD_YKN}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/generated"
        COMMAND yani build "${CMAKE_CURRENT_SOURCE_DIR}/tests/host/host_mod.yk" --aot --target "${YK_TARGET_ARCH}" --out "${CMAKE_BINARY_DIR}/generated"
        DEPENDS yani ykimage_support "${CMAKE_CURRENT_SOURCE_DIR}/tests/host/host_mod.yk"
        COMMENT "Building native image host_mod.ykn"
        VERBATIM
    )
    set(HOST_INIT_PANIC_YKN "${CMAKE_BINARY_DIR}/generated/host_init_panic.ykn")
    add_custom_command(
        OUTPUT "${HOST_INIT_PANIC_YKN}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/generated"
        COMMAND yani build "${CMAKE_CURRENT_SOURCE_DIR}/tests/host/host_init_panic.yk" --aot --target "${YK_TARGET_ARCH}" --out "${CMAKE_BINARY_DIR}/generated"
        DEPENDS yani ykimage_support "${CMAKE_CURRENT_SOURCE_DIR}/tests/host/host_init_panic.yk"
        COMMENT "Building native image host_init_panic.ykn"
        VERBATIM
    )
    add_custom_target(host_mod_images DEPENDS "${HOST_MOD_YKN}" "${HOST_INIT_PANIC_YKN}")

    add_executable(host_tests
        tests/host/host_tests.cpp
    )
    target_include_directories(host_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_compile_definitions(host_tests PRIVATE
        "YK_HOST_MOD_PATH=\"${CMAKE_CURRENT_SOURCE_DIR}/tests/host/host_mod.yk\""
        "YK_HOST_MOD_YKN_PATH=\"${HOST_MOD_YKN}\""
        "YK_HOST_INIT_PANIC_YKN_PATH=\"${HOST_INIT_PANIC_YKN}\""
        "YK_YANI_EXE_PATH=\"$<TARGET_FILE:yani>\""
        "YK_STD_YKB_PATH=\"${YK_STD_YKB_OUT}\""
        "YK_STD_YKN_PATH=\"${YK_STD_YKN_OUT}\""
        "YK_EXT_TEST_DIR=\"${CMAKE_BINARY_DIR}/ext_test_dll\""
        "YK_EXT_ISO_A_DIR=\"${CMAKE_BINARY_DIR}/ext_iso_a\""
        "YK_EXT_ISO_B_DIR=\"${CMAKE_BINARY_DIR}/ext_iso_b\""
    )
    target_link_libraries(host_tests PRIVATE ykc ykrt_vm ykrt_core)
    yk_apply_common_flags(host_tests)
    add_dependencies(host_tests host_mod_images yk_std_modules yani yk_ext_test yk_ext_iso_a yk_ext_iso_b)
endif()

# 格式检查目标
add_custom_target(format-check
    COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckFormat.cmake"
    COMMENT "Checking C/C++ formatting with clang-format"
    VERBATIM
)

enable_testing()
if(NOT YK_IS_CROSS)
    add_test(
        NAME yk_tests
        COMMAND yk_tests --yani "$<TARGET_FILE:yani>" --yani-host "$<TARGET_FILE:yani_host>" --cases "${CMAKE_CURRENT_SOURCE_DIR}/tests/cases" --ext-dll "$<TARGET_FILE:yk_ext_test>" --aot
    )
    add_test(
        NAME yk_tests_gc_stress
        COMMAND yk_tests --yani "$<TARGET_FILE:yani>" --yani-host "$<TARGET_FILE:yani_host>" --cases "${CMAKE_CURRENT_SOURCE_DIR}/tests/cases" --ext-dll "$<TARGET_FILE:yk_ext_test>" --aot
    )
    set_tests_properties(yk_tests_gc_stress PROPERTIES ENVIRONMENT "YK_GC_STRESS=1")
    add_test(
        NAME pure_aot_test
        COMMAND pure_aot_test
    )
    add_test(
        NAME pure_aot_test_gc_stress
        COMMAND pure_aot_test
    )
    set_tests_properties(pure_aot_test_gc_stress PROPERTIES ENVIRONMENT "YK_GC_STRESS=1")
    add_test(
        NAME host_tests
        COMMAND host_tests
    )
    add_test(
        NAME host_tests_gc_stress
        COMMAND host_tests
    )
    set_tests_properties(host_tests_gc_stress PROPERTIES ENVIRONMENT "YK_GC_STRESS=1")
endif()
