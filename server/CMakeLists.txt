cmake_minimum_required(VERSION 3.16)
project(labchat_server LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(labchat
    app/main.cpp
    chat/relay.cpp
    protocol/protocol.cpp
    protocol/frame_decoder.cpp
    io/operation.cpp
    io/io_shard.cpp
    io/uring_executor.cpp
    io/worker_pool.cpp
    storage/database_pool.cpp
    storage/mysql_connection_pool.cpp
    storage/storage.cpp
    storage/redis_cache.cpp)

find_package(OpenSSL REQUIRED)
target_sources(labchat PRIVATE
    platform/storage/sql.cpp platform/storage/schema.cpp
    platform/security/password.cpp platform/core/service.cpp
    platform/core/event_queue.cpp
    platform/cluster/redis_connection.cpp platform/cluster/coordinator.cpp
    platform/auth/accounts.cpp platform/auth/avatar.cpp platform/social/relationships.cpp
    platform/groups/groups.cpp platform/messaging/messages.cpp platform/messaging/batch.cpp
    platform/messaging/render.cpp platform/messaging/conversations.cpp platform/messaging/receipts.cpp
    platform/messaging/prepare.cpp platform/messaging/persist.cpp
    platform/attachments/attachments.cpp)
target_include_directories(labchat PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
target_link_libraries(labchat PRIVATE OpenSSL::Crypto)

target_include_directories(labchat PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

set(LABCHAT_LOCAL_DEPS "${CMAKE_CURRENT_SOURCE_DIR}/../.stage4-deps")
find_path(LABCHAT_MYSQL_INCLUDE_DIR NAMES mysql.h
    HINTS "${LABCHAT_LOCAL_DEPS}/usr/include/mariadb"
    PATH_SUFFIXES mysql mariadb)
find_library(LABCHAT_MYSQL_LIBRARY NAMES mariadb mysqlclient
    HINTS "${LABCHAT_LOCAL_DEPS}/usr/lib/${CMAKE_LIBRARY_ARCHITECTURE}"
          "${LABCHAT_LOCAL_DEPS}/usr/lib/x86_64-linux-gnu")
if (NOT LABCHAT_MYSQL_LIBRARY)
    find_file(LABCHAT_MYSQL_LIBRARY NAMES libmariadb.so.3
        HINTS "${LABCHAT_LOCAL_DEPS}/usr/lib/${CMAKE_LIBRARY_ARCHITECTURE}"
              "${LABCHAT_LOCAL_DEPS}/usr/lib/x86_64-linux-gnu")
endif()
if (LABCHAT_MYSQL_INCLUDE_DIR AND LABCHAT_MYSQL_LIBRARY)
    target_include_directories(labchat PRIVATE ${LABCHAT_MYSQL_INCLUDE_DIR})
    target_compile_definitions(labchat PRIVATE LABCHAT_HAS_MYSQL=1)
    target_link_libraries(labchat PRIVATE ${LABCHAT_MYSQL_LIBRARY})
    set_target_properties(labchat PROPERTIES
        BUILD_RPATH "${LABCHAT_LOCAL_DEPS}/usr/lib/${CMAKE_LIBRARY_ARCHITECTURE};${LABCHAT_LOCAL_DEPS}/usr/lib/x86_64-linux-gnu")
    message(STATUS "LabChat: MySQL C API enabled")
else()
    message(FATAL_ERROR "LabChat platform requires MySQL/MariaDB client headers and library")
endif()

if (MSVC)
    target_compile_options(labchat PRIVATE /W4)
else()
    target_compile_options(labchat PRIVATE -Wall -Wextra -Wpedantic)
endif()
target_link_libraries(labchat PRIVATE uring pthread)

include(CTest)
if (BUILD_TESTING)
    add_executable(storage_test
        tests/storage_test.cpp
        storage/storage.cpp
        storage/mysql_connection_pool.cpp)
    target_include_directories(storage_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(storage_test PRIVATE pthread)
    if (LABCHAT_MYSQL_INCLUDE_DIR AND LABCHAT_MYSQL_LIBRARY)
        target_include_directories(storage_test PRIVATE ${LABCHAT_MYSQL_INCLUDE_DIR})
        target_compile_definitions(storage_test PRIVATE LABCHAT_HAS_MYSQL=1)
        target_link_libraries(storage_test PRIVATE ${LABCHAT_MYSQL_LIBRARY})
        set_target_properties(storage_test PROPERTIES
            BUILD_RPATH "${LABCHAT_LOCAL_DEPS}/usr/lib/${CMAKE_LIBRARY_ARCHITECTURE};${LABCHAT_LOCAL_DEPS}/usr/lib/x86_64-linux-gnu")
    endif()
    add_test(NAME storage_memory COMMAND storage_test)
endif()
