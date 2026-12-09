# Partition phone_camera_tests into balanced parallel shards with exact
# per-shard REQUIRED_FILES and locking. Auto-discovers every Qt test slot in
# phone_camera_tests.cpp so added slots enter a shard automatically without
# omissions or duplicates.
set(_phone_source "${CMAKE_CURRENT_SOURCE_DIR}/phone_camera_tests.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_phone_source}")
file(READ "${_phone_source}" _phone_contents)
string(FIND "${_phone_contents}" "private slots:" _phone_slots_start)
if(_phone_slots_start LESS 0)
    message(FATAL_ERROR "No private Qt slots found in ${_phone_source}")
endif()
string(SUBSTRING "${_phone_contents}" ${_phone_slots_start} -1 _phone_slots_text)
string(REGEX MATCHALL "\n    void [A-Za-z0-9_]+\\(\\)" _phone_defs "${_phone_slots_text}")

set(_phone_h264_slots
    onlyALiveRealSessionKeepsAConfirmedHungDefault
    aSessionThatRegistersRightAfterALiveOneIsNotLive
    sessionLaunchKeepsTheExistingAdbRequests
    sessionRetriesAfterTheActivityRequestWasWritten)
set(_phone_decoder_slot systemDecoderProducesNv12FromOriginalFixture)
set(_phone_proc_id_slots "")
set(_phone_shard_1 "")
set(_phone_shard_2 "")
set(_phone_shard_3 "")
set(_phone_shard_4 "")
set(_phone_shard_idx 0)
set(_phone_seen "")

foreach(_def IN LISTS _phone_defs)
    string(REGEX REPLACE "\n    void ([A-Za-z0-9_]+)\\(\\)" "\\1" _slot "${_def}")
    if(_slot MATCHES "_data$|^(init|cleanup|initTestCase|cleanupTestCase)$")
        continue()
    endif()
    if(_slot IN_LIST _phone_seen)
        message(FATAL_ERROR "Duplicate phone_camera_tests slot discovered: ${_slot}")
    endif()
    list(APPEND _phone_seen "${_slot}")
    if(_slot STREQUAL _phone_decoder_slot OR _slot IN_LIST _phone_h264_slots)
        continue()
    elseif(_slot MATCHES "(leftover|siblingInstance|hungDefault|defaultStop|anyAddressDefault)")
        list(APPEND _phone_proc_id_slots "${_slot}")
    else()
        math(EXPR _bucket "(${_phone_shard_idx} % 4) + 1")
        list(APPEND _phone_shard_${_bucket} "${_slot}")
        math(EXPR _phone_shard_idx "${_phone_shard_idx} + 1")
    endif()
endforeach()

foreach(_required_slot IN LISTS _phone_h264_slots _phone_decoder_slot)
    if(NOT _required_slot IN_LIST _phone_seen)
        message(FATAL_ERROR "Expected phone_camera_tests slot missing: ${_required_slot}")
    endif()
endforeach()

foreach(_idx IN ITEMS 1 2 3 4)
    if(_phone_shard_${_idx})
        add_test(NAME phone_camera_contract.shard_${_idx}
            COMMAND phone_camera_tests ${_phone_shard_${_idx}} -v1)
        set_tests_properties(phone_camera_contract.shard_${_idx} PROPERTIES
            TIMEOUT 240
            LABELS "headless;phone_camera_contract"
            REQUIRED_FILES "$<TARGET_FILE:adb_owned_child_fixture>"
            ENVIRONMENT "QT_FORCE_STDERR_LOGGING=1"
            ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${QT_BIN_DIRECTORY}")
    endif()
endforeach()

if(_phone_proc_id_slots)
    add_test(NAME phone_camera_contract.process_identity
        COMMAND phone_camera_tests ${_phone_proc_id_slots} -v1)
    set_tests_properties(phone_camera_contract.process_identity PROPERTIES
        TIMEOUT 240
        LABELS "headless;phone_camera_contract"
        RESOURCE_LOCK okuflow_process_identity
        REQUIRED_FILES "$<TARGET_FILE:adb_owned_child_fixture>"
        ENVIRONMENT "QT_FORCE_STDERR_LOGGING=1"
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${QT_BIN_DIRECTORY}")
endif()

add_test(NAME phone_camera_contract.media_h264
    COMMAND phone_camera_tests ${_phone_h264_slots} "${_phone_decoder_slot}:H.264" -v1)
set_tests_properties(phone_camera_contract.media_h264 PROPERTIES
    TIMEOUT 240
    LABELS "codec;phone_camera_contract"
    REQUIRED_FILES "${CMAKE_CURRENT_SOURCE_DIR}/data/phone-camera.h264;$<TARGET_FILE:adb_owned_child_fixture>"
    ENVIRONMENT "QT_FORCE_STDERR_LOGGING=1"
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${QT_BIN_DIRECTORY}")

add_test(NAME phone_camera_contract.media_hevc
    COMMAND phone_camera_tests "${_phone_decoder_slot}:HEVC" -v1)
set_tests_properties(phone_camera_contract.media_hevc PROPERTIES
    TIMEOUT 60
    LABELS "codec;phone_camera_contract"
    REQUIRED_FILES "${CMAKE_CURRENT_SOURCE_DIR}/data/phone-camera.hevc"
    ENVIRONMENT "QT_FORCE_STDERR_LOGGING=1"
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${QT_BIN_DIRECTORY}")
