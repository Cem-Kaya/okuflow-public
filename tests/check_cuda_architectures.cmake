# Asserts that the built application embeds native SASS for every CUDA
# architecture OkuFlow claims to support. A missing architecture only fails
# at kernel-launch time or depends on driver/PTX compatibility, so
# this inventory check runs on the build machine instead. Invoke with:
#   cmake -DOKUFLOW_CUOBJDUMP=<cuobjdump> -DOKUFLOW_EXECUTABLE=<exe>
#         -DOKUFLOW_EXPECTED_ARCHS=75,80,... -P check_cuda_architectures.cmake
if(NOT OKUFLOW_CUOBJDUMP OR NOT OKUFLOW_EXECUTABLE OR NOT OKUFLOW_EXPECTED_ARCHS)
    message(FATAL_ERROR
        "check_cuda_architectures.cmake requires OKUFLOW_CUOBJDUMP, "
        "OKUFLOW_EXECUTABLE and OKUFLOW_EXPECTED_ARCHS")
endif()

execute_process(
    COMMAND "${OKUFLOW_CUOBJDUMP}" --list-elf "${OKUFLOW_EXECUTABLE}"
    OUTPUT_VARIABLE elf_list
    ERROR_VARIABLE elf_error
    RESULT_VARIABLE elf_result)
if(NOT elf_result EQUAL 0)
    message(FATAL_ERROR
        "cuobjdump --list-elf failed for ${OKUFLOW_EXECUTABLE}: ${elf_error}")
endif()

if(OKUFLOW_EXPECTED_ARCHS STREQUAL "native")
    string(REGEX MATCHALL "sm_[0-9]+\\.cubin" native_cubins "${elf_list}")
    list(LENGTH native_cubins native_count)
    if(native_count EQUAL 0)
        message(FATAL_ERROR
            "${OKUFLOW_EXECUTABLE} has no embedded native CUDA cubins.\n"
            "Embedded images:\n${elf_list}")
    endif()
    message(STATUS
        "CUDA native architecture coverage OK (${native_count} cubin(s)) in "
        "${OKUFLOW_EXECUTABLE}")
    return()
endif()

string(REPLACE "," ";" expected_archs "${OKUFLOW_EXPECTED_ARCHS}")
set(missing_archs "")
set(expected_cubin_count "")
set(count_mismatches "")
foreach(arch IN LISTS expected_archs)
    string(REGEX MATCHALL "sm_${arch}\\.cubin" arch_matches "${elf_list}")
    list(LENGTH arch_matches arch_count)
    if(arch_count EQUAL 0)
        list(APPEND missing_archs "sm_${arch}")
    elseif(expected_cubin_count STREQUAL "")
        set(expected_cubin_count "${arch_count}")
    elseif(NOT arch_count EQUAL expected_cubin_count)
        list(APPEND count_mismatches "sm_${arch}=${arch_count} (expected ${expected_cubin_count})")
    endif()
endforeach()

if(missing_archs)
    string(JOIN ", " missing_text ${missing_archs})
    message(FATAL_ERROR
        "${OKUFLOW_EXECUTABLE} is missing CUDA cubins: ${missing_text}\n"
        "Embedded images:\n${elf_list}")
endif()

if(count_mismatches)
    string(JOIN ", " mismatch_text ${count_mismatches})
    message(FATAL_ERROR
        "${OKUFLOW_EXECUTABLE} has uneven CUDA cubin counts across architectures: ${mismatch_text}\n"
        "Embedded images:\n${elf_list}")
endif()

message(STATUS
    "CUDA architecture coverage OK (${OKUFLOW_EXPECTED_ARCHS}, ${expected_cubin_count} cubin(s) each) in "
    "${OKUFLOW_EXECUTABLE}")
