cmake_minimum_required(VERSION 3.24)

cmake_policy(SET CMP0091 NEW)

project(NANO_EXEC_MCP LANGUAGES CXX)

if(NOT WIN32 OR NOT MSVC)
    message(FATAL_ERROR "NanoExecMcp only supports Windows with MSVC or clang-cl")
endif()

# 零 CRT：整个项目只有一个目标，直接接管全局编译/链接标志，去掉 CMake 默认的 /EHsc /GR /RTC1 等 CRT 依赖项。
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
set(CMAKE_CXX_FLAGS "/DWIN32 /D_WINDOWS /utf-8 /GR- /EHs-c- /GS- /Zl /Zc:threadSafeInit- /Gy /GF /W4")
set(CMAKE_CXX_FLAGS_DEBUG "/Od /Ob0 /Zi")
# /Ob0：实测关闭内联反而更小（单文件里多数函数只调用一两次，内联省下的调用开销抵不过重复展开）。
# 多个编译单元不开 LTCG：/Ob0 下没有跨模块内联的收益，实测 /GL + /LTCG 反而多出约 100 字节。
set(CMAKE_CXX_FLAGS_RELEASE "/O1 /Os /Oi /Ob0 /volatileMetadata- /DNDEBUG")
set(CMAKE_CXX_STANDARD_LIBRARIES "kernel32.lib")

add_executable(NanoExecMcp
    src/main.cpp
    src/crt.cpp
    src/buffer.cpp
    src/json.cpp
    src/text.cpp
    src/process.cpp
    src/session.cpp
    src/tools.cpp
)
target_compile_features(NanoExecMcp PRIVATE cxx_std_20)
set_target_properties(NanoExecMcp PROPERTIES CXX_EXTENSIONS OFF)

target_link_options(NanoExecMcp PRIVATE
    /NODEFAULTLIB
    /ENTRY:entry
    /SUBSYSTEM:CONSOLE
    /MANIFEST:NO
    $<$<CONFIG:Release>:/OPT:REF /OPT:ICF /DEBUG:NONE /MERGE:.rdata=.text /MERGE:.pdata=.text>
    # 节对齐 = 文件对齐 = 16：x64 加载器接受这种"文件即内存镜像"布局，省掉每节 512 字节的填充。
    # LNK4108 只是提醒 /ALIGN 通常用于驱动，这里已实测可正常加载运行。
    $<$<CONFIG:Release>:/ALIGN:16 /FILEALIGN:16 /IGNORE:4108>
    # 64 字节的最小 DOS 头（仅 MZ 签名）替换默认 DOS stub，省掉 "This program cannot be run in DOS mode"。
    # LNK4060 提示该 stub 缺少 16 位 DOS 头字段，对 PE 加载无影响。
    $<$<CONFIG:Release>:/STUB:${CMAKE_CURRENT_SOURCE_DIR}/cmake/dos_stub.bin /IGNORE:4060>
)

# 仅 MSVC link.exe 认识的体积开关：去掉 Rich 头与 POGO 调试目录。
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    target_link_options(NanoExecMcp PRIVATE $<$<CONFIG:Release>:/EMITTOOLVERSIONINFO:NO /NOCOFFGRPINFO>)
endif()

include(GNUInstallDirs)
install(TARGETS NanoExecMcp RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
