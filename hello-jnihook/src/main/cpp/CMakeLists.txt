cmake_minimum_required(VERSION 3.22.1)
project(hellojnihook LANGUAGES C CXX)

add_library(hellojnihook SHARED native-lib.cpp)

target_link_libraries(hellojnihook
    PRIVATE
    log
)
