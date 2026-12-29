cmake_minimum_required(VERSION 3.16)
project(agent_restart_test C)

set(CONFIG_ENABLE_AI_COMPONENTS ON)
set(CONFIG_ENABLE_AI_PLAYER OFF)
set(CONFIG_ENABLE_COMP_AI_AUDIO OFF)
add_subdirectory(../../examples/linux/agent_demo demo)
get_target_property(demo_libs agent_demo LINK_LIBRARIES)

enable_testing()
add_executable(agent_restart restart.c)
target_include_directories(agent_restart PRIVATE ../../agent-core/svc_ai_agent/src)
target_compile_options(agent_restart PRIVATE -UNDEBUG -Wall)
target_link_libraries(agent_restart PRIVATE ${demo_libs})
foreach(fn IN ITEMS tuya_iot_client_get tuya_svc_netmgr_get_status core_thread_create_and_start
        core_event_unsubscribe core_time_check_time_sync tuya_ai_basic_setup
        tuya_ai_http_get_secret_key tuya_ai_basic_session_new tuya_ai_basic_uuid_v4)
    target_link_options(agent_restart PRIVATE "-Wl,--wrap=${fn}")
endforeach()
foreach(scenario IN ITEMS offline early session callback backoff)
    add_test(NAME agent_${scenario} COMMAND agent_restart ${scenario})
    set_tests_properties(agent_${scenario} PROPERTIES TIMEOUT 10)
endforeach()

add_executable(agent_read_stop read_stop.c)
target_include_directories(agent_read_stop PRIVATE ../../agent-core/svc_ai_basic/src)
target_compile_options(agent_read_stop PRIVATE -UNDEBUG -Wall)
target_link_libraries(agent_read_stop PRIVATE ${demo_libs})
foreach(fn IN ITEMS tuya_iot_client_get tuya_svc_netmgr_get_status core_time_check_time_sync
        core_netif_get_ip tuya_ai_mq_ser_cfg_req tuya_ai_basic_client_hello tuya_ai_auth_resp
        tuya_transporter_create)
    target_link_options(agent_read_stop PRIVATE "-Wl,--wrap=${fn}")
endforeach()
add_test(NAME agent_read_stop COMMAND agent_read_stop)
set_tests_properties(agent_read_stop PROPERTIES TIMEOUT 8)
