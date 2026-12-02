cmake_minimum_required(VERSION 3.16)
project(cpp_proxy LANGUAGES C CXX)

find_package(Threads REQUIRED)
find_package(CURL REQUIRED)

find_package(SQLite3 QUIET)
if(SQLite3_FOUND)
    set(CPP_PROXY_SQLITE_TARGET SQLite::SQLite3)
else()
    include(FetchContent)
    FetchContent_Declare(
        sqlite3_amalgamation
        URL https://www.sqlite.org/2024/sqlite-amalgamation-3470200.zip
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(sqlite3_amalgamation)
    add_library(sqlite3_embedded STATIC "${sqlite3_amalgamation_SOURCE_DIR}/sqlite3.c")
    target_include_directories(sqlite3_embedded PUBLIC "${sqlite3_amalgamation_SOURCE_DIR}")
    target_compile_definitions(sqlite3_embedded PRIVATE
        SQLITE_THREADSAFE=1
        SQLITE_ENABLE_FTS5=0
    )
    target_link_libraries(sqlite3_embedded PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
    set(CPP_PROXY_SQLITE_TARGET sqlite3_embedded)
endif()

add_executable(cpp_proxy
    src/main.cpp
    src/net.cpp
    src/config.cpp
    src/http.cpp
    src/logger.cpp
    src/metrics.cpp
    src/crypto.cpp
    src/key_pool.cpp
    src/auth.cpp
    src/usage.cpp
    src/storage.cpp
    src/admin.cpp
    src/reactor.cpp
)

target_compile_features(cpp_proxy PRIVATE cxx_std_17)
set_target_properties(cpp_proxy PROPERTIES CXX_EXTENSIONS OFF)
target_compile_options(cpp_proxy PRIVATE -Wall -Wextra -Wpedantic)
target_include_directories(cpp_proxy PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
)
target_link_libraries(cpp_proxy PRIVATE
    Threads::Threads
    CURL::libcurl
    ${CPP_PROXY_SQLITE_TARGET}
)

add_executable(epoll_health EXCLUDE_FROM_ALL src/epoll_health.cpp)
target_compile_features(epoll_health PRIVATE cxx_std_17)
set_target_properties(epoll_health PROPERTIES CXX_EXTENSIONS OFF)
target_compile_options(epoll_health PRIVATE -Wall -Wextra -Wpedantic)
