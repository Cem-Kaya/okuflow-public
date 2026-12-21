# In-app WinGet updates: version and catalog parsing, the installed-copy rule,
# the first-run notice and controller states. The launcher's update mode is
# covered by windows_runtime_contract; the full MSI upgrade by
# scripts/test_winget_update.ps1 in Windows Sandbox.
add_executable(app_update_tests app_update_tests.cpp
    ${PROJECT_SOURCE_DIR}/include/okuflow/app/update_controller.hpp
    ${PROJECT_SOURCE_DIR}/src/app/app_update.cpp
    ${PROJECT_SOURCE_DIR}/src/app/update_controller.cpp)
target_include_directories(app_update_tests PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_compile_definitions(app_update_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
    OKUFLOW_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
target_compile_options(app_update_tests PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
target_link_libraries(app_update_tests PRIVATE Qt6::Core Qt6::Test msi)
okuflow_add_headless_cases(app_update app_update_tests AppUpdateTests)
set_property(TEST ${app_update_cases} APPEND PROPERTY REQUIRED_FILES
    "${PROJECT_SOURCE_DIR}/scripts/windows-installer/tools.json"
    "${PROJECT_SOURCE_DIR}/scripts/generate_winget_manifest.ps1")
