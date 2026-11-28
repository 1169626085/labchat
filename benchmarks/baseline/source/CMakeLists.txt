cmake_minimum_required(VERSION 3.16)
project(labchat_baseline LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(labchat
    main.cpp
    operation.cpp
    protocol.cpp
    relay.cpp
    io_shard.cpp
    frame_decoder.cpp
    uring_executor.cpp
    worker_pool.cpp
    database_pool.cpp
    storage.cpp
    redis_cache.cpp)

set(LABCHAT_LOCAL_DEPS "${CMAKE_CURRENT_SOURCE_DIR}/../../../.stage4-deps")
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
    message(STATUS "LabChat: MySQL C API not found; using compatibility store")
endif()

if (MSVC)
    target_compile_options(labchat PRIVATE /W4)
else()
    target_compile_options(labchat PRIVATE -Wall -Wextra -Wpedantic)
endif()
target_link_libraries(labchat PRIVATE uring pthread)

