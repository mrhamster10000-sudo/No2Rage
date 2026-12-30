if(WIN32)
    add_executable(mnm_icmp_tests test_windows_icmp.cpp)
    target_include_directories(mnm_icmp_tests PRIVATE ../src/infrastructure)
    target_link_libraries(mnm_icmp_tests PRIVATE mnm_icmp)
    add_test(NAME mnm.windows_icmp COMMAND mnm_icmp_tests)

    add_executable(mnm_windows_dns_tests test_windows_dns.cpp ../src/infrastructure/windows_dns.cpp)
    target_include_directories(mnm_windows_dns_tests PRIVATE ../src/infrastructure)
    target_compile_definitions(mnm_windows_dns_tests PRIVATE
        UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00 WINVER=0x0A00
    )
    target_link_libraries(mnm_windows_dns_tests PRIVATE mnm_application mnm_core ole32 shell32 advapi32 iphlpapi ws2_32)
    add_test(NAME mnm.windows_dns COMMAND mnm_windows_dns_tests)
endif()

add_executable(mnm_storage_tests test_storage.cpp)
target_link_libraries(mnm_storage_tests PRIVATE mnm_storage mnm_sqlite)
add_test(NAME mnm.storage COMMAND mnm_storage_tests)

add_executable(mnm_data_migration_tests test_data_migration.cpp)
target_link_libraries(mnm_data_migration_tests PRIVATE mnm_application mnm_storage mnm_core mnm_sqlite)
add_test(NAME mnm.data_migration COMMAND mnm_data_migration_tests)

add_executable(mnm_integration_tests test_integration.cpp)
target_link_libraries(mnm_integration_tests PRIVATE mnm_storage mnm_application mnm_core mnm_sqlite)
add_test(NAME mnm.integration COMMAND mnm_integration_tests)

add_executable(mnm_monitor_tests test_monitor.cpp)
target_link_libraries(mnm_monitor_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.monitor COMMAND mnm_monitor_tests)

add_executable(mnm_alert_tests test_alert.cpp)
target_link_libraries(mnm_alert_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.alerts COMMAND mnm_alert_tests)

add_executable(mnm_diagnostics_tests test_diagnostics.cpp)
target_link_libraries(mnm_diagnostics_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.diagnostics COMMAND mnm_diagnostics_tests)

add_executable(mnm_quality_analysis_tests test_quality_analysis.cpp)
target_link_libraries(mnm_quality_analysis_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.quality_analysis COMMAND mnm_quality_analysis_tests)

add_executable(mnm_monitoring_session_tests test_monitoring_session.cpp)
target_link_libraries(mnm_monitoring_session_tests PRIVATE mnm_application mnm_storage mnm_core mnm_sqlite)
add_test(NAME mnm.monitoring_session COMMAND mnm_monitoring_session_tests)

add_executable(mnm_history_service_tests test_history_service.cpp)
target_link_libraries(mnm_history_service_tests PRIVATE mnm_application mnm_storage mnm_core mnm_sqlite)
add_test(NAME mnm.history_service COMMAND mnm_history_service_tests)

add_executable(mnm_dashboard_model_tests test_dashboard_model.cpp)
target_link_libraries(mnm_dashboard_model_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.dashboard_model COMMAND mnm_dashboard_model_tests)

add_executable(mnm_alert_diagnostics_model_tests test_alert_diagnostics_model.cpp)
target_link_libraries(mnm_alert_diagnostics_model_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.alert_diagnostics_model COMMAND mnm_alert_diagnostics_model_tests)

add_executable(mnm_history_quality_tests test_history_quality.cpp)
target_link_libraries(mnm_history_quality_tests PRIVATE mnm_application mnm_storage mnm_core mnm_sqlite)
add_test(NAME mnm.history_quality COMMAND mnm_history_quality_tests)

add_executable(mnm_statistics_tests test_statistics.cpp)
target_link_libraries(mnm_statistics_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.statistics COMMAND mnm_statistics_tests)

add_executable(mnm_display_tests test_display.cpp)
target_link_libraries(mnm_display_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.display COMMAND mnm_display_tests)

add_executable(mnm_runner_tests test_probe_runner.cpp)
target_link_libraries(mnm_runner_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.runner COMMAND mnm_runner_tests)

add_executable(mnm_live_presentation_tests test_live_presentation.cpp)
target_link_libraries(mnm_live_presentation_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.live_presentation COMMAND mnm_live_presentation_tests)

add_executable(mnm_live_target_catalog_tests test_live_target_catalog.cpp)
target_link_libraries(mnm_live_target_catalog_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.live_target_catalog COMMAND mnm_live_target_catalog_tests)

add_executable(mnm_connection_info_tests test_connection_info.cpp)
target_link_libraries(mnm_connection_info_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.connection_info COMMAND mnm_connection_info_tests)

add_executable(mnm_flag_pack_tests test_flag_pack.cpp)
target_link_libraries(mnm_flag_pack_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.flag_pack COMMAND mnm_flag_pack_tests)

add_executable(mnm_dns_catalog_tests test_dns_catalog.cpp)
target_link_libraries(mnm_dns_catalog_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.dns_catalog COMMAND mnm_dns_catalog_tests)

add_executable(mnm_dns_manager_tests test_dns_manager.cpp)
target_link_libraries(mnm_dns_manager_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.dns_manager COMMAND mnm_dns_manager_tests)

add_executable(mnm_dns_controller_tests test_dns_controller.cpp)
target_link_libraries(mnm_dns_controller_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.dns_controller COMMAND mnm_dns_controller_tests)

add_executable(mnm_dns_benchmark_tests test_dns_benchmark.cpp)
target_link_libraries(mnm_dns_benchmark_tests PRIVATE mnm_dns_benchmark)
add_test(NAME mnm.dns_benchmark COMMAND mnm_dns_benchmark_tests)

add_executable(mnm_target_tests test_target.cpp)
target_link_libraries(mnm_target_tests PRIVATE mnm_core)
add_test(NAME mnm.target COMMAND mnm_target_tests)

add_executable(mnm_gui_settings_tests test_gui_settings.cpp)
target_link_libraries(mnm_gui_settings_tests PRIVATE mnm_application mnm_storage mnm_core mnm_sqlite)
add_test(NAME mnm.gui_settings COMMAND mnm_gui_settings_tests)

add_executable(mnm_probe_tests test_probe.cpp)
target_link_libraries(mnm_probe_tests PRIVATE mnm_core)
add_test(NAME mnm.probe COMMAND mnm_probe_tests)

add_executable(mnm_tests test_main.cpp)
target_link_libraries(mnm_tests PRIVATE mnm_application mnm_core mnm_logging)
foreach(suite IN ITEMS version arguments logger)
    add_test(NAME mnm.${suite} COMMAND mnm_tests ${suite})
endforeach()
