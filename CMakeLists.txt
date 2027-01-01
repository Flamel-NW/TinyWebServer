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

add_executable(TinyWebServer
    main.cc
    ./utils/utils.cc
    ./server/server.cc
    ./timer/timer.cc
)

target_include_directories(TinyWebServer PRIVATE server thread timer utils)
target_link_libraries(TinyWebServer PRIVATE tiny_http tiny_config)

# 以受版本控制的页面为准。保留源码目录下两份已有的 root/。
set(web_root "${CMAKE_CURRENT_SOURCE_DIR}/build/root")
if(NOT CMAKE_CURRENT_BINARY_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR AND
   NOT "${CMAKE_CURRENT_BINARY_DIR}/root" STREQUAL web_root)
    file(GLOB_RECURSE web_files CONFIGURE_DEPENDS "${web_root}/*")
    set_property(TARGET TinyWebServer APPEND PROPERTY LINK_DEPENDS "${web_files}")
    add_custom_command(TARGET TinyWebServer POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${web_root}" "$<TARGET_FILE_DIR:TinyWebServer>/root"
        VERBATIM)
endif()

add_executable(migrate_users cgi-mysql/migrate_users.cc)
target_link_libraries(migrate_users PRIVATE tiny_http)

include(CTest)
if(BUILD_TESTING)
    add_executable(config_test tests/config_test.cc)
    target_link_libraries(config_test PRIVATE tiny_config)
    add_test(NAME config_validation COMMAND config_test)
    add_test(NAME cli_help COMMAND TinyWebServer --help)
    set_tests_properties(cli_help PROPERTIES PASS_REGULAR_EXPRESSION "--root" TIMEOUT 5)
    add_test(NAME migration_help COMMAND migrate_users --help)
    set_tests_properties(migration_help PROPERTIES PASS_REGULAR_EXPRESSION "--source form[|]raw" TIMEOUT 5)

    add_executable(lifecycle_test tests/lifecycle_test.cc timer/timer.cc)
    target_compile_features(lifecycle_test PRIVATE cxx_std_17)
    target_include_directories(lifecycle_test PRIVATE thread timer queue)
    target_link_libraries(lifecycle_test PRIVATE Threads::Threads)
    add_test(NAME timer_lifecycle COMMAND lifecycle_test timer)
    add_test(NAME thread_pool_shutdown COMMAND lifecycle_test pool)
    add_test(NAME thread_pool_cancel COMMAND lifecycle_test cancel)
    add_test(NAME queue_shutdown COMMAND lifecycle_test queue)
    add_test(NAME queue_fifo_timeout COMMAND lifecycle_test fifo)
    add_test(NAME queue_concurrent COMMAND lifecycle_test concurrent)
    set_tests_properties(timer_lifecycle thread_pool_shutdown thread_pool_cancel queue_shutdown
        queue_fifo_timeout queue_concurrent PROPERTIES TIMEOUT 10)

    add_executable(log_test tests/log_test.cc)
    target_link_libraries(log_test PRIVATE tiny_http)
    target_link_options(log_test PRIVATE "-Wl,--wrap=gettimeofday" "-Wl,--wrap=write")
    add_test(NAME log_sync COMMAND log_test sync)
    add_test(NAME log_async COMMAND log_test async)
    add_test(NAME log_backpressure COMMAND log_test pressure)
    add_test(NAME log_shutdown_drain COMMAND log_test drain)
    set_tests_properties(log_sync log_async log_backpressure log_shutdown_drain PROPERTIES TIMEOUT 30)

    # 需要独立的真实 MySQL 实例，由 tests/database_integration.py 运行。
    add_executable(db_pool_test tests/db_pool_test.cc)
    target_link_libraries(db_pool_test PRIVATE tiny_http)

    add_executable(http_test tests/http_test.cc)
    target_link_libraries(http_test PRIVATE tiny_http)
    target_link_options(http_test PRIVATE "-Wl,--wrap=writev")
    add_test(NAME http_parser COMMAND http_test parser)
    add_test(NAME http_segmented_io COMMAND http_test io)
    set_tests_properties(http_parser http_segmented_io PROPERTIES
        TIMEOUT 10 WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/build")
endif()
