cmake_minimum_required(VERSION 3.20)
project(No2Rage VERSION 1.0.1 LANGUAGES C CXX)

# The portable Windows package ships without a VC++ redistributable: link the
# MSVC runtime and C++ standard library statically. Debug keeps the debug CRT.
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# One authoritative release version: the CMake project version generates both
# the C++ version function and Windows executable version-info resources.
set(MNM_GENERATED_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/include")
if(WIN32)
    enable_language(RC)
endif()
if(DEFINED PROJECT_VERSION_TWEAK AND NOT PROJECT_VERSION_TWEAK STREQUAL "")
    set(MNM_PROJECT_VERSION_TWEAK "${PROJECT_VERSION_TWEAK}")
else()
    set(MNM_PROJECT_VERSION_TWEAK "0")
endif()
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/version_config.h.in"
    "${MNM_GENERATED_INCLUDE_DIR}/mnm/core/version_config.h"
    @ONLY
)
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/mnm_version_numbers.rc.in"
    "${CMAKE_CURRENT_BINARY_DIR}/mnm_version_numbers.rc"
    @ONLY
)

# Upstream amalgamation is C; keep project C++ warning switches off this target.
add_library(mnm_sqlite STATIC third_party/sqlite/sqlite3.c)
target_include_directories(mnm_sqlite PUBLIC third_party/sqlite)
target_compile_definitions(mnm_sqlite PRIVATE SQLITE_OMIT_LOAD_EXTENSION)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(MSVC)
    add_compile_options(/W4 /permissive- /EHsc /utf-8)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()

find_package(Threads REQUIRED)
add_library(mnm_core STATIC src/core/version.cpp src/core/probe.cpp src/core/target.cpp)
target_include_directories(mnm_core PUBLIC include "${MNM_GENERATED_INCLUDE_DIR}")

add_library(mnm_logging STATIC src/infrastructure/logging/logger.cpp)
target_include_directories(mnm_logging PUBLIC include)
target_link_libraries(mnm_logging PUBLIC Threads::Threads)

add_library(mnm_dns_benchmark STATIC src/app/dns_benchmark.cpp)
target_include_directories(mnm_dns_benchmark PUBLIC include)
target_link_libraries(mnm_dns_benchmark PUBLIC Threads::Threads)
if(WIN32)
    target_sources(mnm_dns_benchmark PRIVATE src/infrastructure/windows_dns_query.cpp)
    target_link_libraries(mnm_dns_benchmark PRIVATE iphlpapi ws2_32)
endif()

add_library(mnm_application STATIC src/app/application.cpp src/app/live_target_catalog.cpp src/app/probe_runner.cpp src/app/monitor.cpp src/app/monitoring_statistics.cpp src/app/monitoring_display.cpp src/app/alert_engine.cpp src/app/diagnostics_engine.cpp src/app/quality_analysis.cpp src/app/monitoring_session.cpp src/app/history_service.cpp src/app/dashboard_model.cpp src/app/alert_diagnostics_model.cpp src/app/quality_presentation.cpp src/app/history_quality_controller.cpp src/app/gui_settings.cpp src/app/live_presentation.cpp src/app/connection_info.cpp src/app/connection_info_controller.cpp src/app/flag_pack.cpp src/app/json_lite.cpp src/app/dns_address.cpp src/app/dns_catalog.cpp src/app/dns_manager.cpp src/app/dns_controller.cpp)
target_include_directories(mnm_application PUBLIC include)
target_link_libraries(mnm_application PRIVATE mnm_core mnm_logging)
target_link_libraries(mnm_application PUBLIC mnm_dns_benchmark)

if(WIN32)
    add_library(mnm_icmp STATIC src/infrastructure/windows_icmp_probe.cpp)
    target_link_libraries(mnm_icmp PUBLIC mnm_core PRIVATE iphlpapi ws2_32)
    target_link_libraries(mnm_application PRIVATE mnm_icmp user32)
endif()

