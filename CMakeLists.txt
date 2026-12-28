cmake_minimum_required(VERSION 3.16)
project(webdav-server
    VERSION 1.7.0
    DESCRIPTION "A lightweight WebDAV server with browser directory listing"
    LANGUAGES CXX C
)

# ── Dependencies ──────────────────────────────────────────────────────────────
include(GNUInstallDirs)
find_package(Threads REQUIRED)

# ── Vendored liburing (built from source, no system install required) ────────
# The io_uring library source lives in third_party/liburing. We build it
# out-of-source during the project build and statically link it, so the
# project is fully self-contained and portable.
set(LIBURING_SOURCE_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/liburing)
set(LIBURING_BUILD_DIR   ${CMAKE_CURRENT_BINARY_DIR}/liburing-build)
set(LIBURING_INSTALL_DIR ${CMAKE_CURRENT_BINARY_DIR}/liburing-install)

# Pre-create the include dir so CMake's generate step doesn't reject the
# IMPORTED target (headers are populated later by `make install`).
file(MAKE_DIRECTORY ${LIBURING_INSTALL_DIR}/include)

include(ExternalProject)

# ── LTO-aware archiver (only if gcc-ar / gcc-ranlib exist; otherwise
#    fall back to CMake defaults so the project builds on any toolchain) ─
# 优先用 CMake 自动定位的 CMAKE_CXX_COMPILER_AR/RANLIB（它会基于编译器路径
# 找带交叉前缀的 gcc-ar，如 arm-linux-gnueabihf-gcc-ar），比 find_program
# 可靠——后者在交叉编译时可能 fallback 到本机 x86 的 gcc-ar 导致 LTO 插件
# ABI 不匹配、链接失败。
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    if(CMAKE_CXX_COMPILER_AR AND CMAKE_CXX_COMPILER_RANLIB)
        set(CMAKE_AR  ${CMAKE_CXX_COMPILER_AR})
        set(CMAKE_RANLIB ${CMAKE_CXX_COMPILER_RANLIB})
        set(CMAKE_C_ARCHIVE_CREATE   "<CMAKE_AR> qcs <TARGET> <LINK_FLAGS> <OBJECTS>")
        set(CMAKE_CXX_ARCHIVE_CREATE "<CMAKE_AR> qcs <TARGET> <LINK_FLAGS> <OBJECTS>")
        set(WEBDAV_HAS_LTO_AR TRUE)
    endif()
endif()

