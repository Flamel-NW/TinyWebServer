cmake_minimum_required(VERSION 3.16)

project(TINY_WEB_SERVER LANGUAGES CXX)

if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(MYSQLCLIENT REQUIRED IMPORTED_TARGET mysqlclient)
pkg_check_modules(SODIUM REQUIRED IMPORTED_TARGET libsodium>=1.0.15)

add_library(tiny_http STATIC
    ./cgi-mysql/mysql_conn.cc
    ./cgi-mysql/user_store.cc
    ./http/http_conn.cc
    ./http/http_request.cc
    ./http/url_codec.cc
    ./log/log.cc
)
target_compile_features(tiny_http PUBLIC cxx_std_17)
target_include_directories(tiny_http PUBLIC cgi-mysql http log PRIVATE queue)
target_link_libraries(tiny_http PUBLIC PkgConfig::MYSQLCLIENT Threads::Threads PkgConfig::SODIUM)

add_library(tiny_config STATIC config/config.cc)
target_compile_features(tiny_config PUBLIC cxx_std_17)
target_include_directories(tiny_config PUBLIC config)

add_library(tiny_server STATIC
    ./utils/utils.cc
    ./server/listener_log.cc
    ./server/server.cc
    ./timer/timer.cc
)
target_include_directories(tiny_server PUBLIC server thread timer utils)
target_link_libraries(tiny_server PUBLIC tiny_http tiny_config)

add_executable(TinyWebServer main.cc)
target_link_libraries(TinyWebServer PRIVATE tiny_server)

