# Centralized multi-consumer source inventories so monolith splits update one
# manifest instead of drifting across cmake/ and tests/*.cmake files.

set(OKUFLOW_CUDA_KERNEL_SOURCES
    "${PROJECT_SOURCE_DIR}/src/cuda/cuda_kernels.cu"
    "${PROJECT_SOURCE_DIR}/src/cuda/cuda_kernels_stabilization.cu"
    "${PROJECT_SOURCE_DIR}/src/cuda/cuda_kernels_color.cu"
    "${PROJECT_SOURCE_DIR}/src/cuda/cuda_kernels_text.cu"
)

set(OKUFLOW_UCT_KERNEL_SOURCES
    "${PROJECT_SOURCE_DIR}/src/cuda/uct_kernels.cu"
)

set(OKUFLOW_UCT_CORE_SOURCES
    "${PROJECT_SOURCE_DIR}/src/common/ultra_clear_text.cpp"
    "${PROJECT_SOURCE_DIR}/src/common/uct_workers.cpp"
    "${PROJECT_SOURCE_DIR}/src/common/uct_overlay_model.cpp"
)

set(OKUFLOW_CUDA_INTEROP_SOURCES
    "${PROJECT_SOURCE_DIR}/src/cuda/cuda_interop.cpp"
    "${PROJECT_SOURCE_DIR}/src/cuda/cuda_interop_buffers.cpp"
    "${PROJECT_SOURCE_DIR}/src/cuda/cuda_interop_process_frame.cpp"
)

set(OKUFLOW_MAIN_WINDOW_SOURCES
    "${PROJECT_SOURCE_DIR}/src/ui/main_window.cpp"
    "${PROJECT_SOURCE_DIR}/src/ui/main_window_accessors.cpp"
    "${PROJECT_SOURCE_DIR}/src/ui/main_window_chrome.cpp"
)
