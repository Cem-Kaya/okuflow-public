if(WIN32)
    include("${PROJECT_SOURCE_DIR}/cmake/PowerShell.cmake")
    okuflow_find_powershell(OKUFLOW_PWSH_EXECUTABLE)
    add_test(NAME bundle_publication_contract COMMAND "${OKUFLOW_PWSH_EXECUTABLE}" -NoProfile -File
        "${PROJECT_SOURCE_DIR}/scripts/test_bundle_publication.ps1" -CaseSet Exchange)
    add_test(NAME bundle_publication_refusals COMMAND "${OKUFLOW_PWSH_EXECUTABLE}" -NoProfile -File
        "${PROJECT_SOURCE_DIR}/scripts/test_bundle_publication.ps1" -CaseSet Refusals)
    add_test(NAME bundle_publication_rollback COMMAND "${OKUFLOW_PWSH_EXECUTABLE}" -NoProfile -File
        "${PROJECT_SOURCE_DIR}/scripts/test_bundle_publication.ps1" -CaseSet Rollback)
    set(bundle_publication_cases bundle_publication_contract bundle_publication_refusals bundle_publication_rollback)
    add_test(NAME bundle_toolchain_contract COMMAND "${OKUFLOW_PWSH_EXECUTABLE}" -NoProfile -File
        "${PROJECT_SOURCE_DIR}/scripts/test_bundle_toolchain.ps1")
    get_filename_component(bundle_fixture_qt_prefix "${QT_BIN_DIRECTORY}" DIRECTORY)
    set_property(TEST bundle_toolchain_contract APPEND PROPERTY ENVIRONMENT
        "QT_ROOT_DIR=${bundle_fixture_qt_prefix}")
    set_tests_properties(${bundle_publication_cases} bundle_toolchain_contract PROPERTIES
        TIMEOUT 60 LABELS "headless;packaging")
    # The publication fixture owns a hidden, normally exiting OkuFlow-named
    # process; serialize against fail-closed native process-identity probes.
    set_tests_properties(${bundle_publication_cases} PROPERTIES RESOURCE_LOCK okuflow_process_identity)
    set_property(TEST ${bundle_publication_cases} APPEND PROPERTY REQUIRED_FILES
        "${PROJECT_SOURCE_DIR}/scripts/test_bundle_publication.ps1"
        "${PROJECT_SOURCE_DIR}/scripts/publish_release_bundle.ps1"
        "$ENV{ComSpec}")
    set_property(TEST bundle_toolchain_contract APPEND PROPERTY REQUIRED_FILES
        "${PROJECT_SOURCE_DIR}/scripts/test_bundle_toolchain.ps1"
        "${PROJECT_SOURCE_DIR}/scripts/check_bundle_toolchain.ps1"
        "${PROJECT_SOURCE_DIR}/scripts/windows-build/resolve_vs.ps1"
        "${PROJECT_SOURCE_DIR}/scripts/build_release_bundle.bat"
        "$ENV{ComSpec}"
        "$ENV{ProgramFiles\(x86\)}/Microsoft Visual Studio/Installer/vswhere.exe"
        "${QT_QMAKE_EXECUTABLE}"
        "${QT_BIN_DIRECTORY}/windeployqt.exe")
    set(bundle_fixture_qt_source "$ENV{QT_SOURCE_ROOT}")
    if(NOT bundle_fixture_qt_source)
        get_filename_component(bundle_fixture_qt_source "${bundle_fixture_qt_prefix}/../Src" ABSOLUTE)
    endif()
    set_property(TEST bundle_toolchain_contract APPEND PROPERTY ENVIRONMENT
        "QT_SOURCE_ROOT=${bundle_fixture_qt_source}")
    set(bundle_fixture_qt_license "${bundle_fixture_qt_prefix}/LICENSES/LGPL-3.0-only.txt")
    if(NOT EXISTS "${bundle_fixture_qt_license}")
        get_filename_component(bundle_fixture_qt_license "${bundle_fixture_qt_prefix}/../../Licenses/LICENSE" ABSOLUTE)
    endif()
    if(NOT EXISTS "${bundle_fixture_qt_license}")
        set(bundle_fixture_qt_license "${bundle_fixture_qt_source}/qtmultimedia/LICENSES/LGPL-3.0-only.txt")
    endif()
    set_property(TEST bundle_toolchain_contract APPEND PROPERTY REQUIRED_FILES
        "${bundle_fixture_qt_license}"
        "${bundle_fixture_qt_source}/qtmultimedia/LICENSES/LGPL-3.0-only.txt"
        "${bundle_fixture_qt_source}/qtmultimedia/src/3rdparty/ffmpeg/LICENSE.LGPL-2.1-or-later.txt")
    foreach(module IN ITEMS qtbase qtimageformats qtmultimedia qtspeech qtsvg)
        set_property(TEST bundle_toolchain_contract APPEND PROPERTY REQUIRED_FILES
            "${bundle_fixture_qt_prefix}/sbom/${module}-${Qt6_VERSION}.spdx.json")
    endforeach()

    add_test(NAME publication_time_contract COMMAND "${OKUFLOW_PWSH_EXECUTABLE}" -NoProfile -File
        "${PROJECT_SOURCE_DIR}/scripts/test_publication_time.ps1")
    set_tests_properties(publication_time_contract PROPERTIES TIMEOUT 30 LABELS "headless;packaging"
        REQUIRED_FILES "${PROJECT_SOURCE_DIR}/scripts/test_publication_time.ps1;${PROJECT_SOURCE_DIR}/scripts/windows-installer/publication_time.ps1")

    add_test(NAME update_acceptance_contract COMMAND "${OKUFLOW_PWSH_EXECUTABLE}" -NoProfile -File
        "${PROJECT_SOURCE_DIR}/scripts/test_update_acceptance.ps1")
    set_tests_properties(update_acceptance_contract PROPERTIES TIMEOUT 60 LABELS "headless;packaging"
        REQUIRED_FILES "${PROJECT_SOURCE_DIR}/scripts/test_update_acceptance.ps1;${PROJECT_SOURCE_DIR}/scripts/windows-installer/update_acceptance.ps1")

    add_test(NAME release_provenance_contract COMMAND "${OKUFLOW_PWSH_EXECUTABLE}" -NoProfile -File
        "${PROJECT_SOURCE_DIR}/scripts/test_release_provenance.ps1"
        -CMake "${CMAKE_COMMAND}" -Ninja "${CMAKE_MAKE_PROGRAM}")
    set_tests_properties(release_provenance_contract PROPERTIES TIMEOUT 120 LABELS "headless;packaging"
        REQUIRED_FILES "${PROJECT_SOURCE_DIR}/scripts/test_release_provenance.ps1;${PROJECT_SOURCE_DIR}/scripts/windows-installer/wix_tool.ps1;${PROJECT_SOURCE_DIR}/scripts/windows-installer/release_build_facts.ps1")

    if(TARGET okuflow_launcher AND TARGET okuflow_mcp)
        # The import policy covers release binaries only.
        set(msi_app_audit)
        if(TARGET oku_flow AND CMAKE_BUILD_TYPE MATCHES "^(Release|RelWithDebInfo|MinSizeRel)$")
            set(msi_app_audit -AppExe "$<TARGET_FILE:oku_flow>" -QtBinDirectory "${QT_BIN_DIRECTORY}")
        endif()
        add_test(NAME msi_multicab_contract COMMAND "${OKUFLOW_PWSH_EXECUTABLE}" -NoProfile -File
            "${PROJECT_SOURCE_DIR}/scripts/test_msi_multicab.ps1"
            -LauncherExe "$<TARGET_FILE:okuflow_launcher>"
            -McpExe "$<TARGET_FILE:okuflow_mcp>" ${msi_app_audit})
        set_tests_properties(msi_multicab_contract PROPERTIES TIMEOUT 180 LABELS "headless;packaging"
            REQUIRED_FILES "${PROJECT_SOURCE_DIR}/scripts/test_msi_multicab.ps1;${PROJECT_SOURCE_DIR}/scripts/build_msi.ps1;${PROJECT_SOURCE_DIR}/scripts/test_msi_package.ps1;${PROJECT_SOURCE_DIR}/scripts/windows-installer/tools.json;${PROJECT_SOURCE_DIR}/scripts/windows-installer/pe_import_audit.ps1;${PROJECT_SOURCE_DIR}/scripts/vc-runtime/pins.json;$<TARGET_FILE:okuflow_launcher>;$<TARGET_FILE:okuflow_mcp>")
        if(msi_app_audit)
            set_property(TEST msi_multicab_contract APPEND PROPERTY REQUIRED_FILES "$<TARGET_FILE:oku_flow>")
        endif()
    endif()
endif()
