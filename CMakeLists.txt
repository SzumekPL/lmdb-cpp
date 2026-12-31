cmake_minimum_required(VERSION 3.24)
project(lmdb_cpp LANGUAGES C CXX)

include(FetchContent)
FetchContent_Declare(lmdb
    GIT_REPOSITORY https://github.com/LMDB/lmdb.git
    GIT_TAG        LMDB_1.0.2 # .github/upstream-check.sh reads and bumps this line
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(lmdb) # upstream has only a Makefile: this just downloads the sources

# C++17 stand-ins for std::expected and std::span (header-only; the header picks std:: when it can).
# SOURCE_SUBDIR points nowhere on purpose: we only need their headers, not their CMake projects.
FetchContent_Declare(tl_expected
    GIT_REPOSITORY https://github.com/TartanLlama/expected.git
    GIT_TAG        v1.3.1
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_Declare(span_lite
    GIT_REPOSITORY https://github.com/martinmoene/span-lite.git
    GIT_TAG        v0.11.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_MakeAvailable(tl_expected span_lite)

include(GNUInstallDirs)
find_package(Threads REQUIRED)

# The library objects from upstream's Makefile without module.c, which only loads encryption plugins
# for the command line tools (and would need libdl).
set(lmdb_dir ${lmdb_SOURCE_DIR}/libraries/liblmdb)
add_library(lmdb STATIC ${lmdb_dir}/mdb.c ${lmdb_dir}/midl.c)
target_include_directories(lmdb PUBLIC
    $<BUILD_INTERFACE:${lmdb_dir}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/lmdb_cpp>)
target_link_libraries(lmdb PUBLIC Threads::Threads $<$<PLATFORM_ID:Windows>:advapi32>)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" AND NOT MSVC)
    # mdb.c reads misaligned numbers on x86 on purpose (MISALIGNED_OK): UBSan must not stop on them.
    target_compile_options(lmdb PRIVATE -fno-sanitize=alignment)
endif()

add_library(lmdb_cpp INTERFACE)
add_library(lmdb_cpp::lmdb_cpp ALIAS lmdb_cpp) # same name as after find_package
target_include_directories(lmdb_cpp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${tl_expected_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${span_lite_SOURCE_DIR}/include>
    # lmdb_cpp/ first: our lmdb.h and stand-ins win over other copies in the same prefix
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/lmdb_cpp>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(lmdb_cpp INTERFACE lmdb)
target_compile_features(lmdb_cpp INTERFACE cxx_std_17)

# cmake --install, then find_package(lmdb_cpp CONFIG) + lmdb_cpp::lmdb_cpp.
install(FILES include/lmdb.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
# lmdb.h, liblmdb and the stand-ins in subdirectories, so they never overwrite another package's
# copy of the same files (a system lmdb installs lmdb.h and liblmdb too).
install(FILES ${lmdb_dir}/lmdb.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/lmdb_cpp)
install(FILES ${tl_expected_SOURCE_DIR}/include/tl/expected.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/lmdb_cpp/tl)
install(FILES ${span_lite_SOURCE_DIR}/include/nonstd/span.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/lmdb_cpp/nonstd)
install(TARGETS lmdb_cpp lmdb EXPORT lmdb_cpp-targets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}/lmdb_cpp)
install(EXPORT lmdb_cpp-targets NAMESPACE lmdb_cpp:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/lmdb_cpp)
install(FILES cmake/lmdb_cpp-config.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/lmdb_cpp)

enable_testing()
add_executable(lmdb_test test/lmdb_test.cpp)
target_link_libraries(lmdb_test PRIVATE lmdb_cpp)
add_test(NAME lmdb_test COMMAND lmdb_test)