# 生成每个配置的实际输出路径，避免同步目标反向依赖可执行文件。
set(web_sync "${CMAKE_CURRENT_SOURCE_DIR}/cmake/sync_web_root.cmake")
set(web_step "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/web-root-$<CONFIG>.cmake")
file(GENERATE OUTPUT "${web_step}" CONTENT
"set(web_source [==[${CMAKE_CURRENT_SOURCE_DIR}/build/root]==])
set(web_output [==[$<TARGET_FILE_DIR:TinyWebServer>/root]==])
include([==[${web_sync}]==])
")
# 每次构建都核对页面，资源增删和恢复不需要重新链接服务器。
add_custom_target(web_resources
    COMMAND "${CMAKE_COMMAND}" -P "${web_step}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
    VERBATIM)
add_dependencies(TinyWebServer web_resources)

add_executable(migrate_users cgi-mysql/migrate_users.cc)
target_link_libraries(migrate_users PRIVATE tiny_http)

include(CTest)
if(BUILD_TESTING)
    add_test(NAME readme_commands COMMAND bash
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/readme_test.sh" "${CMAKE_CURRENT_SOURCE_DIR}/README.md")
    set_tests_properties(readme_commands PROPERTIES TIMEOUT 10)

    add_executable(config_test tests/config_test.cc)
    target_link_libraries(config_test PRIVATE tiny_config)
    add_test(NAME config_validation COMMAND config_test)
    add_test(NAME cli_help COMMAND TinyWebServer --help)
    set_tests_properties(cli_help PROPERTIES PASS_REGULAR_EXPRESSION "--root" TIMEOUT 5)
    add_test(NAME migration_help COMMAND migrate_users --help)
    set_tests_properties(migration_help PROPERTIES PASS_REGULAR_EXPRESSION "--source form[|]raw" TIMEOUT 5)

    add_executable(lifecycle_test tests/lifecycle_test.cc timer/timer.cc)
    target_compile_features(lifecycle_test PRIVATE cxx_std_17)
    target_include_directories(lifecycle_test PRIVATE thread timer queue server)
    target_link_libraries(lifecycle_test PRIVATE Threads::Threads)
    add_test(NAME timer_lifecycle COMMAND lifecycle_test timer)
    add_test(NAME timer_ownership COMMAND lifecycle_test timer_ownership)
    add_test(NAME timer_ordering COMMAND lifecycle_test timer_ordering)
    add_executable(timer_benchmark tests/timer_benchmark.cc)
    target_link_libraries(timer_benchmark PRIVATE tiny_server)
    add_test(NAME timer_mixed_deadlines COMMAND timer_benchmark)
    add_test(NAME timer_linger_stress COMMAND timer_benchmark --stress)
    set_tests_properties(timer_ordering timer_mixed_deadlines timer_linger_stress PROPERTIES TIMEOUT 15)
    add_test(NAME thread_pool_shutdown COMMAND lifecycle_test pool)
    add_test(NAME thread_pool_cancel COMMAND lifecycle_test cancel)
    add_test(NAME request_task_timeout COMMAND lifecycle_test task)
    add_test(NAME queue_shutdown COMMAND lifecycle_test queue)
    add_test(NAME queue_fifo_timeout COMMAND lifecycle_test fifo)
    add_test(NAME queue_concurrent COMMAND lifecycle_test concurrent)
    set_tests_properties(timer_lifecycle timer_ownership thread_pool_shutdown thread_pool_cancel request_task_timeout queue_shutdown
        queue_fifo_timeout queue_concurrent PROPERTIES TIMEOUT 10)

    add_executable(log_test tests/log_test.cc)
    target_link_libraries(log_test PRIVATE tiny_http)
    target_link_options(log_test PRIVATE "-Wl,--wrap=gettimeofday" "-Wl,--wrap=write" "-Wl,--wrap=ftruncate")
    add_test(NAME log_sync COMMAND log_test sync)
    add_test(NAME log_async COMMAND log_test async)
    add_test(NAME log_utf8_sync COMMAND log_test utf8_sync)
    add_test(NAME log_utf8_async COMMAND log_test utf8_async)
    add_test(NAME log_partial_sync COMMAND log_test partial_sync)
    add_test(NAME log_partial_async COMMAND log_test partial_async)
    add_test(NAME log_backpressure COMMAND log_test pressure)
    add_test(NAME log_shutdown_drain COMMAND log_test drain)
    set_tests_properties(log_sync log_async log_utf8_sync log_utf8_async log_partial_sync log_partial_async
        log_backpressure log_shutdown_drain PROPERTIES TIMEOUT 30)

    # 需要独立的真实 MySQL 实例，由 tests/database_integration.py 运行。
    add_executable(db_pool_test tests/db_pool_test.cc)
    target_link_libraries(db_pool_test PRIVATE tiny_http)
    add_executable(accept_retry_test main.cc tests/accept_retry_test.cc)
    target_link_libraries(accept_retry_test PRIVATE tiny_server)
    target_link_options(accept_retry_test PRIVATE
        "-Wl,--wrap=accept4" "-Wl,--wrap=epoll_wait" "-Wl,--wrap=epoll_ctl")
    add_dependencies(accept_retry_test web_resources)
    add_executable(queue_write_test tests/queue_write_test.cc)
    target_link_libraries(queue_write_test PRIVATE tiny_server)
    add_dependencies(queue_write_test web_resources)
    add_executable(migration_commit_test cgi-mysql/migrate_users.cc tests/migration_commit_test.cc)
    target_link_libraries(migration_commit_test PRIVATE tiny_http)
    target_link_options(migration_commit_test PRIVATE "-Wl,--wrap=mysql_commit")

    add_test(NAME web_root_contents COMMAND "${CMAKE_COMMAND}" -Dverify=ON -P "${web_step}")
    add_test(NAME web_root_incremental COMMAND "${CMAKE_COMMAND}"
        "-Dweb_sync=${web_sync}" "-Dhttp_test=$<TARGET_FILE:http_test>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/web_root_test.cmake")
    set_tests_properties(web_root_contents web_root_incremental PROPERTIES TIMEOUT 30)

    add_executable(http_test tests/http_test.cc)
    add_dependencies(http_test web_resources)
    target_link_libraries(http_test PRIVATE tiny_http)
    target_link_options(http_test PRIVATE "-Wl,--wrap=writev")
    add_test(NAME http_parser COMMAND http_test parser)
    add_test(NAME http_home COMMAND http_test home)
    add_test(NAME http_segmented_io COMMAND http_test io)
    add_test(NAME http_expect_continue COMMAND http_test expect)
    set_tests_properties(http_parser http_home http_segmented_io http_expect_continue PROPERTIES
        TIMEOUT 10 WORKING_DIRECTORY "$<TARGET_FILE_DIR:TinyWebServer>")
endif()
