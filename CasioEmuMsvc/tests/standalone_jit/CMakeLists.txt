# ROM-free CPU tests. Can be configured directly, even with no SDL,
# front-end, network access or model packages installed.
cmake_minimum_required(VERSION 3.24)
project(cemu_standalone_jit LANGUAGES C CXX)
enable_testing()

set(EMU_ROOT "${CMAKE_CURRENT_LIST_DIR}/../..")
set(CORES "${EMU_ROOT}/src/Chipset")
file(GLOB EPS_SOURCES CONFIGURE_DEPENDS "${CORES}/EPS6800Core/*.c")
option(CEM_TEST_INTERPRETER_ONLY "Exercise no-JIT build without AsmJit" OFF)
if(NOT CEM_TEST_INTERPRETER_ONLY)
    set(ASMJIT_STATIC ON CACHE BOOL "" FORCE)
    set(ASMJIT_TEST OFF CACHE BOOL "" FORCE)
    add_subdirectory("${EMU_ROOT}/third_party/asmjit" asmjit)
endif()
find_package(Threads REQUIRED)
add_executable(cemu_cpu_jit_check
    "${EMU_ROOT}/tools/headless/standalone_jit_checks.cpp"
    "${CORES}/StandaloneJit.cpp"
    "${CORES}/T4xCore.cpp"
    "${CORES}/T4xDebugger.cpp"
    "${CORES}/ePSCpu.cpp"
    ${EPS_SOURCES})
target_compile_features(cemu_cpu_jit_check PRIVATE c_std_17 cxx_std_20)
target_include_directories(cemu_cpu_jit_check PRIVATE "${EMU_ROOT}/src" "${CORES}")
target_compile_definitions(cemu_cpu_jit_check PRIVATE CEM_JIT_CHECK_MAIN)
target_link_libraries(cemu_cpu_jit_check PRIVATE Threads::Threads)
if(CEM_TEST_INTERPRETER_ONLY)
    target_compile_definitions(cemu_cpu_jit_check PRIVATE ASMJIT_NO_JIT)
else()
    target_link_libraries(cemu_cpu_jit_check PRIVATE asmjit::asmjit)
endif()
if(MSVC)
    target_compile_options(cemu_cpu_jit_check PRIVATE /utf-8 /bigobj)
endif()
foreach(cpu IN ITEMS eps t4x)
    add_test(NAME "cpu-jit-${cpu}" COMMAND cemu_cpu_jit_check ${cpu})
endforeach()
