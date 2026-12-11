# 收集 std/src/*.yk（按相对路径字典序）生成 yk_std_sources.hpp，供单文件 yk_compile() 默认注入 std 依赖契约
file(GLOB_RECURSE STD_YK_FILES RELATIVE "${STD_SRC_DIR}" "${STD_SRC_DIR}/*.yk")
list(SORT STD_YK_FILES)

set(OUT_CONTENT "#pragma once\n\n#include <cstddef>\n#include <vector>\n\nnamespace yk {\n\nstruct EmbeddedStdFile {\n    const char* filePath;\n    const char* sourceUtf8;\n    size_t sourceLen;\n};\n\ninline const std::vector<EmbeddedStdFile>& builtinStdSourceFiles() {\n    static const std::vector<EmbeddedStdFile> kFiles = {\n")

foreach(REL_PATH IN LISTS STD_YK_FILES)
    set(ABS_PATH "${STD_SRC_DIR}/${REL_PATH}")
    file(READ "${ABS_PATH}" RAW_CONTENT)
    set(VPATH "std/src/${REL_PATH}")
    string(APPEND OUT_CONTENT "        { \"${VPATH}\", R\"YKSTD_DELIM(${RAW_CONTENT})YKSTD_DELIM\", sizeof(R\"YKSTD_DELIM(${RAW_CONTENT})YKSTD_DELIM\") - 1u },\n")
endforeach()

string(APPEND OUT_CONTENT "    };\n    return kFiles;\n}\n\n} // namespace yk\n")

file(MAKE_DIRECTORY "${OUT_DIR}")
set(OUT_FILE "${OUT_DIR}/yk_std_sources.hpp")
set(NEED_WRITE TRUE)
if(EXISTS "${OUT_FILE}")
    file(READ "${OUT_FILE}" OLD_CONTENT)
    if(OLD_CONTENT STREQUAL OUT_CONTENT)
        set(NEED_WRITE FALSE)
    endif()
endif()
if(NEED_WRITE)
    file(WRITE "${OUT_FILE}" "${OUT_CONTENT}")
endif()
