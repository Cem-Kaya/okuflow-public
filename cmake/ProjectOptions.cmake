# Project-wide configuration options and defaults.

option(OKUFLOW_ENABLE_CUDA "Enable CUDA interop path" ON)
option(OKUFLOW_ENABLE_TESTS "Enable building tests" OFF)
option(OKUFLOW_BUILD_BENCHMARKS "Expose standalone UCT benchmark targets for explicit builds" OFF)
set(OKUFLOW_USE_PCH "AUTO" CACHE STRING
    "Precompiled header policy: AUTO (disabled when CMAKE_CXX_COMPILER_LAUNCHER is set), ON, or OFF")
set_property(CACHE OKUFLOW_USE_PCH PROPERTY STRINGS AUTO ON OFF)
set(OKUFLOW_CUDA_ARCH_PROFILE "release" CACHE STRING
    "CUDA architecture target profile: release (full supported SM list) or native (fast single-arch dev build)")
set_property(CACHE OKUFLOW_CUDA_ARCH_PROFILE PROPERTY STRINGS release native)
option(OKUFLOW_ENABLE_TEXT_SR "Enable the runtime-loaded NVIDIA Video Effects SuperRes adapter" ON)

if (MSVC)
    # Match the shared Qt and ncnn ABIs. The preflight launcher, MCP bridge
    # and standalone bootstrap fixtures explicitly retain their static CRT.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
endif()
