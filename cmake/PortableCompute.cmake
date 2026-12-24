# Only the Windows GPU SDK tools are needed at build time. The driver owns
# the Vulkan loader and may be absent even on a machine running this binary.
set(effects_dir "${PROJECT_SOURCE_DIR}/src/processing")
set(effects_shader "${effects_dir}/effects.hlsl")
set(generated "${CMAKE_CURRENT_BINARY_DIR}/portable")
file(MAKE_DIRECTORY "${generated}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${effects_shader}")
file(READ "${effects_shader}" hlsl HEX)
string(REGEX REPLACE "(..)" "0x\\1," hlsl "${hlsl}")
file(CONFIGURE OUTPUT "${generated}/effects_hlsl.hpp"
    CONTENT "inline constexpr char kEffectsHlsl[] = {@hlsl@0};" @ONLY)
add_library(okuflow_compute STATIC
    "${effects_dir}/effects.cpp" "${effects_dir}/geometry.cpp"
    "${effects_dir}/directx_compute.cpp" "${effects_dir}/vulkan_compute.cpp"
    "${effects_dir}/portable_pipeline.cpp")
target_include_directories(okuflow_compute PRIVATE "${generated}" PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_compile_definitions(okuflow_compute PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE
    OKUFLOW_HAS_CUDA_EXT_MEMORY=0)
if(WIN32)
    target_link_libraries(okuflow_compute PRIVATE d3d11 dxgi d3dcompiler)
endif()
find_package(Vulkan QUIET)
if(Vulkan_FOUND AND Vulkan_GLSLC_EXECUTABLE)
    add_custom_command(OUTPUT "${generated}/effects.spv.inc"
        COMMAND "${Vulkan_GLSLC_EXECUTABLE}" -x hlsl -fshader-stage=compute -fentry-point=main
            --target-env=vulkan1.1 -O -mfmt=c "${effects_shader}" -o "${generated}/effects.spv.inc"
        DEPENDS "${effects_shader}" VERBATIM)
    file(CONFIGURE OUTPUT "${generated}/effects_spv.hpp" CONTENT
        "inline constexpr uint32_t kEffectsSpv[] =\n#include \"effects.spv.inc\"\n;\n")
    target_sources(okuflow_compute PRIVATE "${generated}/effects.spv.inc")
    target_compile_definitions(okuflow_compute PRIVATE OKUFLOW_VULKAN=1)
    if(WIN32)
        target_link_libraries(okuflow_compute PRIVATE Vulkan::Headers)
    else()
        target_link_libraries(okuflow_compute PRIVATE Vulkan::Vulkan)
    endif()
elseif(OKUFLOW_REQUIRE_PORTABLE_GPU)
    message(FATAL_ERROR "The Vulkan SDK and glslc are required to ship the effects shader")
else()
    target_compile_definitions(okuflow_compute PRIVATE OKUFLOW_VULKAN=0)
endif()
