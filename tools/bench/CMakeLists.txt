# Independent, on-demand measurement tools. No CTest entries, install rules,
# app/test executable dependencies or custom targets in the default build.
set(common "${PROJECT_SOURCE_DIR}/src/common")
add_library(okuflow_bench_core STATIC EXCLUDE_FROM_ALL
    bench.cpp
    ${OKUFLOW_UCT_CORE_SOURCES}
    ${common}/uct_timing_trace.cpp
    ${common}/uct_region_planner.cpp
    ${common}/view_transform.cpp)
target_include_directories(okuflow_bench_core PUBLIC ${PROJECT_SOURCE_DIR}/include ${common})
target_link_libraries(okuflow_bench_core PUBLIC Qt6::Core Qt6::Gui)
target_compile_definitions(okuflow_bench_core PUBLIC
    NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE
    OKUFLOW_BENCH_OCR=$<BOOL:${OKUFLOW_ENABLE_CUDA}>)
target_compile_options(okuflow_bench_core PUBLIC $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)

if(OKUFLOW_ENABLE_CUDA)
    target_sources(okuflow_bench_core PRIVATE
        gpu_reader.cpp
        ${common}/uct_paddle.cpp
        ${common}/uct_paddle_processing.cpp
        ${common}/uct_tensorrt.cpp
        ${PROJECT_SOURCE_DIR}/src/cuda/uct_analysis_pool.cpp)
    okuflow_configure_ocr(okuflow_bench_core)
    target_link_libraries(okuflow_bench_core PRIVATE okuflow_uct_kernels_obj CUDA::cudart_static)
    add_executable(okuflow_ocr_accuracy EXCLUDE_FROM_ALL ocr_accuracy_main.cpp)
    target_link_libraries(okuflow_ocr_accuracy PRIVATE okuflow_bench_core)
endif()

add_executable(okuflow_rerender_accuracy EXCLUDE_FROM_ALL
    rerender_accuracy_main.cpp
    ${PROJECT_SOURCE_DIR}/include/okuflow/ui/ultra_clear_text_overlay.hpp
    ${PROJECT_SOURCE_DIR}/include/okuflow/ui/uct_screen_text_accessible.hpp
    ${PROJECT_SOURCE_DIR}/src/ui/ultra_clear_text_overlay.cpp
    ${PROJECT_SOURCE_DIR}/src/ui/uct_screen_text_accessible.cpp
    ${PROJECT_SOURCE_DIR}/src/ui/ui_translation.cpp
    ${PROJECT_SOURCE_DIR}/src/ui/translation_catalog.cpp)
target_link_libraries(okuflow_rerender_accuracy PRIVATE okuflow_bench_core Qt6::Widgets)