add_library(mnm_storage STATIC src/infrastructure/sqlite_cycle_sink.cpp src/infrastructure/instance_lock.cpp src/infrastructure/history_reader.cpp src/infrastructure/data_migration.cpp)
target_link_libraries(mnm_storage PUBLIC mnm_core PRIVATE mnm_sqlite)
target_link_libraries(mnm_application PRIVATE mnm_storage)

add_executable(mnm_app src/main.cpp)
target_link_libraries(mnm_app PRIVATE mnm_application)
set_target_properties(mnm_app PROPERTIES OUTPUT_NAME "No2Rage-cli")
if(WIN32)
    target_sources(mnm_app PRIVATE src/cli/version.rc)
    target_include_directories(mnm_app PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
endif()

if(WIN32)
    enable_language(RC)
    # Native Windows GUI dashboard. Monitoring, database and history work stays
    # in mnm_application/background threads; GUI sources live only under src/ui/win32.
    add_executable(mnm_gui_app WIN32
        src/ui/win32/main.cpp
        src/ui/win32/app_window.cpp
        src/ui/win32/dashboard_view.cpp
        src/ui/win32/graphics_resources.cpp
        src/ui/win32/monitoring_host.cpp
        src/infrastructure/winhttp_client.cpp
        src/infrastructure/windows_dns.cpp
        src/ui/win32/resources.rc
    )
    target_include_directories(mnm_gui_app PRIVATE src/ui/win32 "${CMAKE_CURRENT_BINARY_DIR}")
    set_target_properties(mnm_gui_app PROPERTIES OUTPUT_NAME "No2Rage")
    target_compile_definitions(mnm_gui_app PRIVATE
        UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00 WINVER=0x0A00
    )
    target_link_libraries(mnm_gui_app PRIVATE mnm_application d2d1 dwrite user32 winhttp windowscodecs ole32 iphlpapi shell32 advapi32)
    if(MSVC)
        # The manifest is embedded by resources.rc; suppress the linker's
        # separate default manifest so CVTRES does not see duplicate ID 1.
        target_link_options(mnm_gui_app PRIVATE /MANIFEST:NO)
    endif()
endif()

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()

if(WIN32 AND MSVC)
    # Build the portable x64 Release ZIP with:
    #   cmake --build build --config Release --target package_windows
    add_custom_target(package_windows
        COMMAND powershell -NoProfile -ExecutionPolicy Bypass -File "${CMAKE_CURRENT_SOURCE_DIR}/scripts/package_windows.ps1"
                -BuildDir "${CMAKE_BINARY_DIR}" -Config Release -SourceDir "${CMAKE_CURRENT_SOURCE_DIR}"
                -AppVersion "${PROJECT_VERSION}"
        DEPENDS mnm_gui_app mnm_app
        COMMENT "Packaging portable Windows x64 Release ZIP (dist/)"
        VERBATIM
    )

    # Build the standalone single-EXE Windows x64 GUI distribution:
    #   cmake --build build --config Release --target standalone_exe
    add_custom_target(standalone_exe
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_SOURCE_DIR}/dist"
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:mnm_gui_app>" "${CMAKE_CURRENT_SOURCE_DIR}/dist/No2Rage.exe"
        DEPENDS mnm_gui_app
        COMMENT "Staging standalone Windows x64 GUI (dist/No2Rage.exe)"
        VERBATIM
    )

    # Build the single-file v1 installer:
    #   cmake --build build --config Release --target package_installer
    # Inno Setup is detected automatically by scripts/build_installer.ps1.
    add_custom_target(package_installer
        COMMAND powershell -NoProfile -ExecutionPolicy Bypass -File "${CMAKE_CURRENT_SOURCE_DIR}/scripts/build_installer.ps1"
                -BuildDir "${CMAKE_BINARY_DIR}/$<CONFIG>" -Config "$<CONFIG>"
                -SourceDir "${CMAKE_CURRENT_SOURCE_DIR}" -OutDir "${CMAKE_CURRENT_SOURCE_DIR}/dist"
                -AppVersion "${PROJECT_VERSION}"
        DEPENDS mnm_gui_app mnm_app
        COMMENT "Building single-file Windows x64 No2Rage installer (dist/)"
        VERBATIM
    )
endif()
