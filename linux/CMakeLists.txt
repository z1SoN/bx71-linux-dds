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
set(DSP_SOURCES
    "${DSP_DIR}/src/excitation.cpp"
    "${DSP_DIR}/src/filters.cpp"
    "${DSP_DIR}/src/job.cpp"
    "${DSP_DIR}/src/measure.cpp"
    "${DSP_DIR}/src/measure_fast.cpp"
    "${DSP_DIR}/src/measure_harmonics.cpp"
    "${DSP_DIR}/src/pilot.cpp"
    "${DSP_DIR}/src/present.cpp"
    "${DSP_DIR}/src/signal.cpp"
    "${DSP_DIR}/src/workflow.cpp"
)

add_executable(bx71_daemon
    daemon/src/bx71_engine.cpp
    daemon/src/hid_gadget.cpp
    daemon/src/main.cpp
    ${DSP_SOURCES}
)
target_include_directories(bx71_daemon PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/daemon/src"
    "${DSP_DIR}/include"
)
target_compile_options(bx71_daemon PRIVATE -O2 -ffp-contract=off -Wall -Wextra)
target_link_libraries(bx71_daemon PRIVATE bx71_hw)

if(UNIX)
    target_link_libraries(bx71_daemon PRIVATE m pthread)
elseif(WIN32)
    target_link_libraries(bx71_daemon PRIVATE ws2_32)
endif()

if(BX71_USE_FFTW3)
    target_sources(bx71_daemon PRIVATE daemon/src/fft_fftw3.cpp)
    target_link_options(bx71_daemon PRIVATE -Wl,--wrap=_Z6fw_fftRSt6vectorISt7complexIdESaIS1_EEb)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(FFTW3 REQUIRED fftw3)
        target_compile_definitions(bx71_daemon PRIVATE BX71_USE_FFTW3)
        target_include_directories(bx71_daemon PRIVATE ${FFTW3_INCLUDE_DIRS})
        target_link_libraries(bx71_daemon PRIVATE ${FFTW3_LIBRARIES})
    else()
        target_compile_definitions(bx71_daemon PRIVATE BX71_USE_FFTW3)
        target_link_libraries(bx71_daemon PRIVATE fftw3)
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
