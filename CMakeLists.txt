cmake_minimum_required(VERSION 3.16)
project(cpp_proxy LANGUAGES CXX)

add_executable(cpp_proxy
    src/main.cpp
    src/net.cpp
    src/deepseek.cpp
)

target_compile_features(cpp_proxy PRIVATE cxx_std_17)
set_target_properties(cpp_proxy PROPERTIES CXX_EXTENSIONS OFF)
target_compile_options(cpp_proxy PRIVATE -Wall -Wextra -Wpedantic)
find_package(Threads REQUIRED)
find_package(CURL REQUIRED)
target_link_libraries(cpp_proxy PRIVATE Threads::Threads CURL::libcurl)

add_executable(epoll_health EXCLUDE_FROM_ALL src/epoll_health.cpp)
target_compile_features(epoll_health PRIVATE cxx_std_17)
set_target_properties(epoll_health PROPERTIES CXX_EXTENSIONS OFF)
target_compile_options(epoll_health PRIVATE -Wall -Wextra -Wpedantic)
