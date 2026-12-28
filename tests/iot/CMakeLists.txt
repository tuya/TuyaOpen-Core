cmake_minimum_required(VERSION 3.16)
project(iot_suspend_test C)
set(CMAKE_C_STANDARD 99)
get_filename_component(TUYAOPEN_CORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(TUYAOPEN_PORT_DIR "${TUYAOPEN_CORE_DIR}/port/linux")
include(${TUYAOPEN_CORE_DIR}/tuyaopen-core.cmake)
# Keep the Core BLE manager in BLE builds, but run without a BlueZ adapter.
function(add_test_port)
    set(CONFIG_ENABLE_BLUETOOTH OFF)
    add_subdirectory(${TUYAOPEN_PORT_DIR} ${CMAKE_BINARY_DIR}/tuyaopen-port)
endfunction()
add_test_port()
if(CONFIG_ENABLE_BLUETOOTH)
    target_sources(tuyaopen-port PRIVATE ble_stub.c)
endif()

enable_testing()
add_executable(iot_suspend suspend.c)
target_compile_options(iot_suspend PRIVATE -UNDEBUG -Wall)
target_link_libraries(iot_suspend PRIVATE -Wl,--start-group ${TUYAOPEN_CORE_LIBS}
    $<TARGET_FILE:tuyaopen-port> -Wl,--end-group tuyaopen-port tuyaopen-headers pthread)
foreach(fn IN ITEMS core_kv_get core_kv_set core_kv_del tuya_endpoint_init tuya_endpoint_cert_get
        tuya_endpoint_domain_get tuya_endpoint_get tuya_cert_manager_init tuya_tls_init tuya_lan_enable
        tuya_sock_loop_shared tuya_sock_loop_is_inited tuya_sock_loop_disable
        mqtt_client_init mqtt_client_deinit mqtt_client_new mqtt_client_free
        mqtt_client_connect mqtt_client_disconnect mqtt_client_yield
        mqtt_client_subscribe mqtt_client_unsubscribe mqtt_client_publish
        atop_service_version_update_v41 core_semaphore_wait core_system_sleep
        core_sw_timer_create core_sw_timer_start core_sw_timer_stop
        core_sw_timer_delete core_sw_timer_is_running iot_ota_busy
        core_workq_init_delayed core_workq_start_delayed core_workq_stop_delayed core_workq_cancel_delayed
        core_event_subscribe core_event_unsubscribe tuya_mqtt_protocol_data_publish)
    target_link_options(iot_suspend PRIVATE "-Wl,--wrap=${fn}")
endforeach()
if(CONFIG_ENABLE_DEVICE_TIMER)
    target_link_options(iot_suspend PRIVATE -Wl,--wrap=core_workq_schedule)
    add_test(NAME iot_timer_recovery COMMAND iot_suspend timer-recovery)
    set_tests_properties(iot_timer_recovery PROPERTIES TIMEOUT 15)
endif()
add_test(NAME iot_suspend COMMAND iot_suspend)
add_test(NAME iot_transitions COMMAND iot_suspend transitions)
foreach(scenario IN ITEMS no-handler callbacks resume-stop resume-reset)
    add_test(NAME iot_${scenario} COMMAND iot_suspend ${scenario})
    set_tests_properties(iot_${scenario} PROPERTIES TIMEOUT 15)
endforeach()
foreach(scenario IN ITEMS stop reset reject)
    add_test(NAME iot_interrupt_${scenario} COMMAND iot_suspend ${scenario})
    set_tests_properties(iot_interrupt_${scenario} PROPERTIES TIMEOUT 15)
endforeach()
add_test(NAME iot_subscription_rollback COMMAND iot_suspend subscription-rollback)
add_test(NAME iot_event_errors COMMAND iot_suspend event-errors)
add_test(NAME iot_cert_events COMMAND iot_suspend cert-events)
add_test(NAME iot_lan_resume COMMAND iot_suspend lan-resume)
set_tests_properties(iot_suspend iot_transitions iot_subscription_rollback iot_event_errors
    iot_cert_events iot_lan_resume PROPERTIES TIMEOUT 15)

add_executable(lan_suspend lan_suspend.c)
target_compile_options(lan_suspend PRIVATE -UNDEBUG -Wall)
target_link_libraries(lan_suspend PRIVATE -Wl,--start-group ${TUYAOPEN_CORE_LIBS}
    $<TARGET_FILE:tuyaopen-port> -Wl,--end-group tuyaopen-port tuyaopen-headers pthread)
foreach(fn IN ITEMS core_thread_create_and_start core_net_close core_net_socket_create core_net_set_reuse
        core_net_bind core_net_listen core_net_select core_malloc core_queue_post)
    target_link_options(lan_suspend PRIVATE "-Wl,--wrap=${fn}")
endforeach()
add_test(NAME lan_suspend COMMAND lan_suspend)
set_tests_properties(lan_suspend PROPERTIES TIMEOUT 10)

add_executable(iot_init init.c)
target_compile_options(iot_init PRIVATE -UNDEBUG -Wall)
target_link_libraries(iot_init PRIVATE -Wl,--start-group ${TUYAOPEN_CORE_LIBS}
    $<TARGET_FILE:tuyaopen-port> -Wl,--end-group tuyaopen-port tuyaopen-headers pthread)
foreach(fn IN ITEMS tuya_tls_init tuya_register_center_init core_kv_get core_kv_del
        core_semaphore_create_init core_semaphore_release core_sw_timer_create core_sw_timer_start
        core_sw_timer_delete core_workq_init_delayed core_workq_cancel_delayed tuya_ota_init
        core_thread_create_and_start tuya_iotdns_query_domain_certs http_file_download
        tuya_mqtt_dispatch_register tuya_device_meta_add_number
        core_mutex_create_init core_mutex_release core_event_subscribe core_event_unsubscribe)
    target_link_options(iot_init PRIVATE "-Wl,--wrap=${fn}")
endforeach()
add_test(NAME iot_init_rollback COMMAND iot_init)
add_test(NAME iot_ota_lifecycle COMMAND iot_init ota)
set_tests_properties(iot_init_rollback iot_ota_lifecycle PROPERTIES TIMEOUT 15)
