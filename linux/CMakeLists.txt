cmake_minimum_required(VERSION 3.16)
project(bx71_linux C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(BX71_USE_FFTW3 "Link FFTW3 for faster mixed-radix double FFTs on Linux ARM" OFF)

set(DSP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/dsp")

# ------------------------------------------------------------------------------
# 1. libbx71_hw: Pure C ABI hardware abstraction library (UIO + u-dma-buf + sim)
#    Callable from C++, C# ([DllImport("libbx71_hw.so")]), and Python (ctypes).
# ------------------------------------------------------------------------------
add_library(bx71_hw SHARED
    libbx71_hw/src/bx71_hw.c
    libbx71_hw/src/bx71_hw_sim.c
    libbx71_hw/src/bx71_hw_linux.c
)
target_include_directories(bx71_hw PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/libbx71_hw/include"
)
target_compile_definitions(bx71_hw PRIVATE BX71_HW_BUILD_DLL)
target_compile_options(bx71_hw PRIVATE -O2 -ffp-contract=off -Wall -Wextra)
if(UNIX)
    target_link_libraries(bx71_hw PRIVATE m pthread)
endif()

# ------------------------------------------------------------------------------
# 2. bx71_daemon: Resident Linux C++ measurement service
#    Compiles the self-contained audio DSP core in linux/dsp/.
# ------------------------------------------------------------------------------
# 主机脚本与 ARM 构建共用这份相对 linux/ 的清单，改动后 CMake 自动重新配置。
set(engine_list "${CMAKE_CURRENT_SOURCE_DIR}/daemon/sources.txt")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${engine_list}")
file(STRINGS "${engine_list}" engine_sources)

# 命令行服务和回归测试链接同一批目标文件，避免重复编译和浮点选项漂移。
add_library(bx71_engine OBJECT ${engine_sources})
target_include_directories(bx71_engine PUBLIC daemon/src "${DSP_DIR}/include")
target_compile_options(bx71_engine PUBLIC -O2 -ffp-contract=off -Wall -Wextra)
target_link_libraries(bx71_engine PUBLIC bx71_hw)

add_executable(bx71_daemon daemon/src/hid_gadget.cpp daemon/src/main.cpp)
target_link_libraries(bx71_daemon PRIVATE bx71_engine)

if(UNIX)
    target_link_libraries(bx71_daemon PRIVATE m pthread)
elseif(WIN32)
    target_link_libraries(bx71_daemon PRIVATE ws2_32)
endif()

if(BX71_USE_FFTW3)
    target_sources(bx71_engine PRIVATE daemon/src/fft_fftw3.cpp)
    target_compile_definitions(bx71_engine PRIVATE BX71_USE_FFTW3)
    target_link_options(bx71_engine INTERFACE -Wl,--wrap=_Z6fw_fftRSt6vectorISt7complexIdESaIS1_EEb)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(FFTW3 REQUIRED IMPORTED_TARGET fftw3)
        target_link_libraries(bx71_engine PUBLIC PkgConfig::FFTW3)
    else()
        target_link_libraries(bx71_engine PUBLIC fftw3)
    endif()
endif()

# ------------------------------------------------------------------------------
# 3. Install rules for target Zynq Linux rootfs (/opt/bx71)
# ------------------------------------------------------------------------------
install(TARGETS bx71_hw bx71_daemon
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
)
install(FILES libbx71_hw/include/bx71_hw.h DESTINATION include)

option(BX71_BUILD_DSP_TESTS "Build RF measurement and independent capture replay tests" OFF)
if(BX71_BUILD_DSP_TESTS)
    enable_testing()
    # 仅测试构建统计 CPU 预览变换次数，避免为了计数保留硬件 FFT 派发层。
    target_compile_definitions(bx71_hw PUBLIC BX71_TEST_COUNTS)
    add_executable(test_rf_measure tests/test_rf_measure.cpp tests/test_rf_progress.cpp)
    target_link_libraries(test_rf_measure PRIVATE bx71_engine)
    if(UNIX)
        target_link_libraries(test_rf_measure PRIVATE pthread)
    endif()
    add_test(NAME rf_measure COMMAND test_rf_measure)
    add_executable(test_pair_ring tests/test_pair_ring.c)
    target_include_directories(test_pair_ring PRIVATE libbx71_hw/src)
    add_test(NAME pair_ring COMMAND test_pair_ring)
    # 原版对照只在测试目标中使用这个离线入口，不改变守护进程的链接依赖。
    add_executable(ap_replay tests/ap_reference/replay.cpp)
    target_link_libraries(ap_replay PRIVATE bx71_engine)
    if(UNIX)
        target_link_libraries(ap_replay PRIVATE pthread)
    endif()
    add_executable(compare_remix_transfer tests/transfer_reference/compare.cpp)
    target_link_libraries(compare_remix_transfer PRIVATE bx71_engine)
endif()
