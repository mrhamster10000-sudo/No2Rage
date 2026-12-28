if(WIN32)
    add_executable(mnm_icmp_tests test_windows_icmp.cpp)
    target_include_directories(mnm_icmp_tests PRIVATE ../src/infrastructure)
    target_link_libraries(mnm_icmp_tests PRIVATE mnm_icmp)
    add_test(NAME mnm.windows_icmp COMMAND mnm_icmp_tests)
endif()

add_executable(mnm_storage_tests test_storage.cpp)
target_link_libraries(mnm_storage_tests PRIVATE mnm_storage mnm_sqlite)
add_test(NAME mnm.storage COMMAND mnm_storage_tests)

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

add_executable(mnm_statistics_tests test_statistics.cpp)
target_link_libraries(mnm_statistics_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.statistics COMMAND mnm_statistics_tests)

add_executable(mnm_display_tests test_display.cpp)
target_link_libraries(mnm_display_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.display COMMAND mnm_display_tests)

add_executable(mnm_runner_tests test_probe_runner.cpp)
target_link_libraries(mnm_runner_tests PRIVATE mnm_application mnm_core)
add_test(NAME mnm.runner COMMAND mnm_runner_tests)

add_executable(mnm_target_tests test_target.cpp)
target_link_libraries(mnm_target_tests PRIVATE mnm_core)
add_test(NAME mnm.target COMMAND mnm_target_tests)

add_executable(mnm_probe_tests test_probe.cpp)
target_link_libraries(mnm_probe_tests PRIVATE mnm_core)
add_test(NAME mnm.probe COMMAND mnm_probe_tests)

add_executable(mnm_tests test_main.cpp)
target_link_libraries(mnm_tests PRIVATE mnm_application mnm_core mnm_logging)
foreach(suite IN ITEMS version arguments logger)
    add_test(NAME mnm.${suite} COMMAND mnm_tests ${suite})
endforeach()
