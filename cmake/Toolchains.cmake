# Global machine-wide toolchain normalization for Qt 6, CUDA 12.9+/13.4, and TensorRT.
# Resolves Windows case-insensitive QT6_DIR vs Qt6_DIR collisions and supports
# global TENSORRT_ROOT (flat or nested) alongside project-local .work/sdk caches.

function(okuflow_normalize_qt_toolchain)
    set(_candidates "")
    if(Qt6_DIR)
        list(APPEND _candidates "${Qt6_DIR}")
    endif()
    if(DEFINED ENV{QT_PREFIX} AND NOT "$ENV{QT_PREFIX}" STREQUAL "")
        list(APPEND _candidates "$ENV{QT_PREFIX}")
    endif()
    if(DEFINED ENV{QT6_DIR} AND NOT "$ENV{QT6_DIR}" STREQUAL "")
        list(APPEND _candidates "$ENV{QT6_DIR}")
    endif()
    if(DEFINED ENV{QT_ROOT_DIR} AND NOT "$ENV{QT_ROOT_DIR}" STREQUAL "")
        list(APPEND _candidates "$ENV{QT_ROOT_DIR}")
    endif()
    list(APPEND _candidates "C:/Qt/6.12.0/msvc2022_64")

    set(_resolved_prefix "")
    set(_resolved_qt6_dir "")
    foreach(_raw IN LISTS _candidates)
        file(TO_CMAKE_PATH "${_raw}" _path)
        string(REGEX REPLACE "/+$" "" _path "${_path}")
        if(EXISTS "${_path}/Qt6Config.cmake")
            set(_resolved_qt6_dir "${_path}")
            get_filename_component(_p1 "${_path}" DIRECTORY)
            get_filename_component(_p2 "${_p1}" DIRECTORY)
            get_filename_component(_resolved_prefix "${_p2}" DIRECTORY)
            break()
        elseif(EXISTS "${_path}/lib/cmake/Qt6/Qt6Config.cmake")
            set(_resolved_prefix "${_path}")
            set(_resolved_qt6_dir "${_path}/lib/cmake/Qt6")
            break()
        endif()
    endforeach()

    if(_resolved_qt6_dir)
        list(PREPEND CMAKE_PREFIX_PATH "${_resolved_prefix}")
        list(REMOVE_DUPLICATES CMAKE_PREFIX_PATH)
        set(CMAKE_PREFIX_PATH "${CMAKE_PREFIX_PATH}" PARENT_SCOPE)
        set(Qt6_DIR "${_resolved_qt6_dir}" CACHE PATH "Normalized Qt6 CMake package directory" FORCE)
        set(OKUFLOW_QT_PREFIX "${_resolved_prefix}" PARENT_SCOPE)
    endif()
endfunction()

function(okuflow_resolve_tensorrt_root out_var)
    set(_candidates "")
    if(OKUFLOW_UCT_TENSORRT_ROOT)
        list(APPEND _candidates "${OKUFLOW_UCT_TENSORRT_ROOT}")
    endif()
    if(DEFINED ENV{OKUFLOW_UCT_TENSORRT_ROOT} AND NOT "$ENV{OKUFLOW_UCT_TENSORRT_ROOT}" STREQUAL "")
        list(APPEND _candidates "$ENV{OKUFLOW_UCT_TENSORRT_ROOT}")
    endif()
    if(DEFINED ENV{TENSORRT_ROOT} AND NOT "$ENV{TENSORRT_ROOT}" STREQUAL "")
        list(APPEND _candidates "$ENV{TENSORRT_ROOT}")
    endif()
    # Global machine-wide TensorRT 11.4.0.106 (CUDA 13.4) installation
    list(APPEND _candidates "C:/Program Files/NVIDIA GPU Computing Toolkit/TensorRT/11.4.0.106")
    # Project-local / inherited .work/sdk and legacy LocalAppData fallbacks
    if(OKUFLOW_SHARED_WORK_DIR)
        list(APPEND _candidates
            "${OKUFLOW_SHARED_WORK_DIR}/sdk/TensorRT-11.4.0.106"
            "${OKUFLOW_SHARED_WORK_DIR}/sdk/TensorRT-11.4.0.106-cuda13.4/TensorRT-11.4.0.106"
            "${OKUFLOW_SHARED_WORK_DIR}/sdk/TensorRT-11.4.0.106-cuda12.9/TensorRT-11.4.0.106")
    endif()
    if(DEFINED OKUFLOW_UCT_SDK_ROOT AND OKUFLOW_UCT_SDK_ROOT)
        list(APPEND _candidates
            "${OKUFLOW_UCT_SDK_ROOT}/TensorRT-11.4.0.106-cuda13.4/TensorRT-11.4.0.106"
            "${OKUFLOW_UCT_SDK_ROOT}/TensorRT-11.4.0.106-cuda12.9/TensorRT-11.4.0.106"
            "${OKUFLOW_UCT_SDK_ROOT}/TensorRT-11.4.0.106")
    endif()

    set(_found "")
    foreach(_raw IN LISTS _candidates)
        file(TO_CMAKE_PATH "${_raw}" _path)
        string(REGEX REPLACE "/+$" "" _path "${_path}")
        if(EXISTS "${_path}/include/NvInfer.h")
            set(_found "${_path}")
            break()
        elseif(EXISTS "${_path}/TensorRT-11.4.0.106/include/NvInfer.h")
            set(_found "${_path}/TensorRT-11.4.0.106")
            break()
        endif()
    endforeach()

    set(${out_var} "${_found}" PARENT_SCOPE)
endfunction()
