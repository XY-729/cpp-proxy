cmake_minimum_required(VERSION 3.16)
project(cpp_proxy LANGUAGES CXX)

add_executable(cpp_proxy src/main.cpp)

target_compile_features(cpp_proxy PRIVATE cxx_std_17)
set_target_properties(cpp_proxy PROPERTIES CXX_EXTENSIONS OFF)
target_compile_options(cpp_proxy PRIVATE -Wall -Wextra -Wpedantic)