# ── Target architecture detection (compile-time, cross-compile safe) ─────────
# 不要用 CMAKE_SYSTEM_PROCESSOR：交叉编译时它经常还是主机架构（比如在 aarch64
# 主机上交叉编译 armhf，CMAKE_SYSTEM_PROCESSOR 仍是 aarch64），会把 -mcpu=cortex-a55
# 误加到 32 位编译上导致失败。这里让编译器自己报它的目标架构，100% 准确。
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)  # 交叉编译无 sysroot 时也能通过
include(CheckCXXSourceCompiles)
check_cxx_source_compiles("
#if !defined(__aarch64__)
#error not aarch64
#endif
int main() { return 0; }
" WEBDAV_IS_AARCH64)
set(CMAKE_TRY_COMPILE_TARGET_TYPE EXECUTABLE)

# CPU 调优：默认 Cortex-A55（RK3566/RK3568 等）；RK3588 用户可
# -DWEBDAV_CPU_TUNE="-mcpu=cortex-a76"。非 aarch64 平台强制为空。
set(WEBDAV_CPU_TUNE "-mcpu=cortex-a55" CACHE STRING
    "ARM CPU tuning flags (e.g. -mcpu=cortex-a76 for RK3588; empty to disable)")
if(NOT WEBDAV_IS_AARCH64)
    set(WEBDAV_CPU_TUNE "")
endif()
set(CPU_TUNE_FLAGS ${WEBDAV_CPU_TUNE})

# ── liburing: 必须把交叉编译器/ar 传给 ExternalProject！ ─────────────────────
# 否则 configure/make 会用系统默认 gcc，编出主机架构的 .a，链接必然失败。
# configure 支持 --cc= 与 CC 环境变量；make 命令行变量可覆盖 Makefile 默认值。
set(LIBURING_ENV
    "CC=${CMAKE_C_COMPILER}"
    "AR=${CMAKE_AR}"
    "RANLIB=${CMAKE_RANLIB}"
    "CFLAGS=${CMAKE_C_FLAGS}"
)
ExternalProject_Add(liburing_ext
    SOURCE_DIR    ${LIBURING_SOURCE_DIR}
    BINARY_DIR    ${LIBURING_BUILD_DIR}
    CONFIGURE_COMMAND ${CMAKE_COMMAND} -E env ${LIBURING_ENV}
        ${LIBURING_SOURCE_DIR}/configure --prefix=${LIBURING_INSTALL_DIR}
    BUILD_COMMAND ${CMAKE_COMMAND} -E env ${LIBURING_ENV}
        make -j2 library
    INSTALL_COMMAND ${CMAKE_COMMAND} -E env ${LIBURING_ENV}
        make install
    INSTALL_DIR   ${LIBURING_INSTALL_DIR}
    BUILD_BYPRODUCTS ${LIBURING_INSTALL_DIR}/lib/liburing.a
    LOG_CONFIGURE TRUE
    LOG_BUILD     TRUE
    LOG_INSTALL   TRUE
)

add_library(liburing STATIC IMPORTED GLOBAL)
set_target_properties(liburing PROPERTIES
    IMPORTED_LOCATION ${LIBURING_INSTALL_DIR}/lib/liburing.a
    INTERFACE_INCLUDE_DIRECTORIES ${LIBURING_INSTALL_DIR}/include
)

# ── Core library ─────────────────────────────────────────────────────────────
add_library(webdav-core STATIC)
target_compile_features(webdav-core PUBLIC cxx_std_20)
target_include_directories(webdav-core PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
)
target_link_libraries(webdav-core PUBLIC Threads::Threads liburing)
# liburing is an IMPORTED target (can't take add_dependencies directly), so
# chain the build dependency through webdav-core to guarantee liburing_ext
# finishes (configure + make + install) before we compile against it.
add_dependencies(webdav-core liburing_ext)

target_sources(webdav-core PRIVATE
    src/utils.cpp          src/utils.h
    src/file_ops.cpp       src/file_ops.h
    src/http_parser.cpp    src/http_parser.h
    src/webdav_handler.cpp src/webdav_handler.h
    src/xml_utils.cpp      src/xml_utils.h
    src/html_dir.cpp       src/html_dir.h
    src/thumbnail.cpp      src/thumbnail.h
    src/server.cpp         src/server.h
)

# ── Executable ────────────────────────────────────────────────────────────────
add_executable(webdav-server)
target_compile_features(webdav-server PUBLIC cxx_std_20)
target_link_libraries(webdav-server PRIVATE webdav-core)
target_sources(webdav-server PRIVATE src/main.cpp)

# ── 64-bit file offsets on 32-bit platforms ──────────────────────────────
# Without this, off_t / size_t-based offsets stay 32-bit on armv7 (armhf),
# truncating file offsets beyond 2 GiB. It is a no-op on 64-bit targets
# (glibc/musl/bionic/macOS all default to 64-bit off_t there), so it's safe
# to define unconditionally.
add_compile_definitions(_FILE_OFFSET_BITS=64)

# ── Compiler flags ───────────────────────────────────────────────────────────
# -mcpu=cortex-a55 : tune for Cortex-A55 pipeline (aarch64 实测检测通过才加)
# -flto=auto       : link-time optimisation（仅当有匹配的 gcc-ar 时启用，
#                    否则 LTO 静态库会因 ar 不认 LTO 字节码而失败）
# -fno-semantic-interposition : assume no symbol interposition (better inlining)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set(COMMON_FLAGS -Wall -Wextra -Wpedantic ${CPU_TUNE_FLAGS} -fno-semantic-interposition)
    if(WEBDAV_HAS_LTO_AR)
        list(APPEND COMMON_FLAGS -flto=auto)
    endif()
    target_compile_options(webdav-core   PRIVATE ${COMMON_FLAGS})
    target_compile_options(webdav-server PRIVATE ${COMMON_FLAGS})
    if(WEBDAV_HAS_LTO_AR)
        target_link_options(webdav-server PRIVATE -flto=auto)
    endif()
endif()

# ── Default install prefix ───────────────────────────────────────────────────
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "$ENV{HOME}/.local" CACHE PATH
        "Install path prefix (default: ~/.local)" FORCE)
endif()

# ── Install ──────────────────────────────────────────────────────────────────
install(TARGETS webdav-server
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)
